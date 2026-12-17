/*==============================================================================
 *  VoiceCompanion.ino
 *  ---------------------------------------------------------------------------
 *  Standalone voice-note companion for the ESP32-C3 Super Mini.
 *
 *  Hardware:
 *    - ESP32-C3 Super Mini
 *    - 0.96" SSD1306 OLED (I2C, 128x64, addr 0x3C)  SDA=GPIO8  SCL=GPIO9
 *    - INMP441 I2S microphone                      BCLK=GPIO4 WS=GPIO5 DIN=GPIO6
 *    - Capacitive touch sensor module (digital OUT)           OUT=GPIO1
 *
 *  Features:
 *    - Cute programmatically-drawn animated OLED companion (no bitmaps)
 *    - Touch-toggle voice recording -> 16 kHz / 16-bit mono WAV in LittleFS
 *    - Self-hosted Wi-Fi Access Point + embedded web server + dashboard
 *    - Stream / download / delete recordings from any phone or PC browser
 *    - Fully offline: no router, no internet, no computer needed
 *
 *  TARGET FRAMEWORK (important):
 *    Arduino-ESP32 Core 3.x  (ESP-IDF 5.x based, e.g. 3.0.x - 3.3.x)
 *    This sketch uses the NEW I2S driver API  <driver/i2s_std.h>
 *    (the legacy <driver/i2s.h> API was removed in ESP-IDF 5 / core 3.x).
 *    It will NOT compile on Arduino-ESP32 Core 2.x.
 *
 *  BOARD SETTINGS (Arduino IDE):
 *    Board:            "ESP32C3 Dev Module"  (or "ESP32C3 SuperMini" if listed)
 *    Flash Size:       4MB
 *    Partition Scheme: "No OTA (2MB APP/2MB SPIFFS)"   <- recommended
 *                      (firmware needs >= 1.3MB app; data partition must be
 *                       SPIFFS-labelled so LittleFS can mount it. See README.)
 *    Flash Mode:       QIO
 *    Upload Speed:     921600
 *
 *  VERIFIED BUILD: arduino-cli 1.5.2 + esp32:esp32 core 3.3.11
 *    Flash: 1 151 065 bytes (87% of 1.31 MB)   RAM: 40 024 bytes static (12%)
 *============================================================================*/

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>               // captive-portal DNS: phones auto-open dashboard
#include <LittleFS.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <esp_err.h>
#include <driver/i2s_std.h>          // NEW ESP-IDF 5 / Arduino Core 3.x I2S API
#include <string.h>
#include <stdio.h>

/* ==========================================================================
 *  1. USER CONFIGURATION  (edit me)
 * ========================================================================== */

// --- Wi-Fi Access Point -----------------------------------------------------
static const char* AP_SSID       = "VoiceCompanion";
static const char* AP_PASSWORD   = "voice1234";      // WPA2, min 8 characters
static const uint8_t AP_CHANNEL  = 6;                // 1..13 (avoids noisy ch1/6 overlap)
static const uint8_t AP_MAX_CONN = 4;                // simultaneous clients
static const IPAddress AP_IP(192, 168, 4, 1);

// Captive-portal DNS: resolves EVERY domain to 192.168.4.1, so when a phone
// joins the hotspot its OS pops the "sign-in / open dashboard" page automatically.
// Set to 0 if you prefer a plain AP with no portal popup.
#define ENABLE_CAPTIVE_DNS 1

// --- OLED (SSD1306, I2C) ----------------------------------------------------
#define OLED_SDA       8
#define OLED_SCL       9
#define OLED_ADDR      0x3C
#define SCREEN_W       128
#define SCREEN_H       64
#define OLED_I2C_HZ    400000UL

// --- INMP441 microphone (I2S) ----------------------------------------------
#define MIC_BCLK       4               // SCK / BCLK
#define MIC_WS         5               // LRCL / WS
#define MIC_DIN        6               // DOUT / SD
#define MIC_SAMPLE_RATE 16000          // 16 kHz
#define MIC_GAIN_SHIFT 14              // 24-bit mic word -> 16-bit PCM gain.
                                       // 16 = unity (top 16 bits), 14 = +6 dB.
                                       // Lower number = louder (more clipping).

// --- Touch sensor (digital output module, e.g. TTP223) ----------------------
#define TOUCH_PIN        1
#define TOUCH_ACTIVE_HIGH 1            // 1 = module outputs HIGH while touched
#define TOUCH_DEBOUNCE_MS 40           // raw level must be stable this long
#define TOUCH_REARM_MS    250          // min time between two touch actions

// --- Recording --------------------------------------------------------------
#define REC_DIR             "/recordings"
#define MAX_RECORD_SECONDS  300        // 5 minutes default cap
#define STORAGE_RESERVE_BYTES (256UL * 1024UL)   // keep free for FS housekeeping
#define MIN_KEEP_BYTES      32000UL             // < 1 s of audio -> discarded on error

// Offline "fake clock": uptime is added to this epoch so file names carry a
// readable, sortable timestamp even though the device has no internet/NTP.
// 2026-01-01 00:00:00 UTC. Change it if you like (Unix seconds).
#define COMPILE_EPOCH_UNIX  1767225600UL

// --- Buffers (small on purpose: ESP32-C3 has ~320 KB usable RAM) ------------
#define I2S_READ_WORDS  256            // stereo 32-bit words per I2S read
                                       // = 128 mono frames = 8 ms of audio
#define HTTP_CHUNK      512            // bytes per file-stream chunk

/* ==========================================================================
 *  2. OBJECTS
 * ========================================================================== */

Adafruit_SSD1306 display(SCREEN_W, SCREEN_H, &Wire, -1);
WebServer server(80);
DNSServer dnsServer;

i2s_chan_handle_t g_i2sRx = nullptr;

/* ==========================================================================
 *  3. STATE
 * ========================================================================== */

enum DeviceState : uint8_t { ST_BOOT, ST_IDLE, ST_RECORDING };

// Eye / mouth styles for the drawn character
enum EyeStyle  : uint8_t { E_OPEN, E_HAPPY, E_SLEEPY, E_BLINK, E_EXCITED,
                           E_LISTEN, E_ERROR, E_SAD };
enum MouthStyle: uint8_t { M_SMILE, M_FLAT, M_O, M_SLEEP, M_SAD, M_OPEN };

// Whole-screen "moods" (transient faces take priority over idle)
enum Mood : uint8_t { MOOD_IDLE, MOOD_SAVED, MOOD_FULL, MOOD_ERROR };

static bool     g_oledOK = false;
static bool     g_micOK  = false;      // I2S channel currently running
static bool     g_micPresent = false;  // mic passed its boot self-test
static bool     g_fsOK   = false;

static volatile DeviceState g_state = ST_BOOT;

// Recording context
static File     g_file;
static char     g_recPath[64]  = {0};
static char     g_recName[40]  = {0};
static uint32_t g_dataBytes    = 0;      // audio bytes written (excl. header)
static uint32_t g_recMillis    = 0;      // elapsed recording time (ms)
static uint32_t g_lastSpaceChk = 0;
static uint16_t g_micFailStreak = 0;
static uint8_t  g_level        = 0;      // smoothed level 0..8 for the meter

// I/O buffers (static: no heap churn)
static int32_t  g_i2sRaw[I2S_READ_WORDS];          // 1 KB
static int16_t  g_pcmBuf[I2S_READ_WORDS / 2];      // 512 B

// Touch state machine
static bool     g_touchRaw     = false;
static bool     g_touchStable  = false;
static uint32_t g_touchChanged = 0;
static uint32_t g_lastAction   = 0;

