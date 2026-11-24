// camera_setup.h - shared camera init for AI-Thinker ESP32-CAM + OV5640 (grayscale)
#pragma once
#include <Arduino.h>
#include "esp_camera.h"

// ---- Orientation: flip these if the image comes out upside down / mirrored ----
#ifndef CAM_VFLIP
#define CAM_VFLIP   1
#endif
#ifndef CAM_HMIRROR
#define CAM_HMIRROR 0
#endif

// ---- AI-Thinker ESP32-CAM pin map ----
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

// Initializes the camera in 8-bit grayscale at the given frame size.
// QVGA (320x240) is the size used for both data collection and detection,
// so training images and live images look exactly the same.
static bool cameraInit(framesize_t frameSize = FRAMESIZE_QVGA, int xclkHz = 20000000) {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;   // on very old cores rename to pin_sscb_sda
  config.pin_sccb_scl = SIOC_GPIO_NUM;   // on very old cores rename to pin_sscb_scl
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;

  config.xclk_freq_hz = xclkHz;              // drop to 10000000 if the image is garbled
  config.pixel_format = PIXFORMAT_GRAYSCALE; // raw 8-bit, 1 byte per pixel
  config.frame_size   = frameSize;
  config.jpeg_quality = 12;                  // unused in grayscale
  config.grab_mode    = CAMERA_GRAB_LATEST;  // always hand us the newest frame

  if (psramFound()) {
    config.fb_location = CAMERA_FB_IN_PSRAM;
    config.fb_count    = 2;
  } else {
    Serial.println("WARNING: no PSRAM found - select 'AI Thinker ESP32-CAM' board / enable PSRAM");
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.fb_count    = 1;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x (check 5V supply, ribbon cable, try XCLK 10 MHz)\n", err);
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  Serial.printf("Camera sensor PID: 0x%04x%s\n", s->id.PID,
                s->id.PID == OV5640_PID ? " (OV5640)" : "");
  s->set_vflip(s, CAM_VFLIP);
  s->set_hmirror(s, CAM_HMIRROR);

  // Throw away the first couple of frames while auto-exposure settles.
  for (int i = 0; i < 3; i++) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) esp_camera_fb_return(fb);
    delay(100);
  }
  return true;
}
