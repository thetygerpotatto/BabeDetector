// BaBeneitor - ESP32-CAM (AI-Thinker) + OV5640 baby position detector
//
// Runs the Edge Impulse FOMO model on grayscale QVGA frames and reports where
// the baby is in the crib (normalized 0..1 coordinates, 3x3 zone, near edge,
// absent). WiFi credentials are provisioned over HTTP: if no stored network
// connects, the board opens the AP "connect-to-config" at 192.168.0.1.
//
// Routes:
//   /               live page: debug image + status
//   /status         JSON: {"present":true,"x":0.51,"y":0.43,"zone":"middle-center",...}
//   /debug.jpg      last analysed frame with detections drawn on it
//   /capture        last frame as JPEG
//   /capture.bmp    last frame as BMP (alias /capture.bmp, used by tools/collect.py)
//   /update-creds   POST ssid=...&password=...  -> connect and store credentials

#include <cstdio>
#include <Babe-detectorV2_inferencing.h>

#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include <Preferences.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "camera_setup.h"

#if !defined(EI_CLASSIFIER_OBJECT_DETECTION) || (EI_CLASSIFIER_OBJECT_DETECTION != 1)
#error "This firmware needs an object detection (FOMO) model exported from Edge Impulse"
#endif

// =============================== CONFIG ===============================
static const char *AP_SSID   = "connect-to-config";
static const char *AP_PASSWD = "";
// mDNS name (http://babe-cam.local/) and service the Babenitor app looks for.
static const char *MDNS_HOST = "babe-cam";
static const char *FW_VERSION = "0.2";

// Must match "Resize mode" in the Edge Impulse impulse:
//   1 = Squash (keeps the whole crib in view)   0 = Fit shortest axis (center crop)
#define RESIZE_SQUASH 1

// Labels the model may use for the baby. Every one of them counts as "baby" for
// the position. When the model was trained with one label per posture, the posture
// is the label with the highest total confidence among the cells that fired.
// "baby" (no posture) is kept so older single-label models still work.
static const char *BABY_LABELS[]     = { "face_up", "face_down", "side", "baby" };
static const char *FACE_DOWN_LABEL   = "face_down";
// Minimum confidence for a FOMO cell to count.
static const float DETECT_THRESHOLD  = 0.55f;

// Face-down alert: it turns on after this many analysed frames in a row with the
// baby face down, and turns off after this many frames with another posture (or
// when the baby is reported absent, which is an alert of its own).
static const int   FACE_DOWN_ALERT_FRAMES = 2;
static const int   FACE_DOWN_CLEAR_FRAMES = 3;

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

#if (EI_CLASSIFIER_RESIZE_MODE == EI_CLASSIFIER_RESIZE_SQUASH) != (RESIZE_SQUASH == 1)
#error "RESIZE_SQUASH does not match the resize mode of the Edge Impulse impulse"
#endif

static const int FRAME_W = 320, FRAME_H = 240;          // QVGA
static const int IN_W = EI_CLASSIFIER_INPUT_WIDTH;      // 96
static const int IN_H = EI_CLASSIFIER_INPUT_HEIGHT;
static const int MAX_BOXES = 16;
static const int NUM_BABY_LABELS = sizeof(BABY_LABELS) / sizeof(BABY_LABELS[0]);

struct Box { int x, y, w, h; float v; uint8_t cls; };   // in frame pixels; cls = index in BABY_LABELS

struct Status {
    bool     present = false;
    float    x = 0, y = 0;            // smoothed center, normalized to the whole frame
    float    confidence = 0;
    int      boxCount = 0;
    int      framesWithout = 0;
    bool     nearEdge = false;
    bool     outsideCrib = false;
    char     zone[24] = "none";
    const char *posture = "none";     // face_up / face_down / side / unknown / none
    float    postureConf = 0;         // share of the cells' confidence that agrees with posture (0..1)
    bool     faceDown = false;        // the face-down ALERT (debounced), not just this frame
    int      faceDownFrames = 0;      // consecutive frames seen face down
    uint32_t dspMs = 0, nnMs = 0, totalMs = 0;
    uint32_t frames = 0;
    uint32_t updatedAt = 0;
    Box      boxes[MAX_BOXES];
};

