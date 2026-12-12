/*
  BOARD 2 — ESP32-WROOM-32 / DevKit
  MPU6050 (I2C) + BLE Central/Client (dari ESP32-C3) + GPS + LoRa TX

  Input BLE Board 1: STATUS,BPM,SPO2,TEMP_C
  Output LoRa Board 3: DEVICE_ID,BPM,SPO2,TEMP_C,LAT,LON,FALL,ACTIVITY
  Board 3 emits JSON CRLF matching the Senseresq Node.js serial listener.

  Library:
    Adafruit MPU6050, Adafruit Unified Sensor, Adafruit BusIO
    NimBLE-Arduino 2.x, LoRa by Sandeep Mistry, TinyGPSPlus

  STATUS WEBSITE: Active / Idle / Fall Detected (enum FallState: 3 nilai).
  INTERNAL FALL DETECTION: tahap teknis disimpan di enum DetectionPhase.

  IMPORTANT: Deteksi jatuh dan klasifikasi Active/Idle adalah prototipe
  berbasis ambang, bukan sistem keselamatan yang tervalidasi.
  Sensor tunggal tidak dapat membedakan semua postur duduk diam dari idle.
*/

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <NimBLEDevice.h>
#include <SPI.h>
#include <LoRa.h>
#include <TinyGPSPlus.h>
#include <math.h>
#include <string.h>

// ==================== TIPE DATA ====================
// Letakkan di sini: perbaikan error 'Vector3 does not name a type'.
// Hanya tiga STATUS untuk website/backend:
// 0 = Idle, 1 = Active, 2 = Fall (keluar sebagai "Fall Detected").
enum FallState {
  STATE_IDLE = 0,
  STATE_ACTIVE = 1,
  STATE_FALL = 2
};

// Tahapan TEKNIS deteksi jatuh dipisahkan dari status website.
// Ini bukan status website, melainkan urutan pemeriksaan kejadian.
enum DetectionPhase {
  PHASE_MONITOR,
  PHASE_FREEFALL,
  PHASE_IMPACT,
  PHASE_POST_IMPACT,
  PHASE_NON_FALL,
  PHASE_COOLDOWN
};

// Penampung vektor sensor (x, y, z).
// Harus dideklarasikan sebelum fungsi-fungsi yang memakainya.
struct Vector3 {
  float x;
  float y;
  float z;
};

// ==================== PIN / KONFIGURASI ====================
#define SDA_PIN 21
#define SCL_PIN 22
#define SERIAL_BAUD 115200

// ==================== TAMBAHAN: BUZZER + BUTTON RESET ====================
// Button reset di GPIO25 ke GND (INPUT_PULLUP); buzzer aktif HIGH di GPIO27.
#define BUZZER_PIN 27
#define RESET_BUTTON_PIN 25
const unsigned long BUTTON_DEBOUNCE_MS = 50;

// Ambang parameter fisiologis dari tabel dasar teori.
// Batas bawah dan atas termasuk kategori NORMAL.
const float HR_MIN_NORMAL = 60.0f;
const float HR_MAX_NORMAL = 175.0f;
const float TEMP_MIN_NORMAL = 36.4f;
const float TEMP_MAX_NORMAL = 37.6f;
const float SPO2_MIN_NORMAL = 95.0f;
const float SPO2_MAX_NORMAL = 100.0f;
const unsigned long MONITOR_PRINT_INTERVAL = 1000;

// ID harus sudah terdaftar pada tabel Device di database Senseresq.
// Panjang maksimum 10 karakter (VARCHAR(10)).
#define DEVICE_ID "DEV001"

// Agar tidak mengirim pembacaan 0 palsu ke perhitungan kesehatan backend,
// default menunggu GPS fix dan data vital yang benar-benar tersedia.
// Ubah hanya jika backend sudah mendukung data invalid / null.
const bool REQUIRE_VALID_VITAL = true;
const bool REQUIRE_GPS_FIX = false;


// LoRa SX1278 — BOARD 2, ESP32-WROOM
#define LORA_SCK 18
#define LORA_MISO 19
#define LORA_MOSI 23
#define LORA_SS 5
#define LORA_RST 14
#define LORA_DIO0 26
#define LORA_FREQUENCY 433E6

// GPS NEO-M8N, ubah bila modul dipasang di pin lain
#define GPS_RX_PIN 16
#define GPS_TX_PIN 17
#define GPS_BAUD 9600

#define BLE_SERVICE_UUID "7d3b6001-8acc-4a84-9093-1b90004d8891"
#define BLE_DATA_UUID    "7d3b6002-8acc-4a84-9093-1b90004d8891"

