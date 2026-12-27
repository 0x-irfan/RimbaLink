/***********************************************************
 * RIMBALINK NODE FIRMWARE (FULL)
 * Board   : ESP32-WROOM-32 (NodeMCU-32S)
 *
 * Data yang dikirim via LoRa:
 * 1. DHT22       (suhu udara, kelembaban udara)     - REAL
 * 2. MQ2         (gas analog)                       - REAL
 * 3. Soil Moisture Capacitive v2.0 (analog)         - REAL
 * 4. Suhu tanah                                      - DUMMY (modul belum dirakit)
 * 5. VBAT (baterai 2S 18650, divider 100K/47K)       - REAL
 * 6. Status charging (siang=charging, malam=tidak)  - DUMMY (modul solar bermasalah)
 * 7. Status relay 4 channel                          - DUMMY
 * 8. Label deteksi dari ESP32-CAM (via UART2)        - REAL (dari modul CAM)
 *
 * Library yang dibutuhkan (Library Manager):
 * - LoRa by Sandeep Mistry
 * - DHT sensor library by Adafruit (+ Adafruit Unified Sensor)
 ***********************************************************/

#include <SPI.h>
#include <LoRa.h>
#include <DHT.h>

// ===================== PIN DEFINITION =====================
#define PIN_DHT22        15
#define PIN_MQ2          34   // ADC1, analog gas sensor
#define PIN_SOIL_AN      33   // ADC1, capacitive soil moisture analog output
#define PIN_VBAT         36   // ADC1, divider 100K/47K

// ----- LoRa RFM95HW (SPI - VSPI) -----
#define PIN_LORA_MOSI    23
#define PIN_LORA_MISO    19
#define PIN_LORA_SCK     18
#define PIN_LORA_NSS     5
#define PIN_LORA_DIO0    27
#define PIN_LORA_RST     14

// ----- UART dari ESP32-CAM -----
// ESP32-CAM mengirim SATU ARAH lewat U0T (GPIO1) -> RX2/GPIO16 ESP32 DevKit.
// Tidak ada jalur balik (TX2/GPIO17 tidak dipakai oleh firmware CAM ini,
// tetap didefinisikan di sini supaya UART2 bisa di-init, tapi boleh dibiarkan NC di PCB).
#define PIN_CAM_RX2      16   // Menerima label dari U0T (GPIO1) ESP32-CAM
#define PIN_CAM_TX2      17   // Tidak dipakai (one-way), aman dibiarkan NC
#define CAM_BAUD         115200

// ===================== LORA CONFIG =====================
#define LORA_FREQUENCY   915E6
#define LORA_SYNCWORD    0x52      // "RimbaLink" -> HARUS SAMA dengan gateway
#define NODE_ID          1

// ===================== KALIBRASI =====================
// --- Divider VBAT: R_atas=100K (ke BAT+), R_bawah=47K (ke GND) ---
#define VBAT_R_ATAS      100000.0
#define VBAT_R_BAWAH     47000.0
#define ADC_VREF         3.3
#define ADC_RESOLUTION   4095.0

// --- Kalibrasi soil moisture capacitive v2.0 (SESUAIKAN setelah kalibrasi manual) ---
#define SOIL_DRY_ADC     3000   // nilai ADC saat kering (placeholder, WAJIB dikalibrasi)
#define SOIL_WET_ADC     1200   // nilai ADC saat basah (placeholder, WAJIB dikalibrasi)

// ===================== DHT CONFIG =====================
#define DHTTYPE DHT22
DHT dht(PIN_DHT22, DHTTYPE);

// ===================== UART2 ke ESP32-CAM =====================
HardwareSerial CamSerial(2); // UART2

// ===================== SIMULASI WAKTU (DUMMY, krn node tidak punya RTC) =====================
// 1 "jam" simulasi = 5 detik real, sehingga 1 siklus 24 jam = 120 detik.
// GANTI dengan RTC/waktu dari gateway kalau modul solar sudah berfungsi.
#define SIM_MS_PER_HOUR  5000UL
int getSimulatedHour() {
  return (int)((millis() / SIM_MS_PER_HOUR) % 24);
}
bool isDaySimulated() {
  int h = getSimulatedHour();
  return (h >= 6 && h < 18); // siang = jam 6 - 17
}