static Preferences settings;

static volatile bool applyRequest = false;   // set by the web server task, read by loop()
static char ssidCandidate[33];
static char passwordCandidate[65];

static SemaphoreHandle_t stateLock;
static Status   state;                       // guarded by stateLock
static uint8_t *lastFrame  = nullptr;        // FRAME_W*FRAME_H gray copy, guarded by stateLock
static uint8_t *modelInput = nullptr;        // IN_W*IN_H gray, used by inference task only
static volatile bool do_inference = true;    // toggled by /do-inference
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

// Index of a model label in BABY_LABELS, or -1 if it isn't a baby label.
static int babyLabelIndex(const char *label) {
    for (int i = 0; i < NUM_BABY_LABELS; i++) if (strcmp(label, BABY_LABELS[i]) == 0) return i;
    return -1;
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
    int   faceDownFrames = 0, notFaceDownFrames = 0;
    bool  faceDownAlert = false;
    const char *posture = "none";
    float postureConf = 0;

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

        if (!do_inference) continue;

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
        float labelScore[NUM_BABY_LABELS] = {0};   // summed confidence per label
        for (uint32_t i = 0; i < result.bounding_boxes_count; i++) {
            const ei_impulse_result_bounding_box_t &bb = result.bounding_boxes[i];
            if (bb.value < DETECT_THRESHOLD) continue;
            int cls = babyLabelIndex(bb.label);
            if (cls < 0) continue;
            labelScore[cls] += bb.value;
            float cx = sx + (bb.x + bb.width  / 2.0f) * scaleX;   // frame pixels
            float cy = sy + (bb.y + bb.height / 2.0f) * scaleY;
            wx += cx * bb.value; wy += cy * bb.value; wsum += bb.value;
            if (bb.value > best) best = bb.value;
            if (n < MAX_BOXES) {
                boxes[n++] = { (int)(sx + bb.x * scaleX), (int)(sy + bb.y * scaleY),
                (int)(bb.width * scaleX), (int)(bb.height * scaleY), bb.value, (uint8_t)cls };
            }
        }

        bool detected = wsum > 0;
        if (detected) {
            float nx = (wx / wsum) / FRAME_W, ny = (wy / wsum) / FRAME_H;
            if (!haveSmooth) { smoothX = nx; smoothY = ny; haveSmooth = true; }
            else { smoothX += SMOOTHING * (nx - smoothX); smoothY += SMOOTHING * (ny - smoothY); }
            framesWithout = 0;

            // Posture of this frame = label with the largest summed confidence.
            int win = 0;
            for (int c = 1; c < NUM_BABY_LABELS; c++) if (labelScore[c] > labelScore[win]) win = c;
            posture     = strcmp(BABY_LABELS[win], "baby") == 0 ? "unknown" : BABY_LABELS[win];
            postureConf = labelScore[win] / wsum;

            // Debounce: a single frame never raises or clears the alert.
            if (strcmp(BABY_LABELS[win], FACE_DOWN_LABEL) == 0) {
                faceDownFrames++; notFaceDownFrames = 0;
                if (faceDownFrames >= FACE_DOWN_ALERT_FRAMES) faceDownAlert = true;
            } else {
                notFaceDownFrames++; faceDownFrames = 0;
                if (notFaceDownFrames >= FACE_DOWN_CLEAR_FRAMES) faceDownAlert = false;
            }
        } else {
            framesWithout++;
            // A missed frame is neither face up nor face down: counters stay as they are.
        }
        bool present = framesWithout < ABSENT_AFTER_FRAMES;
        if (!present) {
            haveSmooth = false;
            posture = "none"; postureConf = 0;
            faceDownAlert = false; faceDownFrames = notFaceDownFrames = 0;   // "absent" alert takes over
        }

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
        state.posture        = posture;
        state.postureConf    = postureConf;
        state.faceDown       = faceDownAlert;
        state.faceDownFrames = faceDownFrames;
        state.dspMs     = result.timing.dsp;
        state.nnMs      = result.timing.classification;
        state.totalMs   = millis() - t0;
        state.frames++;
        state.updatedAt = millis();
        Status snap = state;
        xSemaphoreGive(stateLock);

        if (snap.present)
        Serial.printf("baby  x=%.2f y=%.2f zone=%s posture=%s (%.2f) conf=%.2f cells=%d%s%s  (%lu ms)\n",
        snap.x, snap.y, snap.zone, snap.posture, snap.postureConf, snap.confidence, snap.boxCount,
        snap.nearEdge ? "  NEAR EDGE" : "", snap.faceDown ? "  FACE DOWN" : "",
        (unsigned long)snap.totalMs);
        else
        Serial.printf("no baby (%d frames)  (%lu ms)\n", snap.framesWithout, (unsigned long)snap.totalMs);

        if (INFERENCE_PAUSE_MS) vTaskDelay(pdMS_TO_TICKS(INFERENCE_PAUSE_MS));
        else vTaskDelay(1);   // let the web server and idle task breathe
    }
}