// ==================== MPU: PARAMETER DETEKSI JATUH ====================
// Nilai dipertahankan sesuai parameter yang digunakan pada sketch sebelumnya.
const float GRAVITY = 9.80665f;
const float FREEFALL_THRESHOLD = 0.65f;
const unsigned long FREEFALL_MIN_TIME = 60;
const unsigned long FREEFALL_TIMEOUT = 1000;
const float IMPACT_THRESHOLD = 2.20f;
const float IMPACT_GYRO_THRESHOLD = 120.0f;
const float HARD_IMPACT_THRESHOLD = 3.00f;
const float HARD_IMPACT_GYRO = 220.0f;
const float FALL_ORIENTATION_CHANGE = 50.0f;
const float SAFE_ORIENTATION_CHANGE = 35.0f;
const float STILL_ACC_MIN = 0.82f;
const float STILL_ACC_MAX = 1.18f;
const float STILL_GYRO_MAX = 35.0f;
const unsigned long QUIET_REQUIRED = 700;
const unsigned long IMPACT_SETTLE_TIME = 250;
const unsigned long POST_IMPACT_TIMEOUT = 3500;
const unsigned long SAMPLE_INTERVAL = 10; // nominal 100 Hz
const float SENSOR_FILTER_ALPHA = 0.25f;
const unsigned long LORA_SEND_INTERVAL = 1000;

// ==================== GLOBAL MPU ====================
Adafruit_MPU6050 mpu;
bool mpuReady = false;
uint8_t mpuAddress = 0;
FallState currentState = STATE_IDLE;
DetectionPhase detectionPhase = PHASE_MONITOR;
unsigned long lastSampleTime = 0;
unsigned long stateStartTime = 0;
unsigned long freefallStartTime = 0;
unsigned long impactTime = 0;
unsigned long quietTime = 0;
unsigned long sampleId = 0;
unsigned long fallCount = 0;
unsigned long rejectedCount = 0;

float filteredAccelMag = 1.0f;  // g
float filteredGyroMag = 0.0f;   // derajat per detik
float rawAx = 0, rawAy = 0, rawAz = 0;
float rawGx = 0, rawGy = 0, rawGz = 0;
float gyroBiasX = 0, gyroBiasY = 0, gyroBiasZ = 0;
Vector3 stableGravity = {0, 0, 1};
Vector3 preImpactOrientation = {0, 0, 1};
Vector3 postImpactOrientation = {0, 0, 1};
bool stableOrientationValid = false;
bool postOrientationValid = false;
float postOrientationAngle = 0;
// Aktivitas: toleransi sejenak saat gerakan berhenti agar status tidak bergetar.
const unsigned long ACTIVITY_HOLD_MS = 3500;
const float ACTIVE_ACCEL_DEVIATION = 0.08f; // g
const float ACTIVE_GYRO_THRESHOLD = 8.0f;  // derajat/detik
// Orientasi relatif posisi awal membantu mengenali beberapa postur duduk.
// Ini bukan pendeteksi duduk yang pasti (khususnya duduk tegak).
const float POSTURE_ACTIVE_ANGLE = 25.0f;
unsigned long lastMotionTime = 0;
bool motionSeen = false;
Vector3 initialOrientation = {0.0f, 0.0f, 1.0f};
bool initialOrientationValid = false;

// ==================== GLOBAL BLE ====================
NimBLEClient* vitalClient = nullptr;
NimBLERemoteCharacteristic* vitalCharacteristic = nullptr;
volatile bool vitalBLEConnected = false;
portMUX_TYPE vitalPacketMux = portMUX_INITIALIZER_UNLOCKED;
char vitalPacketBuffer[40] = "W,0,0,0.0";
volatile bool vitalPacketNew = false;
char vitalStatus = 'W';
float vitalBPM = 0.0f;
float vitalSpO2 = 0.0f;
float vitalTempC = 0.0f;
unsigned long lastVitalPacketTime = 0;
bool vitalDataReceived = false;

// ==================== GLOBAL LORA & GPS ====================
bool loraReady = false;
unsigned long lastLoRaSend = 0;
HardwareSerial GPSSerial(2);
TinyGPSPlus gps;
double gpsLatitude = 0.0;
double gpsLongitude = 0.0;
bool gpsHasFix = false;

// ==================== GLOBAL TAMBAHAN: BUZZER, BUTTON, MONITOR ====================
bool buzzerOn = false;
bool alarmMuted = false;  // Status alarm sudah dibisukan oleh button
bool buttonLastReading = HIGH;
bool buttonStableState = HIGH;
unsigned long buttonLastChangeTime = 0;
unsigned long lastMonitorPrint = 0;

// ==================== FUNGSI VECTOR ====================
float vectorLength(Vector3 v) {
  return sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
}

