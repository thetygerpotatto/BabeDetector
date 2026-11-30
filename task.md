# Task: connect the Babenitor Android app to the two ESP32 boards

Handoff for a new session. Read this first. Nothing here is built yet; step 1 is
to confirm the open questions with the user, then build in the order of the phases.

## The system

```
              home WiFi (LAN, no internet needed)
   ┌──────────────────────┬────────────────────────┐
   │                      │                        │
 ESP32-CAM "camera"     ESP32 "audio + temp"     Android phone
 (this repo)            (other firmware,          (Babenitor app,
 baby position,          not written by us yet)    ../Babenitor)
 posture, face-down     sound level, crying,
 alert, snapshots       temperature
```

The phone talks to each ESP directly over HTTP on the LAN. There is no server
and no cloud.

## Repositories

| Repo | Path | State |
|---|---|---|
| Camera firmware | `BabeDetector/` (this repo), branch `detector-firmware` | Working. PlatformIO, ESP32-CAM + OV5640, Edge Impulse FOMO model `lib/Babe-detectorV2_inferencing` (labels `face_down`, `face_up`, 96×96 Squash grayscale) |
| Android app | `../Babenitor`, GitHub `JuanJoseR18/Babenitor` | `main` has only a README. The code is on **`origin/prototype`** (one commit, `969a57d`). The local checkout is on `main`, so check out `prototype` (or branch from it) before working |
| Audio/temp firmware | doesn't exist yet | Its API must be agreed. Ask the user who writes it |

Docs in this repo: `docs/HOW_IT_WORKS.md` (whole camera firmware explained),
`docs/RETRAINING.md`.

## Camera ESP today (what the app can use)

All routes are served by `esp_http_server` (`src/main.cpp`). Inference runs
about every 2.5 s.

| Route | Returns |
|---|---|
| `GET /status` | JSON, see below |
| `GET /debug.jpg` | last analysed frame with detections drawn (JPEG) |
| `GET /capture` | last frame, JPEG, 320×240 grayscale |
| `GET /capture.bmp` | same as BMP (used by `tools/collect.py`) |
| `GET /do-inference?inf=0\|1` | pause or resume inference |
| `POST /update-creds` | `ssid=...&password=...`, connects and stores WiFi |
| `GET /` | debug web page |

`/status` example:
```json
{"present":true,"x":0.512,"y":0.430,"zone":"middle-center","confidence":0.91,
 "posture":"face_down","posture_conf":0.83,"face_down":true,"face_down_frames":3,
 "near_edge":false,"outside_crib":false,"cells":4,"frames_without_baby":0,
 "dsp_ms":3,"nn_ms":2400,"total_ms":2510,"frames":1234,"age_ms":800}
```
- `x`, `y`: baby centre, 0..1 of the **whole frame** (same coordinates the app's
  `ZoneRect` uses).
- `face_down`: the debounced alert (2 frames to raise, 3 to clear). This is the
  most important signal.
- `posture`: `face_up` / `face_down` / `none`.
- `age_ms`: how old the data is.

WiFi provisioning: if no stored network connects, the board opens the AP
`connect-to-config` at `192.168.0.1`, and credentials go in through `POST /update-creds`.
The board has **no mDNS name** yet, so the app would have to know its IP.

## The app today (`origin/prototype`)

Kotlin + Jetpack Compose, Material 3, single activity, minSdk 24, targetSdk 36.
UI text is in Spanish. There is no ViewModel; all state lives in `BabenitorApp.kt`
(`remember` variables). The data is demo data (`defaultZones()`, `defaultAlerts()`).

The integration seam is already there: **`Esp32Integration.kt`**
- `interface Esp32Bridge { isReady; telemetry: StateFlow<Esp32TelemetrySnapshot>; publishZones(); setLiveAudio(); setAlertsPaused() }`
- `Esp32BridgeFactory.create()` returns `PendingEsp32Bridge` (does nothing, `isReady=false`)
- `BabenitorApp.kt` already collects `telemetry` when `isReady` is true. It maps
  it to `ConnectionState`, `babyDetected` and `soundState`, and marks data as
  stale after 30 s.

Screens: `HomeScreen` (status, camera card with a **placeholder drawing**, not a
real image, plus zone overlays), `ZonesScreen` (draw safe/risk rectangles on the
image), `AlertsScreen`, `SettingsScreen` (only dark theme).

### Mismatches between the app and the real hardware (to fix)

1. **Sound is put on the camera device.** `Esp32DeviceTelemetry.soundState`
   is read from `snapshot.camera`, and `liveAudioAvailable` depends on
   `cameraAvailable`. In reality sound and temperature are on the **second**
   ESP. Rename `Esp32Device.Temperatura` to something like `AudioTemp`, and move
   sound and live audio there.
2. **No face-down or posture anywhere.** `Esp32DeviceTelemetry` has only
   `babyDetected`. Add `posture`, `faceDown`, the position (`x`,`y`), `nearEdge`,
   and an `AlertCategory` for face down (e.g. `BocaAbajo`) with the highest priority.
3. **Zones.** The app has user-drawn zones (safe = alert if the baby leaves,
   risk = alert if the baby enters). The firmware only has a fixed crib
   rectangle (`CRIB_*` constants) and a 3×3 grid. **Recommendation:** evaluate
   the zones **in the app**, using `x`,`y` from `/status`. That needs no
   firmware change, and `publishZones()` can stay a no-op for now. The
   alternative, sending zones to the ESP, only matters if the ESP must alert on
   its own.
