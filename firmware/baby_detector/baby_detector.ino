// baby_detector.ino - finds the baby in the crib on an ESP32-CAM (AI-Thinker) + OV5640
//
// Runs your Edge Impulse FOMO model on grayscale frames and reports where the
// baby is (normalized 0..1 coordinates), which zone of the crib, and whether
// it's near the edge / missing.
//
// Routes:
//   /            live page: debug image + status
//   /status      JSON: {"present":true,"x":0.51,"y":0.43,"zone":"middle-center",...}
//   /debug.jpg   last analysed frame with detections drawn on it
//
// Board: "AI Thinker ESP32-CAM" (PSRAM enabled). Partition scheme with >=2MB app
// ("Huge APP (3MB No OTA)") so the model fits.
//
// BEFORE COMPILING: install the Arduino library exported from Edge Impulse
// (Sketch > Include Library > Add .ZIP Library) and change the include below to
// the header name of that library (see its examples folder).

#include <baby_monitor_inferencing.h>   // <-- change to your library's header

#include <WiFi.h>
#include <WebServer.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "camera_setup.h"

#if !defined(EI_CLASSIFIER_OBJECT_DETECTION) || (EI_CLASSIFIER_OBJECT_DETECTION != 1)
#error "This sketch needs an object detection (FOMO) model exported from Edge Impulse"
#endif

// =============================== CONFIG ===============================
const char *WIFI_SSID     = "YOUR_WIFI";
const char *WIFI_PASSWORD = "YOUR_PASSWORD";

// Must match "Resize mode" in your Edge Impulse impulse (Create impulse > Image data):
//   1 = Squash (recommended: keeps the whole crib in view)   0 = Fit shortest axis (center crop)
#define RESIZE_SQUASH 1

// Label your model uses for the baby, and minimum confidence for a detection.
static const char *BABY_LABEL        = "baby";
static const float DETECT_THRESHOLD  = 0.55f;

// Crib area inside the camera image (normalized 0..1). Leave 0,0,1,1 if the
// crib fills the frame; otherwise measure it on /debug.jpg.
static const float CRIB_LEFT = 0.0f, CRIB_TOP = 0.0f, CRIB_RIGHT = 1.0f, CRIB_BOTTOM = 1.0f;
// "near_edge" turns on when the baby's center is within this share of the crib border.
static const float EDGE_MARGIN = 0.12f;

// Frames without a detection before reporting "absent" (avoids flicker).
static const int   ABSENT_AFTER_FRAMES = 3;
// Position smoothing: 1.0 = no smoothing, 0.3 = heavy smoothing.
static const float SMOOTHING = 0.5f;
// Extra pause between inferences (ms). 0 = run as fast as possible.
static const uint32_t INFERENCE_PAUSE_MS = 0;
// ======================================================================

static const int FRAME_W = 320, FRAME_H = 240;          // QVGA
static const int IN_W = EI_CLASSIFIER_INPUT_WIDTH;      // usually 96
static const int IN_H = EI_CLASSIFIER_INPUT_HEIGHT;
static const int MAX_BOXES = 16;

struct Box { int x, y, w, h; float v; };                // in frame pixels

struct Status {
  bool     present = false;
  float    x = 0, y = 0;            // smoothed center, normalized to the whole frame
  float    confidence = 0;
  int      boxCount = 0;
  int      framesWithout = 0;
  bool     nearEdge = false;
  bool     outsideCrib = false;
  char     zone[24] = "none";
  uint32_t dspMs = 0, nnMs = 0, totalMs = 0;
  uint32_t frames = 0;
  uint32_t updatedAt = 0;
  Box      boxes[MAX_BOXES];
};

static WebServer server(80);
static SemaphoreHandle_t stateLock;
static Status   state;                       // guarded by stateLock
static uint8_t *lastFrame  = nullptr;        // FRAME_W*FRAME_H gray copy, guarded by stateLock
static uint8_t *modelInput = nullptr;        // IN_W*IN_H gray, used by inference task only

// ---------------------------------------------------------------------
// Image helpers
// ---------------------------------------------------------------------

// Source rectangle of the frame that is fed to the model.
static void sourceRect(int &sx, int &sy, int &sw, int &sh) {
#if RESIZE_SQUASH
  sx = 0; sy = 0; sw = FRAME_W; sh = FRAME_H;
#else
  // center crop to the model's aspect ratio
  float target = (float)IN_W / IN_H;
  if ((float)FRAME_W / FRAME_H > target) { sh = FRAME_H; sw = (int)(FRAME_H * target); }
  else                                   { sw = FRAME_W; sh = (int)(FRAME_W / target); }
  sx = (FRAME_W - sw) / 2; sy = (FRAME_H - sh) / 2;
#endif
}