Vector3 normalizeVector(Vector3 v) {
  float length = vectorLength(v);

  // Vektor dengan panjang hampir 0 tidak punya arah.
  // Kembalikan vektor nol (jangan mengarang arah gravitasi).
  if (length < 0.00001f) {
    return {0.0f, 0.0f, 0.0f};
  }

  return {v.x / length, v.y / length, v.z / length};
}

float angleBetweenVectors(Vector3 a, Vector3 b) {
  if (vectorLength(a) < 0.00001f || vectorLength(b) < 0.00001f) {
    return 0.0f; // data belum cukup untuk menghitung sudut
  }

  a = normalizeVector(a);
  b = normalizeVector(b);

  float d = a.x * b.x + a.y * b.y + a.z * b.z;
  d = constrain(d, -1.0f, 1.0f);
  return acosf(d) * 180.0f / PI;
}

// Nama status harus persis seperti enumerasi website.
const char* getStateName(FallState state) {
  switch (state) {
    case STATE_ACTIVE: return "Active";
    case STATE_IDLE:   return "Idle";
    case STATE_FALL:   return "Fall Detected";
    default:           return "Idle";
  }
}

const char* getPhaseName(DetectionPhase phase) {
  switch (phase) {
    case PHASE_MONITOR:     return "MONITOR";
    case PHASE_FREEFALL:    return "FREEFALL";
    case PHASE_IMPACT:      return "IMPACT";
    case PHASE_POST_IMPACT: return "POST_IMPACT";
    case PHASE_NON_FALL:    return "NON_FALL";
    case PHASE_COOLDOWN:    return "COOLDOWN";
    default:                return "UNKNOWN";
  }
}

// Perubahan status yang dikirim ke website: hanya Active / Idle / Fall.
void setState(FallState newState) {
  if (currentState == newState) return;
  currentState = newState;

  Serial.print("ACTIVITY_STATUS:");
  Serial.println(getStateName(currentState));

  if (newState == STATE_FALL) {
    fallCount++;
    Serial.println("WARNING:FALL_DETECTED; ketik R di Serial Monitor untuk reset");
  }
}

// Perubahan fase internal, tidak dikirim sebagai activity_status.
void setDetectionPhase(DetectionPhase newPhase) {
  if (detectionPhase == newPhase) return;
  detectionPhase = newPhase;
  stateStartTime = millis();

  if (newPhase == PHASE_NON_FALL) {
    rejectedCount++;
  }

  Serial.print("FALL_PHASE:");
  Serial.println(getPhaseName(detectionPhase));
}

void savePreImpactOrientation(Vector3 accelVector) {
  preImpactOrientation = stableOrientationValid
                         ? stableGravity
                         : normalizeVector(accelVector);
  postOrientationValid = false;
  postOrientationAngle = 0;
  quietTime = 0;
}

void updateStableOrientation(Vector3 accelVector, float accMag, float gyrMag) {
  if (accMag >= STILL_ACC_MIN && accMag <= STILL_ACC_MAX &&
      gyrMag <= STILL_GYRO_MAX) {
    Vector3 direction = normalizeVector(accelVector);
    if (!stableOrientationValid) {
      stableGravity = direction;
      stableOrientationValid = true;
    } else {
      const float alpha = 0.05f;
      stableGravity = normalizeVector({
        (1 - alpha) * stableGravity.x + alpha * direction.x,
        (1 - alpha) * stableGravity.y + alpha * direction.y,
        (1 - alpha) * stableGravity.z + alpha * direction.z
      });
    }
  }
}

void updatePostImpactOrientation(Vector3 accelVector, float accMag) {
  if (accMag < STILL_ACC_MIN || accMag > STILL_ACC_MAX) return;
  Vector3 direction = normalizeVector(accelVector);
  if (!postOrientationValid) {
    postImpactOrientation = direction;
    postOrientationValid = true;
  } else {
    const float alpha = 0.10f;
    postImpactOrientation = normalizeVector({
      (1 - alpha) * postImpactOrientation.x + alpha * direction.x,
      (1 - alpha) * postImpactOrientation.y + alpha * direction.y,
      (1 - alpha) * postImpactOrientation.z + alpha * direction.z
    });
  }
  postOrientationAngle = angleBetweenVectors(preImpactOrientation, postImpactOrientation);
}

bool beginMPU() {
  if (mpu.begin(0x68, &Wire)) {
    mpuAddress = 0x68;
    return true;
  }
  if (mpu.begin(0x69, &Wire)) {
    mpuAddress = 0x69;
    return true;
  }
  return false;
}

void calibrateGyroscope() {
  const int n = 300;
  float bx = 0, by = 0, bz = 0;
  Serial.println("INFO:Biarkan MPU6050 diam untuk kalibrasi gyro");
  for (int i = 0; i < n; i++) {
    sensors_event_t a, g, t;
    mpu.getEvent(&a, &g, &t);
    bx += g.gyro.x;
    by += g.gyro.y;
    bz += g.gyro.z;
    delay(5);
  }
  gyroBiasX = bx / n;
  gyroBiasY = by / n;
  gyroBiasZ = bz / n;
}

