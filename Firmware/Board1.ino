// ESP32-C3 Super Mini — MAX30102 + MLX90614 + OLED SSD1306
// SDA: GPIO4 | SCL: GPIO5 | UART USB Serial: 115200
// Sensor & filter mengikuti sketch asli, ditambah BLE NimBLE-Arduino 2.x.
// USB CDC On Boot = Enabled untuk Serial Monitor pada ESP32-C3.
// BLE packet CSV: STATUS,BPM,SPO2,TEMP_C; setiap 1 detik.
// STATUS: W=no finger, C=calibrating, M=monitoring, E=MAX30102 error.
// Angka 0 menandakan belum ada hasil valid atau sensor error.

#include <Wire.h>
#include "MAX30105.h"
#include "spo2_algorithm.h"
#include <Adafruit_MLX90614.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <NimBLEDevice.h>

// OLED SSD1306 0.91 inch, 128x32. SDA/SCL share the existing Wire bus.
#define OLED_ADDRESS 0x3C
// Restore 400 kHz after OLED transfers, matching the existing MAX bus setting.
Adafruit_SSD1306 oled(128, 32, &Wire, -1, 400000UL, 400000UL);
bool oledAvailable = false;
unsigned long lastOLEDUpdate = 0;
int lastOLEDState = -1;
void setupOLED();
void updateOLED();
MAX30105 sensor;
Adafruit_MLX90614 mlx = Adafruit_MLX90614();

// =====================================================
// CONFIGURATION MAX30102
// =====================================================
#define BUFFER_SIZE 100
#define FINGER_THRESHOLD 50000
#define CALIBRATION_TIME 10000
#define UPDATE_INTERVAL 1000

// =====================================================
// MLX90614
// =====================================================
#define MLX_READ_INTERVAL 1000
#define TEMP_BUFFER_SIZE 5
float tempBuffer[TEMP_BUFFER_SIZE];
int tempBufferIndex = 0;
int tempBufferCount = 0;
float stableTemperature = 0;
unsigned long lastMLXRead = 0;
bool mlxAvailable = false;
bool mlxHasValidReading = false;

// =====================================================
// BUFFER MAX30102
// =====================================================
uint32_t irBuffer[BUFFER_SIZE];
uint32_t redBuffer[BUFFER_SIZE];
int bufferIndex = 0;

// =====================================================
// RAW RESULT
// =====================================================
int32_t rawSpO2 = 0;
int8_t validSpO2 = 0;
int32_t rawHeartRate = 0;
int8_t validHeartRate = 0;

// =====================================================
// STABLE OUTPUT
// =====================================================
float stableBPM = 0;
float stableSpO2 = 0;

// =====================================================
// MEDIAN BUFFER
// =====================================================
#define MEDIAN_SIZE 5
float bpmHistory[MEDIAN_SIZE];
float spo2History[MEDIAN_SIZE];
int bpmHistoryCount = 0;
int spo2HistoryCount = 0;
int bpmHistoryIndex = 0;
int spo2HistoryIndex = 0;

// =====================================================
// SYSTEM STATE
// =====================================================
enum State
{
  WAIT_FINGER,
  CALIBRATING,
  MONITORING
};
State currentState = WAIT_FINGER;
unsigned long calibrationStart = 0;
unsigned long lastCalibrationPrint = 0;
unsigned long lastOutput = 0;

// =====================================================
// MEDIAN FILTER MAX30102
// =====================================================
float medianFilter(float *data, int size)
{
  float temp[MEDIAN_SIZE];
  for (int i = 0; i < size; i++)
  {
    temp[i] = data[i];
  }
  for (int i = 0; i < size - 1; i++)
  {
    for (int j = i + 1; j < size; j++)
    {
      if (temp[j] < temp[i])
      {
        float x = temp[i];
        temp[i] = temp[j];
        temp[j] = x;
      }
    }
  }
  if (size % 2 == 0)
  {
    return (
      temp[size / 2 - 1] +
      temp[size / 2]
    ) / 2.0;
  }
  return temp[size / 2];
}