// ---------------------------------------------------------------------
// Web server
//
// Uses ESP-IDF's esp_http_server: it runs in its own task on core 0 and serves
// several connections at once, so idle browser connections never block it and
// JPEG encoding does not take CPU time from the inference task on core 1.
// ---------------------------------------------------------------------
static const char INDEX_HTML[] = R"HTML(
<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>BaBeneitor</title>
<style>body{font-family:sans-serif;background:#111;color:#eee;text-align:center}
img{width:100%;max-width:640px;image-rendering:pixelated;border:1px solid #444}
#s{font-size:1.2em}.warn{color:#f96}
#a{display:none;background:#c00;color:#fff;font-size:1.6em;font-weight:bold;padding:.5em;margin:.5em auto;max-width:640px}
button{font-size:1em;padding:.4em 1em}</style></head><body>
<h3>BaBeneitor</h3><div id="a"></div><img id="v" src="/debug.jpg"><p id="s">-</p>
<button id="b">Enable alarm sound</button>
<script>
const v=document.getElementById('v'),s=document.getElementById('s'),a=document.getElementById('a'),b=document.getElementById('b');
let shown=-1,busy=false,ctx=null;
v.onload=v.onerror=()=>{busy=false};
b.onclick=()=>{ctx=ctx||new AudioContext();ctx.resume();b.textContent='Alarm sound on'};
function beep(){if(!ctx)return;const o=ctx.createOscillator(),g=ctx.createGain();
o.frequency.value=880;g.gain.value=.3;o.connect(g).connect(ctx.destination);o.start();o.stop(ctx.currentTime+.25)}
setInterval(async()=>{try{const j=await (await fetch('/status')).json();
if(j.frames!==shown&&!busy){shown=j.frames;busy=true;v.src='/debug.jpg?f='+j.frames}
const alarm=j.face_down?'BABY FACE DOWN':(!j.present?'NO BABY DETECTED':'');
a.style.display=alarm?'block':'none';a.textContent=alarm;if(alarm)beep();
s.innerHTML=j.present?`Baby at <b>${j.zone}</b> (x ${j.x}, y ${j.y}) conf ${j.confidence}`+
`<br>Posture: <b>${j.posture.replace('_',' ')}</b> (${Math.round(j.posture_conf*100)}%)`+
(j.near_edge?' <span class="warn">NEAR EDGE</span>':'')+(j.outside_crib?' <span class="warn">OUTSIDE CRIB</span>':'')
:'<span class="warn">No baby detected</span>';
s.innerHTML+=`<br><small>${j.total_ms} ms/frame (model ${j.nn_ms} ms)</small>`}catch(e){}},1000);
</script></body></html>
)HTML";

static esp_err_t handleIndex(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t sendJson(httpd_req_t *req, const char *json) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handleStatus(httpd_req_t *req) {
    xSemaphoreTake(stateLock, portMAX_DELAY);
    Status s = state;
    xSemaphoreGive(stateLock);

    char json[512];
    snprintf(json, sizeof(json),
        "{\"present\":%s,\"x\":%.3f,\"y\":%.3f,\"zone\":\"%s\",\"confidence\":%.2f,"
        "\"posture\":\"%s\",\"posture_conf\":%.2f,\"face_down\":%s,\"face_down_frames\":%d,"
        "\"near_edge\":%s,\"outside_crib\":%s,\"cells\":%d,\"frames_without_baby\":%d,"
        "\"dsp_ms\":%lu,\"nn_ms\":%lu,\"total_ms\":%lu,\"frames\":%lu,\"age_ms\":%lu}",
        s.present ? "true" : "false", s.x, s.y, s.zone, s.confidence,
        s.posture, s.postureConf, s.faceDown ? "true" : "false", s.faceDownFrames,
        s.nearEdge ? "true" : "false", s.outsideCrib ? "true" : "false",
        s.boxCount, s.framesWithout,
        (unsigned long)s.dspMs, (unsigned long)s.nnMs, (unsigned long)s.totalMs,
        (unsigned long)s.frames, (unsigned long)(millis() - s.updatedAt));
    return sendJson(req, json);
}

static esp_err_t handleInfo(httpd_req_t *req) {
    char json[128];
    snprintf(json, sizeof(json), "{\"type\":\"camera\",\"name\":\"%s\",\"fw\":\"%s\"}",
             MDNS_HOST, FW_VERSION);
    return sendJson(req, json);
}

static inline void px(uint8_t *img, int x, int y, uint8_t v) {
    if (x >= 0 && x < FRAME_W && y >= 0 && y < FRAME_H) img[y * FRAME_W + x] = v;
}

static void drawRect(uint8_t *img, int x, int y, int w, int h, uint8_t v) {
    for (int i = 0; i < w; i++) { px(img, x + i, y, v); px(img, x + i, y + h - 1, v); }
    for (int i = 0; i < h; i++) { px(img, x, y + i, v); px(img, x + w - 1, y + i, v); }
}

// Copies the last analysed frame (and optionally the status) into a new PSRAM buffer.
static uint8_t *copyLastFrame(Status *s = nullptr) {
    uint8_t *img = (uint8_t *)ps_malloc(FRAME_W * FRAME_H);
    if (!img) return nullptr;
    xSemaphoreTake(stateLock, portMAX_DELAY);
    memcpy(img, lastFrame, FRAME_W * FRAME_H);
    if (s) *s = state;
    xSemaphoreGive(stateLock);
    return img;
}

// Encodes img (takes ownership of it) and sends it.
static esp_err_t sendEncoded(httpd_req_t *req, uint8_t *img, bool bmp) {
    if (!img) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    uint8_t *out = nullptr; size_t outLen = 0;
    bool ok = bmp ? fmt2bmp(img, FRAME_W * FRAME_H, FRAME_W, FRAME_H, PIXFORMAT_GRAYSCALE, &out, &outLen)
                  : fmt2jpg(img, FRAME_W * FRAME_H, FRAME_W, FRAME_H, PIXFORMAT_GRAYSCALE, 85, &out, &outLen);
    free(img);
    if (!ok) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Image conversion failed");
    httpd_resp_set_type(req, bmp ? "image/bmp" : "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t res = httpd_resp_send(req, (const char *)out, outLen);
    free(out);
    return res;
}

static esp_err_t handleDebug(httpd_req_t *req) {
    Status s;
    uint8_t *img = copyLastFrame(&s);
    if (img) {
        // crib area (gray), FOMO cells (white; face-down cells get an extra black
        // frame inside), estimated center (black/white cross)
        drawRect(img, CRIB_LEFT * FRAME_W, CRIB_TOP * FRAME_H,
                 (CRIB_RIGHT - CRIB_LEFT) * FRAME_W, (CRIB_BOTTOM - CRIB_TOP) * FRAME_H, 128);
        for (int i = 0; i < s.boxCount; i++) {
            const Box &b = s.boxes[i];
            drawRect(img, b.x, b.y, b.w, b.h, 255);
            if (strcmp(BABY_LABELS[b.cls], FACE_DOWN_LABEL) == 0)
                drawRect(img, b.x + 2, b.y + 2, b.w - 4, b.h - 4, 0);
        }
        if (s.present) {
            int cx = s.x * FRAME_W, cy = s.y * FRAME_H;
            for (int d = -10; d <= 10; d++) {
                px(img, cx + d, cy, 255); px(img, cx, cy + d, 255);
                px(img, cx + d, cy + 1, 0); px(img, cx + 1, cy + d, 0);
            }
        }
    }
    return sendEncoded(req, img, false);
}

static esp_err_t handleCapture(httpd_req_t *req)    { return sendEncoded(req, copyLastFrame(), false); }
static esp_err_t handleCaptureBMP(httpd_req_t *req) { return sendEncoded(req, copyLastFrame(), true); }

// Decodes application/x-www-form-urlencoded text in place ("a+b%21" -> "a b!").
static void urlDecode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, nullptr, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

// POST ssid=...&password=...   The WiFi switch itself happens in loop().
static esp_err_t handleSetCreds(httpd_req_t *req) {
    char body[256];
    if (req->content_len >= sizeof(body))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too long");
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) return ESP_FAIL;
        got += r;
    }
    body[got] = 0;

    char ssid[sizeof(ssidCandidate)] = "", pass[sizeof(passwordCandidate)] = "";
    if (httpd_query_key_value(body, "ssid", ssid, sizeof(ssid)) != ESP_OK || !ssid[0])
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
    httpd_query_key_value(body, "password", pass, sizeof(pass));
    urlDecode(ssid);
    urlDecode(pass);

    strlcpy(ssidCandidate, ssid, sizeof(ssidCandidate));
    strlcpy(passwordCandidate, pass, sizeof(passwordCandidate));
    Serial.printf("New credentials received for ssid: %s\n", ssidCandidate);
    applyRequest = true;   // set last: loop() reads the buffers after seeing it
    return sendJson(req, "{\"status\": \"ok\"}");
}

// GET /do-inference        -> report
// GET /do-inference?inf=0  -> pause the model (frames are still captured)
// GET /do-inference?inf=1  -> resume
static esp_err_t handleDoInference(httpd_req_t *req) {
    char query[32], val[4];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "inf", val, sizeof(val)) == ESP_OK) {
        if      (!strcmp(val, "0")) do_inference = false;
        else if (!strcmp(val, "1")) do_inference = true;
        else return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "inf must be 0 or 1");
    }
    char msg[32];
    snprintf(msg, sizeof(msg), "{\"do_inference\": %d}", do_inference ? 1 : 0);
    return sendJson(req, msg);
}