// ==================== ALGORITMA FALL DETECTION ====================
// Threshold dan urutan pemeriksaan dari program awal dipertahankan.
// Tahapan pemeriksaan menggunakan detectionPhase, bukan FallState website.
void processFallState(Vector3 accel, float accMag, float gyrMag, unsigned long now) {
  // Jika sudah Fall, peringatan tetap terkunci sampai di-reset.
  if (currentState == STATE_FALL) return;

  bool impact = accMag > IMPACT_THRESHOLD && gyrMag > IMPACT_GYRO_THRESHOLD;
  bool hardImpact = accMag > HARD_IMPACT_THRESHOLD && gyrMag > HARD_IMPACT_GYRO;

  switch (detectionPhase) {
    case PHASE_MONITOR:
      updateStableOrientation(accel, accMag, gyrMag);
      if (accMag < FREEFALL_THRESHOLD) {
        if (freefallStartTime == 0) freefallStartTime = now;
        if (now - freefallStartTime >= FREEFALL_MIN_TIME) {
          savePreImpactOrientation(accel);
          setDetectionPhase(PHASE_FREEFALL);
        }
      } else {
        freefallStartTime = 0;
      }
      if (hardImpact && detectionPhase == PHASE_MONITOR) {
        savePreImpactOrientation(accel);
        impactTime = now;
        setDetectionPhase(PHASE_IMPACT);
      }
      break;

    case PHASE_FREEFALL:
      if (impact || hardImpact) {
        impactTime = now;
        setDetectionPhase(PHASE_IMPACT);
      } else if (now - stateStartTime > FREEFALL_TIMEOUT) {
        setDetectionPhase(PHASE_NON_FALL);
      }
      break;

    case PHASE_IMPACT:
      if (now - impactTime >= IMPACT_SETTLE_TIME) {
        quietTime = 0;
        setDetectionPhase(PHASE_POST_IMPACT);
      }
      break;

    case PHASE_POST_IMPACT: {
      updatePostImpactOrientation(accel, accMag);

      bool quiet = accMag >= STILL_ACC_MIN && accMag <= STILL_ACC_MAX &&
                   gyrMag <= STILL_GYRO_MAX;
      if (quiet) {
        if (quietTime == 0) quietTime = now;
      } else {
        quietTime = 0;
      }

      if (quietTime != 0 && now - quietTime >= QUIET_REQUIRED) {
        if (postOrientationValid && postOrientationAngle >= FALL_ORIENTATION_CHANGE) {
          setState(STATE_FALL);
        } else if (postOrientationValid && postOrientationAngle <= SAFE_ORIENTATION_CHANGE) {
          setDetectionPhase(PHASE_NON_FALL);
        }
      }

      if (currentState != STATE_FALL &&
          detectionPhase == PHASE_POST_IMPACT &&
          now - stateStartTime >= POST_IMPACT_TIMEOUT) {
        setDetectionPhase(PHASE_NON_FALL);
      }
      break;
    }

    case PHASE_NON_FALL:
      if (now - stateStartTime > 500) setDetectionPhase(PHASE_COOLDOWN);
      break;

    case PHASE_COOLDOWN:
      if (now - stateStartTime > 1500) {
        freefallStartTime = 0;
        setDetectionPhase(PHASE_MONITOR);
      }
      break;
  }
}

// ==================== KLASIFIKASI 3 STATUS ====================
void updateActivityStatus(unsigned long now, Vector3 accel,
                          float accMag, float gyrMag) {
  if (currentState == STATE_FALL) return;

  // Lari, berjalan, melompat, berpindah duduk, dll. dianggap gerak / Active.
  bool moving = (fabsf(accMag - 1.0f) > ACTIVE_ACCEL_DEVIATION ||
                 gyrMag > ACTIVE_GYRO_THRESHOLD);
  if (moving) {
    lastMotionTime = now;
    motionSeen = true;
  }

  // Saat sensor miring relatif posisi awal (misalnya beberapa postur duduk),
  // status bisa tetap Active walau sensor sedang relatif diam.
  // Harus dikalibrasi saat awal dipasang pada posisi referensi.
  bool differentPosture = false;
  if (initialOrientationValid &&
      accMag >= STILL_ACC_MIN && accMag <= STILL_ACC_MAX &&
      gyrMag <= STILL_GYRO_MAX) {
    float angle = angleBetweenVectors(initialOrientation, accel);
    differentPosture = (angle >= POSTURE_ACTIVE_ANGLE);
  }

  // Pertahankan Active selama tahapan kandidat jatuh berlangsung.
  bool checkingFall = (detectionPhase == PHASE_FREEFALL ||
                       detectionPhase == PHASE_IMPACT ||
                       detectionPhase == PHASE_POST_IMPACT);
  bool recentlyMoved = motionSeen &&
                       (now - lastMotionTime < ACTIVITY_HOLD_MS);

  if (checkingFall || moving || recentlyMoved || differentPosture) {
    setState(STATE_ACTIVE);
  } else {
    setState(STATE_IDLE);
  }
}

