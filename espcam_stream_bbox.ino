

#include <api-asap_inferencing.h>   // <-- GANTI sesuai nama library hasil export Edge Impulse

#include <WiFi.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "esp_http_server.h"
#include "FS.h"
#include "SD_MMC.h"

#if EI_CLASSIFIER_OBJECT_DETECTION != 1
#error "Model harus bertipe Object Detection (FOMO) agar ada bounding box."
#endif

// ================== KONFIGURASI ==================
#define WIFI_SSID          "Kontrakan 2,4"
#define WIFI_PASS          "K0NTR4K4N"

#define LINK_TX_PIN        13          // TX ke ESP32 penerima
#define LINK_RX_PIN        12          // tidak dikabel
#define LINK_BAUD          115200

#define DETECT_THRESHOLD   0.60f       // skor minimum kotak dianggap valid
#define SAVE_INTERVAL_MS   3000        // jeda minimal antar simpan foto
#define FLASH_LED_PIN      4

#define CAM_W 320                      // FRAMESIZE_QVGA
#define CAM_H 240
#define EI_W  EI_CLASSIFIER_INPUT_WIDTH
#define EI_H  EI_CLASSIFIER_INPUT_HEIGHT

// ================== PIN AI-THINKER ==================
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

// ================== DATA GLOBAL ==================
struct Box {
  char  label[16];
  float score;
  int   x, y, w, h;          // koordinat dalam ruang 320x240
};
#define MAX_BOXES 10

static Box g_boxes[MAX_BOXES];
static int g_count = 0;
static SemaphoreHandle_t g_mutex;

static uint8_t *snapshot_buf = nullptr;   // RGB888 (urutan byte B,G,R) 320x240, di PSRAM
static uint8_t *ei_buf       = nullptr;   // RGB888 (B,G,R) ukuran input model
static bool     sd_ok        = false;
static uint32_t last_save_ms = 0;

static httpd_handle_t web_httpd    = NULL;
static httpd_handle_t stream_httpd = NULL;

// ================== KAMERA ==================
static camera_config_t camera_config = {
  .pin_pwdn = PWDN_GPIO_NUM, .pin_reset = RESET_GPIO_NUM, .pin_xclk = XCLK_GPIO_NUM,
  .pin_sccb_sda = SIOD_GPIO_NUM, .pin_sccb_scl = SIOC_GPIO_NUM,
  .pin_d7 = Y9_GPIO_NUM, .pin_d6 = Y8_GPIO_NUM, .pin_d5 = Y7_GPIO_NUM, .pin_d4 = Y6_GPIO_NUM,
  .pin_d3 = Y5_GPIO_NUM, .pin_d2 = Y4_GPIO_NUM, .pin_d1 = Y3_GPIO_NUM, .pin_d0 = Y2_GPIO_NUM,
  .pin_vsync = VSYNC_GPIO_NUM, .pin_href = HREF_GPIO_NUM, .pin_pclk = PCLK_GPIO_NUM,
  .xclk_freq_hz = 20000000,
  .ledc_timer = LEDC_TIMER_0, .ledc_channel = LEDC_CHANNEL_0,
  .pixel_format = PIXFORMAT_JPEG,
  .frame_size = FRAMESIZE_QVGA,
  .jpeg_quality = 12,
  .fb_count = 2,
  .fb_location = CAMERA_FB_IN_PSRAM,
  .grab_mode = CAMERA_GRAB_LATEST,
};