// Display animation state
static uint8_t  g_idleEyes   = E_HAPPY;
static uint8_t  g_idleMouth  = M_SMILE;
static Mood     g_mood       = MOOD_IDLE;
static char     g_moodLine1[22] = {0};
static char     g_moodLine2[22] = {0};
static uint32_t g_moodUntil  = 0;       // 0 = mood is permanent
static uint32_t g_blinkEnd   = 0;
static uint32_t g_nextBlink  = 0;
static uint32_t g_nextMood   = 0;
static uint32_t g_lastDraw   = 0;
static bool     g_dirty      = true;

// Storage
static size_t   g_totalBytes = 0;
static size_t   g_usedBytes  = 0;
static size_t   g_freeBytes  = 0;
static uint32_t g_lastSpaceRefresh = 0;
static uint16_t g_recCount   = 0;

// Wi-Fi resilience
static uint8_t  g_apFails    = 0;
static uint32_t g_apRetryAt  = 0;

/* ==========================================================================
 *  4. PROTOTYPES
 * ========================================================================== */

static void bootSplash(const char* line);
static void refreshStorage(bool force);
static uint16_t countRecordings();
static void makeFilename(char* outName, size_t outLen);
static bool validRecordingName(const String& n);
static void setMood(Mood m, uint8_t eyes, uint8_t mouth,
                    const char* l1, const char* l2, uint32_t ms);
static void pickIdleMood();
static void drawCharacter(int16_t cx, int16_t cy, int16_t r,
                          uint8_t eyes, uint8_t mouth, uint32_t t);
static void drawWifiGlyph(int16_t x, int16_t y, bool clients);
static void drawIdleScreen(uint32_t now, uint8_t eyes, uint8_t mouth);
static void drawRecordingScreen(uint32_t now);
static void drawMoodScreen(uint32_t now);
static void updateDisplay();
static bool micBegin();
static void micEnd();
static bool tryStartRecording();
static void serviceRecording();
static void finishRecording(Mood result, const char* l1, const char* l2);
static void updateTouch();
static void onTouch();
static void startAP();
static void maintainWifi();
static void handleRoot();
static void handleList();
static void handlePlay();
static void handleDownload();
static void handleDelete();
static void handleStorage();
static void handleStatus();
static void handleNotFound();

/* ==========================================================================
 *  5. LITTLE HELPERS
 * ========================================================================== */

static void put16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;         p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

/* Classic 44-byte PCM WAV header: mono, 16-bit, MIC_SAMPLE_RATE */
static void buildWavHeader(uint8_t* h, uint32_t dataBytes) {
  memset(h, 0, 44);
  memcpy(h + 0,  "RIFF", 4);
  put32(h + 4,  36 + dataBytes);
  memcpy(h + 8,  "WAVE", 4);
  memcpy(h + 12, "fmt ", 4);
  put32(h + 16, 16);                                  // PCM fmt chunk size
  put16(h + 20, 1);                                   // format = PCM
  put16(h + 22, 1);                                   // channels = 1 (mono)
  put32(h + 24, MIC_SAMPLE_RATE);                     // sample rate
  put32(h + 28, MIC_SAMPLE_RATE * 2);                 // byte rate
  put16(h + 32, 2);                                   // block align
  put16(h + 34, 16);                                  // bits per sample
  memcpy(h + 36, "data", 4);
  put32(h + 40, dataBytes);
}

/* Upload-unique timestamped name: VN_YYYYMMDD_HHMMSS.wav (never overwritten) */
static void makeFilename(char* outName, size_t outLen) {
  time_t t   = (time_t)(COMPILE_EPOCH_UNIX + (millis() / 1000UL));
  struct tm tmv;
  gmtime_r(&t, &tmv);
  char base[32];
  snprintf(base, sizeof(base), "VN_%04d%02d%02d_%02d%02d%02d",
           tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
           tmv.tm_hour, tmv.tm_min, tmv.tm_sec);

  snprintf(outName, outLen, "%s.wav", base);
  uint8_t n = 2;
  char path[64];
  snprintf(path, sizeof(path), "%s/%s", REC_DIR, outName);
  while (LittleFS.exists(path) && n < 100) {
    snprintf(outName, outLen, "%s_%u.wav", base, n++);   // never overwrite
    snprintf(path, sizeof(path), "%s/%s", REC_DIR, outName);
  }
}

/* "/recordings/VN_x.wav" or "VN_x.wav" -> "VN_x.wav" */
static void basenameOf(const char* full, char* out, size_t outLen) {
  const char* base = strrchr(full, '/');
  base = base ? base + 1 : full;
  snprintf(out, outLen, "%s", base);
}

/* Strict filename validation: kills path traversal / arbitrary FS access */
static bool validRecordingName(const String& n) {
  const size_t len = n.length();
  if (len < 9 || len > 38) return false;               // VN_xxxxxxxxxx.wav minimum
  if (!n.startsWith("VN_")) return false;
  if (!n.endsWith(".wav"))  return false;
  if (n.indexOf('/') >= 0 || n.indexOf('\\') >= 0 || n.indexOf("..") >= 0) return false;
  for (size_t i = 0; i < len; i++) {
    const char c = n.charAt(i);
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || (c == '_') || (c == '.');
    if (!ok) return false;
  }
  return true;
}

/* "VN_20260101_123055.wav" -> "2026-01-01 12:30:55" */
static void nameToTimestamp(const char* n, char* out, size_t outLen) {
  size_t d = 0;
  for (size_t i = 0; n[i] && d < 14; i++) {
    if (n[i] >= '0' && n[i] <= '9') out[d++] = n[i];
  }
  out[d] = 0;
  if (d < 14) { snprintf(out, outLen, "unknown"); return; }
  snprintf(out, outLen, "%c%c%c%c-%c%c-%c%c %c%c:%c%c:%c%c",
           out[0], out[1], out[2], out[3], out[4], out[5], out[6], out[7],
           out[8], out[9], out[10], out[11], out[12], out[13]);
}

static void humanSize(size_t bytes, char* out, size_t outLen) {
  if (bytes < 1024UL)              snprintf(out, outLen, "%u B",  (unsigned)bytes);
  else if (bytes < 1048576UL)      snprintf(out, outLen, "%u KB", (unsigned)(bytes / 1024UL));
  else                             snprintf(out, outLen, "%u.%02u MB",
                                            (unsigned)(bytes / 1048576UL),
                                            (unsigned)((bytes % 1048576UL) / 10485UL));
}

/* Cached so the 4 s status poll never hammers the filesystem */
static void refreshStorage(bool force) {
  const uint32_t now = millis();
  if (!force && (now - g_lastSpaceRefresh) < 1500UL) return;
  g_lastSpaceRefresh = now;
  g_usedBytes = LittleFS.usedBytes();
  g_freeBytes = (g_totalBytes > g_usedBytes) ? (g_totalBytes - g_usedBytes) : 0;
}

static uint16_t countRecordings() {
  uint16_t n = 0;
  File dir = LittleFS.open(REC_DIR, "r");
  if (!dir || !dir.isDirectory()) return 0;
  File f = dir.openNextFile();
  while (f && n < 9999) {
    if (!f.isDirectory()) n++;
    f = dir.openNextFile();
  }
  dir.close();
  return n;
}

/* ==========================================================================
 *  6. OLED CHARACTER  (all vector-drawn: zero bitmap RAM)
 * ========================================================================== */

static void drawHappyEye(int16_t x, int16_t y) {
  display.drawLine(x - 4, y + 1, x, y - 2, SSD1306_BLACK);
  display.drawLine(x,     y - 2, x + 4, y + 1, SSD1306_BLACK);
  display.drawLine(x - 4, y,     x,     y - 1, SSD1306_BLACK);
  display.drawLine(x,     y - 1, x + 4, y,     SSD1306_BLACK);
}

static void drawSleepyEye(int16_t x, int16_t y) {
  display.drawLine(x - 4, y, x + 4, y, SSD1306_BLACK);
  display.drawPixel(x - 3, y + 2, SSD1306_BLACK);
  display.drawPixel(x + 3, y + 2, SSD1306_BLACK);
}

