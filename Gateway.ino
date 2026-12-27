/***********************************************************
 * RIMBALINK GATEWAY FIRMWARE (FULL)
 * Board   : ESP32-WROOM-32
 *
 * Fungsi:
 * 1. Terima data node via LoRa, parse, publish ke MQTT
 * 2. Baca VBAT gateway sendiri (divider 100K/47K)   - REAL
 * 3. Status charging gateway (siang=charging)        - DUMMY (modul solar bermasalah)
 * 4. Status ESP32 (uptime, free heap) + sinyal WiFi   - REAL
 * 5. Kirim semua data ke MQTT broker (TLS, port 8883)
 *
 * Library yang dibutuhkan (Library Manager):
 * - LoRa by Sandeep Mistry
 * - PubSubClient by Nick O'Leary
 * - ArduinoJson by Benoit Blanchon (versi 6.x)
 ***********************************************************/

#include <SPI.h>
#include <LoRa.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>

// ===================== WIFI CONFIG =====================
const char* WIFI_SSID = "Kontrakan 2,4";
const char* WIFI_PASS = "K0NTR4K4N";

// ===================== MQTT CONFIG =====================
const char* MQTT_HOST = "a8f1581b.ala.asia-southeast1.emqxsl.com";
const int   MQTT_PORT = 8883;
const char* MQTT_USER = "RIMBALINK";
const char* MQTT_PASS = "pkm-KC2026";
const char* MQTT_CLIENT_ID = "RimbaLinkGateway01";

// Topik MQTT
const char* TOPIC_NODE_DATA    = "rimbalink/node/data";
const char* TOPIC_GATEWAY_STAT = "rimbalink/gateway/status";

// ===================== PIN DEFINITION =====================
// ----- LoRa RFM95HW (SPI - VSPI) -----
#define PIN_LORA_MOSI    23
#define PIN_LORA_MISO    19
#define PIN_LORA_SCK     18
#define PIN_LORA_NSS     5
#define PIN_LORA_DIO0    27
#define PIN_LORA_RST     14

// ----- VBAT gateway -----
#define PIN_VBAT         36   // ADC1, divider 100K/47K

// ===================== LORA CONFIG =====================
#define LORA_FREQUENCY   915E6
#define LORA_SYNCWORD    0x52      // HARUS SAMA dengan node

// ===================== KALIBRASI VBAT =====================
#define VBAT_R_ATAS      100000.0
#define VBAT_R_BAWAH     47000.0
#define ADC_VREF         3.3
#define ADC_RESOLUTION   4095.0

// ===================== NTP CONFIG (untuk status charging real-time) =====================
const char* NTP_SERVER   = "pool.ntp.org";
const long  GMT_OFFSET   = 7 * 3600;  // WIB (UTC+7)
const int   DAYLIGHT_OFFSET = 0;

// ===================== OBJEK GLOBAL =====================
WiFiClientSecure secureClient;
PubSubClient mqttClient(secureClient);

unsigned long lastGatewayStatusSend = 0;
const unsigned long GATEWAY_STATUS_INTERVAL = 30000; // 30 detik

struct NodeData {
  int   nodeId;
  float temperature;
  float humidity;
  int   gasRaw;
  float gasVoltage;
  int   soilRaw;
  int   soilPercent;
  float soilTempDummy;
  float vbat;
  bool  charging;
  int   relay[4];
  String camLabel;
  int   rssi;
  float snr;
  bool  valid;
};