void readMPU() {
  sensors_event_t a, g, t;
  mpu.getEvent(&a, &g, &t);
  rawAx = a.acceleration.x;
  rawAy = a.acceleration.y;
  rawAz = a.acceleration.z;
  rawGx = (g.gyro.x - gyroBiasX) * 180.0f / PI;
  rawGy = (g.gyro.y - gyroBiasY) * 180.0f / PI;
  rawGz = (g.gyro.z - gyroBiasZ) * 180.0f / PI;
  float accMag = sqrtf(rawAx * rawAx + rawAy * rawAy + rawAz * rawAz) / GRAVITY;
  float gyrMag = sqrtf(rawGx * rawGx + rawGy * rawGy + rawGz * rawGz);
  filteredAccelMag += SENSOR_FILTER_ALPHA * (accMag - filteredAccelMag);
  filteredGyroMag += SENSOR_FILTER_ALPHA * (gyrMag - filteredGyroMag);
  Vector3 vectorAccel = {rawAx, rawAy, rawAz};
  unsigned long now = millis();
  processFallState(vectorAccel, filteredAccelMag, filteredGyroMag, now);
  updateActivityStatus(now, vectorAccel, filteredAccelMag, filteredGyroMag);
  sampleId++;
}

void handleSerialCommand() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == 'R' || c == 'r') {
      bool wasFall = (currentState == STATE_FALL);

      freefallStartTime = 0;
      quietTime = 0;
      postOrientationAngle = 0.0f;
      postOrientationValid = false;
      motionSeen = false;
      lastMotionTime = 0;

      // Hindari deteksi ulang akibat gerakan saat reset.
      if (wasFall) {
        setDetectionPhase(PHASE_COOLDOWN);
      } else {
        setDetectionPhase(PHASE_MONITOR);
      }
      setState(STATE_IDLE);
      Serial.println("INFO:FALL_STATE_RESET");
    }
  }
}

// ==================== BLE RX ====================
void onVitalData(NimBLERemoteCharacteristic* chr,
                 uint8_t* raw, size_t length, bool isNotify) {
  if (length == 0 || length >= sizeof(vitalPacketBuffer)) return;
  portENTER_CRITICAL(&vitalPacketMux);
  memcpy(vitalPacketBuffer, raw, length);
  vitalPacketBuffer[length] = '\0';
  vitalPacketNew = true;
  portEXIT_CRITICAL(&vitalPacketMux);
}

class VitalClientCallbacks : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient* c, int reason) override {
    vitalBLEConnected = false;
    vitalCharacteristic = nullptr;
  }
};
VitalClientCallbacks vitalCallbacks;

void vitalBLETask(void* parameter) {
  NimBLEDevice::init("VitalReceiver-ESP32");
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setActiveScan(true);
  scan->setInterval(45);
  scan->setWindow(15);

  for (;;) {
    if (!vitalClient || !vitalClient->isConnected()) {
      vitalBLEConnected = false;
      vitalCharacteristic = nullptr;
      NimBLEScanResults results = scan->getResults(5000, false);
      bool connected = false;
      for (int i = 0; i < results.getCount(); i++) {
        const NimBLEAdvertisedDevice* dev = results.getDevice(i);
        if (!dev || !dev->isAdvertisingService(NimBLEUUID(BLE_SERVICE_UUID))) continue;
        if (!vitalClient) {
          vitalClient = NimBLEDevice::createClient();
          vitalClient->setClientCallbacks(&vitalCallbacks, false);
        }
        if (vitalClient->connect(dev)) {
          NimBLERemoteService* svc = vitalClient->getService(BLE_SERVICE_UUID);
          if (svc) vitalCharacteristic = svc->getCharacteristic(BLE_DATA_UUID);
          if (vitalCharacteristic && vitalCharacteristic->canNotify() &&
              vitalCharacteristic->subscribe(true, onVitalData)) {
            vitalBLEConnected = true;
            connected = true;
            Serial.println("INFO:BLE_CONNECTED");
            break;
          }
          vitalClient->disconnect();
        }
      }
      scan->clearResults();
      if (!connected) vTaskDelay(pdMS_TO_TICKS(1500));
    } else {
      vitalBLEConnected = true;
      vTaskDelay(pdMS_TO_TICKS(300));
    }
  }
}