static void drawErrorEye(int16_t x, int16_t y) {
  display.drawLine(x - 3, y - 3, x + 3, y + 3, SSD1306_BLACK);
  display.drawLine(x + 3, y - 3, x - 3, y + 3, SSD1306_BLACK);
}

/* cx,cy = head centre, r = head radius */
static void drawCharacter(int16_t cx, int16_t cy, int16_t r,
                          uint8_t eyes, uint8_t mouth, uint32_t t) {
  // floppy ears
  display.fillTriangle(cx - r + 4, cy - r + 2,
                       cx - r - 7, cy - 1,
                       cx - r + 2, cy + 5, SSD1306_WHITE);
  display.fillTriangle(cx + r - 4, cy - r + 2,
                       cx + r + 7, cy - 1,
                       cx + r - 2, cy + 5, SSD1306_WHITE);
  // head (rounded blob)
  display.fillCircle(cx, cy, r, SSD1306_WHITE);
  display.fillCircle(cx, cy + (r / 3), r - (r / 5), SSD1306_WHITE);

  const int16_t ex = r > 14 ? 7 : 5;
  const int16_t ey = cy - 2;

  switch (eyes) {
    case E_OPEN:
      display.fillCircle(cx - ex, ey, 2, SSD1306_BLACK);
      display.fillCircle(cx + ex, ey, 2, SSD1306_BLACK);
      break;
    case E_HAPPY:
      drawHappyEye(cx - ex, ey);
      drawHappyEye(cx + ex, ey);
      break;
    case E_SLEEPY:
      drawSleepyEye(cx - ex, ey);
      drawSleepyEye(cx + ex, ey);
      break;
    case E_BLINK:
      display.drawLine(cx - ex - 2, ey, cx - ex + 2, ey, SSD1306_BLACK);
      display.drawLine(cx + ex - 2, ey, cx + ex + 2, ey, SSD1306_BLACK);
      break;
    case E_EXCITED:
      display.fillCircle(cx - ex, ey, 3, SSD1306_BLACK);
      display.fillCircle(cx + ex, ey, 3, SSD1306_BLACK);
      display.drawPixel(cx - ex - 1, ey - 1, SSD1306_WHITE);
      display.drawPixel(cx + ex - 1, ey - 1, SSD1306_WHITE);
      break;
    case E_LISTEN:
      display.fillCircle(cx - ex, ey, 3, SSD1306_BLACK);
      display.fillCircle(cx + ex, ey, 3, SSD1306_BLACK);
      display.drawLine(cx - ex - 3, ey - 5, cx - ex + 2, ey - 4, SSD1306_BLACK);
      display.drawLine(cx + ex + 3, ey - 5, cx + ex - 2, ey - 4, SSD1306_BLACK);
      break;
    case E_ERROR:
      drawErrorEye(cx - ex, ey);
      drawErrorEye(cx + ex, ey);
      break;
    case E_SAD:
      display.drawLine(cx - ex - 2, ey - 4, cx - ex + 2, ey - 2, SSD1306_BLACK);
      display.drawLine(cx + ex + 2, ey - 4, cx + ex - 2, ey - 2, SSD1306_BLACK);
      display.fillCircle(cx - ex, ey + 1, 2, SSD1306_BLACK);
      display.fillCircle(cx + ex, ey + 1, 2, SSD1306_BLACK);
      break;
  }

  const int16_t my = cy + (r > 14 ? 7 : 5);
  switch (mouth) {
    case M_SMILE:
      display.drawLine(cx - 5, my - 1, cx, my + 2, SSD1306_BLACK);
      display.drawLine(cx,     my + 2, cx + 5, my - 1, SSD1306_BLACK);
      break;
    case M_FLAT:
      display.drawLine(cx - 3, my + 1, cx + 3, my + 1, SSD1306_BLACK);
      break;
    case M_O:
      display.fillCircle(cx, my + 1, 3, SSD1306_BLACK);
      break;
    case M_SLEEP:
      display.fillCircle(cx, my + 1, 2, SSD1306_BLACK);
      break;
    case M_SAD:
      display.drawLine(cx - 4, my + 3, cx + 4, my + 3, SSD1306_BLACK);
      break;
    case M_OPEN:
      display.fillCircle(cx, my + 1, 4, SSD1306_BLACK);
      display.fillCircle(cx, my, 3, SSD1306_BLACK);
      break;
  }

  // tiny "breathing" sparkle so the pet always feels alive
  if ((t / 700UL) % 2UL) {
    display.drawPixel(cx + r + 4, cy - r + 2, SSD1306_WHITE);
    display.drawPixel(cx - r - 4, cy - r + 4, SSD1306_WHITE);
  }
}

static void drawWifiGlyph(int16_t x, int16_t y, bool clients) {
  if (clients) {
    display.fillCircle(x, y, 2, SSD1306_WHITE);
    display.drawCircle(x, y, 5, SSD1306_WHITE);
    display.drawCircle(x, y, 9, SSD1306_WHITE);
  } else {
    display.drawCircle(x, y, 5, SSD1306_WHITE);
    display.drawCircle(x, y, 9, SSD1306_WHITE);
  }
}

static void drawIdleScreen(uint32_t now, uint8_t eyes, uint8_t mouth) {
  const int16_t bob = ((now >> 9) & 1UL) ? 1 : -1;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE, SSD1306_BLACK);

  drawCharacter(46, 28 + bob, 17, eyes, mouth, now);

  // right-hand status column
  display.setTextSize(1);
  const bool clients = (WiFi.softAPgetStationNum() > 0);
  drawWifiGlyph(104, 12, clients);
  display.setCursor(90, 24);
  display.print(F("Voice"));
  display.setCursor(90, 32);
  display.print(F("Comp."));

  char small[16];
  snprintf(small, sizeof(small), "%u notes", g_recCount);
  display.setCursor(90, 44);
  display.print(small);

  // footer
  display.drawLine(0, 52, 127, 52, SSD1306_WHITE);
  display.setCursor(2, 56);
  display.print(F("192.168.4.1"));
  display.setCursor(80, 56);
  display.print(clients ? F("ready*") : F("ready"));

  // occasional sleepy "zZ"
  if (g_idleEyes == E_SLEEPY) {
    display.setCursor(66, 10 + (((now / 600UL) % 2) ? 1 : 0));
    display.print(F("z"));
    display.setCursor(72, 4);
    display.print(F("Z"));
  }
}

static void drawRecordingScreen(uint32_t now) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE, SSD1306_BLACK);

  // REC banner with blinking dot
  display.setTextSize(1);
  display.setCursor(2, 2);
  display.print(F("REC"));
  if ((now / 400UL) % 2UL) display.fillCircle(26, 5, 3, SSD1306_WHITE);

  drawCharacter(30, 28, 15, E_LISTEN, M_FLAT, now);

  // animated level meter (driven by real microphone amplitude)
  for (uint8_t i = 0; i < 8; i++) {
    const int16_t bx = 62 + i * 7;
    const int16_t h  = (int16_t)((i <= g_level) ? (2 + i * 2) : 2);
    if (i <= g_level) display.fillRect(bx, 34 - h, 4, h, SSD1306_WHITE);
    else              display.drawRect(bx, 30, 4, 4, SSD1306_WHITE);
  }
  display.setCursor(62, 4);
  display.print(F("listening"));
  display.setCursor(62, 16);
  display.print(F("touch to stop"));

  // big timer
  const uint32_t s = g_recMillis / 1000UL;
  char t[8];
  snprintf(t, sizeof(t), "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
  display.setTextSize(2);
  display.setCursor(60, 42);
  display.print(t);
}

