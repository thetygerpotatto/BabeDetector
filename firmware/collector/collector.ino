// collector.ino - ESP32-CAM (AI-Thinker) + OV5640 data-collection firmware
//
// Serves grayscale QVGA (320x240) frames over HTTP so tools/collect.py can
// build the training dataset with the exact camera, angle and lighting the
// detector will see later.
//
// Routes:
//   /             live preview page (refreshes ~1x per second)
//   /capture.jpg  one frame as JPEG  (for viewing)
//   /capture.bmp  one frame as BMP   (lossless - use this for the dataset)
//   /ir?on=1|0    switch IR LEDs (only if IR_LED_PIN is set)
//
// Board: "AI Thinker ESP32-CAM" (PSRAM enabled).

#include <WiFi.h>
#include <WebServer.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "camera_setup.h"

// ------------------------- CONFIG -------------------------
const char *WIFI_SSID     = "YOUR_WIFI";
const char *WIFI_PASSWORD = "YOUR_PASSWORD";

// GPIO driving your IR LED board through a transistor/MOSFET, or -1 if none.
// Do NOT use GPIO 4: that's the bright white flash LED - never point it at a baby.
#define IR_LED_PIN -1
// ----------------------------------------------------------

WebServer server(80);

static const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32-CAM collector</title>
<style>body{font-family:sans-serif;background:#111;color:#eee;text-align:center}
img{width:100%;max-width:640px;image-rendering:pixelated;border:1px solid #444}
a{color:#8cf}</style></head><body>
<h3>ESP32-CAM collector (320x240 grayscale)</h3>
<img id="v" src="/capture.jpg">
<p id="s">-</p>
<p><a href="/capture.bmp" download="frame.bmp">Download lossless BMP</a></p>
<script>
let n=0;const v=document.getElementById('v'),s=document.getElementById('s');
v.onload=()=>{n++;s.textContent='frames: '+n;setTimeout(()=>v.src='/capture.jpg?t='+Date.now(),1000)};
v.onerror=()=>setTimeout(()=>v.src='/capture.jpg?t='+Date.now(),2000);
</script></body></html>
)HTML";

static void sendBuffer(const char *type, const uint8_t *buf, size_t len) {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, type, (const char *)buf, len);
}

static void handleIndex() { server.send_P(200, "text/html", INDEX_HTML); }

static void handleJpg() {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) { server.send(500, "text/plain", "Capture failed"); return; }

  uint8_t *jpg = nullptr; size_t jpgLen = 0;
  bool ok = frame2jpg(fb, 90, &jpg, &jpgLen);   // raw grayscale -> JPEG
  esp_camera_fb_return(fb);
  if (!ok) { server.send(500, "text/plain", "JPEG conversion failed"); return; }

  sendBuffer("image/jpeg", jpg, jpgLen);
  free(jpg);
}

static void handleBmp() {
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) { server.send(500, "text/plain", "Capture failed"); return; }

  uint8_t *bmp = nullptr; size_t bmpLen = 0;
  bool ok = frame2bmp(fb, &bmp, &bmpLen);       // raw grayscale -> BMP (lossless)
  esp_camera_fb_return(fb);
  if (!ok) { server.send(500, "text/plain", "BMP conversion failed"); return; }

  sendBuffer("image/bmp", bmp, bmpLen);
  free(bmp);
}

static void handleIr() {
#if IR_LED_PIN >= 0
  bool on = server.arg("on") == "1";
  digitalWrite(IR_LED_PIN, on ? HIGH : LOW);
  server.send(200, "text/plain", on ? "IR on" : "IR off");
#else
  server.send(404, "text/plain", "IR_LED_PIN not configured");
#endif
}

void setup() {
  Serial.begin(115200);
  Serial.println("\nBaby monitor - data collector");

#if IR_LED_PIN >= 0
  pinMode(IR_LED_PIN, OUTPUT);
  digitalWrite(IR_LED_PIN, LOW);
#endif

  if (!cameraInit(FRAMESIZE_QVGA)) {
    Serial.println("Restarting in 5 s...");
    delay(5000);
    ESP.restart();
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);                         // lower latency for HTTP
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(500); Serial.print('.'); }
  Serial.printf("\nReady: http://%s/\n", WiFi.localIP().toString().c_str());

  server.on("/", handleIndex);
  server.on("/capture.jpg", handleJpg);
  server.on("/capture.bmp", handleBmp);
  server.on("/ir", handleIr);
  server.begin();
}

void loop() {
  server.handleClient();
  delay(2);
}