void updateVitalBLEData() {
  char packet[40];
  bool hasNew = false;
  portENTER_CRITICAL(&vitalPacketMux);
  if (vitalPacketNew) {
    strcpy(packet, vitalPacketBuffer); // selalu NUL terminated di callback
    vitalPacketNew = false;
    hasNew = true;
  }
  portEXIT_CRITICAL(&vitalPacketMux);
  if (!hasNew) return;

  char st = '?';
  float bpm = 0, spo2 = 0, tempC = 0;
  if (sscanf(packet, " %c,%f,%f,%f", &st, &bpm, &spo2, &tempC) == 4 &&
      (st == 'M' || st == 'W' || st == 'C' || st == 'E')) {
    vitalStatus = st;
    vitalBPM = bpm;
    vitalSpO2 = spo2;
    vitalTempC = tempC;
    vitalDataReceived = true;
    lastVitalPacketTime = millis();
  }
}

// ==================== TAMBAHAN: FATIGUE SCORE, BUZZER, BUTTON ====================
// Nilai -1 berarti data fisiologis belum valid/segar.
// STATUS BLE 'M' mengikuti syarat data valid yang sudah dipakai untuk LoRa.
int getFatigueScore() {
  const unsigned long now = millis();
  const bool freshVital = vitalDataReceived &&
                          vitalBLEConnected &&
                          (now - lastVitalPacketTime <= 5000) &&
                          (vitalStatus == 'M') &&
                          isfinite(vitalBPM) && (vitalBPM > 0.0f) &&
                          isfinite(vitalSpO2) && (vitalSpO2 > 0.0f) &&
                          isfinite(vitalTempC) && (vitalTempC > 0.0f);

  if (!freshVital) return -1;

  int score = 0;
  if (vitalBPM < HR_MIN_NORMAL || vitalBPM > HR_MAX_NORMAL) score++;
  if (vitalTempC < TEMP_MIN_NORMAL || vitalTempC > TEMP_MAX_NORMAL) score++;
  if (vitalSpO2 < SPO2_MIN_NORMAL || vitalSpO2 > SPO2_MAX_NORMAL) score++;
  return score;
}

const char* getPhysiologicalStatus(int score) {
  switch (score) {
    case 0: return "NORMAL";
    case 1: return "WARNING";
    case 2: return "HIGH RISK";
    case 3: return "CRITICAL";
    default: return "DATA BELUM VALID";
  }
}

// Buzzer ON bila FALL terdeteksi atau fatigue score 3.
// Fatigue score 0, 1, 2 tetap OFF jika status tidak FALL.
void updateBuzzer() {
  int fatigueScore = getFatigueScore();

  bool alarmRequired =
      (currentState == STATE_FALL) ||
      (fatigueScore == 2) ||
      (fatigueScore == 3);

  // Aktifkan kembali alarm jika semua kondisi sudah normal
  if (!alarmRequired) {
    alarmMuted = false;
  }

  // Buzzer hanya menyala jika ada alarm dan belum di-mute
  bool buzzerShouldOn = alarmRequired && !alarmMuted;

  if (buzzerShouldOn != buzzerOn) {
    buzzerOn = buzzerShouldOn;

    digitalWrite(BUZZER_PIN, buzzerOn ? HIGH : LOW);

    Serial.print("BUZZER:");
    Serial.println(buzzerOn ? "ON" : "OFF");
  }
}

// Debounce: eksekusi sekali tiap penekanan tombol.
// Tombol hanya mereset kondisi FALL; CRITICAL tetap mengikuti data vital.
void handleResetButton() {
  bool reading = digitalRead(RESET_BUTTON_PIN);
  unsigned long now = millis();

  // Debounce button
  if (reading != buttonLastReading) {
    buttonLastChangeTime = now;
  }

  if ((now - buttonLastChangeTime >= BUTTON_DEBOUNCE_MS) &&
      reading != buttonStableState) {

    buttonStableState = reading;

    // Tombol ditekan (aktif LOW)
    if (buttonStableState == LOW) {

      int fatigueScore = getFatigueScore();

      bool alarmActive =
          (currentState == STATE_FALL) ||
          (fatigueScore == 2) ||
          (fatigueScore == 3);

      if (alarmActive) {

        // Membisukan alarm
        alarmMuted = true;

        // Jika penyebab alarm adalah FALL, reset status MPU
        if (currentState == STATE_FALL) {

          freefallStartTime = 0;
          quietTime = 0;
          postOrientationAngle = 0.0f;
          postOrientationValid = false;
          motionSeen = false;
          lastMotionTime = 0;

          setDetectionPhase(PHASE_COOLDOWN);
          setState(STATE_IDLE);

          Serial.println("INFO:FALL_STATE_RESET_BY_BUTTON");
        }

        Serial.println("INFO:ALARM_MUTED_BY_BUTTON");
      }
    }
  }

  buttonLastReading = reading;
}