4. **No real camera image.** `CameraPreviewCard` and the Zones screen draw a fake room.
   Use `/debug.jpg` or `/capture` (refresh every 2–3 s; no extra library is needed
   beyond decoding a JPEG to `ImageBitmap`).
5. **Alerts are in-app only** (a list plus snackbars). There are no Android
   notifications and nothing runs in the background. A face-down alert must
   reach the parent with the app closed or the screen off.
6. **Live audio** (`setLiveAudio`) has no device behind it yet. It depends on
   the audio ESP.

## Recommended design

- **Discovery:** add mDNS to both ESPs (`ESPmDNS`, hostnames `babe-cam` and
  `babe-audio`, service `_babenitor._tcp` with a TXT record `type=camera|audio`).
  The app finds them with Android `NsdManager`. As a fallback, a manual IP
  field in Settings, saved in DataStore. Also add `GET /info` on both boards:
  `{"type":"camera","name":"...","fw":"..."}`.
- **Transport:** plain HTTP polling of `/status` (camera ~1–2 s, audio/temp
  ~1–2 s) with OkHttp or `HttpURLConnection` + kotlinx.serialization. No MQTT
  (it would need a broker on the LAN). If polling latency is too high, the next
  step is WebSocket or Server-Sent Events on the ESP.
- **Background:** a **foreground service** (type `dataSync` or `connectedDevice`,
  with a persistent notification "Babenitor vigilando") does the polling and
  posts high-priority notifications (a separate channel for face down, with
  sound and vibration). Needs `INTERNET`, `ACCESS_NETWORK_STATE`,
  `POST_NOTIFICATIONS` (Android 13+), `FOREGROUND_SERVICE` + the matching type,
  and `CHANGE_WIFI_MULTICAST_STATE` for mDNS. Release builds also need cleartext
  HTTP to local IPs allowed (`network_security_config`), because the ESPs use plain `http://`.
- **State:** move the state out of `BabenitorApp.kt` into a repository and
  `ViewModel` that both the UI and the service share, so the service and the
  screens see the same telemetry and alerts.
- **Device-offline:** keep the existing 30 s stale logic. Treat the camera as
  offline after ~3 failed polls.

## Proposed API for the audio/temp ESP (to agree with whoever writes it)

```
GET /info    {"type":"audio","name":"babe-audio","fw":"0.1"}
GET /status  {"temperature_c":24.6,"humidity":51.0,"sound_db":42.0,
              "sound_state":"quiet|crying|loud","crying":false,"age_ms":300}
GET /audio   (later) live audio stream, e.g. 16 kHz 16-bit PCM or WAV over HTTP
```
`sound_state` maps to the app's `SoundState` (`Tranquilo`, `Llanto`, `SonidoFuerte`).

## Work plan

**Phase 0. Decide (ask the user)**
- Who writes the audio/temp firmware, and is the API above OK?
- Zones evaluated in the app (recommended) or on the ESP?
- Is a foreground service with persistent notification acceptable? It's needed
  for face-down alerts while the screen is off.
- Live image: is `/debug.jpg` every 2–3 s enough, or is a real stream (MJPEG) needed?
  A stream costs CPU on the same chip that runs the model.

**Phase 1. Camera firmware (this repo)**
- Add mDNS (`babe-cam`, service `_babenitor._tcp`, TXT `type=camera`).
- Add `GET /info`.
- Optional: add `Access-Control-Allow-Origin: *` (not needed for the native app).
- Keep `/status` backwards compatible (`tools/watch_status.py` reads it).

**Phase 2. App data layer (`../Babenitor`, branch from `prototype`)**
- Extend the models: camera telemetry gets posture / faceDown / x / y / nearEdge;
  audio-temp telemetry gets sound + temperature. Rename the `Temperatura` device.
- `HttpEsp32Bridge`: NSD discovery + manual IP fallback, polling, and JSON parsing
  into `Esp32TelemetrySnapshot`, with `isReady = true`.
- Repository + ViewModel; move the state out of `BabenitorApp.kt`.
- Fix the sound wiring so it comes from the audio device.

**Phase 3. Alerts**
- Face-down alert (highest priority) + zone alerts computed from `x`,`y`
  against `Zone.area`, using the existing `raiseAlertOnce` / `clearEvent` logic.
- Foreground service + notification channels + runtime permission for notifications.
- Respect "pause alerts" (`alertsPausedUntilMillis`), but never pause face down
  silently. Confirm this with the user.

**Phase 4. UI**
- Real image in `CameraPreviewCard` and `ZonesScreen` (`/debug.jpg`).
- Posture and face-down banner on Home.
- Settings: device list (found / manual IP), connection test, WiFi provisioning
  of a new board via `connect-to-config` + `POST /update-creds` (optional).

**Phase 5. Test on the real LAN**
- Both boards and the phone on home WiFi; app in background with the screen off;
  doll face down → notification within ~5 s.
- Unplug each board → "Desconexión" alert.

## Constraints

- **No Claude attribution in commits or PRs** (no `Co-Authored-By`, no
  "Generated with" line). The user asked for this explicitly.
- Commit only when the user asks. Work on a branch, not `main`.
- `test/curlscript` in this repo holds a real WiFi password. Never commit or
  print it (it's in `.gitignore`).
- The app's UI text is Spanish; keep new strings in Spanish.
- The face-down alert is an aid, not a certified safety device. Don't present it
  as one in the UI.
- In this repo, the latest model swap (`lib/Babe-detectorV2_inferencing`,
  `platformio.ini`, `src/main.cpp`) and the `tools/ei_push_labels.py` change are
  **not committed yet**. Ask the user before committing.