static bool startWebServer() {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.core_id          = 0;      // keep core 1 free for the model
    cfg.stack_size       = 8192;
    cfg.max_uri_handlers = 12;
    cfg.lru_purge_enable = true;   // drop the oldest idle connection when all sockets are in use

    httpd_handle_t httpd = nullptr;
    if (httpd_start(&httpd, &cfg) != ESP_OK) return false;

    static const httpd_uri_t routes[] = {
        { "/",             HTTP_GET,  handleIndex,       nullptr },
        { "/status",       HTTP_GET,  handleStatus,      nullptr },
        { "/info",         HTTP_GET,  handleInfo,        nullptr },
        { "/debug.jpg",    HTTP_GET,  handleDebug,       nullptr },
        { "/capture",      HTTP_GET,  handleCapture,     nullptr },
        { "/capture.bmp",  HTTP_GET,  handleCaptureBMP,  nullptr },
        { "/capture/bmp",  HTTP_GET,  handleCaptureBMP,  nullptr },
        { "/do-inference", HTTP_GET,  handleDoInference, nullptr },
        { "/update-creds", HTTP_POST, handleSetCreds,    nullptr },
    };
    for (const httpd_uri_t &r : routes) httpd_register_uri_handler(httpd, &r);
    return true;
}

// ---------------------------------------------------------------------
// WiFi
// ---------------------------------------------------------------------
static bool connectSTA(const String &ssid, const String &password) {
    if (ssid.isEmpty()) return false;
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), password.c_str());

    Serial.print("Connecting to WiFi");
    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
        delay(250);
        Serial.print(".");
    }
    Serial.println();

    if (WiFi.status() == WL_CONNECTED) {
        WiFi.setSleep(false);   // lower latency for the web server
        Serial.printf("Connected: http://%s/\n", WiFi.localIP().toString().c_str());
        return true;
    }
    Serial.println("Connection failed");
    return false;
}