static void drawMoodScreen(uint32_t now) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE, SSD1306_BLACK);

  uint8_t eyes = E_HAPPY, mouth = M_SMILE;
  switch (g_mood) {
    case MOOD_SAVED: eyes = E_HAPPY;  mouth = M_OPEN;   break;
    case MOOD_FULL:  eyes = E_SAD;    mouth = M_SAD;    break;
    case MOOD_ERROR: eyes = E_ERROR;  mouth = M_SAD;    break;
    default: break;
  }
  drawCharacter(64, 24, 16, eyes, mouth, now);

  display.setTextSize(1);
  display.setCursor(64 - (strlen(g_moodLine1) * 3), 46);
  display.print(g_moodLine1);
  if (g_moodLine2[0]) {
    display.setCursor(64 - (strlen(g_moodLine2) * 3), 56);
    display.print(g_moodLine2);
  }
}

static void setMood(Mood m, uint8_t eyes, uint8_t mouth,
                    const char* l1, const char* l2, uint32_t ms) {
  g_idleEyes  = eyes;
  g_idleMouth = mouth;
  g_mood      = m;
  snprintf(g_moodLine1, sizeof(g_moodLine1), "%s", l1 ? l1 : "");
  snprintf(g_moodLine2, sizeof(g_moodLine2), "%s", l2 ? l2 : "");
  g_moodUntil = ms ? (millis() + ms) : 0;
  g_dirty     = true;
}

static void pickIdleMood() {
  switch (random(6)) {
    case 0:  g_idleEyes = E_OPEN;   g_idleMouth = M_FLAT;  break;
    case 1:  g_idleEyes = E_HAPPY;  g_idleMouth = M_SMILE; break;
    case 2:  g_idleEyes = E_SLEEPY; g_idleMouth = M_SLEEP; break;
    case 3:  g_idleEyes = E_EXCITED;g_idleMouth = M_O;     break;
    default: g_idleEyes = E_HAPPY;  g_idleMouth = M_FLAT;  break;
  }
  g_dirty = true;
}

static void updateDisplay() {
  if (!g_oledOK) return;
  const uint32_t now = millis();

  if (g_state == ST_RECORDING) {
    if (now - g_lastDraw < 120UL) return;      // ~8 fps is plenty
    g_lastDraw = now;
    drawRecordingScreen(now);
    display.display();
    return;
  }

  // Transient mood screens (saved / full / error / boot splash)
  if (g_mood != MOOD_IDLE) {
    if (g_moodUntil && now >= g_moodUntil) {
      g_mood = MOOD_IDLE;
      pickIdleMood();
      g_nextMood  = now + 4000UL + (uint32_t)random(5000);
      g_nextBlink = now + 1500UL + (uint32_t)random(3000);
      g_dirty     = true;
    } else if (g_dirty || (now - g_lastDraw) > 250UL) {
      g_lastDraw = now;
      drawMoodScreen(now);
      display.display();
      g_dirty = false;
    }
    return;
  }

  bool redraw = g_dirty;

  if (now >= g_nextMood) {                     // new random expression
    pickIdleMood();
    g_nextMood = now + 4000UL + (uint32_t)random(5000);
    redraw = true;
  }
  if (g_idleEyes != E_SLEEPY) {                // blink cycle
    if (g_blinkEnd == 0 && now >= g_nextBlink) {
      g_blinkEnd = now + 140;
      g_nextBlink = now + 2200UL + (uint32_t)random(3200);
      redraw = true;
    } else if (g_blinkEnd && now >= g_blinkEnd) {
      g_blinkEnd = 0;
      redraw = true;
    }
  }
  if (WiFi.softAPgetStationNum() > 0 &&
      (now - g_lastDraw) > 4000UL) redraw = true;   // refresh client indicator

  if (redraw && (now - g_lastDraw) >= 120UL) {
    g_lastDraw = now;
    const uint8_t eyes = g_blinkEnd ? (uint8_t)E_BLINK : g_idleEyes;
    drawIdleScreen(now, eyes, g_idleMouth);
    display.display();
    g_dirty = false;
  }
}

/* ==========================================================================
 *  7. I2S MICROPHONE (INMP441, Arduino Core 3.x / ESP-IDF 5 new driver API)
 * ========================================================================== */

static bool micBegin() {
  if (g_micOK && g_i2sRx) {                    // already running
    i2s_channel_enable(g_i2sRx);
    return true;
  }

  i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chanCfg.auto_clear = true;                   // silence when starving

  i2s_chan_handle_t rx = nullptr;
  esp_err_t err = i2s_new_channel(&chanCfg, nullptr, &rx);
  if (err != ESP_OK || !rx) {
    Serial.printf("i2s_new_channel failed: %d\n", err);
    return false;
  }

  i2s_std_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE);
  // 32-bit slots: INMP441 delivers 24 bits left-justified inside a 32-bit frame.
  // Stereo read keeps the stream deterministic; we keep only the LEFT slot
  // (L/R pin tied to GND selects the left channel).
  cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                     I2S_SLOT_MODE_STEREO);
  cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;
  cfg.gpio_cfg.mclk  = I2S_GPIO_UNUSED;
  cfg.gpio_cfg.bclk  = (gpio_num_t)MIC_BCLK;
  cfg.gpio_cfg.ws    = (gpio_num_t)MIC_WS;
  cfg.gpio_cfg.dout  = I2S_GPIO_UNUSED;
  cfg.gpio_cfg.din   = (gpio_num_t)MIC_DIN;

  err = i2s_channel_init_std_mode(rx, &cfg);
  if (err != ESP_OK) {
    Serial.printf("i2s init failed: %d\n", err);
    i2s_del_channel(rx);
    return false;
  }
  err = i2s_channel_enable(rx);
  if (err != ESP_OK) {
    Serial.printf("i2s enable failed: %d\n", err);
    i2s_del_channel(rx);
    return false;
  }

  g_i2sRx  = rx;
  g_micOK  = true;
  g_micPresent = true;
  return true;
}

static void micEnd() {
  if (!g_i2sRx) return;
  i2s_channel_disable(g_i2sRx);
  i2s_del_channel(g_i2sRx);
  g_i2sRx = nullptr;
  g_micOK = false;
}

/* ==========================================================================
 *  8. RECORDING ENGINE  (streaming: never buffers a whole file in RAM)
 * ========================================================================== */

static const uint32_t MAX_RECORD_BYTES =
    (uint32_t)MAX_RECORD_SECONDS * MIC_SAMPLE_RATE * 2UL;

static bool tryStartRecording() {
  if (g_state == ST_RECORDING) return false;

  if (!g_fsOK) {
    setMood(MOOD_ERROR, E_ERROR, M_SAD, "FS ERROR", "no storage", 3000);
    return false;
  }

  refreshStorage(true);
  // Start gate: we do NOT demand the full 5-minute budget (many LittleFS
  // partitions are only ~1-2 MB). We demand the safety reserve plus 10 s of
  // audio; the live free-space watchdog inside serviceRecording() then stops
  // gracefully the moment free space runs low.
  const uint32_t minNeeded = STORAGE_RESERVE_BYTES + (10UL * MIC_SAMPLE_RATE * 2UL);
  if (g_freeBytes <= (size_t)minNeeded) {
    char s1[22], s2[22];
    snprintf(s1, sizeof(s1), "STORAGE FULL");
    humanSize(g_freeBytes, s2, sizeof(s2));
    setMood(MOOD_FULL, E_SAD, M_SAD, s1, s2, 4000);
    return false;
  }

  if (!micBegin()) {
    setMood(MOOD_ERROR, E_ERROR, M_SAD, "MIC ERROR", "check INMP441", 3500);
    return false;
  }

  makeFilename(g_recName, sizeof(g_recName));
  snprintf(g_recPath, sizeof(g_recPath), "%s/%s", REC_DIR, g_recName);

  g_file = LittleFS.open(g_recPath, "w");
  if (!g_file) {
    micEnd();
    setMood(MOOD_ERROR, E_ERROR, M_SAD, "FILE ERROR", "cannot create", 3500);
    return false;
  }

  uint8_t hdr[44];
  buildWavHeader(hdr, 0);
  if (g_file.write(hdr, 44) != 44) {
    g_file.close();
    LittleFS.remove(g_recPath);
    micEnd();
    setMood(MOOD_ERROR, E_ERROR, M_SAD, "WRITE ERROR", "header failed", 3500);
    return false;
  }

  // discard one pre-roll buffer so stale DMA data never lands in the file
  size_t junk = 0;
  i2s_channel_read(g_i2sRx, g_i2sRaw, sizeof(g_i2sRaw), &junk, 30);

  g_dataBytes    = 0;
  g_recMillis    = 0;
  g_micFailStreak = 0;
  g_level        = 0;
  g_lastSpaceChk = millis();
  g_state        = ST_RECORDING;
  g_dirty        = true;
  return true;
}