// Box-filter downscale (averages every source pixel -> less noise than nearest-neighbour).
static void resizeToModel(const uint8_t *src) {
  int sx, sy, sw, sh;
  sourceRect(sx, sy, sw, sh);
  for (int oy = 0; oy < IN_H; oy++) {
    int y0 = sy + oy * sh / IN_H, y1 = sy + (oy + 1) * sh / IN_H;
    if (y1 <= y0) y1 = y0 + 1;
    for (int ox = 0; ox < IN_W; ox++) {
      int x0 = sx + ox * sw / IN_W, x1 = sx + (ox + 1) * sw / IN_W;
      if (x1 <= x0) x1 = x0 + 1;
      uint32_t sum = 0;
      for (int y = y0; y < y1; y++) {
        const uint8_t *row = src + y * FRAME_W;
        for (int x = x0; x < x1; x++) sum += row[x];
      }
      modelInput[oy * IN_W + ox] = sum / ((y1 - y0) * (x1 - x0));
    }
  }
}

// Edge Impulse expects each pixel packed as 0xRRGGBB in a float, even for grayscale models.
static int getModelData(size_t offset, size_t length, float *out) {
  for (size_t i = 0; i < length; i++) {
    uint32_t g = modelInput[offset + i];
    out[i] = (float)((g << 16) | (g << 8) | g);
  }
  return 0;
}

static void zoneName(float x, float y, char *out, size_t n) {
  // zones relative to the crib area
  float cx = (x - CRIB_LEFT) / (CRIB_RIGHT - CRIB_LEFT);
  float cy = (y - CRIB_TOP)  / (CRIB_BOTTOM - CRIB_TOP);
  const char *rows[] = {"top", "middle", "bottom"};
  const char *cols[] = {"left", "center", "right"};
  int r = constrain((int)(cy * 3), 0, 2), c = constrain((int)(cx * 3), 0, 2);
  snprintf(out, n, "%s-%s", rows[r], cols[c]);
}