// =====================================================
// RESET MAX30102
// =====================================================
void resetMeasurement()
{
  bufferIndex = 0;
  stableBPM = 0;
  stableSpO2 = 0;
  bpmHistoryCount = 0;
  spo2HistoryCount = 0;
  bpmHistoryIndex = 0;
  spo2HistoryIndex = 0;
  for (int i = 0; i < MEDIAN_SIZE; i++)
  {
    bpmHistory[i] = 0;
    spo2History[i] = 0;
  }
}

// =====================================================
// UPDATE BPM
// =====================================================
void updateStableBPM(float newBPM)
{
  // Reject nilai tidak realistis
  if (newBPM < 45 || newBPM > 180)
  {
    return;
  }
  bpmHistory[bpmHistoryIndex] = newBPM;
  bpmHistoryIndex++;
  if (bpmHistoryIndex >= MEDIAN_SIZE)
  {
    bpmHistoryIndex = 0;
  }
  if (bpmHistoryCount < MEDIAN_SIZE)
  {
    bpmHistoryCount++;
  }
  float medianBPM =
    medianFilter(
      bpmHistory,
      bpmHistoryCount
    );
  // Nilai valid pertama
  if (stableBPM == 0)
  {
    stableBPM = medianBPM;
    return;
  }
  float difference =
    medianBPM - stableBPM;
  // Reject perubahan terlalu ekstrem
  if (difference > 25 ||
      difference < -25)
  {
    return;
  }
  // Batasi perubahan maksimum
  if (difference > 8)
  {
    difference = 8;
  }
  if (difference < -8)
  {
    difference = -8;
  }
  // EMA
  stableBPM =
    stableBPM +
    (0.25 * difference);
}

// =====================================================
// UPDATE SPO2
// =====================================================
void updateStableSpO2(float newSpO2)
{
  if (newSpO2 < 80 ||
      newSpO2 > 100)
  {
    return;
  }
  spo2History[spo2HistoryIndex] = newSpO2;
  spo2HistoryIndex++;
  if (spo2HistoryIndex >= MEDIAN_SIZE)
  {
    spo2HistoryIndex = 0;
  }
  if (spo2HistoryCount < MEDIAN_SIZE)
  {
    spo2HistoryCount++;
  }
  float medianSpO2 =
    medianFilter(
      spo2History,
      spo2HistoryCount
    );
  if (stableSpO2 == 0)
  {
    stableSpO2 = medianSpO2;
    return;
  }
  float difference =
    medianSpO2 - stableSpO2;
  // Reject lonjakan besar
  if (difference > 5 ||
      difference < -5)
  {
    return;
  }
  // SpO2 dibuat lebih tahan perubahan
  if (difference > 1.5)
  {
    difference = 1.5;
  }
  if (difference < -1.5)
  {
    difference = -1.5;
  }
  // EMA
  stableSpO2 =
    stableSpO2 +
    (0.12 * difference);
  if (stableSpO2 > 100)
  {
    stableSpO2 = 100;
  }
}

// =====================================================
// CALCULATE HR & SPO2
// =====================================================
void calculateMeasurement()
{
  maxim_heart_rate_and_oxygen_saturation(
    irBuffer,
    BUFFER_SIZE,
    redBuffer,
    &rawSpO2,
    &validSpO2,
    &rawHeartRate,
    &validHeartRate
  );

  // ===================================================
  // HEART RATE
  // ===================================================
  if (validHeartRate == 1)
  {
    if (rawHeartRate >= 45 &&
        rawHeartRate <= 160)
    {
      updateStableBPM(
        rawHeartRate
      );
    }
  }

  // ===================================================
  // SPO2
  // ===================================================
  if (validSpO2 == 1)
  {
    if (rawSpO2 >= 80 &&
        rawSpO2 <= 100)
    {
      updateStableSpO2(
        rawSpO2
      );
    }
  }
}

// =====================================================
// MEDIAN FILTER MLX90614
// =====================================================
float getMedianTemperature()
{
  float temp[TEMP_BUFFER_SIZE];
  for (int i = 0; i < tempBufferCount; i++)
  {
    temp[i] = tempBuffer[i];
  }
  for (int i = 0; i < tempBufferCount - 1; i++)
  {
    for (int j = i + 1; j < tempBufferCount; j++)
    {
      if (temp[j] < temp[i])
      {
        float x = temp[i];
        temp[i] = temp[j];
        temp[j] = x;
      }
    }
  }
  if (tempBufferCount % 2 == 0)
  {
    return (
      temp[tempBufferCount / 2 - 1] +
      temp[tempBufferCount / 2]
    ) / 2.0;
  }
  return temp[tempBufferCount / 2];
}