void setup() {
  Serial.begin(115200);
  while (!Serial);

  Serial.println("=== RimbaLink Gateway Booting ===");

  analogReadResolution(12);

  // ---- Init LoRa ----
  SPI.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_NSS);
  LoRa.setPins(PIN_LORA_NSS, PIN_LORA_RST, PIN_LORA_DIO0);

  if (!LoRa.begin(LORA_FREQUENCY)) {
    Serial.println("LoRa init GAGAL! Cek wiring modul RFM95HW.");
    while (1) delay(1000);
  }
  LoRa.setSyncWord(LORA_SYNCWORD);
  Serial.println("LoRa init OK.");

  // ---- Koneksi WiFi ----
  connectWiFi();

  // ---- Sinkronisasi waktu via NTP (untuk status charging real-time) ----
  configTime(GMT_OFFSET, DAYLIGHT_OFFSET, NTP_SERVER);
  Serial.println("Menunggu sinkronisasi waktu NTP...");
  struct tm timeinfo;
  int ntpRetry = 0;
  while (!getLocalTime(&timeinfo) && ntpRetry < 10) {
    delay(1000);
    ntpRetry++;
  }
  if (ntpRetry < 10) {
    Serial.println("Waktu NTP tersinkronisasi.");
  } else {
    Serial.println("Gagal sinkronisasi NTP, status charging dummy pakai fallback jam device.");
  }

  // ---- Setup MQTT (TLS) ----
  // CATATAN KEAMANAN: setInsecure() melewati verifikasi sertifikat broker.
  // Ini mempercepat setup untuk testing, tapi tidak memvalidasi identitas
  // server. Untuk produksi, pertimbangkan memasang root CA certificate
  // EMQX dengan secureClient.setCACert(ca_cert).
  secureClient.setInsecure();

  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setBufferSize(768); // perbesar buffer karena payload JSON (termasuk timestamp)

  connectMQTT();

  Serial.println("Gateway siap menerima data node dan publish ke MQTT.\n");
}

void loop() {
  // Jaga koneksi WiFi & MQTT
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
  }
  if (!mqttClient.connected()) {
    connectMQTT();
  }
  mqttClient.loop();

  // ---- Cek data masuk dari LoRa ----
  int packetSize = LoRa.parsePacket();
  if (packetSize) {
    String incoming = "";
    while (LoRa.available()) {
      incoming += (char)LoRa.read();
    }
    int rssi = LoRa.packetRssi();
    float snr = LoRa.packetSnr();

    NodeData data = parseNodePacket(incoming, rssi, snr);
    if (data.valid) {
      time_t receivedEpoch;
      String receivedFormatted;
      getCurrentTimestamp(receivedEpoch, receivedFormatted);

      printNodeData(data, receivedEpoch, receivedFormatted);
      publishNodeData(data, receivedEpoch, receivedFormatted);
    } else {
      Serial.println("Paket LoRa tidak valid / gagal diparse.");
    }
  }

  // ---- Kirim status gateway tiap interval ----
  if (millis() - lastGatewayStatusSend >= GATEWAY_STATUS_INTERVAL) {
    lastGatewayStatusSend = millis();
    publishGatewayStatus();
  }
}

// ===================== WIFI =====================
void connectWiFi() {
  Serial.print("Menghubungkan ke WiFi: ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  int retry = 0;
  while (WiFi.status() != WL_CONNECTED && retry < 20) {
    delay(500);
    Serial.print(".");
    retry++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi terhubung.");
    Serial.print("IP Address : "); Serial.println(WiFi.localIP());
    Serial.print("RSSI       : "); Serial.print(WiFi.RSSI()); Serial.println(" dBm");
  } else {
    Serial.println("\nWiFi GAGAL terhubung, akan dicoba lagi di loop berikutnya.");
  }
}

// ===================== MQTT =====================
void connectMQTT() {
  int retry = 0;
  while (!mqttClient.connected() && retry < 5) {
    Serial.print("Menghubungkan ke MQTT broker... ");
    if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS)) {
      Serial.println("Terhubung!");
    } else {
      Serial.print("Gagal, rc="); Serial.print(mqttClient.state());
      Serial.println(" coba lagi dalam 3 detik...");
      delay(3000);
      retry++;
    }
  }
}

// ===================== VBAT GATEWAY =====================
float readVBAT() {
  int raw = analogRead(PIN_VBAT);
  float vAdc = raw * (ADC_VREF / ADC_RESOLUTION);
  float vbat = vAdc * ((VBAT_R_ATAS + VBAT_R_BAWAH) / VBAT_R_BAWAH);
  return vbat;
}

// ===================== WAKTU (TIMESTAMP SAAT PAKET DITERIMA) =====================
// Menghasilkan dua bentuk: epoch unix (angka, gampang diolah) dan
// string format "YYYY-MM-DD HH:MM:SS" (gampang dibaca manusia/Serial Monitor).
// Kalau NTP belum/gagal sinkron, keduanya fallback ke indikator "waktu belum sinkron".
void getCurrentTimestamp(time_t &epochOut, String &formattedOut) {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo, 100)) { // timeout 100ms, non-blocking kalau gagal
    epochOut = 0;
    formattedOut = "NTP_NOT_SYNCED";
    return;
  }

  time_t now;
  time(&now);
  epochOut = now;

  char buf[25];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &timeinfo);
  formattedOut = String(buf);
}