// ================== HALAMAN WEB ==================
static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-CAM Api &amp; Asap</title>
<style>
body{background:#111;color:#eee;font-family:sans-serif;text-align:center;margin:0;padding:12px}
#wrap{position:relative;display:inline-block}
#wrap img{display:block;width:640px;max-width:100%}
#ov{position:absolute;left:0;top:0;width:100%;height:100%}
#st{font-size:20px;margin-top:10px}
.alarm{color:#ff3b30;font-weight:bold}
</style></head><body>
<h3>Deteksi Api &amp; Asap</h3>
<div id="wrap"><img id="v"><canvas id="ov"></canvas></div>
<div id="st">menunggu...</div>
<script>
const v=document.getElementById('v'),c=document.getElementById('ov'),st=document.getElementById('st');
v.src='http://'+location.hostname+':81/stream';
const col={api:'#ff3b30',fire:'#ff3b30',asap:'#ffd60a',smoke:'#ffd60a'};
async function tick(){
  try{
    const r=await fetch('/detections');const d=await r.json();
    c.width=v.clientWidth;c.height=v.clientHeight;
    const g=c.getContext('2d');g.clearRect(0,0,c.width,c.height);
    const sx=c.width/d.w,sy=c.height/d.h;
    g.lineWidth=3;g.font='bold 16px sans-serif';
    d.boxes.forEach(b=>{
      const k=col[b.l]||'#00ff66';g.strokeStyle=k;g.fillStyle=k;
      g.strokeRect(b.x*sx,b.y*sy,b.w*sx,b.h*sy);
      g.fillText(b.l+' '+(b.s*100).toFixed(0)+'%',b.x*sx+3,Math.max(16,b.y*sy-5));
    });
    if(d.boxes.length){st.className='alarm';st.textContent='TERDETEKSI: '+[...new Set(d.boxes.map(b=>b.l))].join(', ');}
    else{st.className='';st.textContent='Normal';}
  }catch(e){}
  setTimeout(tick,250);
}
tick();
</script></body></html>
)rawliteral";

// ================== HTTP HANDLER ==================
#define PART_BOUNDARY "123456789000000000000987654321"
static const char *STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_BOUNDARY     = "\r\n--" PART_BOUNDARY "\r\n";
static const char *STREAM_PART         = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static esp_err_t index_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t detections_handler(httpd_req_t *req) {
  String json = "{\"w\":" + String(CAM_W) + ",\"h\":" + String(CAM_H) + ",\"boxes\":[";
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  for (int i = 0; i < g_count; i++) {
    if (i) json += ",";
    json += "{\"l\":\"" + String(g_boxes[i].label) + "\",\"s\":" + String(g_boxes[i].score, 2) +
            ",\"x\":" + String(g_boxes[i].x) + ",\"y\":" + String(g_boxes[i].y) +
            ",\"w\":" + String(g_boxes[i].w) + ",\"h\":" + String(g_boxes[i].h) + "}";
  }
  xSemaphoreGive(g_mutex);
  json += "]}";
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, json.c_str(), json.length());
}

static esp_err_t stream_handler(httpd_req_t *req) {
  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  char part_buf[64];
  while (true) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      res = ESP_FAIL;
    } else {
      size_t hlen = snprintf(part_buf, sizeof(part_buf), STREAM_PART, (unsigned)fb->len);
      res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
      if (res == ESP_OK) res = httpd_resp_send_chunk(req, part_buf, hlen);
      if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
      esp_camera_fb_return(fb);
    }
    if (res != ESP_OK) break;     // klien putus
  }
  return res;
}