// =====================================================
// RESET MLX FILTER
// =====================================================
void resetTemperatureFilter()
{
  stableTemperature = 0;
  tempBufferIndex = 0;
  tempBufferCount = 0;
  mlxHasValidReading = false;
  for (int i = 0; i < TEMP_BUFFER_SIZE; i++)
  {
    tempBuffer[i] = 0;
  }
}

// =====================================================
// UPDATE TEMPERATURE
// =====================================================
void updateStableTemperature(float newTemperature)
{
  if (isnan(newTemperature))
  {
    return;
  }
  // Range fisik MLX90614
  if (newTemperature < -70 ||
      newTemperature > 380)
  {
    return;
  }
  mlxHasValidReading = true;
  tempBuffer[tempBufferIndex] =
    newTemperature;
  tempBufferIndex++;
  if (tempBufferIndex >= TEMP_BUFFER_SIZE)
  {
    tempBufferIndex = 0;
  }
  if (tempBufferCount < TEMP_BUFFER_SIZE)
  {
    tempBufferCount++;
  }
  // Belum cukup untuk median
  if (tempBufferCount < TEMP_BUFFER_SIZE)
  {
    return;
  }
  float medianTemperature =
    getMedianTemperature();
  // Nilai pertama setelah 5 sampel
  if (stableTemperature == 0)
  {
    stableTemperature =
      medianTemperature;
    return;
  }
  // EMA
  // Suhu berubah jauh lebih lambat daripada HR
  stableTemperature =
    stableTemperature +
    0.20 *
    (medianTemperature -
     stableTemperature);
}

// =====================================================
// READ MLX90614
// =====================================================
void readMLXTemperature()
{
  if (!mlxAvailable)
  {
    return;
  }
  if (millis() -
      lastMLXRead <
      MLX_READ_INTERVAL)
  {
    return;
  }
  lastMLXRead =
    millis();

  // ---------------------------------------------------
  // MLX90614 dibaca pada 100 kHz
  // ---------------------------------------------------
  Wire.setClock(100000);
  float temperature =
    mlx.readObjectTempC();

  // ---------------------------------------------------
  // SELESAI membaca MLX.
  // Kembalikan bus ke 400 kHz untuk MAX30102.
  // ---------------------------------------------------
  Wire.setClock(400000);
  updateStableTemperature(
    temperature
  );
}

// =====================================================
// BLE SERVICE (harus identik dengan kode ESP32 receiver)
// =====================================================
#define BLE_SERVICE_UUID "7d3b6001-8acc-4a84-9093-1b90004d8891"
#define BLE_DATA_UUID    "7d3b6002-8acc-4a84-9093-1b90004d8891"

NimBLEServer* bleServer = nullptr;
NimBLECharacteristic* bleData = nullptr;
bool maxAvailable = false;
unsigned long lastBLEUpdate = 0;

class VitalServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* server, NimBLEConnInfo& info) override {
    Serial.println("BLE: ESP32 receiver tersambung");
  }
  void onDisconnect(NimBLEServer* server, NimBLEConnInfo& info, int reason) override {
    Serial.println("BLE: receiver terputus, advertising ulang");
    NimBLEDevice::startAdvertising();
  }
};
VitalServerCallbacks bleCallbacks;