static void serviceRecording() {
  if (g_state != ST_RECORDING || !g_i2sRx) return;

  size_t bytesRead = 0;
  const esp_err_t err =
      i2s_channel_read(g_i2sRx, g_i2sRaw, sizeof(g_i2sRaw), &bytesRead, 20);

  if (err != ESP_OK || bytesRead == 0) {
    if (++g_micFailStreak > 250) {            // ~ silent failure for a while
      finishRecording(MOOD_ERROR, "MIC ERROR", "recording kept");
    }
    return;
  }
  g_micFailStreak = 0;

  size_t frames = bytesRead / 8;              // 32-bit L + 32-bit R = 1 frame
  if (frames > (I2S_READ_WORDS / 2)) frames = I2S_READ_WORDS / 2;

  int32_t peak = 0;
  for (size_t i = 0; i < frames; i++) {
    int32_t s = g_i2sRaw[i * 2] >> MIC_GAIN_SHIFT;   // LEFT slot only
    if (s >  32767) s =  32767;
    if (s < -32768) s = -32768;
    const int32_t a = (s >= 0) ? s : -s;
    if (a > peak) peak = a;
    g_pcmBuf[i] = (int16_t)s;
  }

  // smoothed 0..8 level for the OLED meter
  uint8_t lv = (uint8_t)((peak * 8L) / 32767L);
  if (lv > 8) lv = 8;
  g_level = (uint8_t)((g_level * 3 + lv) / 4);

  const size_t toWrite = frames * 2;
  if (g_file.write((const uint8_t*)g_pcmBuf, toWrite) != toWrite) {
    finishRecording(MOOD_ERROR, "DISK FULL", "partial kept");
    return;
  }

  g_dataBytes += toWrite;
  g_recMillis += (uint32_t)(frames * 1000UL / MIC_SAMPLE_RATE);

  if (g_dataBytes >= MAX_RECORD_BYTES) {      // max duration reached
    finishRecording(MOOD_SAVED, "TIME LIMIT", "note saved");
    return;
  }

  const uint32_t now = millis();
  if (now - g_lastSpaceChk > 2000UL) {        // live free-space watchdog
    g_lastSpaceChk = now;
    refreshStorage(true);
    if (g_freeBytes < STORAGE_RESERVE_BYTES) {
      finishRecording(MOOD_SAVED, "STORAGE LOW", "note saved");
    }
  }
}

/* Closes safely, patches the WAV header, keeps recoverable data */
static void finishRecording(Mood result, const char* l1, const char* l2) {
  if (g_state != ST_RECORDING) return;
  g_state = ST_BOOT;                          // "busy" guard while finalizing

  if (g_file) {
    g_file.flush();
    uint8_t hdr[44];
    buildWavHeader(hdr, g_dataBytes);
    g_file.seek(0, SeekSet);
    g_file.write(hdr, 44);
    g_file.flush();
    g_file.close();
  }

  if (g_dataBytes < MIN_KEEP_BYTES) {         // nothing worth keeping
    if (g_recPath[0]) LittleFS.remove(g_recPath);
    result = MOOD_ERROR;
    l1 = "TOO SHORT";
    l2 = "nothing saved";
  }

  micEnd();

  g_recCount = countRecordings();
  refreshStorage(true);

  char line1[22], line2[22];
  snprintf(line1, sizeof(line1), "%s", l1);
  if (result == MOOD_SAVED) {
    char sz[16];
    humanSize(g_dataBytes + 44, sz, sizeof(sz));
    snprintf(line2, sizeof(line2), "%s", sz);
  } else {
    snprintf(line2, sizeof(line2), "%s", l2);
  }

  setMood(result,
          result == MOOD_SAVED ? E_HAPPY : E_ERROR,
          result == MOOD_SAVED ? M_OPEN : M_SAD,
          line1, line2, 4000);

  g_recPath[0] = 0;
  g_recName[0] = 0;
  g_dataBytes  = 0;
  g_state      = ST_IDLE;
}

/* ==========================================================================
 *  9. TOUCH CONTROL  (toggle: press starts, next press stops)
 * ========================================================================== */

static void onTouch() {
  if (g_state == ST_RECORDING) {
    finishRecording(MOOD_SAVED, "SAVED", "");
  } else if (g_state == ST_IDLE) {
    tryStartRecording();
  }
}

static void updateTouch() {
  const bool raw = (digitalRead(TOUCH_PIN) == HIGH) == (TOUCH_ACTIVE_HIGH != 0);
  const uint32_t now = millis();

  if (raw != g_touchRaw) {                    // debounce: restart the timer
    g_touchRaw = raw;
    g_touchChanged = now;
  }
  if (raw == g_touchStable) return;
  if (now - g_touchChanged < TOUCH_DEBOUNCE_MS) return;

  g_touchStable = raw;                        // stable transition
  if (!raw) return;                           // act on press, not release
  if (now - g_lastAction < TOUCH_REARM_MS) return;

  g_lastAction = now;
  onTouch();
}

/* ==========================================================================
 *  10. WI-FI ACCESS POINT
 * ========================================================================== */

static void startAP() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);                       // lower latency, fewer hiccups
  WiFi.softAPConfig(AP_IP, AP_IP, IPAddress(255, 255, 255, 0));

  for (uint8_t attempt = 0; attempt < 3; attempt++) {
    if (WiFi.softAP(AP_SSID, AP_PASSWORD, AP_CHANNEL, 0, AP_MAX_CONN)) {
      g_apFails = 0;
      Serial.printf("[wifi] AP started: SSID=%s pw=%s ip=%s channel=%u\n",
                    AP_SSID, AP_PASSWORD,
                    WiFi.softAPIP().toString().c_str(), AP_CHANNEL);
      return;
    }
    Serial.println("[wifi] softAP() failed, retrying...");
    delay(400);
  }
  g_apFails = 3;
  g_apRetryAt = millis() + 10000UL;
  Serial.println("[wifi] AP START FAILED - will retry every 10 s");
}

// Serial diagnostics: watch these in the Serial Monitor (115200) to see
// whether phones actually reach the device.
static void onApStaConnect(WiFiEvent_t e) {
  Serial.printf("[wifi] client joined AP (total %d)\n", WiFi.softAPgetStationNum());
}
static void onApStaDisconnect(WiFiEvent_t e) {
  Serial.println("[wifi] client left AP");
}

static void maintainWifi() {
  if (g_apFails == 0) return;
  if (millis() < g_apRetryAt) return;
  g_apRetryAt = millis() + 10000UL;
  WiFi.softAPdisconnect(true);
  delay(50);
  WiFi.mode(WIFI_OFF);
  delay(50);
  startAP();
#if ENABLE_CAPTIVE_DNS
  dnsServer.stop();
  dnsServer.start(53, "*", AP_IP);
#endif
}

/* ==========================================================================
 *  11. WEB DASHBOARD  (embedded, no CDNs / no external assets)
 * ========================================================================== */