// Laporan 1 detik sekali agar Serial Monitor mudah dibaca.
void printMonitoringStatus() {
  unsigned long now = millis();
  if (now - lastMonitorPrint < MONITOR_PRINT_INTERVAL) return;
  lastMonitorPrint = now;

  int score = getFatigueScore();
  Serial.println("===== MONITORING BOARD 2 =====");
  Serial.print("BLE: ");
  Serial.print(vitalBLEConnected ? "CONNECTED" : "DISCONNECTED");
  Serial.print(" | Paket: ");
  Serial.println(vitalStatus);

  if (score >= 0) {
    Serial.print("FISIOLOGIS | HR: ");
    Serial.print(vitalBPM, 1);
    Serial.print(" bpm | Suhu: ");
    Serial.print(vitalTempC, 2);
    Serial.print(" C | SpO2: ");
    Serial.print(vitalSpO2, 1);
    Serial.println(" %");
  } else {
    Serial.println("FISIOLOGIS | Menunggu data BLE valid/terbaru");
  }

  Serial.print("FATIGUE SCORE: ");
  if (score >= 0) Serial.print(score);
  else Serial.print("-");
  Serial.print(" | STATUS FISIOLOGIS: ");
  Serial.println(getPhysiologicalStatus(score));

  Serial.print("FALL DETECTION | STATUS: ");
  Serial.print(getStateName(currentState));
  Serial.print(" | FALL: ");
  Serial.print(currentState == STATE_FALL ? "YES" : "NO");
  Serial.print(" | FASE: ");
  Serial.println(getPhaseName(detectionPhase));

  if (mpuReady) {
    Serial.print("MPU6050 | Accel: ");
    Serial.print(filteredAccelMag, 2);
    Serial.print(" g | Gyro: ");
    Serial.print(filteredGyroMag, 1);
    Serial.print(" deg/s | Sudut: ");
    Serial.print(postOrientationAngle, 1);
    Serial.println(" deg");
  } else {
    Serial.println("MPU6050 | TIDAK TERDETEKSI");
  }

// GPS MONITORING
  Serial.print("GPS STATUS: ");

  if (gpsHasFix) {
    Serial.println("FIX VALID");

    Serial.print("GPS LATITUDE: ");
    Serial.println(gpsLatitude, 6);

    Serial.print("GPS LONGITUDE: ");
    Serial.println(gpsLongitude, 6);

    Serial.print("GPS SATELLITES: ");
    Serial.println(gps.satellites.value());
  } else {
    Serial.println("WAITING FOR GPS FIX");

    Serial.print("GPS SATELLITES: ");
    Serial.println(gps.satellites.value());

    Serial.print("GPS CHARACTERS: ");
    Serial.println(gps.charsProcessed());
  }
  
  Serial.print("BUZZER: ");
  Serial.println(buzzerOn ? "ON" : "OFF");
  Serial.println("==============================");
}

// ==================== GPS ====================
void updateGPS() {
  // Membaca seluruh data NMEA yang diterima dari modul GPS
  while (GPSSerial.available() > 0) {
    char gpsChar = GPSSerial.read();
    gps.encode(gpsChar);
  }

  // Memeriksa apakah GPS sudah memperoleh koordinat valid
  gpsHasFix = gps.location.isValid() &&
              gps.location.age() < 5000;

  // Memperbarui koordinat jika GPS mendapatkan fix
  if (gpsHasFix) {
    gpsLatitude = gps.location.lat();
    gpsLongitude = gps.location.lng();
  }
}

// ==================== LORA TX ====================
void setupLoRaSender() {
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_SS);
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQUENCY)) {
    Serial.println("ERROR:LORA_INIT_FAILED");
    return;
  }
  LoRa.setSpreadingFactor(10);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(8);
  LoRa.setSyncWord(0x12);
  LoRa.enableCrc();
  loraReady = true;
  Serial.println("INFO:LORA_TX_READY");
}

// Hanya tiga nama status yang dikirim ke Board 3 / website.
const char* getActivityStatus() {
  return getStateName(currentState);
}