void setupBLE() {
  NimBLEDevice::init("VitalMonitor-C3");
  bleServer = NimBLEDevice::createServer();
  bleServer->setCallbacks(&bleCallbacks);

  NimBLEService* service = bleServer->createService(BLE_SERVICE_UUID);
  bleData = service->createCharacteristic(
      BLE_DATA_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  bleData->setValue("W,0,0,0.0");
  service->start();

  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setName("VitalMonitor-C3");
  adv->addServiceUUID(BLE_SERVICE_UUID);
  adv->enableScanResponse(true);
  adv->start();
  Serial.println("BLE: VitalMonitor-C3 advertising");
}

// Maks. 20 bytes, sehingga tetap aman pada MTU BLE default (ATT 23).
void sendBLE() {
  if (millis() - lastBLEUpdate < 1000) return;
  lastBLEUpdate = millis();

  char state = !maxAvailable ? 'E' :
               currentState == WAIT_FINGER ? 'W' :
               currentState == CALIBRATING ? 'C' : 'M';
  float bpm = (state == 'M' && stableBPM > 0 && bpmHistoryCount >= 3)
                 ? stableBPM : 0;
  float spo2 = (state == 'M' && stableSpO2 > 0 && spo2HistoryCount >= 3)
                  ? stableSpO2 : 0;
  float temp = (state == 'M' && mlxAvailable &&
                stableTemperature > 0 && tempBufferCount >= TEMP_BUFFER_SIZE)
                   ? stableTemperature : 0;

  char payload[24];
  // Bulatkan BPM & SpO2; suhu ditampilkan 1 angka desimal via BLE.
  // Panjang maksimum data normal: "M,180,100,380.0" = 15 byte.
  snprintf(payload, sizeof(payload), "%c,%.0f,%.0f,%.1f",
           state, bpm, spo2, temp);
  bleData->setValue(payload);
  if (bleServer->getConnectedCount() > 0) {
    bleData->notify();
    Serial.print("BLE TX: ");
    Serial.println(payload);
  }
}

// =====================================================
// SETUP
// =====================================================
void setup()
{
  Serial.begin(115200);
  Wire.begin(4, 5);  // ESP32-C3 Super Mini: SDA = GPIO4, SCL = GPIO5
  setupOLED();
  setupBLE();

  // ===================================================
  // MAX30102
  // ===================================================
  maxAvailable = sensor.begin(Wire, I2C_SPEED_FAST);
  if (!maxAvailable) {
    Serial.println("MAX30102 tidak ditemukan: BLE tetap aktif, status E.");
  }

  // ===================================================
  // SENSOR CONFIG
  // ===================================================
  byte ledBrightness = 60;
  byte sampleAverage = 4;
  byte ledMode = 2;
  int sampleRate = 100;
  int pulseWidth = 411;
  int adcRange = 4096;
  if (maxAvailable) {
    sensor.setup(
      ledBrightness,
      sampleAverage,
      ledMode,
      sampleRate,
      pulseWidth,
      adcRange
    );
  }

  // ===================================================
  // MLX90614
  // Init MLX pada 100 kHz.
  // ===================================================
  Wire.setClock(100000);
  mlxAvailable =
    mlx.begin();

  // Setelah MLX selesai init,
  // MAX kembali memakai 400 kHz.
  Wire.setClock(400000);
  if (mlxAvailable)
  {
    Serial.println(
      "MLX90614 detected."
    );
  }
  else
  {
    Serial.println(
      "MLX90614 TIDAK ditemukan!"
    );
  }
  resetTemperatureFilter();
  Serial.println();
  Serial.println(
    "======================================"
  );
  Serial.println(
    "MAX30102 + MLX90614 Monitor"
  );
  Serial.println(
    "======================================"
  );
  Serial.println(
    "Get Started."
  );
}

// =====================================================
// LOOP
// =====================================================
void loop()
{
  // ===================================================
  // MAX30102
  //
  // PRIORITAS UTAMA:
  // proses FIFO MAX sampai selesai.
  // ===================================================
  if (maxAvailable) {
  sensor.check();
  while (sensor.available())
  {
    uint32_t ir =
      sensor.getFIFOIR();
    uint32_t red =
      sensor.getFIFORed();
    sensor.nextSample();

    // =================================================
    // FINGER REMOVED
    // =================================================
    if (ir < FINGER_THRESHOLD)
    {
      if (currentState != WAIT_FINGER)
      {
        Serial.println();
        Serial.println(
          "Finger removed."
        );
        Serial.println(
          "Get Started."
        );
        currentState =
          WAIT_FINGER;
        resetMeasurement();
      }
      continue;
    }

    // =================================================
    // NEW FINGER
    // =================================================
    if (currentState == WAIT_FINGER)
    {
      resetMeasurement();
      resetTemperatureFilter();
      calibrationStart =
        millis();
      lastCalibrationPrint =
        0;
      currentState =
        CALIBRATING;
      Serial.println();
      Serial.println(
        "Finger detected."
      );
      Serial.println(
        "Calibrating sensor..."
      );
    }

    // =================================================
    // COLLECT BUFFER MAX30102
    // =================================================
    irBuffer[bufferIndex] =
      ir;
    redBuffer[bufferIndex] =
      red;
    bufferIndex++;
    if (bufferIndex >= BUFFER_SIZE)
    {
      calculateMeasurement();

      // =================================================
      // OVERLAPPING WINDOW
      // =================================================
      for (
        int i = 25;
        i < BUFFER_SIZE;
        i++
      )
      {
        irBuffer[i - 25] =
          irBuffer[i];
        redBuffer[i - 25] =
          redBuffer[i];
      }
      bufferIndex =
        BUFFER_SIZE - 25;
    }
  }
  } // akhir pembacaan FIFO saat MAX30102 tersedia

  // =====================================================
  // MLX DIBACA SETELAH FIFO MAX30102 HABIS
  // =====================================================
  if (currentState == CALIBRATING ||
      currentState == MONITORING)
  {
    readMLXTemperature();
  }

  // =====================================================
  // CALIBRATION 10 SECONDS
  // =====================================================
  if (currentState == CALIBRATING)
  {
    if (millis() -
        lastCalibrationPrint >=
        1000)
    {
      lastCalibrationPrint =
        millis();
      int elapsed =
        (millis() -
         calibrationStart) /
        1000;
      int remaining =
        10 - elapsed;
      if (remaining < 0)
      {
        remaining = 0;
      }
      Serial.print(
        "Calibrating: "
      );
      Serial.print(
        remaining
      );
      Serial.println(
        " s"
      );
    }

    // =================================================
    // Setelah 10 detik
    // =================================================
    if (millis() -
        calibrationStart >=
        CALIBRATION_TIME)
    {
      Serial.println();
      Serial.println(
        "Calibration complete."
      );
      Serial.println(
        "Measurement started."
      );
      Serial.println(
        "======================================"
      );
      currentState =
        MONITORING;
      lastOutput =
        millis();
    }
  }

  // =====================================================
  // MONITORING
  // =====================================================
  if (currentState == MONITORING)
  {
    if (millis() -
        lastOutput >=
        UPDATE_INTERVAL)
    {
      lastOutput =
        millis();

      // =================================================
      // HEART RATE
      // =================================================
      Serial.print(
        "HR: "
      );
      if (stableBPM > 0 &&
          bpmHistoryCount >= 3)
      {
        Serial.print(
          stableBPM,
          1
        );
      }
      else
      {
        Serial.print(
          "--"
        );
      }
      Serial.print(
        " BPM"
      );

      // =================================================
      // SPO2
      // =================================================
      Serial.print(
        " | SpO2: "
      );
      if (stableSpO2 > 0 &&
          spo2HistoryCount >= 3)
      {
        Serial.print(
          stableSpO2,
          1
        );
      }
      else
      {
        Serial.print(
          "--"
        );
      }
      Serial.print(
        " %"
      );
      
      // =================================================
      // TEMPERATURE
      // =================================================
      Serial.print(
        " | Temp: "
      );
      if (!mlxAvailable)
      {
        Serial.println(
          "MLX ERROR"
        );
      }
      else if (
        stableTemperature > 0 &&
        tempBufferCount >=
        TEMP_BUFFER_SIZE
      )
      {
        Serial.print(
          stableTemperature,
          2
        );
        Serial.println(
          " C"
        );
      }
      else if (
        !mlxHasValidReading
      )
      {
        Serial.println(
          "READ ERROR"
        );
      }
      else
      {
        Serial.println(
          "-- C"
        );
      }
    }
  }
  updateOLED(); // Tampilan dan algoritma measurement asli dipertahankan.
  sendBLE();    // Kirim data sensor melalui BLE setiap 1 detik.
}

// ================= OLED DISPLAY ONLY =================
void oledCenter(const char *text, int x, int y, int width, uint8_t size)
{
  oled.setTextSize(size);
  int16_t bx, by;
  uint16_t w, h;
  oled.getTextBounds(text, 0, 0, &bx, &by, &w, &h);
  oled.setCursor(x + (width - (int)w) / 2, y);
  oled.print(text);
}

void setupOLED()
{
  Wire.beginTransmission(OLED_ADDRESS);
  if (Wire.endTransmission() != 0) {
    Serial.println("OLED tidak terdeteksi di 0x3C; sensor tetap berjalan.");
    return;
  }
  // Wire is already initialized; do not initialize it again.
  oledAvailable = oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS, false, false);
  if (!oledAvailable) {
    Serial.println("OLED gagal inisialisasi; sensor tetap berjalan.");
    return;
  }
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextWrap(false);
  oledCenter("VITAL MONITOR", 0, 2, 128, 1);
  oled.drawFastHLine(4, 12, 120, SSD1306_WHITE);
  oledCenter("Memulai sensor...", 0, 21, 128, 1);
  oled.display();
}