static void start_servers() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.core_id = 0;                       // inferensi jalan di core 1 (loop)

  httpd_uri_t index_uri  = { "/",           HTTP_GET, index_handler,      NULL };
  httpd_uri_t detect_uri = { "/detections", HTTP_GET, detections_handler, NULL };
  httpd_uri_t stream_uri = { "/stream",     HTTP_GET, stream_handler,     NULL };

  config.server_port = 80;
  if (httpd_start(&web_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(web_httpd, &index_uri);
    httpd_register_uri_handler(web_httpd, &detect_uri);
  }

  config.server_port = 81;                  // stream di server terpisah agar tidak memblokir
  config.ctrl_port  += 1;
  if (httpd_start(&stream_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(stream_httpd, &stream_uri);
  }
}

// ================== PENGOLAHAN GAMBAR ==================
// Perkecil 320x240 -> ukuran input model (squash, rata-rata blok) agar
// koordinat kotak bisa dipetakan linear kembali ke 320x240.
static void squash_resize() {
  for (int y = 0; y < EI_H; y++) {
    int y0 = y * CAM_H / EI_H;
    int y1 = (y + 1) * CAM_H / EI_H;
    if (y1 <= y0) y1 = y0 + 1;
    for (int x = 0; x < EI_W; x++) {
      int x0 = x * CAM_W / EI_W;
      int x1 = (x + 1) * CAM_W / EI_W;
      if (x1 <= x0) x1 = x0 + 1;
      uint32_t sb = 0, sg = 0, sr = 0, n = 0;
      for (int yy = y0; yy < y1; yy++) {
        for (int xx = x0; xx < x1; xx++) {
          const uint8_t *s = &snapshot_buf[(yy * CAM_W + xx) * 3];
          sb += s[0]; sg += s[1]; sr += s[2]; n++;
        }
      }
      uint8_t *d = &ei_buf[(y * EI_W + x) * 3];
      d[0] = sb / n; d[1] = sg / n; d[2] = sr / n;
    }
  }
}

static int ei_get_data(size_t offset, size_t length, float *out_ptr) {
  size_t pixel_ix = offset * 3;
  size_t out_ix = 0;
  while (length--) {
    // buffer berurutan B,G,R -> Edge Impulse butuh 0xRRGGBB
    out_ptr[out_ix++] = (ei_buf[pixel_ix + 2] << 16) +
                        (ei_buf[pixel_ix + 1] << 8) +
                         ei_buf[pixel_ix];
    pixel_ix += 3;
  }
  return 0;
}

static inline void set_px(int x, int y, uint8_t r, uint8_t g, uint8_t b) {
  if (x < 0 || x >= CAM_W || y < 0 || y >= CAM_H) return;
  uint8_t *p = &snapshot_buf[(y * CAM_W + x) * 3];
  p[0] = b; p[1] = g; p[2] = r;
}

static void draw_rect(const Box &b, uint8_t r, uint8_t g, uint8_t bl) {
  const int t = 2;
  int x2 = b.x + b.w - 1;
  int y2 = b.y + b.h - 1;
  for (int k = 0; k < t; k++) {
    for (int xx = b.x; xx <= x2; xx++) { set_px(xx, b.y + k, r, g, bl); set_px(xx, y2 - k, r, g, bl); }
    for (int yy = b.y; yy <= y2; yy++) { set_px(b.x + k, yy, r, g, bl); set_px(x2 - k, yy, r, g, bl); }
  }
}

static bool is_fire_label(const char *l) {
  return strcmp(l, "api") == 0 || strcmp(l, "fire") == 0;
}

// ================== SIMPAN KE SD ==================
static void save_annotated(const Box *boxes, int n) {
  if (!sd_ok || n == 0) return;

  int top = 0;
  for (int i = 0; i < n; i++) {
    if (boxes[i].score > boxes[top].score) top = i;
    if (is_fire_label(boxes[i].label)) draw_rect(boxes[i], 255, 0, 0);       // merah
    else                               draw_rect(boxes[i], 255, 255, 0);     // kuning
  }

  uint8_t *jpg = nullptr;
  size_t jlen = 0;
  if (!fmt2jpg(snapshot_buf, CAM_W * CAM_H * 3, CAM_W, CAM_H, PIXFORMAT_RGB888, 85, &jpg, &jlen)) {
    Serial.println("Encode JPEG gagal");
    return;
  }

  char path[48];
  snprintf(path, sizeof(path), "/%s_%lu.jpg", boxes[top].label, (unsigned long)millis());
  File f = SD_MMC.open(path, FILE_WRITE);
  if (f) {
    f.write(jpg, jlen);
    f.close();
    Serial.printf("Tersimpan: %s\n", path);
  } else {
    Serial.println("Gagal membuka file SD");
  }
  free(jpg);

  // log CSV: waktu_ms,label,skor,x,y,w,h,file
  File lg = SD_MMC.open("/log.csv", FILE_APPEND);
  if (lg) {
    for (int i = 0; i < n; i++) {
      lg.printf("%lu,%s,%.2f,%d,%d,%d,%d,%s\n", (unsigned long)millis(), boxes[i].label,
                boxes[i].score, boxes[i].x, boxes[i].y, boxes[i].w, boxes[i].h, path);
    }
    lg.close();
  }
}

// ================== SETUP ==================
void setup() {
  Serial.begin(115200);                                        // debug USB
  Serial2.begin(LINK_BAUD, SERIAL_8N1, LINK_RX_PIN, LINK_TX_PIN);

  g_mutex = xSemaphoreCreateMutex();

  if (esp_camera_init(&camera_config) != ESP_OK) {
    Serial.println("Kamera gagal diinisialisasi");
    while (true) delay(1000);
  }

  // SD card mode 1-bit (membebaskan GPIO12/13)
  if (SD_MMC.begin("/sdcard", true)) sd_ok = (SD_MMC.cardType() != CARD_NONE);
  pinMode(FLASH_LED_PIN, OUTPUT);
  digitalWrite(FLASH_LED_PIN, LOW);
  Serial.println(sd_ok ? "SD card OK" : "SD card tidak terdeteksi (deteksi tetap jalan)");

  snapshot_buf = (uint8_t *)ps_malloc(CAM_W * CAM_H * 3);
  ei_buf       = (uint8_t *)malloc(EI_W * EI_H * 3);
  if (!snapshot_buf || !ei_buf) {
    Serial.println("Alokasi memori gagal (cek PSRAM = Enabled)");
    while (true) delay(1000);
  }

  // WiFi (fallback ke mode Access Point bila gagal)
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  WiFi.setSleep(false);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(300);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nBuka: http://%s/\n", WiFi.localIP().toString().c_str());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("ESP32CAM-FireSmoke", "12345678");
    Serial.printf("\nMode AP. SSID: ESP32CAM-FireSmoke | Buka: http://%s/\n",
                  WiFi.softAPIP().toString().c_str());
  }

  start_servers();
}

