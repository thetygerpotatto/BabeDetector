# How BaBeneitor works

This document walks through every part of the project: what each file does, how
the pieces talk to each other, and why the code is written the way it is.

## Contents
1. [The big picture](#1-the-big-picture)
2. [Project layout](#2-project-layout)
3. [Build configuration: `platformio.ini`](#3-build-configuration-platformioini)
4. [Camera setup: `include/camera_setup.h`](#4-camera-setup-includecamera_setuph)
5. [The firmware: `src/main.cpp`](#5-the-firmware-srcmaincpp)
   - 5.1 [Includes and the model check](#51-includes-and-the-model-check)
   - 5.2 [Configuration constants](#52-configuration-constants)
   - 5.3 [Data structures and shared state](#53-data-structures-and-shared-state)
   - 5.4 [Image helpers](#54-image-helpers)
   - 5.5 [The inference task (the heart of the detector)](#55-the-inference-task-the-heart-of-the-detector)
   - 5.6 [The web server and its routes](#56-the-web-server-and-its-routes)
   - 5.7 [WiFi: station mode and the configuration hotspot](#57-wifi-station-mode-and-the-configuration-hotspot)
   - 5.8 [`setup()` and `loop()`](#58-setup-and-loop)
   - 5.9 [Posture and the face-down alert](#59-posture-and-the-face-down-alert)
6. [The Edge Impulse library](#6-the-edge-impulse-library)
7. [Python tools](#7-python-tools)
8. [End-to-end workflow](#8-end-to-end-workflow)
9. [Tuning cheat sheet](#9-tuning-cheat-sheet)
10. [Glossary](#10-glossary)

---

## 1. The big picture

The ESP32-CAM takes grayscale pictures of the crib, runs a small neural network
(**FOMO**, trained in Edge Impulse) on each picture **on the chip itself**, and
works out:

- whether the baby is in the image (`present`)
- where the baby is (`x`, `y` from 0 to 1)
- which ninth of the crib it is in (`zone`, e.g. `middle-center`)
- how the baby is lying (`posture`: `face_up`, `face_down`, `side`) and a debounced **face-down alert** (`face_down`)
- whether it is close to the crib border (`near_edge`) or outside the crib area (`outside_crib`)

It publishes all of that over WiFi as a web page and a JSON endpoint. No server
or cloud is involved at run time.

```
          ┌───────────────────────────── ESP32-CAM ─────────────────────────────┐
          │                                                                      │
 OV5640 ──┼─> frame buffer ──> inferenceTask (core 1) ──> state + lastFrame ─┐   │
 camera   │   320x240 gray      resize → FOMO → position     (mutex)         │   │
          │                                                                  │   │
          │                     web server task (port 80) <─────────────────┘   │
          │                       /  /status  /debug.jpg  /capture  ...          │
          └──────────────────────────────────┬───────────────────────────────────┘
                                             │ WiFi
                        browser · tools/collect.py · tools/watch_status.py
```

Two things run **at the same time**:

| Who | Runs on | Does |
|---|---|---|
| `inferenceTask` | CPU core 1, own FreeRTOS task | grab frame → run model → update results |
| web server (`esp_http_server`) | CPU core 0, own FreeRTOS task | answer HTTP requests, encode JPEG/BMP |
| `loop()` | CPU core 1, Arduino main task | mostly asleep; applies new WiFi credentials |
| WiFi stack | CPU core 0 | radio, TCP/IP (managed by ESP-IDF) |

They share data through a **mutex** (`stateLock`) so the web server never reads a
half-written result.

---

## 2. Project layout

```
BabeDetector/
├── platformio.ini                 build configuration (board, flags, libraries)
├── src/main.cpp                   the whole firmware
├── include/camera_setup.h         camera pins + cameraInit()
├── lib/thetygerpotatto-project-1_inferencing/   Edge Impulse library (your trained model + SDK)
├── tools/                         Python helpers that run on your PC
│   ├── collect.py                 grab images from the camera for the dataset
│   ├── prep_dataset.py            convert Roboflow datasets to Edge Impulse format
│   ├── watch_status.py            poll /status and print alerts
│   └── requirements.txt
├── data/edge_impulse/             prepared dataset (training/ and testing/)
├── firmware/                      old Arduino-IDE sketches, kept only as reference (not built)
└── test/curlscript                example request to send WiFi credentials
```

---

## 3. Build configuration: `platformio.ini`

```ini
[env:esp32cam]
platform = espressif32
board = esp32cam
framework = arduino
board_build.partitions = huge_app.csv
```

- **`platform = espressif32`**: the toolchain and ESP-IDF for ESP32 chips. It is
  currently the latest version (8.x), which uses **Arduino core 3.x**.
- **`board = esp32cam`**: the AI-Thinker ESP32-CAM: classic ESP32, 4 MB flash, 4 MB PSRAM.
- **`board_build.partitions = huge_app.csv`**: splits the 4 MB flash so the
  program gets ~3 MB (no OTA updates). The model plus the TensorFlow Lite runtime
  is large: the build currently uses ~1.3 MB.

```ini
monitor_speed = 115200
monitor_rts = 0
monitor_dtr = 0
monitor_filters = esp32_exception_decoder
```

- Serial monitor at 115200 baud (same as `Serial.begin(115200)`).
- `rts/dtr = 0`: opening the monitor won't reset the board or put it in download mode.
- `esp32_exception_decoder`: if the firmware crashes, the backtrace is shown as
  function names and line numbers instead of raw addresses.

```ini
lib_deps =
    esp32-camera
```

The camera driver. The Edge Impulse library is **not** listed here because it sits
in `lib/`, and PlatformIO automatically builds everything in `lib/`.

```ini
build_flags =
    -DBOARD_HAS_PSRAM
    -mfix-esp32-psram-cache-issue
    -I lib/.../esp-dsp/modules/fft/include
    -I lib/.../esp-dsp/modules/common/include
    -I ${platformio.packages_dir}/framework-arduinoespressif32-esp32-libs/include/xtensa/esp32/include
    -I ${platformio.packages_dir}/framework-arduinoespressif32-esp32-libs/include/xtensa/include
```

- **`-DBOARD_HAS_PSRAM`**: tells the Arduino core to enable the 4 MB external RAM.
  Without it, `ps_malloc()` and the camera's PSRAM frame buffers fail.
- **`-mfix-esp32-psram-cache-issue`**: a compiler workaround for a silicon bug in
  older ESP32 revisions that can corrupt PSRAM reads.
- **The four `-I` lines** fix build errors in the Edge Impulse SDK. The SDK includes
  Espressif's DSP library (`esp-dsp`) with hand-written assembly (`.S`) files.
  PlatformIO compiles those files but does not give them the same include folders
  as C/C++ files, so they could not find `dsps_fft2r_platform.h` and then
  `xtensa/config/core-matmap.h`. These lines add the missing folders by hand.

---

## 4. Camera setup: `include/camera_setup.h`

### Pin map

The `#define ..._GPIO_NUM` lines tell the camera driver which ESP32 pins are wired
to the camera on the AI-Thinker board: 8 data lines (`Y2`–`Y9`), clocks
(`XCLK`, `PCLK`), sync signals (`VSYNC`, `HREF`), the I²C-like control bus (`SIOD`
= data, `SIOC` = clock) and power-down (`PWDN`). Those are fixed by the board; you
don't change them.

### `cameraInit()`

```cpp
static bool cameraInit(framesize_t frameSize = FRAMESIZE_QVGA, int xclkHz = 20000000)
```

Fills a `camera_config_t` and calls `esp_camera_init()`. The important choices:

| Setting | Value | Why |
|---|---|---|
| `pixel_format` | `PIXFORMAT_GRAYSCALE` | 1 byte per pixel. The model is grayscale, so there's no colour to throw away, and night IR images are gray anyway. |
| `frame_size` | `FRAMESIZE_QVGA` (320×240) | Big enough to shrink nicely to 96×96, small enough to copy quickly. Training images were collected at the same size. |
| `xclk_freq_hz` | 20 MHz | Camera master clock. Drop to 10 MHz if the image is garbled. |
| `fb_location` / `fb_count` | PSRAM, 2 buffers | Two buffers let the camera fill one while the code reads the other. |
| `grab_mode` | `CAMERA_GRAB_LATEST` | Always return the **newest** frame. Inference is slow (~1 s), so without this you would analyse an old, queued frame. |

After init, it:
1. Prints the sensor ID (`0x5640` = OV5640) so you can confirm the right camera is detected.
2. Applies `CAM_VFLIP` / `CAM_HMIRROR` (change them at the top of the file if the image is upside down or mirrored).
3. Throws away 3 frames so auto-exposure has time to settle.

It returns `false` if the camera didn't start (bad cable, weak power supply).
`setup()` then restarts the board.

---

## 5. The firmware: `src/main.cpp`

### 5.1 Includes and the model check

```cpp
#include <thetygerpotatto-project-1_inferencing.h>
```

This single header pulls in your trained model and the Edge Impulse SDK. It
defines things like `EI_CLASSIFIER_INPUT_WIDTH` (96), `run_classifier()`,
`signal_t` and `ei_impulse_result_t`.

Two compile-time checks stop the build early if something doesn't match:

```cpp
#if !defined(EI_CLASSIFIER_OBJECT_DETECTION) || (EI_CLASSIFIER_OBJECT_DETECTION != 1)
#error "This firmware needs an object detection (FOMO) model ..."
#endif

#if (EI_CLASSIFIER_RESIZE_MODE == EI_CLASSIFIER_RESIZE_SQUASH) != (RESIZE_SQUASH == 1)
#error "RESIZE_SQUASH does not match the resize mode of the Edge Impulse impulse"
#endif
```

The second check matters because the model learned on images prepared one way
(squashed or cropped). If the firmware prepares them differently, positions come
out wrong and accuracy drops, so a mismatch is a build error.

### 5.2 Configuration constants

Everything you might want to tune is at the top, between the `CONFIG` lines:

| Constant | Default | Meaning |
|---|---|---|
| `AP_SSID` / `AP_PASSWD` | `connect-to-config` / empty | Name and password of the hotspot the board opens when it can't join a WiFi network. |
| `MDNS_HOST` / `FW_VERSION` | `babe-cam` / `0.2` | mDNS name (`http://babe-cam.local/`) and firmware version. `startMdns()` also announces the `_babenitor._tcp` service with TXT `type=camera`, which the Android app uses to find the board without knowing its IP. |
| `RESIZE_SQUASH` | `1` | 1 = stretch the full 320×240 frame to 96×96 (whole crib visible). 0 = crop the centre square. Must match Edge Impulse. |
| `BABY_LABELS` | `face_up`, `face_down`, `side`, `baby` | Labels that count as the baby. The posture is taken from which of them wins (section 5.9). `baby` = no posture, for single-label models. |
| `FACE_DOWN_LABEL` | `"face_down"` | The label that triggers the face-down alert. |
| `FACE_DOWN_ALERT_FRAMES` | `2` | Consecutive face-down frames before the alert turns on. |
| `FACE_DOWN_CLEAR_FRAMES` | `3` | Consecutive frames with another posture before it turns off. |
| `DETECT_THRESHOLD` | `0.55` | Minimum confidence (0–1) for a FOMO cell to count as "baby". Higher = fewer false alarms but more misses. |
| `CRIB_LEFT/TOP/RIGHT/BOTTOM` | `0,0,1,1` | The crib rectangle inside the image, as fractions. `0,0,1,1` = the whole image. |
| `EDGE_MARGIN` | `0.12` | How close to the crib border (as a fraction of the crib size) counts as "near edge". |
| `ABSENT_AFTER_FRAMES` | `3` | How many frames in a row without a detection before reporting "absent". This prevents flickering when one frame misses. |
| `SMOOTHING` | `0.5` | How quickly the reported position follows new detections (1 = instantly, smaller = smoother but slower). |
| `INFERENCE_PAUSE_MS` | `0` | Extra wait between inferences, to save power and heat. |

Below the config, some fixed sizes:

```cpp
static const int FRAME_W = 320, FRAME_H = 240;      // camera frame (QVGA)
static const int IN_W = EI_CLASSIFIER_INPUT_WIDTH;  // model input, 96
static const int IN_H = EI_CLASSIFIER_INPUT_HEIGHT; // 96
static const int MAX_BOXES = 16;                    // max FOMO cells we remember for drawing
```

### 5.3 Data structures and shared state

```cpp
struct Box { int x, y, w, h; float v; };
```
One FOMO detection cell, already converted to **camera-frame pixels**, plus its confidence `v`.

```cpp
struct Status { present, x, y, confidence, boxCount, framesWithout,
                nearEdge, outsideCrib, zone, dspMs, nnMs, totalMs,
                frames, updatedAt, boxes[] };
```
Everything the detector knows after the last frame. `/status` reports exactly this.

Global variables:

| Variable | What it is | Who writes | Who reads |
|---|---|---|---|
| `settings` | `Preferences` = small key/value store in flash, used for the WiFi credentials | `loop()` | `setup()` |
| `applyRequest`, `ssidCandidate`, `passwordCandidate` | new WiFi credentials waiting to be tried | `handleSetCreds` | `loop()` |
| `stateLock` | **mutex** guarding `state` and `lastFrame` | — | everyone |
| `state` | the current `Status` | inference task | web handlers |
| `lastFrame` | copy of the last analysed 320×240 image (76.8 KB, in PSRAM) | inference task | web handlers |
| `modelInput` | the 96×96 image fed to the model (9 KB, internal RAM) | inference task only | inference task only |

**Why a mutex?** The inference task and the web server run concurrently. Without
the mutex, `/status` could read `x` from the new frame and `y` from the old one,
or `/debug.jpg` could encode a picture while it's being overwritten. The pattern
used everywhere is: take the lock → copy what you need → release the lock → do the
slow work on your own copy. That keeps the lock held for only microseconds.

### 5.4 Image helpers

#### `sourceRect(sx, sy, sw, sh)`
Says which part of the 320×240 frame goes into the model:
- **Squash** (`RESIZE_SQUASH 1`): the whole frame `(0, 0, 320, 240)`. It gets squeezed to 96×96, so things look a bit narrower, but the model was trained that way.
- **Crop** (`0`): the largest centred square, `(40, 0, 240, 240)`.

#### `resizeToModel(src)`
Shrinks the chosen rectangle to 96×96 using a **box filter**. Each output pixel is
the **average** of all source pixels that fall into it (about 3.3 × 2.5 pixels
when squashing). Averaging removes sensor noise, which matters for grainy night
IR images. It is better than just picking one pixel (nearest-neighbour).

```
for each output pixel (ox, oy):
    find the source block [x0,x1) × [y0,y1) that maps to it
    output = sum of the block / number of pixels in the block
```

#### `getModelData(offset, length, out)`
Edge Impulse doesn't take an image array directly. It **asks** for pixels through
this callback, a few at a time, which saves memory. The SDK expects every pixel
packed as an RGB number `0xRRGGBB` stored in a `float`, **even for grayscale
models**. So a gray value `g` becomes `(g<<16) | (g<<8) | g`, i.e. R = G = B = g.
The SDK's image DSP block then converts it back to grayscale and scales it for the network.

#### `zoneName(x, y, out)`
Converts a position into a name like `top-left` or `bottom-center`:
1. Makes the position relative to the crib rectangle (0 = crib's left/top edge, 1 = right/bottom edge).
2. Splits the crib into a 3×3 grid: rows `top/middle/bottom`, columns `left/center/right`.
3. `constrain(..., 0, 2)` keeps it valid even if the baby is slightly outside the crib.

### 5.5 The inference task (the heart of the detector)

`inferenceTask` is an endless loop started from `setup()` with
`xTaskCreatePinnedToCore(..., 32 KB stack, priority 1, core 1)`. The large stack
is needed because TensorFlow Lite uses a lot of it. One pass of the loop:

```
 ┌─ 1. grab frame ──────────────── esp_camera_fb_get()
 │  2. sanity check ────────────── 320x240 grayscale? otherwise skip
 │  3. resize to 96x96 ─────────── resizeToModel(fb->buf)
 │  4. save a copy (locked) ────── memcpy → lastFrame
 │  5. return the frame buffer ─── esp_camera_fb_return(fb)
 │  6. run the model ───────────── run_classifier()
 │  7. combine FOMO cells ──────── weighted centre
 │  8. smooth + presence logic ─── EMA, framesWithout
 │  9. publish (locked) ────────── update state
 │ 10. print to serial
 └─ 11. yield ───────────────────── vTaskDelay
```

**Steps 1–5: grab and release quickly.** The camera buffer is returned *before*
the slow model run (step 5 comes before step 6). Holding it during inference
would stall the camera driver.

**Step 6: run the model.**
```cpp
signal_t signal;
signal.total_length = IN_W * IN_H;     // 9216 pixels
signal.get_data = &getModelData;       // how the SDK fetches them
ei_impulse_result_t result = {0};
run_classifier(&signal, &result, false);  // false = no debug printing
```
`run_classifier` does two stages, and both are timed:
- **DSP** (`result.timing.dsp`): turns the packed pixels into the normalized grayscale input.
- **NN** (`result.timing.classification`): runs the quantized FOMO network.

**Step 7: combine FOMO cells into one position.**
FOMO doesn't output one box around the baby. It divides the 96×96 input into a
**12×12 grid of 8×8-pixel cells** and says, for each cell, "the centre of a baby
is here" with some confidence. A baby usually lights up several neighbouring
cells. The code:

1. Ignores cells below `DETECT_THRESHOLD` or with a different label.
2. Converts each cell's centre from model coordinates (0–96) to frame pixels by
   multiplying by `scaleX = 320/96` and `scaleY = 240/96` (plus the crop offset).
3. Computes a **confidence-weighted average** of the cell centres:
   `x = Σ(cx·conf) / Σ(conf)`. Confident cells pull the result harder.
4. Remembers the best confidence and up to 16 boxes for drawing on `/debug.jpg`.

**Step 8: smoothing and presence.**
- The raw position is divided by the frame size, giving 0–1.
- **EMA (exponential moving average)**: `smooth += SMOOTHING × (new − smooth)`.
  With `SMOOTHING = 0.5`, each new frame moves the reported position halfway
  towards the new detection. That removes jitter. The first detection after an
  absence jumps straight to the new position (`haveSmooth`).
- `framesWithout` counts frames with no detection. The baby is reported
  `present` until that counter reaches `ABSENT_AFTER_FRAMES`, so a single missed
  frame doesn't flip the status to "absent".

**Step 9: publish (inside the lock).** Writes everything into `state`, including:
- `outsideCrib`: the centre is outside the crib rectangle.
- `nearEdge`: the centre is within `EDGE_MARGIN` of any crib side. The margin is
  scaled to the crib's width (horizontal) and height (vertical).
- `zone`: from `zoneName()`, or `"none"` when absent.
- timings, frame counter, `updatedAt` timestamp.

It also takes a local copy (`snap`) so the serial print in step 10 happens
**after** releasing the lock.

**Step 11: yield.** `vTaskDelay(1)` (or the configured pause) gives the web
server and the FreeRTOS idle task a chance to run. Without it, the watchdog could
trigger.

Error handling: if no frame comes, the frame has the wrong format, or
`run_classifier` fails, the task waits a little and retries. It never stops.

### 5.6 The web server and its routes

The server is ESP-IDF's **`esp_http_server`**, started by `startWebServer()`. It
runs in **its own task on core 0** and serves several connections at once.

It replaced Arduino's `WebServer`, which only worked when `loop()` called
`handleClient()` and handled one connection at a time. Browsers open spare
connections and leave them idle, and `WebServer` waited on each one for up to
5 s before taking the next request, while spinning on core 1 and taking CPU time
from the model. That made the page update every ~5 s and slowed inference.

Each handler has the form `esp_err_t handler(httpd_req_t *req)` and is listed in
the `routes[]` table inside `startWebServer()`. `/do-inference?inf=0|1` pauses or
resumes the model.

| Route | Method | Handler | Returns |
|---|---|---|---|
| `/` | GET | `handleIndex` | The live HTML page |
| `/status` | GET | `handleStatus` | JSON with the detection result |
| `/info` | GET | `handleInfo` | `{"type":"camera","name":"babe-cam","fw":"0.2"}`, used by the app to identify the board |
| `/debug.jpg` | GET | `handleDebug` | Last analysed frame with drawings |
| `/capture` | GET | `handleCapture` | Last analysed frame as JPEG |
| `/capture/bmp`, `/capture.bmp` | GET | `handleCaptureBMP` | Same frame as BMP (lossless) |
| `/update-creds` | POST | `handleSetCreds` | `{"status": "ok"}`, then tries the new WiFi |

#### `/` – live page (`INDEX_HTML`)
A small HTML page stored in flash (`PROGMEM`, `R"HTML( ... )HTML"` is a C++ raw
string so quotes don't need escaping). Its JavaScript:
- reloads `/debug.jpg` one second after each image finishes loading (the `?t=` timestamp stops the browser cache), and
- fetches `/status` every second and shows the zone, coordinates, warnings and ms per frame.

#### `/status` – JSON
Copies `state` under the lock, then formats it with `snprintf`. Example:
```json
{"present":true,"x":0.512,"y":0.431,"zone":"middle-center","confidence":0.87,
 "posture":"face_up","posture_conf":0.92,"face_down":false,"face_down_frames":0,
 "near_edge":false,"outside_crib":false,"cells":4,"frames_without_baby":0,
 "dsp_ms":3,"nn_ms":640,"total_ms":690,"frames":1532,"age_ms":120}
```
- `posture`: posture of the last frame where the baby was seen (`face_up`, `face_down`, `side`, `unknown` for a single-label model, `none` when absent).
- `posture_conf`: share of the cells' confidence that agrees with `posture`. Around 0.5 means the model is torn between two postures.
- `face_down`: the **alert**, debounced (see 5.9). `face_down_frames`: consecutive face-down frames so far.
- `cells`: how many FOMO cells fired.
- `dsp_ms`, `nn_ms`, `total_ms`: time spent in each stage of the last frame.
- `frames`: frames analysed since boot.
- `age_ms`: how old this result is. If it keeps growing, the inference task is stuck.
- `Access-Control-Allow-Origin: *` lets a web page on another origin read it.

#### Shared helpers for images
- **`copyLastFrame(&s)`**: allocates a 320×240 buffer in PSRAM, copies `lastFrame`
  (and optionally `state`) under the lock, and returns it. The caller owns the buffer.
- **`sendEncoded(img, bmp)`**: encodes to BMP (`fmt2bmp`) or JPEG quality 85
  (`fmt2jpg`), **frees the input**, sends the result, then **frees the output**.
  Every allocation is freed on every path, so there are no memory leaks.

Raw camera bytes are not an image file a browser can open, which is why they must
be encoded first.

#### `/debug.jpg`
Takes a copy of the frame plus the status, then draws on the copy:
- **gray rectangle** (value 128): the crib area
- **white rectangles**: each FOMO cell that fired
- **cross** (white + black so it's visible on any background): the smoothed baby position

`px()` sets one pixel, but only if it is inside the image, so drawing near the
edges can't write outside the buffer. `drawRect()` draws the 4 sides with `px()`.

#### `/capture` and `/capture.bmp`
These send the **last frame the model analysed**, not a fresh one. This avoids
two pieces of code fighting over the camera, and what you save for the dataset is
exactly what the model sees. The trade-off is that a new image is only available
about once per inference (≈ 1 s).

#### `/update-creds`
Reads `ssid` and `password` from the POST form, stores them in
`ssidCandidate`/`passwordCandidate`, sets `applyRequest = true` and answers
immediately. It does **not** switch WiFi itself: doing that inside the request
would cut the connection before the reply is sent. `loop()` does it afterwards.

Example (from a PC connected to the `connect-to-config` hotspot):
```bash
curl -X POST -d "ssid=MyNetwork&password=secret" http://192.168.0.1/update-creds
```

### 5.7 WiFi: station mode and the configuration hotspot

#### `connectSTA(ssid, password)`
Joins an existing network ("station" mode):
1. Gives up immediately if the SSID is empty.
2. `WiFi.begin()`, then waits up to **15 s** for `WL_CONNECTED`, printing dots.
3. On success: `WiFi.setSleep(false)` (WiFi power saving adds big delays to HTTP
   replies), prints the address `http://<ip>/` and returns `true`.

#### `startAP()`
Turns the board into its own access point:
- SSID `connect-to-config`, open (no password)
- fixed IP **192.168.0.1** (gateway also 192.168.0.1, mask /24)

Detection keeps running in this mode, so you can open `http://192.168.0.1/` from
a phone connected to the hotspot.

#### The credential flow
```
boot ─> read SSID/PASSWD from flash (Preferences "network")
        │
        ├─ connects ─────────────────> normal operation on your WiFi
        └─ empty or fails ─> startAP() ─> hotspot 192.168.0.1
                                  │
                       POST /update-creds (ssid, password)
                                  │
                       loop(): connectSTA(new creds)
                         ├─ ok   → save to flash (survives reboot)
                         └─ fail → startAP() again
```
Credentials are **saved only if they actually work**, so a typo can't lock you
out. You fall back to the hotspot.

### 5.8 `setup()` and `loop()`

#### `setup()` – runs once at boot
1. **Serial** at 115200, prints the model size, label and threshold.
2. **Memory:** creates the mutex, allocates `lastFrame` in PSRAM (`ps_malloc`) and
   `modelInput` in internal RAM (`malloc`). If any of these fail, PSRAM is not
   enabled → message → restart after 5 s.
3. **Camera:** `cameraInit(FRAMESIZE_QVGA)`; on failure → restart after 5 s.
4. **WiFi:** load saved credentials → `connectSTA`, or `startAP` if that fails.
5. **Web server:** `startWebServer()` starts the server task and registers the routes.
6. **Inference:** start `inferenceTask` on core 1. It is started last so the
   camera, memory and lock are guaranteed to exist when it begins.

#### `loop()` – runs forever
1. If `applyRequest` is set: wait 400 ms (so the HTTP reply leaves the board), try
   the new credentials, save them on success or go back to the hotspot on failure.
2. `delay(50)`: sleeps, so core 1 belongs almost entirely to the inference task.

The web server no longer runs here. `applyRequest` is now written by the web
server task and read by `loop()`, so it is declared `volatile`, and the handler
fills the credential buffers **before** setting the flag.

### 5.9 Posture and the face-down alert

The posture comes from the **same FOMO model**. Instead of one label `baby`, the
model is trained with one label per posture: `face_up`, `face_down` and
optionally `side`. Each FOMO cell then says both "baby centre here" and which
posture. Running time barely changes, because only the last layer grows.

**Per frame** (inside `inferenceTask`):
1. Every cell above `DETECT_THRESHOLD` whose label is in `BABY_LABELS` counts
   for the **position**, whatever its posture. The position works exactly as before.
2. The cells' confidences are **summed per label** (`labelScore[]`). The label
   with the largest sum is the frame's posture. A baby lighting up 3 `face_down`
   cells (0.8 + 0.7 + 0.6) and 1 `face_up` cell (0.6) is face down, with
   `posture_conf` = 2.1 / 2.7 ≈ 0.78.

**Debounce** (so one wrong frame doesn't cause or cancel an alarm):

```
face-down frame ──> faceDownFrames++   ── reaches FACE_DOWN_ALERT_FRAMES (2) ──> alert ON
other posture   ──> notFaceDownFrames++ ── reaches FACE_DOWN_CLEAR_FRAMES (3) ─> alert OFF
missed frame    ──> nothing changes (it says nothing about the posture)
baby absent     ──> alert OFF, counters reset; the "no baby" alert takes over
```

At ~1–2.5 s per frame, the alert turns on 2–5 s after the baby turns over.
Raising `FACE_DOWN_ALERT_FRAMES` gives fewer false alarms but a slower alert.
Clearing needs more frames than raising on purpose: dropping a real alarm is
worse than keeping a false one a few seconds longer.

**Where the alert shows up:**
- `/status`: `"face_down": true`
- the live page: a red **BABY FACE DOWN** banner. After you press "Enable alarm
  sound" it beeps every second while the alert is on (browsers only allow sound
  after a click).
- `/debug.jpg`: face-down cells get a black frame inside the white one
- serial log: `FACE DOWN` at the end of the line
- `tools/watch_status.py`: `<-- BABY FACE DOWN`, the highest-priority alert

**Training the posture labels.** The model only knows postures it was trained on:
- Label every box `face_up`, `face_down` or `side`. Don't mix in plain `baby`
  boxes: the model would learn a fourth, posture-less class.
- Collect face-down images in every condition you collect face-up ones: day, IR
  night, blankets, different spots in the crib. Aim for roughly as many face-down
  images as face-up ones.
- Box only what's visible. A baby face down under a blanket may be hard to see,
  so include such images and check how the model does on them.
- Your existing face-up photos already have boxes labelled `baby` in Edge Impulse.
  They must be relabelled `face_up`.
- Public datasets with posture labels can be converted with `prep_dataset.py`, e.g.
  `--map prone=face_down --map suspine=face_up --map supine=face_up --map sideways=side
  --keep face_up --keep face_down --keep side`. Datasets labelled only `baby` (like
  Babies & Cribs) can't be used for posture unless you relabel them.

With a model that has no `face_down` label, everything else keeps working: the
posture is `unknown`, the alert never fires, and the serial log warns at boot.

> The face-down alert is a convenience, not a safety device. The model can miss
> a face-down baby (blanket, darkness, unusual angle), so never rely on it alone.

---

## 6. The Edge Impulse library

`lib/thetygerpotatto-project-1_inferencing/` was exported from your Edge Impulse
project ("Deployment → Arduino library"). The firmware only uses its public
interface, but it helps to know what's inside:

| Folder | Contents |
|---|---|
| `src/model-parameters/` | `model_metadata.h`: input 96×96, 1 label, resize mode Squash, FOMO, engine TFLite. |
| `src/tflite-model/` | The trained, int8-quantized network weights as a C array. |
| `src/edge-impulse-sdk/` | The SDK: `run_classifier()`, image DSP, TensorFlow Lite Micro runtime, and Espressif optimizations (ESP-NN for fast neural-network kernels, esp-dsp). |
| `examples/` | Edge Impulse's own example sketches (not used). |

### Installing a retrained model

1. In Edge Impulse: **Deployment** → **Arduino library** → (Quantized int8, EON
   compiler optional) → **Build**. You get a zip like
   `ei-thetygerpotatto-project-1-arduino-1.0.X-impulse-#N.zip`.
2. Replace the library folder:
   ```bash
   cd BabeDetector
   rm -rf lib/thetygerpotatto-project-1_inferencing
   unzip -q ~/Downloads/ei-thetygerpotatto-project-1-arduino-*.zip -d lib/
   ls lib/thetygerpotatto-project-1_inferencing/src/*.h   # check the header name
   ```
   Only one copy of the library may be in `lib/`. PlatformIO builds **every** folder
   there, so a renamed backup like `..._inferencing_old` still gets compiled. Keep backups
   outside `lib/` (e.g. `model_backups/`). A `.zip` file in `lib/` is ignored.
   The header must sit exactly at
   `lib/thetygerpotatto-project-1_inferencing/src/thetygerpotatto-project-1_inferencing.h`.
   The zip already contains that folder, so unzip into `lib/` itself, not into a new
   folder with the same name, or the paths in `platformio.ini` won't match.
3. Check that the new model still matches the firmware:
   ```bash
   grep -E "INPUT_WIDTH|INPUT_HEIGHT|RESIZE_MODE|OBJECT_DETECTION_LAST_LAYER" \
        lib/thetygerpotatto-project-1_inferencing/src/model-parameters/model_metadata.h
   grep -A3 "categories" lib/thetygerpotatto-project-1_inferencing/src/model-parameters/model_variables.h
   ```
   - Resize mode changed → change `RESIZE_SQUASH` (the build stops with an `#error` if it doesn't match).
   - Labels renamed → change `BABY_LABELS` / `FACE_DOWN_LABEL`. The serial log lists the model's labels at boot and warns if none match.
   - Input size changed → nothing to do, the code reads it from the library. Larger inputs are slower.
4. Rebuild from scratch and flash:
   ```bash
   pio run -t clean && pio run -t upload -t monitor
   ```
   `clean` is needed so the old compiled model isn't reused.
5. Check `/debug.jpg` and the `nn_ms` value in `/status`.

The folder and header names come from the **Edge Impulse project name**, not the
version, so retraining the same project keeps `thetygerpotatto-project-1_inferencing`.
If you export from a **differently named project**, the folder gets a new name. Then update:
- `#include <...>` at the top of `src/main.cpp`
- the two esp-dsp `-I lib/<folder>/...` lines in `platformio.ini`

Your WiFi credentials are stored in flash (Preferences) and survive reflashing.

What the model was trained on must match what the firmware feeds it:
**grayscale, 96×96, Squash**. The `#error` check in `main.cpp` enforces the resize mode.

---

## 7. Python tools

Install the dependencies once: `pip install -r tools/requirements.txt` (Pillow, NumPy).

### `tools/collect.py` – build your own dataset
Repeatedly downloads `/capture.bmp` and saves it as PNG (lossless) under
`data/raw/<session>/`.
- **Duplicate filter:** shrinks each frame to 80×60 and compares it with the last
  saved one. If the average pixel change is below `--min-diff` (default 3 on a
  0–255 scale), the frame is skipped. You can leave it running all night without
  getting thousands of identical images.
- **Retry with back-off:** network errors wait 2, 4, 8 … up to 30 s.
- Options: `--interval` seconds between captures, `--count` stop after N images, `--session` scenario name used in file names.

```bash
python tools/collect.py --url http://192.168.0.1 --session night_ir_doll --interval 5
```

### `tools/prep_dataset.py` – convert public datasets
Converts Roboflow **COCO JSON** exports into Edge Impulse's format:
1. Finds the `train/`, `valid/`, `test/` folders (`train` → `training`, `valid`/`test` → `testing`). With no split, it picks a random 20 % for testing.
2. **Renames labels** with `--map` (e.g. `prone=baby`) and keeps only `--keep` labels (default `baby`).
3. Converts images to **grayscale** and shrinks them to at most 320 px, so they look like ESP32-CAM images. Box coordinates are scaled the same way.
4. Drops tiny boxes (`--min-box`) and **merges duplicates** (two same-label boxes overlapping by IoU ≥ 0.6, which happens when several posture labels map to `baby`).
5. Keeps images with no baby as **negative examples** (`--empty keep`).
6. Writes `bounding_boxes.labels` (Edge Impulse's label file) next to the images.

Then upload with `edge-impulse-uploader --category training data/edge_impulse/training/*`.

**IoU (intersection over union)** = overlapping area ÷ combined area of two boxes. 1 means identical, 0 means not touching.

### `tools/watch_status.py` – alerts
Polls `/status` every second and prints a line. It adds an alert marker when the
state changes to *no baby*, *outside crib* or *near edge*. The line marked
`# hook your notification here` is where you would add Telegram/MQTT messages.

---

## 8. End-to-end workflow

1. **Collect:** flash the firmware, run `collect.py` in different conditions (day,
   IR night, blankets, empty crib, an adult's hand in view).
2. **Prepare:** optionally add public datasets with `prep_dataset.py`.
3. **Label and train in Edge Impulse:** draw boxes labelled `baby`, use a grayscale
   96×96 image block with Squash, then train FOMO.
4. **Export:** Arduino library → replace the folder in `lib/`.
5. **Build and flash:** `pio run -t upload -t monitor`.
6. **Check:** open `http://<ip>/`, and look at `/debug.jpg` to see what fires.
7. **Tune:** set the crib rectangle, threshold and margins (section 9).
8. **Monitor:** `python tools/watch_status.py --url http://<ip>`.

---

## 9. Tuning cheat sheet

| Symptom | What to change |
|---|---|
| Face-down alarms while the baby is on its back | Raise `FACE_DOWN_ALERT_FRAMES`; add more face-up images in that situation and retrain |
| Face-down not recognised | Add more face-down images (night, blankets); check `posture_conf` on `/status` |
| False detections (blanket or toy seen as baby) | Raise `DETECT_THRESHOLD`; add images of those objects **without** boxes to the dataset |
| Baby missed, especially at night | Lower `DETECT_THRESHOLD`; collect more IR images and retrain |
| Status flickers present/absent | Raise `ABSENT_AFTER_FRAMES` |
| Position jumps around | Lower `SMOOTHING` (e.g. 0.3) |
| Position reacts too slowly | Raise `SMOOTHING` (towards 1.0) |
| Zones don't line up with the crib | Measure the crib on `/debug.jpg` and set `CRIB_LEFT/TOP/RIGHT/BOTTOM` (fractions of 320 and 240) |
| `near_edge` too sensitive or too lax | Change `EDGE_MARGIN` |
| Image upside down or mirrored | `CAM_VFLIP` / `CAM_HMIRROR` in `camera_setup.h` |
| Garbled image | XCLK 10 MHz in `cameraInit`; check the 5 V ≥ 1 A supply |
| Too slow | Compare `nn_ms` with Edge Impulse's estimate; consider an ESP32-S3 |

Example: if the crib occupies x = 40…290 px and y = 20…230 px in the 320×240
image, set `CRIB_LEFT = 40/320 = 0.125`, `CRIB_RIGHT = 290/320 ≈ 0.906`,
`CRIB_TOP = 20/240 ≈ 0.083`, `CRIB_BOTTOM = 230/240 ≈ 0.958`.

---

## 10. Glossary

| Term | Meaning |
|---|---|
| **FOMO** | "Faster Objects, More Objects", Edge Impulse's tiny detector. It predicts object **centres** on a grid, not full bounding boxes. |
| **Inference** | Running the trained model on one input. |
| **Quantized int8** | Weights stored as 8-bit integers instead of 32-bit floats. That makes the model 4× smaller and much faster on microcontrollers. |
| **PSRAM** | 4 MB of extra (slower) RAM on the ESP32-CAM, used for big buffers like frames. |
| **FreeRTOS task** | A thread. The ESP32 runs several at once across its 2 cores. |
| **Mutex** | A lock that lets only one task touch shared data at a time. |
| **EMA** | Exponential moving average, the smoothing formula used for the position. |
| **QVGA** | 320 × 240 resolution. |
| **STA / AP** | WiFi station (joins a router) / access point (creates its own network). |
| **Preferences** | ESP32 library that stores key/value pairs in flash, so they survive reboots. |
| **IoU** | Intersection over union, a measure of how much two boxes overlap. |

> This is a hobby project, not a medical or SIDS-prevention device. Keep all
> cables at least 1 m from the crib, and never use the white flash LED (GPIO 4) near the baby.