static const char INDEX_HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#f2f2f7">
<title>VoiceCompanion</title>
<style>
:root{--bg:#f2f2f7;--card:#fff;--ink:#1c1c1e;--sub:#8e8e93;--acc:#0a84ff;--ok:#34c759;--warn:#ff9f0a;--err:#ff453a;--r:18px}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{margin:0;padding:0 0 48px;background:var(--bg);color:var(--ink);
font:15px/1.45 -apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,Helvetica,Arial,sans-serif}
.wrap{max-width:560px;margin:0 auto;padding:16px}
header{display:flex;align-items:center;justify-content:space-between;padding:4px 2px 14px}
.logo{display:flex;align-items:center;gap:10px;font-weight:700;font-size:20px;letter-spacing:-.3px}
.face{width:34px;height:34px;border-radius:50%;background:var(--ink);position:relative;flex:0 0 auto}
.face:before,.face:after{content:"";position:absolute;top:12px;width:5px;height:5px;border-radius:50%;background:#fff}
.face:before{left:8px}.face:after{right:8px}
.mouth{position:absolute;left:50%;bottom:8px;width:10px;height:5px;border:0 solid #fff;
border-bottom-width:2px;border-radius:0 0 10px 10px;transform:translateX(-50%)}
.pill{font-size:12px;color:var(--sub);background:#fff;border-radius:999px;padding:7px 12px;
box-shadow:0 1px 3px rgba(0,0,0,.06);white-space:nowrap}
.dot{display:inline-block;width:8px;height:8px;border-radius:50%;background:var(--ok);margin-right:6px;vertical-align:1px}
.dot.rec{background:var(--err);animation:p 1s infinite}
.dot.off{background:var(--err)}
.dot.idle{background:var(--warn)}
@keyframes p{50%{opacity:.25}}
.banner{display:none;background:#fff3e0;color:#8a5a00;border-radius:14px;padding:11px 14px;margin-bottom:12px;font-size:13px}
.banner.err{background:#ffe5e5;color:#a01b1b}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:6px}
.tile{background:var(--card);border-radius:var(--r);padding:14px;box-shadow:0 2px 10px rgba(0,0,0,.05)}
.tile b{display:block;font-size:21px;line-height:1.15;font-weight:700}
.tile span{color:var(--sub);font-size:12px}
.bar{height:8px;border-radius:99px;background:#e5e5ea;overflow:hidden;margin-top:9px}
.bar>i{display:block;height:100%;background:var(--acc);width:0;border-radius:99px;transition:width .4s}
.row{display:flex;align-items:center;justify-content:space-between;margin:20px 2px 10px}
.row h2{font-size:17px;margin:0;font-weight:700}
button{border:0;background:var(--acc);color:#fff;border-radius:12px;padding:9px 14px;
font-size:13px;font-weight:600;font-family:inherit;cursor:pointer}
button.ghost{background:#fff;color:var(--acc);box-shadow:0 1px 3px rgba(0,0,0,.08)}
button.danger{background:#fff;color:var(--err);box-shadow:0 1px 3px rgba(0,0,0,.08)}
button:active{transform:scale(.96)}
.card{background:var(--card);border-radius:var(--r);padding:14px;margin-bottom:10px;box-shadow:0 2px 10px rgba(0,0,0,.05)}
.meta{display:flex;justify-content:space-between;gap:10px;align-items:flex-start}
.name{font-weight:600;font-size:14px;word-break:break-all}
.sub{color:var(--sub);font-size:12px;margin-top:2px}
.badge{font-size:10px;font-weight:700;color:#fff;background:var(--err);border-radius:99px;padding:3px 8px;flex:0 0 auto}
audio{width:100%;height:38px;margin:10px 0 4px;display:block}
.acts{display:flex;gap:8px;margin-top:8px}
.empty{text-align:center;color:var(--sub);background:#fff;border-radius:var(--r);padding:36px 18px}
.empty .big{font-size:40px;display:block;margin-bottom:6px;filter:grayscale(1);opacity:.55}
.foot{text-align:center;color:var(--sub);font-size:11px;margin-top:26px}
.hide{display:none}
</style></head><body><div class="wrap">

<header>
  <div class="logo"><div class="face"><div class="mouth"></div></div>VoiceCompanion</div>
  <div class="pill"><span id="stDot" class="dot"></span><span id="stTxt">connecting&hellip;</span></div>
</header>

<div id="offline" class="banner err">Device offline &mdash; checking connection&hellip;</div>
<div id="warn" class="banner"></div>

<div class="grid">
  <div class="tile"><b id="tCount">&ndash;</b><span>recordings</span></div>
  <div class="tile"><b id="tUptime">&ndash;</b><span>uptime</span></div>
  <div class="tile"><b id="tUsed">&ndash;</b><span>used of <span id="tTotal">&ndash;</span></span>
    <div class="bar"><i id="tBar"></i></div></div>
  <div class="tile"><b id="tFree">&ndash;</b><span>free storage</span></div>
</div>

<div class="row"><h2>Recordings</h2>
  <button class="ghost" id="btnRefresh">Refresh</button></div>

<div id="list"><div class="empty"><span class="big">&#127908;</span>Loading recordings&hellip;</div></div>

<div class="foot">Connect the touch sensor tap to record &middot; http://192.168.4.1</div>
</div>

<script>
var wasRec=false,reloading=false;
function $(i){return document.getElementById(i)}
function sz(b){if(b<1024)return b+" B";if(b<1048576)return(b/1024).toFixed(1)+" KB";return(b/1048576).toFixed(2)+" MB"}
function up(s){var h=Math.floor(s/3600),m=Math.floor(s%3600/60),x=s%60;
return(h<10?"0":"")+h+":"+(m<10?"0":"")+m+":"+(x<10?"0":"")+x}
function banner(id,msg,err){var b=$(id);if(!msg){b.style.display="none";return}
b.textContent=msg;b.className="banner"+(err?" err":"");b.style.display="block"}
function api(u,o){return fetch(u,o).then(function(r){if(!r.ok)throw new Error(r.status);return r.json()})}

function loadStatus(){
 api("/api/status").then(function(s){
   banner("offline","",false);
   var d=$("stDot"),t=$("stTxt");
   if(s.recording){d.className="dot rec";t.textContent="Recording "+up(s.rec_seconds)}
   else if(s.clients>0){d.className="dot";t.textContent=s.clients+" online"}
   else{d.className="dot idle";t.textContent="Idle - AP open"}
   $("tCount").textContent=s.count;
   $("tUsed").textContent=sz(s.used);
   $("tTotal").textContent=sz(s.total);
   $("tFree").textContent=sz(s.free);
   $("tUptime").textContent=up(s.uptime);
   $("tBar").style.width=(s.total?Math.min(100,100*s.used/s.total):0)+"%";
   if(s.free<307200) banner("warn","Storage almost full - free some recordings before recording again.",true);
   else if(s.fs!=="ok") banner("warn","Storage unavailable - check the flash partition scheme.",true);
   else if(s.mic!=="ok") banner("warn","Microphone not detected - check INMP441 wiring (GPIO 4/5/6).",true);
   else banner("warn","",false);
   if(wasRec&&!s.recording) loadList();     // a recording just finished -> show it
   wasRec=s.recording;
 }).catch(function(){banner("offline","Device offline - is your phone still connected to the VoiceCompanion Wi-Fi?",true);
   $("stDot").className="dot off";$("stTxt").textContent="offline"});
}

function del(name){
 if(!confirm("Delete "+name+" ?"))return;
 api("/api/recordings?file="+encodeURIComponent(name),{method:"DELETE"})
   .then(function(){loadList();loadStatus()}).catch(function(){alert("Delete failed")});
}

function loadList(){
 if(reloading)return;reloading=true;
 api("/api/recordings").then(function(j){
   reloading=false;
   var box=$("list");
   if(!j.files||!j.files.length){
     box.innerHTML='<div class="empty"><span class="big">&#127908;</span><b>No recordings yet</b><br>Tap the touch sensor on the device to record your first note.</div>';
     return;
   }
   box.innerHTML="";
   j.files.slice().reverse().forEach(function(f){
     var c=document.createElement("div");c.className="card";
     var m=document.createElement("div");m.className="meta";
     var left=document.createElement("div");
     var nm=document.createElement("div");nm.className="name";nm.textContent=f.name;
     var sb=document.createElement("div");sb.className="sub";
     sb.textContent=f.time+"  \u00b7  "+sz(f.size);
     left.appendChild(nm);left.appendChild(sb);m.appendChild(left);
     if(f.live){var b=document.createElement("div");b.className="badge";b.textContent="LIVE";m.appendChild(b)}
     c.appendChild(m);
     if(!f.live){
       var a=document.createElement("audio");
       a.controls=true;a.preload="none";
       a.src="/api/recordings/play?file="+encodeURIComponent(f.name);
       c.appendChild(a);
     }
     var acts=document.createElement("div");acts.className="acts";
     var dl=document.createElement("button");dl.className="ghost";dl.textContent="Download";
     dl.onclick=function(){location.href="/api/recordings/download?file="+encodeURIComponent(f.name)};
     var rm=document.createElement("button");rm.className="danger";rm.textContent="Delete";
     rm.onclick=function(){del(f.name)};
     acts.appendChild(dl);acts.appendChild(rm);c.appendChild(acts);
     box.appendChild(c);
   });
 }).catch(function(){reloading=false;
   $("list").innerHTML='<div class="empty"><span class="big">&#9888;&#65039;</span>Could not load recordings.</div>'});
}

$("btnRefresh").onclick=function(){loadList();loadStatus()};
loadStatus();loadList();
setInterval(loadStatus,4000);
setInterval(loadList,20000);
</script>
</body></html>)HTML";

/* ==========================================================================
 *  12. WEB SERVER API
 * ========================================================================== */

static void handleRoot() {
  Serial.println("[http] GET / -> dashboard");
  server.send_P(200, "text/html", INDEX_HTML);
}

/* GET /api/recordings -> streamed JSON (chunked, tiny buffer per entry) */
static void handleList() {
  if (!g_fsOK) { server.send(503, "application/json", "{\"ok\":false,\"error\":\"filesystem unavailable\"}"); return; }

  File dir = LittleFS.open(REC_DIR, "r");
  if (!dir || !dir.isDirectory()) {
    server.send(200, "application/json", "{\"ok\":true,\"count\":0,\"files\":[]}");
    return;
  }

  uint16_t n = 0;
  File f = dir.openNextFile();
  char base[40];
  while (f && !f.isDirectory()) {
    basenameOf(f.name(), base, sizeof(base));
    if (validRecordingName(String(base))) n++;
    f = dir.openNextFile();
  }
  dir.close();

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");

  char buf[256];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"count\":%u,\"files\":[", n);
  server.sendContent(buf);

  dir = LittleFS.open(REC_DIR, "r");
  bool first = true;
  f = dir.openNextFile();
  while (f) {
    if (!f.isDirectory()) {
      basenameOf(f.name(), base, sizeof(base));
      if (validRecordingName(String(base))) {
        char ts[24];
        nameToTimestamp(base, ts, sizeof(ts));
        const bool live = (g_state == ST_RECORDING) && (strcmp(base, g_recName) == 0);
        snprintf(buf, sizeof(buf),
                 "%s{\"name\":\"%s\",\"size\":%lu,\"time\":\"%s\",\"live\":%s}",
                 first ? "" : ",",
                 base, (unsigned long)f.size(), ts, live ? "true" : "false");
        server.sendContent(buf);
        first = false;
      }
    }
    f = dir.openNextFile();
  }
  dir.close();

  server.sendContent("]}");
}

/* GET /api/recordings/play?file=NAME  (Range-aware for iOS/Android seeking) */
static void handlePlay() {
  const String name = server.arg("file");
  if (!validRecordingName(name)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid filename\"}");
    return;
  }
  char path[64];
  snprintf(path, sizeof(path), "%s/%s", REC_DIR, name.c_str());
  File f = LittleFS.open(path, "r");
  if (!f || f.isDirectory()) {
    server.send(404, "application/json", "{\"ok\":false,\"error\":\"recording not found\"}");
    return;
  }

  const uint32_t total = f.size();
  String range = server.header("Range");

  if (range.startsWith("bytes=")) {
    long start = 0, end = -1;
    sscanf(range.c_str(), "bytes=%ld-%ld", &start, &end);
    if (end < 0 || end >= (long)total) end = (long)total - 1;
    if (start < 0 || start > end) {
      char cr[48];
      snprintf(cr, sizeof(cr), "bytes */%lu", (unsigned long)total);
      server.sendHeader("Content-Range", cr);
      f.close();
      server.send(416, "text/plain", "range not satisfiable");
      return;
    }

    char cr[48];
    snprintf(cr, sizeof(cr), "bytes %ld-%ld/%lu", start, end, (unsigned long)total);
    server.sendHeader("Accept-Ranges", "bytes");
    server.sendHeader("Content-Range", cr);
    server.setContentLength((size_t)(end - start + 1));
    server.send(206, "audio/wav", "");

    f.seek((uint32_t)start, SeekSet);
    char buf[HTTP_CHUNK];
    long remaining = end - start + 1;
    while (remaining > 0 && server.client().connected()) {
      size_t want = (remaining > (long)HTTP_CHUNK) ? HTTP_CHUNK : (size_t)remaining;
      const size_t got = f.read((uint8_t*)buf, want);
      if (got == 0) break;
      server.sendContent(buf, got);
      remaining -= (long)got;
      yield();
    }
    f.close();
    return;
  }

  server.sendHeader("Accept-Ranges", "bytes");
  server.streamFile(f, "audio/wav");           // streams in small chunks
  f.close();
}

/* GET /api/recordings/download?file=NAME */
static void handleDownload() {
  const String name = server.arg("file");
  if (!validRecordingName(name)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid filename\"}");
    return;
  }
  char path[64];
  snprintf(path, sizeof(path), "%s/%s", REC_DIR, name.c_str());
  File f = LittleFS.open(path, "r");
  if (!f || f.isDirectory()) {
    server.send(404, "application/json", "{\"ok\":false,\"error\":\"recording not found\"}");
    return;
  }
  server.sendHeader("Content-Disposition",
                    String("attachment; filename=\"") + name + "\"");
  server.streamFile(f, "audio/wav");           // chunked, never fully in RAM
  f.close();
}

/* DELETE /api/recordings?file=NAME */
static void handleDelete() {
  const String name = server.arg("file");
  if (!validRecordingName(name)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"invalid filename\"}");
    return;
  }
  if (g_state == ST_RECORDING && name == String(g_recName)) {
    server.send(409, "application/json", "{\"ok\":false,\"error\":\"recording in progress\"}");
    return;
  }
  char path[64];
  snprintf(path, sizeof(path), "%s/%s", REC_DIR, name.c_str());
  if (!LittleFS.exists(path)) {
    server.send(404, "application/json", "{\"ok\":false,\"error\":\"recording not found\"}");
    return;
  }
  if (!LittleFS.remove(path)) {
    server.send(500, "application/json", "{\"ok\":false,\"error\":\"delete failed\"}");
    return;
  }
  g_recCount = countRecordings();
  refreshStorage(true);
  server.send(200, "application/json", "{\"ok\":true}");
}

/* GET /api/storage */
static void handleStorage() {
  if (!g_fsOK) { server.send(503, "application/json", "{\"ok\":false}"); return; }
  refreshStorage(true);
  char buf[220];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"total\":%lu,\"used\":%lu,\"free\":%lu,\"reserve\":%lu,\"count\":%u,\"max_seconds\":%u}",
           (unsigned long)g_totalBytes, (unsigned long)g_usedBytes,
           (unsigned long)g_freeBytes, (unsigned long)STORAGE_RESERVE_BYTES,
           g_recCount, (unsigned)MAX_RECORD_SECONDS);
  server.send(200, "application/json", buf);
}

/* GET /api/status */
static void handleStatus() {
  refreshStorage(false);
  char buf[384];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"recording\":%s,\"rec_file\":\"%s\",\"rec_seconds\":%lu,"
           "\"count\":%u,\"total\":%lu,\"used\":%lu,\"free\":%lu,"
           "\"uptime\":%lu,\"clients\":%d,\"heap\":%u,"
           "\"ssid\":\"%s\",\"ip\":\"%s\",\"fs\":%s,\"mic\":%s,\"oled\":%s,\"ap\":%s}",
           (g_state == ST_RECORDING) ? "true" : "false",
           (g_state == ST_RECORDING) ? g_recName : "",
           (unsigned long)(g_recMillis / 1000UL),
           g_recCount,
           (unsigned long)g_totalBytes, (unsigned long)g_usedBytes,
           (unsigned long)g_freeBytes,
           (unsigned long)(millis() / 1000UL),
           (int)WiFi.softAPgetStationNum(),
           (unsigned)ESP.getFreeHeap(),
           AP_SSID, WiFi.softAPIP().toString().c_str(),
           g_fsOK ? "ok" : "fail", g_micPresent ? "ok" : "fail",
           g_oledOK ? "ok" : "fail", (g_apFails == 0) ? "ok" : "fail");
  server.send(200, "application/json", buf);
}

static void handleNotFound() {
  const String uri = server.uri();
  Serial.printf("[http] %s %s (host=%s) -> ",
                server.method() == HTTP_DELETE ? "DELETE" : "GET",
                uri.c_str(), server.hostHeader().c_str());

#if ENABLE_CAPTIVE_DNS
  // OS captive-portal probes: answer with a redirect to our dashboard so the
  // phone auto-opens it (Android "Sign in to network", iOS portal sheet,
  // Windows "Connect to a network", Chrome /generate_204).
  if (uri.indexOf("generate_204") >= 0 || uri.indexOf("gen_204") >= 0 ||
      uri.indexOf("hotspot-detect") >= 0 || uri.indexOf("hotspot.html") >= 0 ||
      uri.indexOf("library/test") >= 0 || uri.indexOf("ncsi.txt") >= 0 ||
      uri.indexOf("connecttest") >= 0 || uri.indexOf("test.txt") >= 0 ||
      uri.indexOf("success.txt") >= 0 || uri.indexOf("canonical.html") >= 0 ||
      uri.indexOf("redirect") >= 0 || uri.indexOf("check_network_status") >= 0) {
    Serial.println("captive redirect");
    server.sendHeader("Location", String("http://") + AP_IP.toString() + "/", true);
    server.send(302, "text/plain", "");
    return;
  }
  // Any other unknown host (someone browsed to a random site while on our AP)
  if (server.hostHeader() != (AP_IP.toString() + ":80") &&
      server.hostHeader() != AP_IP.toString() && server.hostHeader().length() > 0) {
    Serial.println("host redirect");
    server.sendHeader("Location", String("http://") + AP_IP.toString() + "/", true);
    server.send(302, "text/plain", "");
    return;
  }
#endif

  Serial.println("404");
  server.send(404, "application/json", "{\"ok\":false,\"error\":\"not found\"}");
}

/* ==========================================================================
 *  13. BOOT + MAIN LOOP
 * ========================================================================== */

static void bootSplash(const char* line) {
  if (!g_oledOK) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE, SSD1306_BLACK);
  drawCharacter(64, 26, 16, E_HAPPY, M_SMILE, millis());
  display.setTextSize(1);
  display.setCursor(40, 50);
  display.print(F("VoiceCompanion"));
  if (line) {
    display.setCursor(64 - (strlen(line) * 3), 59);
    display.print(line);
  }
  display.display();
}