// ================== LOOP: INFERENSI ==================
void loop() {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) { delay(50); return; }
  bool ok = fmt2rgb888(fb->buf, fb->len, PIXFORMAT_JPEG, snapshot_buf);
  esp_camera_fb_return(fb);
  if (!ok) return;

  squash_resize();

  ei::signal_t signal;
  signal.total_length = EI_W * EI_H;
  signal.get_data = &ei_get_data;

  ei_impulse_result_t result = { 0 };
  if (run_classifier(&signal, &result, false) != EI_IMPULSE_OK) {
    Serial.println("run_classifier gagal");
    return;
  }

  // Kumpulkan kotak dan petakan dari ruang model ke 320x240
  Box tmp[MAX_BOXES];
  int n = 0;
  for (uint32_t i = 0; i < result.bounding_boxes_count && n < MAX_BOXES; i++) {
    ei_impulse_result_bounding_box_t bb = result.bounding_boxes[i];
    if (bb.value < DETECT_THRESHOLD) continue;
    strncpy(tmp[n].label, bb.label, sizeof(tmp[n].label) - 1);
    tmp[n].label[sizeof(tmp[n].label) - 1] = '\0';
    tmp[n].score = bb.value;
    tmp[n].x = bb.x * CAM_W / EI_W;
    tmp[n].y = bb.y * CAM_H / EI_H;
    tmp[n].w = max(1, (int)(bb.width  * CAM_W / EI_W));
    tmp[n].h = max(1, (int)(bb.height * CAM_H / EI_H));
    n++;
  }

  // Update data untuk halaman web
  xSemaphoreTake(g_mutex, portMAX_DELAY);
  g_count = n;
  for (int i = 0; i < n; i++) g_boxes[i] = tmp[i];
  xSemaphoreGive(g_mutex);

  if (n > 0) {
    // Kirim satu baris per label (skor tertinggi) ke ESP32 penerima
    for (int i = 0; i < n; i++) {
      bool dup = false;
      float best = tmp[i].score;
      for (int j = 0; j < n; j++) {
        if (strcmp(tmp[j].label, tmp[i].label) == 0) {
          if (j < i) { dup = true; break; }
          if (tmp[j].score > best) best = tmp[j].score;
        }
      }
      if (!dup) {
        Serial2.printf("%s,%.2f\n", tmp[i].label, best);
        Serial.printf("DETEKSI: %s (%.2f)\n", tmp[i].label, best);
      }
    }

    // Simpan gambar + bounding box ke SD (dengan jeda)
    if (millis() - last_save_ms > SAVE_INTERVAL_MS) {
      save_annotated(tmp, n);
      last_save_ms = millis();
    }
  } else {
    Serial2.println("normal,0.00");
  }

  delay(1);
}