// ===================== TIMING KIRIM =====================
unsigned long lastSend = 0;
const unsigned long SEND_INTERVAL = 10000; // kirim tiap 10 detik

// ===================== STATE CAM LABEL =====================
// Label yang dikirim firmware ESP32-CAM hanya salah satu dari tiga ini:
// "Normal", "Asap", atau "Api" (satu baris polos, tanpa prefix, diakhiri '\n')
String lastCamLabel = "Normal"; // default aman sebelum ada data masuk
unsigned long lastCamLabelTime = 0;
const unsigned long CAM_LABEL_TIMEOUT = 60000; // >60 detik tanpa label baru -> dianggap NO_DATA

void setup() {
  Serial.begin(115200);
  while (!Serial);

  Serial.println("=== RimbaLink Node Booting ===");

  dht.begin();
  analogReadResolution(12);

  CamSerial.begin(CAM_BAUD, SERIAL_8N1, PIN_CAM_RX2, PIN_CAM_TX2);

  randomSeed(analogRead(PIN_MQ2) + millis());

  SPI.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_NSS);
  LoRa.setPins(PIN_LORA_NSS, PIN_LORA_RST, PIN_LORA_DIO0);

  if (!LoRa.begin(LORA_FREQUENCY)) {
    Serial.println("LoRa init GAGAL! Cek wiring modul RFM95HW.");
    while (1) delay(1000);
  }

  LoRa.setSyncWord(LORA_SYNCWORD);
  LoRa.setTxPower(17);

  Serial.println("LoRa init OK. Node siap mengirim data.\n");
}

void loop() {
  checkCamLabel();

  if (millis() - lastSend >= SEND_INTERVAL) {
    lastSend = millis();
    sendSensorData();
  }
}

// Format yang dikirim firmware ESP32-CAM (via U0T/GPIO1 -> RX2/GPIO16 node):
// satu baris polos berisi "Normal", "Asap", atau "Api", diakhiri '\n'.
// Tidak ada prefix seperti "LABEL:", jadi di-parse apa adanya.
void checkCamLabel() {
  if (CamSerial.available()) {
    String line = CamSerial.readStringUntil('\n');
    line.trim();

    if (line == "Normal" || line == "Asap" || line == "Api") {
      lastCamLabel = line;
      lastCamLabelTime = millis();
      Serial.print("[CAM] Label diterima: ");
      Serial.println(lastCamLabel);
    } else if (line.length() > 0) {
      // Ada data masuk tapi isinya bukan salah satu dari 3 label yang diharapkan
      Serial.print("[CAM] Baris tidak dikenali, diabaikan: ");
      Serial.println(line);
    }
  }

  // Kalau sudah lama tidak ada label baru masuk, anggap datanya tidak update
  if (lastCamLabelTime != 0 && millis() - lastCamLabelTime > CAM_LABEL_TIMEOUT) {
    lastCamLabel = "NO_DATA";
  }
}

float readVBAT() {
  int raw = analogRead(PIN_VBAT);
  float vAdc = raw * (ADC_VREF / ADC_RESOLUTION);
  float vbat = vAdc * ((VBAT_R_ATAS + VBAT_R_BAWAH) / VBAT_R_BAWAH);
  return vbat;
}

int soilToPercent(int rawADC) {
  int percent = map(rawADC, SOIL_DRY_ADC, SOIL_WET_ADC, 0, 100);
  percent = constrain(percent, 0, 100);
  return percent;
}

float dummySoilTemp() {
  return 26.0 + (random(0, 41) / 10.0); // 26.0 - 30.0 C
}

bool dummyChargingStatus() {
  return isDaySimulated();
}