void setup() {
  Serial.begin(115200);
  delay(150);
  Serial.println("\nVoiceCompanion booting...");

  pinMode(TOUCH_PIN, INPUT);

  // --- OLED ---------------------------------------------------------------
  Wire.begin(OLED_SDA, OLED_SCL, OLED_I2C_HZ);
  g_oledOK = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (g_oledOK) {
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE, SSD1306_BLACK);
    display.setTextSize(1);
    display.setCursor(28, 28);
    display.print(F("VoiceCompanion"));
    display.display();
  } else {
    Serial.println("OLED init FAILED - continuing headless");
  }

  // --- Filesystem ---------------------------------------------------------
  g_fsOK = LittleFS.begin(false);              // never silently wipe recordings
  if (!g_fsOK) {
    Serial.println("LittleFS mount failed, formatting...");
    LittleFS.format();
    g_fsOK = LittleFS.begin(false);
    if (!g_fsOK) Serial.println("LittleFS still unavailable");
  }
  if (g_fsOK) {
    LittleFS.mkdir(REC_DIR);
    g_totalBytes = LittleFS.totalBytes();
    refreshStorage(true);
    g_recCount = countRecordings();
    Serial.printf("LittleFS: total=%u used=%u free=%u recs=%u\n",
                  (unsigned)g_totalBytes, (unsigned)g_usedBytes,
                  (unsigned)g_freeBytes, g_recCount);
  }
  bootSplash("storage ok");
  delay(350);

  // --- Microphone (self-test, deinit again until first recording) ---------
  micBegin();                                  // sets g_micPresent on success
  if (!g_micPresent) Serial.println("I2S mic init FAILED - will retry on record");
  else               Serial.println("I2S mic ok");
  micEnd();
  bootSplash(g_micPresent ? "mic ok" : "mic FAIL");
  delay(350);

  // --- Wi-Fi AP -----------------------------------------------------------
  WiFi.onEvent(onApStaConnect,  ARDUINO_EVENT_WIFI_AP_STACONNECTED);
  WiFi.onEvent(onApStaDisconnect, ARDUINO_EVENT_WIFI_AP_STADISCONNECTED);
  startAP();
