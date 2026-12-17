# VoiceCompanion — ESP32-C3 Standalone Voice-Note Companion

A complete, self-contained firmware for the **ESP32-C3 Super Mini** that turns a
handful of parts into a pocket voice-note companion:

- 🐶 Cute, **programmatically animated** OLED character (no bitmap assets, tiny RAM)
- 🎙️ **Touch-toggle recording** → 16 kHz / 16-bit mono **WAV** via an INMP441 I2S mic
- 📡 Own **Wi-Fi hotspot** (`VoiceCompanion` / `voice1234`, `192.168.4.1`)
- 🌐 Embedded **web server + mobile-friendly dashboard** (no CDN, no external assets)
- 💾 **LittleFS** storage that survives power loss, restarts, and power-bank disconnects
- 🚫 No laptop, no router, no internet, no Python/Node/Flask — the device does everything

Main file: **`VoiceCompanion.ino`**

---

## 1. Required Arduino libraries

Install via *Tools → Manage Libraries…* (all are pulled in automatically if you use the
board core's bundled versions):

| Library | Version | Notes |
|---|---|---|
| **Adafruit SSD1306** | 2.5.x+ | OLED driver (128×64, I2C, 0x3C) |
| **Adafruit GFX Library** | 1.11.x+ | Graphics primitives (installed as a dependency) |
| **WiFi / WebServer / LittleFS** | bundled | Ship inside the ESP32 Arduino core — do **not** install separately |

No other libraries are used. The I2S microphone uses the core's bundled ESP-IDF
driver headers directly (`driver/i2s_std.h`).

---

## 2. Recommended Arduino Core version

**Arduino-ESP32 Core 3.x** (ESP-IDF 5.x based), e.g. **3.0.7 / 3.1.x / 3.2.x**.

> ⚠️ This sketch uses the **new I2S driver API** (`i2s_std.h`, `i2s_new_channel`,
> `i2s_channel_init_std_mode`, `i2s_channel_read`). The legacy `driver/i2s.h` API
> was **removed** in ESP-IDF 5, so the code deliberately targets Core 3.x and will
> **not** compile on Core 2.x. Do not mix the two APIs.

### Install / switch the core
1. *File → Preferences → Additional Boards Manager URLs*:
   `https://espressif.github.io/arduino-esp32/package_esp32_index.json`
2. *Tools → Board → Boards Manager…* → install **esp32 by Espressif Systems** (3.x).
3. Make sure no older 2.x copy is selected in *Tools → Board*.

---

## 3. Board selection & upload settings

| Setting | Value |
|---|---|
| Board | **ESP32C3 Dev Module** (or *ESP32C3 SuperMini* if your core lists it) |
| Upload Speed | 921600 |
| Flash Size | **4 MB** (or 2 MB if that's what your module has) |
| Flash Mode | QIO |
| Flash App Size | Default |
| Partition Scheme | **`No OTA (2MB APP/2MB SPIFFS)`** — see next section |
| PSRAM | Disabled |
| USB CDC On Boot | *Disabled* (use the hardware UART0 TX/RX pins to upload) |
| Port | your ESP32-C3's COM port |

> Most ESP32-C3 Super Mini boards flash over the native USB port. If upload fails,
> hold **BOOT**, tap **RESET**, release **BOOT**, then upload at 115200.

### Verified build (measured with arduino-cli 1.5.2 + esp32 core 3.3.11)

```
Sketch uses 1151065 bytes (87%) of program storage space. Maximum is 1310720 bytes.
Global variables use 40024 bytes (12%) of dynamic memory, leaving 287656 bytes for local variables.
```

So: ~1.15 MB flash, ~40 KB static RAM (≈280 KB heap left for Wi-Fi, I2S DMA and buffers).

---

## 4. Flash partition configuration (important)

The firmware needs **≥ 1.3 MB for the application** (measured binary: 1.15 MB) plus a
data partition for LittleFS. Arduino's LittleFS mounts the partition labelled `spiffs`
by default, so choose one of these SPIFFS-type schemes (exact names from the ESP32-C3
board menu):

| Flash | Recommended scheme (Tools → Partition Scheme) | App | Note storage |
|---|---|---|---|
| **4 MB** (most Super Minis) | **`No OTA (2MB APP/2MB SPIFFS)`** ✅ best balance | 2 MB | ~2 MB ≈ 60 s audio |
| 4 MB | `Default 4MB with spiffs (1.2MB APP/1.5MB SPIFFS)` | 1.2 MB | fits with ~13% app margin, 1.5 MB |
| 2 MB | `Minimal (1.3MB APP/700KB SPIFFS)` | 1.3 MB | ~20 s of audio |
| 4 MB | `Huge APP (3MB No OTA/1MB SPIFFS)` | 3 MB | only 1 MB storage |

⚠️ Do **not** pick a `FATFS`/`ffat` variant — this firmware mounts LittleFS on the
`spiffs` partition label.

Notes:
- The sketch never formats silently on boot; if the filesystem can't mount it attempts
  one recovery format and reports the failure on the OLED and `/api/status`.
- Free space is checked **before** recording (a safety reserve of 256 KB is always kept)
  and monitored every 2 s during recording; recording stops gracefully when space runs low.
- Old recordings are **never** deleted automatically — you delete them from the dashboard.

Rough capacity at 16 kHz / 16-bit mono (32 000 bytes ≈ 32 KB per audio second):

| Data partition | Approx. audio |
|---|---|
| 700 KB | ~15–20 s per note, several short notes |
| 1.5 MB | ~45 s per note |
| 2 MB | ~60 s per note |
| 3 MB (`No OTA (1MB APP/3MB SPIFFS)`) | up to the 5-minute cap — needs a smaller app than this firmware |

---

## 5. Wiring (do not change — matches the firmware pin map)

### OLED (SSD1306, I2C, 128×64, address 0x3C)
| OLED | ESP32-C3 |
|---|---|
| GND | GND |
| VCC | 3V3 |
| SDA | **GPIO 8** |
| SCL/SCK | **GPIO 9** |

### INMP441 microphone (I2S)
| INMP441 | ESP32-C3 |
|---|---|
| VDD | 3V3 |
| GND | GND |
| SCK | **GPIO 4** |
| WS | **GPIO 5** |
| SD | **GPIO 6** |
| L/R | GND |

### Touch sensor module (digital output, e.g. TTP223)
| Module | ESP32-C3 |
|---|---|
| VCC | 3V3 |
| GND | GND |
| OUT / I/O | **GPIO 1** |

Power the whole board from a USB power bank — it runs fully standalone.

---

## 6. Using the device

1. Power on (power bank or USB supply).
2. The OLED shows the boot splash → storage → mic → Wi-Fi status, then the idle pet.
3. On your phone: Wi-Fi → join **VoiceCompanion** (password **voice1234**).
4. Open **http://192.168.4.1**
5. **Tap the touch sensor once** → recording starts (focused face + timer + level meter).
6. **Tap again** → recording stops, the WAV is saved, the "SAVED" face appears.
7. The new note appears on the dashboard within a few seconds (no restart needed).

### Dashboard
- Stats: recording count, uptime, used/free storage with a usage bar
- Per note: filename, timestamp, size, inline **audio player**, **Download**, **Delete**
- Refresh button, empty-state message, storage-full warning, device-offline banner
- Auto-polls `/api/status` every 4 s and refreshes the list every 20 s / when a
  recording finishes

### Configuration (top of the `.ino`)
```cpp
AP_SSID / AP_PASSWORD / AP_CHANNEL / AP_MAX_CONN   // hotspot credentials
ENABLE_CAPTIVE_DNS                                 // 1 = wildcard DNS so phones auto-open the dashboard
MAX_RECORD_SECONDS                                 // default 300 (5 min)
STORAGE_RESERVE_BYTES                              // default 256 KB
MIC_GAIN_SHIFT                                     // 16 = unity, 14 = louder (+6 dB)
COMPILE_EPOCH_UNIX                                 // offline clock base for timestamps
```

Filenames follow `VN_YYYYMMDD_HHMMSS.wav`. Because the device is offline (no NTP),
timestamps are generated from `COMPILE_EPOCH_UNIX + uptime`, and collisions are
resolved with a `_2`, `_3` suffix — existing files are never overwritten.

---

## 7. HTTP API

| Method & path | Purpose |
|---|---|
| `GET /` | Dashboard (embedded HTML/CSS/JS, PROGMEM) |
| `GET /api/recordings` | JSON list: `{name, size, time, live}` (chunked, streamed) |
| `GET /api/recordings/play?file=NAME` | Stream WAV for browser playback (HTTP **Range**/206 supported for iOS & Android seeking) |
| `GET /api/recordings/download?file=NAME` | Download WAV as attachment |
| `DELETE /api/recordings?file=NAME` | Delete a recording |
| `GET /api/storage` | `total / used / free / reserve / count / max_seconds` |
| `GET /api/status` | Recording state, uptime, clients, free heap, FS/mic/OLED/AP health |

All filenames are strictly validated (`VN_…` + `[A-Za-z0-9_.]` only, no `/`, `\`, `..`)
to block path traversal, and files are always **streamed in 512-byte chunks** — a WAV
is never loaded into RAM.

---

## 8. Memory & performance notes

- Audio path buffers: 1 KB (I2S raw) + 512 B (PCM) static — recordings stream straight
  from the microphone to LittleFS in 8 ms slices, never through a full-file buffer.
- The main loop stays responsive: `server.handleClient()`, touch debounce, one small
  I2S read, and a rate-limited display refresh every iteration; **no long `delay()` calls**.
- OLED redraws are event-driven (~2/s idle, ~8 fps while recording).
- Dashboard HTML/CSS/JS lives in **PROGMEM** and is served with `send_P`.
- JSON listing is streamed in chunks so hundreds of files can't exhaust the heap.
- Wi-Fi runs in AP-only mode with sleep disabled; the AP self-heals (retry every 10 s)
  if initialization ever fails. No deep sleep, so the hotspot is always reachable.

---

## 9. Troubleshooting

### ⚠️ "It records but http://192.168.4.1 won't open" — work through this list

This is a **phone/PC connectivity issue**, not a firmware fault (the device only
serves pages to clients that are actually connected to *its* hotspot).

1. **Join the right network.** Your phone must be connected to **`VoiceCompanion`**
   (password `voice1234`). If you are on home Wi-Fi or mobile data, `192.168.4.1`
   will never resolve. `localhost` also will not work — use `http://192.168.4.1`.
2. **Kill the "no internet" auto-switch.** Phones drop Wi-Fi that has no internet:
   - **Android:** Settings → Network → VoiceCompanion → turn **off** *Auto-switch to
     mobile data* / *Wi-Fi assistant*, or enable Airplane mode then re-enable Wi-Fi.
   - **iPhone:** Settings → Wi-Fi → VoiceCompanion → ensure it stays connected
     (you can toggle *Low Data Mode* off). If iOS shows a "Safari can't open the page"
     sheet, tap *Cancel* — the page usually loads on retry, or the captive-portal
     popup (added in v2 of this firmware) opens the dashboard for you.
   - **Windows:** after joining, choose **"Continue"** on the "No internet" notice —
     the connection is kept. Then open `http://192.168.4.1`.
3. **Check the device actually has clients.** The OLED status glyph fills in and the
   footer shows `ready*` when at least one client is connected; the dashboard pill
   shows “1 online”. If it stays `ready`, the phone never really joined.
4. **Open the Serial Monitor (115200 baud)** — firmware v2 logs every event:
   ```
   [wifi] AP started: SSID=VoiceCompanion pw=voice1234 ip=192.168.4.1 channel=6
   [wifi] client joined AP (total 1)
   [http] GET / -> dashboard
   ```
   - Seeing `client joined` but no `[http]` lines → the phone's browser never sent
     the request (go back to step 2).
   - Seeing no `client joined` at all → the phone isn't really connecting (step 1/2).
   - Seeing `[http] ... -> captive redirect` then the dashboard → the portal worked.
5. **Captive-portal popup.** v2 firmware runs a wildcard DNS server, so most phones
   auto-open a "Sign in to network" page that *is* the dashboard. If you dislike the
   popup, set `#define ENABLE_CAPTIVE_DNS 0` at the top of the sketch.
6. **PC instead of phone:** connect the PC to the `VoiceCompanion` hotspot via its
   Wi-Fi adapter (Ethernet-only PCs cannot reach the device), accept the
   "no internet" warning, then browse to `http://192.168.4.1`.

### Other issues

| Symptom | Fix |
|---|---|
| Compile error: `driver/i2s.h` / `i2s_channel_*` not found | You're on Core **2.x** — install/select Arduino-ESP32 **3.x**. |
| Compile error: `SSD1306` not found | Install *Adafruit SSD1306* + *Adafruit GFX Library* in Library Manager. |
| Upload fails | Hold BOOT → tap RESET → release BOOT, upload at 115200; try the other COM port / USB cable (data cable, not charge-only). |
| OLED blank | Check 0x3C address, SDA=GPIO8, SCL=GPIO9. Many C3 Super Mini boards have an RGB LED on GPIO8 — a slight flicker is normal; if the display garbles, set `OLED_I2C_HZ` to `100000UL`. |
| OLED shows "FS ERROR" / storage 0 | Partition scheme has no LittleFS data partition — reflash with a LittleFS scheme (this erases stored notes). |
| Recordings sound like chipmunks or half speed | Wrong `MIC_GAIN_SHIFT`/format is not the cause of speed issues — speed is fixed by the 16 kHz header. If audio is *silent*, check **L/R → GND** and SD → GPIO6. |
| Recording silent | INMP441 wiring: SCK=GPIO4, WS=GPIO5, SD=GPIO6, VDD=3V3. Try lowering `MIC_GAIN_SHIFT` (e.g. 12) for louder input. |
| Touch always triggers / never triggers | Module output must idle LOW and pulse HIGH (`TOUCH_ACTIVE_HIGH 1`). For active-low modules set it to `0`. |
| Phone can't join the hotspot | Password is exactly `voice1234` (8 chars). Forget the network and rejoin; the AP allows 4 clients. |
| Dashboard shows "Device offline" | Phone left the AP (some phones auto-switch to mobile data). See the dedicated checklist in step 9 above. |
| Page loads but no recordings listed | Recording may still be in progress (it appears as `LIVE` when finished it becomes playable); tap Refresh. If files exist but list is empty, check the Serial Monitor for `[http] GET /api/recordings` and LittleFS mount messages at boot. |
| Recordings listed but audio silent on playback | Playback needs the AP bandwidth: stay near the device, disconnect other clients. Also check the mic recorded real signal (record while talking loudly; the OLED level meter should move). |
| A note plays with glitches | A download/stream was running *while* recording; the loop was briefly busy. Recording always completes and stays valid. |
| Very short notes rejected | Notes shorter than ~1 s are discarded automatically ("TOO SHORT"). |
| Heap drops over days | It doesn't — all buffers are static; `/api/status` reports `heap` if you want to watch it. |

---

## 10. Limitations (honest notes)

- The ESP32-C3 has **one** I2S peripheral; it is dedicated to the microphone while
  recording. The OLED uses I2C and touch uses a plain GPIO, so everything coexists.
- `WebServer` serves **one HTTP client at a time** (sequentially). Up to 4 phones can
  be connected to the hotspot; heavy simultaneous downloads may briefly delay each other.
- Starting a note requires free space for at least ~10 s + the 256 KB reserve; the
  5-minute cap is also limited by whatever free space exists (checked live).
- Time-of-day in filenames is uptime-derived (no RTC/NTP offline) — unique and sortable,
  but not calendar-accurate unless you change `COMPILE_EPOCH_UNIX` each flash.

Enjoy your pocket companion! 🐶🎙️