// Announce http://babe-cam.local and the _babenitor._tcp service so the app can find
// the board without knowing its IP. Safe to call again after a WiFi mode change.
static void startMdns() {
    MDNS.end();
    if (!MDNS.begin(MDNS_HOST)) { Serial.println("mDNS failed to start"); return; }
    MDNS.addService("http", "tcp", 80);
    MDNS.addService("babenitor", "tcp", 80);
    MDNS.addServiceTxt("babenitor", "tcp", "type", "camera");
    MDNS.addServiceTxt("babenitor", "tcp", "fw", FW_VERSION);
    Serial.printf("mDNS: http://%s.local/\n", MDNS_HOST);
}

static void startAP() {
    IPAddress ip(192, 168, 0, 1);
    IPAddress mask(255, 255, 255, 0);
    WiFi.mode(WIFI_AP);
    WiFi.softAPsetHostname("BaBeneitor");
    WiFi.softAPConfig(ip, ip, mask);
    WiFi.softAP(AP_SSID, AP_PASSWD);
    Serial.printf("AP '%s' started: http://%s/\n", AP_SSID, WiFi.softAPIP().toString().c_str());
}

// ---------------------------------------------------------------------
void setup() {
    Serial.begin(115200);
    Serial.println("\nBaBeneitor - baby detector");
    Serial.printf("Model input %dx%d, threshold %.2f, labels:", IN_W, IN_H, DETECT_THRESHOLD);
    bool knowsFaceDown = false, anyBabyLabel = false;
    for (int i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++) {
        const char *l = ei_classifier_inferencing_categories[i];
        Serial.printf(" %s", l);
        if (babyLabelIndex(l) >= 0) anyBabyLabel = true;
        if (strcmp(l, FACE_DOWN_LABEL) == 0) knowsFaceDown = true;
    }
    Serial.println();
    if (!anyBabyLabel)  Serial.println("WARNING: none of the model's labels is in BABY_LABELS - nothing will be detected");
    if (!knowsFaceDown) Serial.printf("WARNING: model has no '%s' label - posture and the face-down alert are disabled\n",
                                      FACE_DOWN_LABEL);

    stateLock  = xSemaphoreCreateMutex();
    lastFrame  = (uint8_t *)ps_malloc(FRAME_W * FRAME_H);
    modelInput = (uint8_t *)malloc(IN_W * IN_H);
    if (!stateLock || !lastFrame || !modelInput) {
        Serial.println("Out of memory - is PSRAM enabled?");
        delay(5000); ESP.restart();
    }
    memset(lastFrame, 0, FRAME_W * FRAME_H);

    if (!cameraInit(FRAMESIZE_QVGA)) { delay(5000); ESP.restart(); }

    settings.begin("network", false);
    String ssid     = settings.getString("SSID", "");
    String password = settings.getString("PASSWD", "");
    if (!connectSTA(ssid, password)) startAP();
    startMdns();

    if (!startWebServer()) Serial.println("Web server failed to start");

    // Speed diagnostics: the model's working memory (tensor arena) is fastest in internal RAM.
    Serial.printf("CPU %lu MHz, tensor arena %d bytes, largest free internal block %u bytes\n",
                  (unsigned long)getCpuFrequencyMhz(), EI_CLASSIFIER_TFLITE_LARGEST_ARENA_SIZE,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    // Inference alone on core 1; WiFi and the web server stay on core 0.
    xTaskCreatePinnedToCore(inferenceTask, "infer", 32 * 1024, nullptr, 1, nullptr, 1);
}

void loop() {
    if (applyRequest) {
        applyRequest = false;
        delay(400);   // let the HTTP response go out before switching WiFi mode
        if (connectSTA(ssidCandidate, passwordCandidate)) {
            settings.putString("SSID", ssidCandidate);
            settings.putString("PASSWD", passwordCandidate);
        } else {
            startAP();
        }
        startMdns();
    }
    delay(50);
}
