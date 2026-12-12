/*
  Senseresq Board 3 — LoRa SX1278 433 MHz -> USB Serial -> Node.js backend.

  Input dari Board 2:
    DEVICE_ID,BPM,SPO2,TEMP_C,LATITUDE,LONGITUDE,FALL,ACTIVITY

  Output Serial 115200, 1 JSON per baris, CRLF:
    {"device_id":"DEV001","heart_rate":78,"spo2":98,"temperature":36.5,
     "latitude":-6.350000,"longitude":106.820000,
     "fall_detected":false,"activity_status":"Active"}

  CATATAN: Hanya JSON yang dicetak ke Serial. Tidak ada INFO/DEBUG agar
  parser backend JSON.parse(line) tidak gagal karena pesan lainnya.

  Library: LoRa by Sandeep Mistry
  Board: ESP32 Dev Module (ESP32-WROOM-32 / DevKit)
*/

#include <Arduino.h>
#include <SPI.h>
#include <LoRa.h>
#include <math.h>
#include <string.h>
#include <ctype.h>

#define LORA_SCK       18
#define LORA_MISO      19
#define LORA_MOSI      23
#define LORA_SS         5
#define LORA_RST       14
#define LORA_DIO0      26
#define LORA_FREQUENCY 433E6
#define SERIAL_BAUD 115200

bool loraReady = false;

bool validDeviceId(const char* deviceId) {
  size_t n = strlen(deviceId);
  if (n < 1 || n > 10) return false; // Device.device_id VARCHAR(10)
  for (size_t i = 0; i < n; i++) {
    char c = deviceId[i];
    if (!isalnum((unsigned char)c) && c != '_' && c != '-') return false;
  }
  return true;
}

bool validActivity(const char* activity) {
  return strcmp(activity, "Active") == 0 ||
         strcmp(activity, "Idle") == 0 ||
         strcmp(activity, "Fall Detected") == 0;
}

void setup() {
  Serial.begin(SERIAL_BAUD);
  SPI.begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_SS);
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);

  if (!LoRa.begin(LORA_FREQUENCY)) {
    // Jangan cetak non-JSON ke serial backend.
    loraReady = false;
    return;
  }

  LoRa.setSpreadingFactor(7);
  LoRa.setSignalBandwidth(125E3);
  LoRa.setCodingRate4(5);
  LoRa.setSyncWord(0x12);
  LoRa.enableCrc();

  loraReady = true;
}

void loop() {
  if (!loraReady) {
    delay(1000);
    return;
  }

  int packetSize = LoRa.parsePacket();
  if (packetSize <= 0) return;

  char payload[160];
  size_t used = 0;
  bool overflow = false;

  while (LoRa.available()) {
    char c = (char)LoRa.read();
    if (used < sizeof(payload) - 1) payload[used++] = c;
    else overflow = true;
  }
  payload[used] = '\0';
  if (overflow) return;

  char deviceId[11] = {0};
  char activity[24] = {0};
  int heartRate = 0, spo2 = 0, fall = -1;
  float temperature = 0.0f;
  float latitude = 0.0f, longitude = 0.0f;
  int charsRead = 0;

  // Harus tepat 8 field. %n membantu menolak tambahan karakter liar.
  int fields = sscanf(payload,
                      "%10[^,],%d,%d,%f,%f,%f,%d,%23[^\r\n]%n",
                      deviceId, &heartRate, &spo2, &temperature,
                      &latitude, &longitude, &fall, activity, &charsRead);
  if (fields != 8 || charsRead != (int)used) return;
  if (!validDeviceId(deviceId) || !validActivity(activity)) return;
  if (fall != 0 && fall != 1) return;

  // Jangan kirim payload kontradiktif: Fall Detected <=> fall_detected=true.
  if ((fall == 1) != (strcmp(activity, "Fall Detected") == 0)) return;

  if (!isfinite(temperature) || !isfinite(latitude) || !isfinite(longitude)) return;
  if (heartRate <= 0 || spo2 <= 0 || spo2 > 100 ||
      temperature <= 0.0f ||
      latitude < -90.0f || latitude > 90.0f ||
      longitude < -180.0f || longitude > 180.0f) return;

  // Format persis yang diharapkan processIncomingData pada backend Node.js.
  // DB menyimpan x/y, konversi latitude/longitude dilakukan di backend.
  // timestamp juga dibuat di backend, jadi tidak dikirim dari Arduino.
  char jsonLine[256];
  int written = snprintf(
      jsonLine, sizeof(jsonLine),
      "{\"device_id\":\"%s\","
      "\"heart_rate\":%d,"
      "\"spo2\":%d,"
      "\"temperature\":%.2f,"
      "\"latitude\":%.6f,"
      "\"longitude\":%.6f,"
      "\"fall_detected\":%s,"
      "\"activity_status\":\"%s\"}",
      deviceId, heartRate, spo2, temperature, latitude, longitude,
      fall ? "true" : "false", activity
  );

  if (written <= 0 || written >= (int)sizeof(jsonLine)) return;
  Serial.print(jsonLine);
  Serial.print("\r\n");
}