void sendCombinedLoRaPacket() {
  if (!loraReady || !mpuReady) return;
  const unsigned long now = millis();
  if (now - lastLoRaSend < LORA_SEND_INTERVAL) return;

  const bool freshVital = vitalDataReceived &&
                          vitalBLEConnected &&
                          (now - lastVitalPacketTime <= 5000) &&
                          (vitalStatus == 'M') &&
                          (vitalBPM > 0.0f) &&
                          (vitalSpO2 > 0.0f) &&
                          (vitalTempC > 0.0f);

  if ((REQUIRE_VALID_VITAL && !freshVital) ||
      (REQUIRE_GPS_FIX && !gpsHasFix)) {
    static unsigned long lastWarningTime = 0;
    if (now - lastWarningTime >= 5000) {
      lastWarningTime = now;
      if (!freshVital && REQUIRE_VALID_VITAL) {
        Serial.println("WAITING:VITAL_DATA_FROM_ESP32C3");
      }
      if (!gpsHasFix && REQUIRE_GPS_FIX) {
        Serial.println("WAITING:GPS_FIX");
      }
    }
    return;
  }

  // Source of truth: satu enum FallState untuk kedua field monitoring.
  const bool fallDetected = (currentState == STATE_FALL);
  const char* activity = getStateName(currentState); // Active/Idle/Fall Detected

  const int bpm = freshVital ? (int)lroundf(vitalBPM) : 0;
  const int spo2 = freshVital ? (int)lroundf(vitalSpO2) : 0;
  const float tempC = freshVital ? vitalTempC : 0.0f;

  // Urutan tepat untuk Board 3:
  // DEVICE_ID,BPM,SPO2,TEMP_C,LATITUDE,LONGITUDE,FALL(0/1),ACTIVITY
  char payload[160];
  int written = snprintf(payload, sizeof(payload),
                         "%s,%d,%d,%.2f,%.6f,%.6f,%d,%s",
                         DEVICE_ID, bpm, spo2, tempC,
                         gpsHasFix ? gpsLatitude : 0.0,
                         gpsHasFix ? gpsLongitude : 0.0,
                         fallDetected ? 1 : 0, activity);
  if (written <= 0 || written >= (int)sizeof(payload)) return;

  // beginPacket() mengembalikan 0 bila LoRa masih mentransmisikan paket lain.
  // Jangan gunakan LoRa.isTransmitting(): fungsi itu private.
  if (LoRa.beginPacket() != 1) return;

  LoRa.print(payload);
  LoRa.endPacket(true);  // nonblocking: mengurangi gangguan sampling MPU
  lastLoRaSend = now;

  Serial.print("LORA_TX:");
  Serial.println(payload);
}

// ==================== ARDUINO SETUP / LOOP ====================
void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(700);
  Serial.println("INFO:BOARD2_START");

  // TAMBAHAN: Inisialisasi buzzer GPIO27 dan tombol reset GPIO25 (aktif LOW).
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  pinMode(RESET_BUTTON_PIN, INPUT_PULLUP);

  // I2C MPU6050
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000);
  mpuReady = beginMPU();
  if (mpuReady) {
    mpu.setAccelerometerRange(MPU6050_RANGE_8_G);
    mpu.setGyroRange(MPU6050_RANGE_500_DEG);
    mpu.setFilterBandwidth(MPU6050_BAND_21_HZ);
    Serial.print("INFO:MPU6050_ADDRESS:0x");
    Serial.println(mpuAddress, HEX);
    calibrateGyroscope();

    // Referensi postur awal. Pasang sensor di tubuh pada posisi awal
    // yang konsisten (idealnya berdiri tegak) saat ESP32 dinyalakan.
    Vector3 sum = {0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 30; i++) {
      sensors_event_t a, g, t;
      mpu.getEvent(&a, &g, &t);
      sum.x += a.acceleration.x;
      sum.y += a.acceleration.y;
      sum.z += a.acceleration.z;
      delay(10);
    }
    initialOrientation = normalizeVector(sum);
    initialOrientationValid = vectorLength(initialOrientation) > 0.01f;
    if (initialOrientationValid) {
      stableGravity = initialOrientation;
      stableOrientationValid = true;
    }
  } else {
    Serial.println("ERROR:MPU6050_NOT_FOUND");
  }

  GPSSerial.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
  setupLoRaSender();

  // BLE scanning di task sendiri agar tidak membekukan pembacaan MPU
  xTaskCreatePinnedToCore(vitalBLETask, "VitalBLETask", 8192,
                          nullptr, 1, nullptr, 0);

  lastSampleTime = millis();
  lastMotionTime = 0;
  motionSeen = false;
  Serial.println("INFO:BOARD2_READY");
}

void loop() {
  handleSerialCommand();
  handleResetButton();    // TAMBAHAN: reset FALL memakai tombol GPIO25
  updateVitalBLEData();
  updateGPS();

  unsigned long now = millis();
  if (mpuReady && now - lastSampleTime >= SAMPLE_INTERVAL) {
    lastSampleTime = now;
    readMPU();
  }

  updateBuzzer();         // TAMBAHAN: alarm FALL atau CRITICAL (fatigue score 3)
  printMonitoringStatus(); // TAMBAHAN: tampilkan fisiologis dan status MPU
  sendCombinedLoRaPacket();
  delay(1);
}