// ---------------------------------------------------------------------
// Inference task
// ---------------------------------------------------------------------
static void inferenceTask(void *) {
  int sx, sy, sw, sh;
  sourceRect(sx, sy, sw, sh);
  const float scaleX = (float)sw / IN_W, scaleY = (float)sh / IN_H;
  float smoothX = 0.5f, smoothY = 0.5f;
  bool  haveSmooth = false;
  int   framesWithout = ABSENT_AFTER_FRAMES;  // start as "absent" until first detection

  for (;;) {
    uint32_t t0 = millis();
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) { Serial.println("capture failed"); vTaskDelay(pdMS_TO_TICKS(200)); continue; }
    if (fb->width != FRAME_W || fb->height != FRAME_H || fb->format != PIXFORMAT_GRAYSCALE) {
      Serial.printf("unexpected frame %dx%d fmt %d\n", fb->width, fb->height, fb->format);
      esp_camera_fb_return(fb);
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    resizeToModel(fb->buf);
    xSemaphoreTake(stateLock, portMAX_DELAY);
    memcpy(lastFrame, fb->buf, FRAME_W * FRAME_H);
    xSemaphoreGive(stateLock);
    esp_camera_fb_return(fb);                 // give the buffer back before the slow part

    signal_t signal;
    signal.total_length = IN_W * IN_H;
    signal.get_data = &getModelData;
    ei_impulse_result_t result = {0};
    EI_IMPULSE_ERROR err = run_classifier(&signal, &result, false);
    if (err != EI_IMPULSE_OK) {
      Serial.printf("run_classifier failed (%d)\n", err);
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    // FOMO returns one box per grid cell that fired; a baby usually lights up
    // several cells. Use the confidence-weighted center of all of them.
    Box boxes[MAX_BOXES];
    int n = 0;
    float wsum = 0, wx = 0, wy = 0, best = 0;
    for (uint32_t i = 0; i < result.bounding_boxes_count; i++) {
      const ei_impulse_result_bounding_box_t &bb = result.bounding_boxes[i];
      if (bb.value < DETECT_THRESHOLD || strcmp(bb.label, BABY_LABEL) != 0) continue;
      float cx = sx + (bb.x + bb.width  / 2.0f) * scaleX;   // frame pixels
      float cy = sy + (bb.y + bb.height / 2.0f) * scaleY;
      wx += cx * bb.value; wy += cy * bb.value; wsum += bb.value;
      if (bb.value > best) best = bb.value;
      if (n < MAX_BOXES) {
        boxes[n++] = { (int)(sx + bb.x * scaleX), (int)(sy + bb.y * scaleY),
                       (int)(bb.width * scaleX), (int)(bb.height * scaleY), bb.value };
      }
    }

    bool detected = wsum > 0;
    if (detected) {
      float nx = (wx / wsum) / FRAME_W, ny = (wy / wsum) / FRAME_H;
      if (!haveSmooth) { smoothX = nx; smoothY = ny; haveSmooth = true; }
      else { smoothX += SMOOTHING * (nx - smoothX); smoothY += SMOOTHING * (ny - smoothY); }
      framesWithout = 0;
    } else {
      framesWithout++;
    }
    bool present = framesWithout < ABSENT_AFTER_FRAMES;
    if (!present) haveSmooth = false;

    xSemaphoreTake(stateLock, portMAX_DELAY);
    state.present       = present;
    state.x             = smoothX;
    state.y             = smoothY;
    state.confidence    = best;
    state.boxCount      = n;
    state.framesWithout = framesWithout;
    memcpy(state.boxes, boxes, sizeof(Box) * n);
    state.outsideCrib = present && (smoothX < CRIB_LEFT || smoothX > CRIB_RIGHT ||
                                    smoothY < CRIB_TOP  || smoothY > CRIB_BOTTOM);
    float mx = EDGE_MARGIN * (CRIB_RIGHT - CRIB_LEFT), my = EDGE_MARGIN * (CRIB_BOTTOM - CRIB_TOP);
    state.nearEdge = present && (smoothX < CRIB_LEFT + mx || smoothX > CRIB_RIGHT - mx ||
                                 smoothY < CRIB_TOP + my  || smoothY > CRIB_BOTTOM - my);
    if (present) zoneName(smoothX, smoothY, state.zone, sizeof(state.zone));
    else         strlcpy(state.zone, "none", sizeof(state.zone));
    state.dspMs     = result.timing.dsp;
    state.nnMs      = result.timing.classification;
    state.totalMs   = millis() - t0;
    state.frames++;
    state.updatedAt = millis();
    Status snap = state;
    xSemaphoreGive(stateLock);

    if (snap.present)
      Serial.printf("baby  x=%.2f y=%.2f zone=%s conf=%.2f cells=%d%s  (%lu ms)\n",
                    snap.x, snap.y, snap.zone, snap.confidence, snap.boxCount,
                    snap.nearEdge ? "  NEAR EDGE" : "", (unsigned long)snap.totalMs);
    else
      Serial.printf("no baby (%d frames)  (%lu ms)\n", snap.framesWithout, (unsigned long)snap.totalMs);

    if (INFERENCE_PAUSE_MS) vTaskDelay(pdMS_TO_TICKS(INFERENCE_PAUSE_MS));
    else vTaskDelay(1);   // let the web server and idle task breathe
  }
}

// ---------------------------------------------------------------------
// Web server
// ---------------------------------------------------------------------
static const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Baby detector</title>
<style>body{font-family:sans-serif;background:#111;color:#eee;text-align:center}
img{width:100%;max-width:640px;image-rendering:pixelated;border:1px solid #444}
#s{font-size:1.2em}.warn{color:#f96}</style></head><body>
<h3>Baby detector</h3><img id="v" src="/debug.jpg"><p id="s">-</p>
<script>
const v=document.getElementById('v'),s=document.getElementById('s');
v.onload=v.onerror=()=>setTimeout(()=>v.src='/debug.jpg?t='+Date.now(),1000);
setInterval(async()=>{try{const j=await (await fetch('/status')).json();
s.innerHTML=j.present?`Baby at <b>${j.zone}</b> (x ${j.x}, y ${j.y}) conf ${j.confidence}`+
(j.near_edge?' <span class="warn">NEAR EDGE</span>':'')+(j.outside_crib?' <span class="warn">OUTSIDE CRIB</span>':'')
:'<span class="warn">No baby detected</span>';s.innerHTML+=`<br><small>${j.total_ms} ms/frame</small>`}catch(e){}},1000);
</script></body></html>
)HTML";

static void handleIndex() { server.send_P(200, "text/html", INDEX_HTML); }

static void handleStatus() {
  xSemaphoreTake(stateLock, portMAX_DELAY);
  Status s = state;
  xSemaphoreGive(stateLock);

  char json[384];
  snprintf(json, sizeof(json),
    "{\"present\":%s,\"x\":%.3f,\"y\":%.3f,\"zone\":\"%s\",\"confidence\":%.2f,"
    "\"near_edge\":%s,\"outside_crib\":%s,\"cells\":%d,\"frames_without_baby\":%d,"
    "\"dsp_ms\":%lu,\"nn_ms\":%lu,\"total_ms\":%lu,\"frames\":%lu,\"age_ms\":%lu}",
    s.present ? "true" : "false", s.x, s.y, s.zone, s.confidence,
    s.nearEdge ? "true" : "false", s.outsideCrib ? "true" : "false",
    s.boxCount, s.framesWithout,
    (unsigned long)s.dspMs, (unsigned long)s.nnMs, (unsigned long)s.totalMs,
    (unsigned long)s.frames, (unsigned long)(millis() - s.updatedAt));
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

static inline void px(uint8_t *img, int x, int y, uint8_t v) {
  if (x >= 0 && x < FRAME_W && y >= 0 && y < FRAME_H) img[y * FRAME_W + x] = v;
}
static void drawRect(uint8_t *img, int x, int y, int w, int h, uint8_t v) {
  for (int i = 0; i < w; i++) { px(img, x + i, y, v); px(img, x + i, y + h - 1, v); }
  for (int i = 0; i < h; i++) { px(img, x, y + i, v); px(img, x + w - 1, y + i, v); }
}

static void handleDebug() {
  uint8_t *img = (uint8_t *)ps_malloc(FRAME_W * FRAME_H);
  if (!img) { server.send(500, "text/plain", "out of memory"); return; }

  xSemaphoreTake(stateLock, portMAX_DELAY);
  memcpy(img, lastFrame, FRAME_W * FRAME_H);
  Status s = state;
  xSemaphoreGive(stateLock);

  // crib area (gray), FOMO cells (white), estimated center (black/white cross)
  drawRect(img, CRIB_LEFT * FRAME_W, CRIB_TOP * FRAME_H,
           (CRIB_RIGHT - CRIB_LEFT) * FRAME_W, (CRIB_BOTTOM - CRIB_TOP) * FRAME_H, 128);
  for (int i = 0; i < s.boxCount; i++) drawRect(img, s.boxes[i].x, s.boxes[i].y, s.boxes[i].w, s.boxes[i].h, 255);
  if (s.present) {
    int cx = s.x * FRAME_W, cy = s.y * FRAME_H;
    for (int d = -10; d <= 10; d++) {
      px(img, cx + d, cy, 255); px(img, cx, cy + d, 255);
      px(img, cx + d, cy + 1, 0); px(img, cx + 1, cy + d, 0);
    }
  }

  uint8_t *jpg = nullptr; size_t jpgLen = 0;
  bool ok = fmt2jpg(img, FRAME_W * FRAME_H, FRAME_W, FRAME_H, PIXFORMAT_GRAYSCALE, 85, &jpg, &jpgLen);
  free(img);
  if (!ok) { server.send(500, "text/plain", "JPEG conversion failed"); return; }
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "image/jpeg", (const char *)jpg, jpgLen);
  free(jpg);
}

// ---------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  Serial.println("\nBaby monitor - detector");
  Serial.printf("Model input %dx%d, label '%s', threshold %.2f\n", IN_W, IN_H, BABY_LABEL, DETECT_THRESHOLD);

  stateLock  = xSemaphoreCreateMutex();
  lastFrame  = (uint8_t *)ps_malloc(FRAME_W * FRAME_H);
  modelInput = (uint8_t *)malloc(IN_W * IN_H);
  if (!lastFrame || !modelInput) { Serial.println("Out of memory - is PSRAM enabled?"); delay(5000); ESP.restart(); }
  memset(lastFrame, 0, FRAME_W * FRAME_H);

  if (!cameraInit(FRAMESIZE_QVGA)) { delay(5000); ESP.restart(); }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print('.'); }
  Serial.printf("\nReady: http://%s/\n", WiFi.localIP().toString().c_str());

  server.on("/", handleIndex);
  server.on("/status", handleStatus);
  server.on("/debug.jpg", handleDebug);
  server.begin();

  // Inference on core 1 next to loop(); WiFi stays on core 0.
  xTaskCreatePinnedToCore(inferenceTask, "infer", 32 * 1024, nullptr, 1, nullptr, 1);
}

void loop() {
  server.handleClient();
  delay(2);
}