void dummyRelayStatus(int relayState[4]) {
  for (int i = 0; i < 4; i++) {
    relayState[i] = random(0, 2); // 0 = OFF, 1 = ON
  }
}

void sendSensorData() {
  // ---- DHT22 ----
  float humidity    = dht.readHumidity();
  float temperature = dht.readTemperature();
  bool dhtValid = !(isnan(humidity) || isnan(temperature));
  if (!dhtValid) {
    Serial.println("Gagal membaca DHT22!");
    humidity = -1;
    temperature = -1;
  }

  // ---- MQ2 ----
  int gasRaw = analogRead(PIN_MQ2);
  float gasVoltage = gasRaw * (ADC_VREF / ADC_RESOLUTION);

  // ---- Soil Moisture Capacitive ----
  int soilRaw = analogRead(PIN_SOIL_AN);
  int soilPercent = soilToPercent(soilRaw);

  // ---- Dummy suhu tanah ----
  float soilTempDummy = dummySoilTemp();

  // ---- VBAT asli ----
  float vbat = readVBAT();

  // ---- Dummy status charging ----
  bool charging = dummyChargingStatus();

  // ---- Dummy status relay ----
  int relayState[4];
  dummyRelayStatus(relayState);

  // ---- Label ESP32-CAM ----
  String camLabel = lastCamLabel;

  // ---- Susun payload CSV ----
  // NODE,id,temp,hum,gasRaw,gasVolt,soilRaw,soilPercent,soilTempDummy,vbat,charging,r1,r2,r3,r4,camLabel
  String payload = "NODE,";
  payload += NODE_ID;                                  payload += ",";
  payload += dhtValid ? String(temperature, 1) : "NA"; payload += ",";
  payload += dhtValid ? String(humidity, 1) : "NA";    payload += ",";
  payload += gasRaw;                                   payload += ",";
  payload += String(gasVoltage, 2);                    payload += ",";
  payload += soilRaw;                                  payload += ",";
  payload += soilPercent;                              payload += ",";
  payload += String(soilTempDummy, 1);                 payload += ",";
  payload += String(vbat, 2);                          payload += ",";
  payload += (charging ? "1" : "0");                   payload += ",";
  payload += relayState[0];                            payload += ",";
  payload += relayState[1];                            payload += ",";
  payload += relayState[2];                            payload += ",";
  payload += relayState[3];                            payload += ",";
  payload += camLabel;

  LoRa.beginPacket();
  LoRa.print(payload);
  int txResult = LoRa.endPacket();

  Serial.println("================ NODE - DATA DIKIRIM ================");
  Serial.print("Node ID        : "); Serial.println(NODE_ID);
  Serial.print("Suhu Udara     : "); Serial.print(dhtValid ? String(temperature, 1) : "NA"); Serial.println(" C");
  Serial.print("Kelembaban     : "); Serial.print(dhtValid ? String(humidity, 1) : "NA"); Serial.println(" %");
  Serial.print("Gas (raw/V)    : "); Serial.print(gasRaw); Serial.print(" / "); Serial.print(gasVoltage, 2); Serial.println(" V");
  Serial.print("Soil (raw/%)   : "); Serial.print(soilRaw); Serial.print(" / "); Serial.print(soilPercent); Serial.println(" %");
  Serial.print("Suhu Tanah*    : "); Serial.print(soilTempDummy, 1); Serial.println(" C (*dummy)");
  Serial.print("VBAT           : "); Serial.print(vbat, 2); Serial.println(" V");
  Serial.print("Status Charging: "); Serial.println(charging ? "CHARGING (dummy)" : "NOT CHARGING (dummy)");
  Serial.print("Relay 1-4      : ");
  for (int i = 0; i < 4; i++) { Serial.print(relayState[i]); Serial.print(" "); }
  Serial.println("(dummy)");
  Serial.print("Label CAM      : "); Serial.println(camLabel);
  Serial.print("LoRa TX status : "); Serial.println(txResult == 1 ? "OK" : "GAGAL");
  Serial.println("Payload mentah : " + payload);
  Serial.println("======================================================\n");
}