// ===================== STATUS CHARGING DUMMY (BERDASARKAN WAKTU NYATA) =====================
bool isDayNow() {
  struct tm timeinfo;
  if (!getLocalTime(&timeinfo)) {
    // Fallback kalau NTP gagal: anggap siang (supaya tidak selalu status sama)
    return true;
  }
  int hour = timeinfo.tm_hour;
  return (hour >= 6 && hour < 18);
}

bool dummyChargingStatus() {
  return isDayNow();
}

// ===================== PARSING PAKET NODE =====================
NodeData parseNodePacket(String packet, int rssi, float snr) {
  NodeData d;
  d.valid = false;
  d.rssi = rssi;
  d.snr = snr;

  if (!packet.startsWith("NODE,")) {
    return d;
  }

  // Format:
  // NODE,id,temp,hum,gasRaw,gasVolt,soilRaw,soilPercent,soilTempDummy,vbat,charging,r1,r2,r3,r4,camLabel
  const int MAX_FIELDS = 16;
  int idx[MAX_FIELDS];
  int found = 0;

  for (int i = 0; i < (int)packet.length() && found < MAX_FIELDS; i++) {
    if (packet.charAt(i) == ',') {
      idx[found] = i;
      found++;
    }
  }

  if (found < 14) {
    Serial.println("Paket korup / jumlah field kurang.");
    return d;
  }

  d.nodeId        = packet.substring(idx[0] + 1, idx[1]).toInt();
  String tempStr  = packet.substring(idx[1] + 1, idx[2]);
  String humStr   = packet.substring(idx[2] + 1, idx[3]);
  d.gasRaw        = packet.substring(idx[3] + 1, idx[4]).toInt();
  d.gasVoltage    = packet.substring(idx[4] + 1, idx[5]).toFloat();
  d.soilRaw       = packet.substring(idx[5] + 1, idx[6]).toInt();
  d.soilPercent   = packet.substring(idx[6] + 1, idx[7]).toInt();
  d.soilTempDummy = packet.substring(idx[7] + 1, idx[8]).toFloat();
  d.vbat          = packet.substring(idx[8] + 1, idx[9]).toFloat();
  d.charging      = packet.substring(idx[9] + 1, idx[10]).toInt() == 1;
  d.relay[0]      = packet.substring(idx[10] + 1, idx[11]).toInt();
  d.relay[1]      = packet.substring(idx[11] + 1, idx[12]).toInt();
  d.relay[2]      = packet.substring(idx[12] + 1, idx[13]).toInt();
  d.relay[3]      = packet.substring(idx[13] + 1, idx[14]).toInt();
  d.camLabel      = packet.substring(idx[14] + 1);

  d.temperature = (tempStr == "NA") ? NAN : tempStr.toFloat();
  d.humidity    = (humStr == "NA")  ? NAN : humStr.toFloat();

  d.valid = true;
  return d;
}

// ===================== PRINT KE SERIAL MONITOR =====================
void printNodeData(NodeData d, time_t receivedEpoch, String receivedFormatted) {
  Serial.println("============== GATEWAY - DATA NODE DITERIMA ==============");
  Serial.print("Waktu Terima   : "); Serial.print(receivedFormatted);
  Serial.print(" (epoch: "); Serial.print((unsigned long)receivedEpoch); Serial.println(")");
  Serial.print("Node ID        : "); Serial.println(d.nodeId);
  Serial.print("Suhu Udara     : "); Serial.print(isnan(d.temperature) ? "NA" : String(d.temperature, 1)); Serial.println(" C");
  Serial.print("Kelembaban     : "); Serial.print(isnan(d.humidity) ? "NA" : String(d.humidity, 1)); Serial.println(" %");
  Serial.print("Gas (raw/V)    : "); Serial.print(d.gasRaw); Serial.print(" / "); Serial.print(d.gasVoltage, 2); Serial.println(" V");
  Serial.print("Soil (raw/%)   : "); Serial.print(d.soilRaw); Serial.print(" / "); Serial.print(d.soilPercent); Serial.println(" %");
  Serial.print("Suhu Tanah*    : "); Serial.print(d.soilTempDummy, 1); Serial.println(" C (*dummy dari node)");
  Serial.print("VBAT Node      : "); Serial.print(d.vbat, 2); Serial.println(" V");
  Serial.print("Charging Node* : "); Serial.println(d.charging ? "CHARGING" : "NOT CHARGING"); Serial.println("  (*dummy dari node)");
  Serial.print("Relay 1-4      : ");
  for (int i = 0; i < 4; i++) { Serial.print(d.relay[i]); Serial.print(" "); }
  Serial.println("(dummy dari node)");
  Serial.print("Label CAM      : "); Serial.println(d.camLabel);
  Serial.print("RSSI           : "); Serial.print(d.rssi); Serial.println(" dBm");
  Serial.print("SNR            : "); Serial.println(d.snr);
  Serial.println("============================================================\n");
}