void updateOLED()
{
  if (!oledAvailable) return;
  unsigned long now = millis();
  // One refresh per second, plus state transitions. No delay or animation loop.
  if ((int)currentState == lastOLEDState && now - lastOLEDUpdate < 1000) return;
  lastOLEDUpdate = now;
  lastOLEDState = (int)currentState;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);

  if (!maxAvailable) {
    oledCenter("MAX30102 ERROR", 0, 12, 128, 1);
    oled.display();
    return;
  }

  if (currentState == WAIT_FINGER) {
    // Static heart icon, not a measured pulse indicator.
    oled.fillCircle(8, 6, 3, SSD1306_WHITE);
    oled.fillCircle(14, 6, 3, SSD1306_WHITE);
    oled.fillTriangle(5, 7, 17, 7, 11, 14, SSD1306_WHITE);
    oled.setCursor(25, 4);
    oled.print("VITAL MONITOR");
    oled.drawFastHLine(0, 17, 128, SSD1306_WHITE);
    oledCenter("Get Started", 0, 23, 128, 1);
  }
  else if (currentState == CALIBRATING) {
    unsigned long elapsed = now - calibrationStart;
    if (elapsed > CALIBRATION_TIME) elapsed = CALIBRATION_TIME;
    unsigned long remaining = (CALIBRATION_TIME - elapsed + 999) / 1000;
    char label[24];
    snprintf(label, sizeof(label), "WARMUP %lu s", remaining);
    oledCenter(label, 0, 0, 128, 1);
    oled.drawRoundRect(8, 11, 112, 8, 2, SSD1306_WHITE);
    int fillWidth = (elapsed * 108UL) / CALIBRATION_TIME;
    if (fillWidth > 0) oled.fillRect(10, 13, fillWidth, 4, SSD1306_WHITE);
    oledCenter("Calculating", 0, 24, 128, 1);
  }
  else {
    oled.drawFastVLine(41, 0, 32, SSD1306_WHITE);
    oled.drawFastVLine(84, 0, 32, SSD1306_WHITE);
    oledCenter("BPM", 0, 0, 41, 1);
    oledCenter("O2 %", 42, 0, 42, 1);
    oledCenter("SUHU", 85, 0, 43, 1);
    oled.drawFastHLine(2, 9, 37, SSD1306_WHITE);
    oled.drawFastHLine(44, 9, 38, SSD1306_WHITE);
    oled.drawFastHLine(87, 9, 39, SSD1306_WHITE);
    char value[16];
    // Round only the displayed text; stableBPM/stableSpO2 remain unchanged.
    if (stableBPM > 0 && bpmHistoryCount >= 3)
      snprintf(value, sizeof(value), "%.0f", stableBPM);
    else snprintf(value, sizeof(value), "--");
    oledCenter(value, 0, 13, 41, 2);
    if (stableSpO2 > 0 && spo2HistoryCount >= 3)
      snprintf(value, sizeof(value), "%.0f", stableSpO2);
    else snprintf(value, sizeof(value), "--");
    oledCenter(value, 42, 11, 42, 2);
    
    if (!mlxAvailable) snprintf(value, sizeof(value), "ERR");
    else if (stableTemperature > 0 && tempBufferCount >= TEMP_BUFFER_SIZE)
      snprintf(value, sizeof(value), "%.2f", stableTemperature);
    else if (!mlxHasValidReading) snprintf(value, sizeof(value), "ERR");
    else snprintf(value, sizeof(value), "--");
    oledCenter(value, 85, 14, 43, 1);
    oled.drawCircle(102, 26, 1, SSD1306_WHITE);
    oled.setTextSize(1);
    oled.setCursor(106, 25);
    oled.print("C");
  }
  oled.display();
}