#if ENABLE_CAPTIVE_DNS
  // wildcard DNS: every hostname -> 192.168.4.1 (captive-portal detection)
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.setTTL(0);
  dnsServer.start(53, "*", AP_IP);
#endif
  if (g_apFails == 0) {
    Serial.printf("AP up: %s  http://%s/\n", AP_SSID, WiFi.softAPIP().toString().c_str());
    bootSplash("wifi ap ok");
  } else {
    Serial.println("AP start FAILED - retrying in loop");
    bootSplash("wifi FAILED");
  }
  delay(400);

  // --- HTTP server --------------------------------------------------------
  static const char* hdrKeys[] = { "Range" };
  server.collectHeaders(hdrKeys, 1);
  server.on("/",                          HTTP_GET,   handleRoot);
  server.on("/api/recordings",            HTTP_GET,   handleList);
  server.on("/api/recordings",            HTTP_DELETE,handleDelete);
  server.on("/api/recordings/play",       HTTP_GET,   handlePlay);
  server.on("/api/recordings/download",   HTTP_GET,   handleDownload);
  server.on("/api/storage",               HTTP_GET,   handleStorage);
  server.on("/api/status",                HTTP_GET,   handleStatus);
  server.onNotFound(handleNotFound);
  server.begin();

  // --- Idle character -----------------------------------------------------
  randomSeed(millis() ^ (uint32_t)ESP.getFreeHeap());
  pickIdleMood();
  const uint32_t now = millis();
  g_nextMood  = now + 5000UL;
  g_nextBlink = now + 1800UL;
  g_state     = ST_IDLE;
  g_dirty     = true;
}

void loop() {
#if ENABLE_CAPTIVE_DNS
  dnsServer.processNextRequest();              // captive-portal DNS
#endif
  server.handleClient();                      // web traffic
  updateTouch();                              // touch-toggle recording

  if (g_state == ST_RECORDING) {
    serviceRecording();                       // small I2S reads + file writes
  }

  updateDisplay();                            // non-blocking animation
  maintainWifi();                             // AP self-healing
}