// ===================== PUBLISH KE MQTT =====================
void publishNodeData(NodeData d, time_t receivedEpoch, String receivedFormatted) {
  StaticJsonDocument<640> doc; // diperbesar karena menambah field timestamp

  doc["received_at"]      = receivedFormatted;   // "2026-12-06 14:32:10" atau "NTP_NOT_SYNCED"
  doc["received_epoch"]   = (unsigned long)receivedEpoch; // 0 kalau belum sinkron NTP

  doc["node_id"]       = d.nodeId;
  doc["temperature"]   = isnan(d.temperature) ? -1 : d.temperature;
  doc["humidity"]      = isnan(d.humidity) ? -1 : d.humidity;
  doc["gas_raw"]       = d.gasRaw;
  doc["gas_voltage"]   = d.gasVoltage;
  doc["soil_raw"]      = d.soilRaw;
  doc["soil_percent"]  = d.soilPercent;
  doc["soil_temp_dummy"] = d.soilTempDummy;
  doc["vbat"]          = d.vbat;
  doc["charging_dummy"] = d.charging;

  JsonArray relayArr = doc.createNestedArray("relay");
  for (int i = 0; i < 4; i++) relayArr.add(d.relay[i]);

  doc["cam_label"]     = d.camLabel;
  doc["lora_rssi"]     = d.rssi;
  doc["lora_snr"]      = d.snr;

  char buffer[640];
  size_t n = serializeJson(doc, buffer);

  if (mqttClient.publish(TOPIC_NODE_DATA, buffer, n)) {
    Serial.println("[MQTT] Data node berhasil dipublish.");
  } else {
    Serial.println("[MQTT] GAGAL publish data node.");
  }
}

// ===================== STATUS GATEWAY (VBAT, CHARGING, WIFI, ESP32) =====================
void publishGatewayStatus() {
  float vbat = readVBAT();
  bool charging = dummyChargingStatus();

  int wifiRSSI = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : 0;
  bool wifiConnected = (WiFi.status() == WL_CONNECTED);

  unsigned long uptimeSec = millis() / 1000;
  uint32_t freeHeap = ESP.getFreeHeap();

  StaticJsonDocument<384> doc;
  doc["gateway_vbat"]        = vbat;
  doc["gateway_charging"]    = charging;
  doc["wifi_connected"]      = wifiConnected;
  doc["wifi_rssi"]           = wifiRSSI;
  doc["uptime_sec"]          = uptimeSec;
  doc["free_heap"]           = freeHeap;
  doc["mqtt_connected"]      = mqttClient.connected();

  char buffer[384];
  size_t n = serializeJson(doc, buffer);

  Serial.println("================ GATEWAY - STATUS ================");
  Serial.print("VBAT Gateway   : "); Serial.print(vbat, 2); Serial.println(" V");
  Serial.print("Charging*      : "); Serial.println(charging ? "CHARGING" : "NOT CHARGING"); Serial.println("  (*dummy, berdasarkan waktu NTP siang/malam)");
  Serial.print("WiFi           : "); Serial.print(wifiConnected ? "Terhubung" : "Terputus");
  if (wifiConnected) { Serial.print(" / RSSI: "); Serial.print(wifiRSSI); Serial.print(" dBm"); }
  Serial.println();
  Serial.print("Uptime         : "); Serial.print(uptimeSec); Serial.println(" detik");
  Serial.print("Free Heap      : "); Serial.print(freeHeap); Serial.println(" bytes");
  Serial.print("MQTT           : "); Serial.println(mqttClient.connected() ? "Terhubung" : "Terputus");
  Serial.println("====================================================\n");

  if (mqttClient.publish(TOPIC_GATEWAY_STAT, buffer, n)) {
    Serial.println("[MQTT] Status gateway berhasil dipublish.\n");
  } else {
    Serial.println("[MQTT] GAGAL publish status gateway.\n");
  }
}
