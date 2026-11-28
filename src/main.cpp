// ESP32-S3 SD media player
// 2.8" 240x320 IPS SPI display (ST7789 or ILI9341), NO touch, 2 buttons.
//
//  * Browse the SD card (folders, audio, video)
//  * Audio : mp3 / wav / aac / m4a / flac -> I2S amp/DAC (e.g. MAX98357A)
//  * Video : raw .mjpeg files. If a file with the same name and an audio
//            extension sits next to it (movie.mjpeg + movie.mp3) the sound
//            plays along with the video.
//  * Volume and brightness are saved across restarts.
//
// Buttons (each wired between the GPIO and GND):
//   NEXT short : move down / next track      NEXT hold : move up / volume step
//   OK   short : open / pause / resume       OK   hold : back / stop

#include <Arduino.h>
#include <FS.h>
#include <Preferences.h>
#include <algorithm>
#include <TFT_eSPI.h>
#include <TJpg_Decoder.h>
#include "Audio.h"

// ---------------- SD card interface ----------------
// 0 = SPI   : the SD_CS/SD_MOSI/SD_MISO/SD_SCK pins of the 2.8" module, or any SPI micro-SD module
// 1 = SD_MMC: SDIO 1-bit, only for slots wired for SDIO
#define SD_USE_MMC 0

#if SD_USE_MMC
  #include <SD_MMC.h>
  #define SDFS SD_MMC
#else
  #include <SD.h>
  #include <SPI.h>
  #define SDFS SD
  SPIClass sdSpi(HSPI);   // TFT_eSPI uses the other SPI bus
#endif

// ---------------- Pins (change to match your wiring) ----------------
constexpr uint8_t PIN_BTN_NEXT = 4;
constexpr uint8_t PIN_BTN_OK   = 5;
constexpr uint8_t PIN_BL       = 7;    // module "LED" pin (backlight PWM)

// SD over SPI (module pins SD_CS / SD_MOSI / SD_MISO / SD_SCK)
constexpr int PIN_SD_CS   = 1;
constexpr int PIN_SD_MOSI = 2;
constexpr int PIN_SD_SCK  = 14;
constexpr int PIN_SD_MISO = 21;
// SD_MMC (only if SD_USE_MMC = 1)
constexpr int PIN_SD_CLK = 39;
constexpr int PIN_SD_CMD = 38;
constexpr int PIN_SD_D0  = 40;

// I2S amplifier / DAC
constexpr int PIN_I2S_BCLK = 15;
constexpr int PIN_I2S_LRC  = 16;
constexpr int PIN_I2S_DOUT = 17;

// ---------------- Settings ----------------
constexpr int      VIDEO_FPS   = 15;     // must match the fps you encoded with
constexpr uint32_t LONG_MS     = 700;
constexpr int      MAX_ENTRIES = 100;

// ---------------- Display ----------------
TFT_eSPI tft;
constexpr uint16_t COL_BG  = TFT_BLACK;
constexpr uint16_t COL_FG  = TFT_WHITE;
constexpr uint16_t COL_ACC = TFT_CYAN;
constexpr uint16_t COL_SEL = 0x3A9F;
constexpr uint16_t COL_ROW = 0x1082;
constexpr uint16_t COL_DIM = TFT_DARKGREY;

// ---------------- Saved settings ----------------
Preferences prefs;

// ---------------- Backlight ----------------
constexpr uint8_t BL_CH = 0;
const uint8_t BL_LEVELS[] = {255, 160, 80, 30};
constexpr int BL_COUNT = sizeof(BL_LEVELS) / sizeof(BL_LEVELS[0]);
uint8_t blIndex = 0;

void backlightSet(uint8_t v) { ledcWrite(BL_CH, v); }

// ---------------- Buttons (short + long press) ----------------
class Button {
 public:
  explicit Button(uint8_t pin) : pin_(pin) {}
  void begin() { pinMode(pin_, INPUT_PULLUP); }
  void update() {
    uint32_t now = millis();
    bool raw = digitalRead(pin_);
    if (raw != lastRaw_) { lastRaw_ = raw; lastChange_ = now; }
    if (now - lastChange_ > 30 && raw != stable_) {
      stable_ = raw;
      if (!stable_) { downAt_ = now; longFired_ = false; }   // pressed
      else if (!longFired_) shortEvt_ = true;                // released, no long
    }
    if (!stable_ && !longFired_ && now - downAt_ >= LONG_MS) {
      longFired_ = true;
      longEvt_ = true;
    }
  }
  bool pressed()     { bool e = shortEvt_; shortEvt_ = false; return e; }
  bool longPressed() { bool e = longEvt_;  longEvt_  = false; return e; }
  void clear()       { shortEvt_ = longEvt_ = false; }
 private:
  uint8_t pin_;
  bool lastRaw_ = true, stable_ = true, shortEvt_ = false, longEvt_ = false, longFired_ = false;
  uint32_t lastChange_ = 0, downAt_ = 0;
};

Button btnNext(PIN_BTN_NEXT);
Button btnOk(PIN_BTN_OK);

// ---------------- Audio (runs in its own task on core 0) ----------------
Audio audio;
SemaphoreHandle_t audioMux;
uint8_t volume = 9;            // 0..21
bool audioPaused = false;
uint32_t audioStartedAt = 0;

struct AudioLock {
  AudioLock()  { xSemaphoreTake(audioMux, portMAX_DELAY); }
  ~AudioLock() { xSemaphoreGive(audioMux); }
};

void audioTask(void*) {
  for (;;) {
    if (xSemaphoreTake(audioMux, portMAX_DELAY) == pdTRUE) {
      audio.loop();
      xSemaphoreGive(audioMux);
    }
    vTaskDelay(1);
  }
}

bool audioStart(const String& path) {
  AudioLock l;
  audioPaused = false;
  audioStartedAt = millis();
  return audio.connecttoFS(SDFS, path.c_str());
}
void audioStop() { AudioLock l; audio.stopSong(); audioPaused = false; }
void audioTogglePause() { AudioLock l; audio.pauseResume(); audioPaused = !audioPaused; }
bool audioRunning() { AudioLock l; return audio.isRunning(); }
void audioApplyVolume() { AudioLock l; audio.setVolume(volume); }
void audioTimes(uint32_t& cur, uint32_t& dur) {
  AudioLock l;
  cur = audio.getAudioCurrentTime();
  dur = audio.getAudioFileDuration();
}
void volumeStep() {
  volume = (volume >= 21) ? 3 : volume + 3;
  audioApplyVolume();
  prefs.putUChar("vol", volume);
}

// ---------------- SD + file browser ----------------
enum Kind : uint8_t { K_NONE, K_AUDIO, K_VIDEO };

struct Entry {
  char name[64];
  bool dir;
  Kind kind;
};

Entry entries[MAX_ENTRIES];
int entryCount = 0;
int cursorPos = 0;
int topIndex = 0;
String cwd = "/";
bool sdOk = false;

Kind kindOf(const char* n) {
  const char* e = strrchr(n, '.');
  if (!e) return K_NONE;
  String s(e + 1);
  s.toLowerCase();
  if (s == "mp3" || s == "wav" || s == "aac" || s == "m4a" || s == "flac") return K_AUDIO;
  if (s == "mjpeg" || s == "mjpg") return K_VIDEO;
  return K_NONE;
}

bool mountSd() {
#if SD_USE_MMC
  #ifdef SOC_SDMMC_USE_GPIO_MATRIX
  SD_MMC.setPins(PIN_SD_CLK, PIN_SD_CMD, PIN_SD_D0);
  #endif
  if (!SD_MMC.begin("/sdcard", true, false, 40000)) return false;
  return SD_MMC.cardType() != CARD_NONE;
#else
  sdSpi.begin(PIN_SD_SCK, PIN_SD_MISO, PIN_SD_MOSI, PIN_SD_CS);
  return SD.begin(PIN_SD_CS, sdSpi, 25000000);
#endif
}

String fullPath(const char* name) {
  return (cwd == "/") ? String("/") + name : cwd + "/" + name;
}

void scanDir() {
  entryCount = 0;
  File root = SDFS.open(cwd.c_str());
  if (!root || !root.isDirectory()) return;

  for (File f = root.openNextFile(); f && entryCount < MAX_ENTRIES; f = root.openNextFile()) {
    const char* full = f.name();
    const char* slash = strrchr(full, '/');
    const char* base = slash ? slash + 1 : full;
    bool isDir = f.isDirectory();

    if (base[0] == '.' || strlen(base) >= sizeof(Entry::name)) { f.close(); continue; }
    if (isDir && strcmp(base, "System Volume Information") == 0) { f.close(); continue; }
    Kind k = isDir ? K_NONE : kindOf(base);
    if (!isDir && k == K_NONE) { f.close(); continue; }

    Entry& e = entries[entryCount++];
    strlcpy(e.name, base, sizeof(e.name));
    e.dir = isDir;
    e.kind = k;
    f.close();
  }
  root.close();

  std::sort(entries, entries + entryCount, [](const Entry& a, const Entry& b) {
    if (a.dir != b.dir) return a.dir;
    return strcasecmp(a.name, b.name) < 0;
  });
}

int nextAudioIndex(int from) {
  for (int i = 1; i <= entryCount; i++) {
    int idx = (from + i) % entryCount;
    if (entries[idx].kind == K_AUDIO) return idx;
  }
  return -1;
}

// ---------------- Drawing helpers ----------------
void drawHeader(const char* title, int font = 4) {
  tft.fillRect(0, 0, tft.width(), 34, COL_ACC);
  tft.setTextColor(TFT_BLACK, COL_ACC);
  tft.setTextDatum(ML_DATUM);
  tft.drawString(title, 8, 17, font);
}

void drawFooter(const char* text) {
  tft.fillRect(0, tft.height() - 22, tft.width(), 22, 0x2104);
  tft.setTextColor(COL_DIM, 0x2104);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(text, tft.width() / 2, tft.height() - 11, 2);
}

void showMessage(const char* msg, uint16_t color = TFT_RED) {
  tft.fillScreen(COL_BG);
  tft.setTextColor(color, COL_BG);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(msg, tft.width() / 2, tft.height() / 2, 2);
  delay(1500);
}

String shorten(const char* s, size_t maxLen) {
  String t(s);
  if (t.length() <= maxLen) return t;
  return t.substring(0, maxLen - 2) + "..";
}

String mmss(uint32_t s) {
  char b[12];
  snprintf(b, sizeof(b), "%02u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
  return String(b);
}

// ---------------- Screens ----------------
enum Screen { SCR_HOME, SCR_BROWSER, SCR_PLAYER };
Screen screen = SCR_HOME;

const char* HOME_ITEMS[] = {"Browse SD card", "Brightness", "Reboot"};
constexpr int HOME_COUNT = 3;
int homeIndex = 0;

void drawHome() {
  tft.fillScreen(COL_BG);
  drawHeader("Media Player");
  for (int i = 0; i < HOME_COUNT; i++) {
    int y = 46 + i * 44;
    bool sel = (i == homeIndex);
    tft.fillRoundRect(10, y, tft.width() - 20, 38, 6, sel ? COL_SEL : COL_ROW);
    tft.setTextColor(COL_FG, sel ? COL_SEL : COL_ROW);
    tft.setTextDatum(ML_DATUM);
    tft.drawString(HOME_ITEMS[i], 22, y + 19, 4);
    if (i == 1) {
      char b[8];
      snprintf(b, sizeof(b), "%d%%", BL_LEVELS[blIndex] * 100 / 255);
      tft.setTextDatum(MR_DATUM);
      tft.drawString(b, tft.width() - 22, y + 19, 2);
    }
  }
  char f[40];
  if (sdOk) snprintf(f, sizeof(f), "SD: %.1f GB", (double)SDFS.cardSize() / (1024.0 * 1024.0 * 1024.0));
  else      snprintf(f, sizeof(f), "SD: not found");
  drawFooter(f);
}

constexpr int ROW_H = 30, LIST_Y = 38, VISIBLE = 8;

void drawBrowser() {
  tft.fillScreen(COL_BG);
  String title = cwd;
  if (title.length() > 28) title = ".." + title.substring(title.length() - 26);
  drawHeader(title.c_str(), 2);

  if (entryCount == 0) {
    tft.setTextColor(COL_DIM, COL_BG);
    tft.setTextDatum(MC_DATUM);
    tft.drawString("(empty)", tft.width() / 2, tft.height() / 2, 2);
  }

  if (cursorPos < topIndex) topIndex = cursorPos;
  if (cursorPos >= topIndex + VISIBLE) topIndex = cursorPos - VISIBLE + 1;

  for (int r = 0; r < VISIBLE; r++) {
    int i = topIndex + r;
    if (i >= entryCount) break;
    int y = LIST_Y + r * ROW_H;
    bool sel = (i == cursorPos);
    uint16_t bg = sel ? COL_SEL : COL_BG;
    tft.fillRect(0, y, tft.width(), ROW_H - 2, bg);
    uint16_t tag = entries[i].dir ? TFT_YELLOW : (entries[i].kind == K_AUDIO ? TFT_GREEN : TFT_MAGENTA);
    tft.fillRoundRect(8, y + 8, 10, 10, 2, tag);
    tft.setTextColor(COL_FG, bg);
    tft.setTextDatum(ML_DATUM);
    String n = shorten(entries[i].name, 26);
    if (entries[i].dir) n += "/";
    tft.drawString(n, 26, y + 13, 2);
  }
  drawFooter("NEXT:down OK:open  hold:up/back");
}

// ---------------- Audio player screen ----------------
int curTrack = -1;
uint32_t lastPlayerDraw = 0;

void drawPlayerStatic() {
  tft.fillScreen(COL_BG);
  drawHeader("Now Playing");
  tft.setTextColor(COL_FG, COL_BG);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(shorten(entries[curTrack].name, 28), tft.width() / 2, 100, 2);
  drawFooter("OK:pause NEXT:skip hold:back/vol");
}

void drawPlayerDynamic() {
  uint32_t cur = 0, dur = 0;
  audioTimes(cur, dur);

  const int bx = 20, by = 150, bw = tft.width() - 40, bh = 12;
  tft.drawRoundRect(bx, by, bw, bh, 4, COL_DIM);
  tft.fillRect(bx + 2, by + 2, bw - 4, bh - 4, COL_BG);
  int fill = dur ? (int)((uint64_t)min(cur, dur) * (bw - 4) / dur) : 0;
  tft.fillRect(bx + 2, by + 2, fill, bh - 4, COL_ACC);

  tft.setTextColor(COL_FG, COL_BG);
  tft.setTextDatum(MC_DATUM);
  tft.setTextPadding(tft.width() - 20);
  String t = mmss(cur) + " / " + mmss(dur);
  tft.drawString(t, tft.width() / 2, 185, 2);

  char s[40];
  snprintf(s, sizeof(s), "%s   Vol %u/21", audioPaused ? "Paused " : "Playing", volume);
  tft.drawString(s, tft.width() / 2, 215, 2);
  tft.setTextPadding(0);
}

bool startTrack(int idx) {
  curTrack = idx;
  String p = fullPath(entries[idx].name);
  if (!audioStart(p)) {
    showMessage("Cannot play file");
    return false;
  }
  audioApplyVolume();
  drawPlayerStatic();
  drawPlayerDynamic();
  lastPlayerDraw = millis();
  return true;
}

// ---------------- Video (raw MJPEG) ----------------
bool tftOutput(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
  if (y >= tft.height()) return false;
  tft.pushImage(x, y, w, h, bitmap);   // tft.setSwapBytes(true) is set in setup()
  return true;
}

void playVideo(const String& path) {
  File f = SDFS.open(path.c_str());
  if (!f) { showMessage("Cannot open video"); return; }

  const size_t FRAME_MAX = psramFound() ? 128 * 1024 : 48 * 1024;
  uint8_t* fb = (uint8_t*)(psramFound() ? ps_malloc(FRAME_MAX) : malloc(FRAME_MAX));
  if (!fb) { f.close(); showMessage("Out of memory"); return; }

  // Optional soundtrack with the same base name
  bool haveAudio = false;
  String base = path.substring(0, path.lastIndexOf('.'));
  const char* exts[] = {".mp3", ".wav", ".aac", ".m4a", ".flac"};
  for (const char* ext : exts) {
    if (SDFS.exists((base + ext).c_str())) {
      haveAudio = audioStart(base + ext);
      if (haveAudio) audioApplyVolume();
      break;
    }
  }

  tft.setRotation(1);   // landscape 320x240
  tft.fillScreen(TFT_BLACK);
  TJpgDec.setJpgScale(1);
  TJpgDec.setCallback(tftOutput);

  static uint8_t rbuf[4096];
  int rpos = 0, rlen = 0;
  uint8_t prev = 0;
  bool inFrame = false, firstFrame = true, paused = false, ended = false;
  size_t len = 0;
  int16_t offX = 0, offY = 0;
  const uint32_t frameMs = 1000 / VIDEO_FPS;
  uint32_t next = millis();

  btnNext.clear();
  btnOk.clear();

  while (!ended) {
    btnNext.update();
    btnOk.update();
    if (btnOk.longPressed()) break;
    if (btnOk.pressed()) {
      paused = !paused;
      if (haveAudio) audioTogglePause();
      if (!paused) next = millis();
    }
    if (btnNext.longPressed()) volumeStep();
    btnNext.pressed();   // discard

    if (paused) { delay(20); continue; }

    // ---- extract one JPEG frame from the stream ----
    bool got = false;
    while (!got) {
      if (rpos >= rlen) {
        rlen = f.read(rbuf, sizeof(rbuf));
        rpos = 0;
        if (rlen <= 0) { ended = true; break; }
      }
      uint8_t b = rbuf[rpos++];
      if (!inFrame) {
        if (prev == 0xFF && b == 0xD8) {
          inFrame = true;
          fb[0] = 0xFF; fb[1] = 0xD8;
          len = 2;
        }
      } else {
        if (len < FRAME_MAX) {
          fb[len++] = b;
        } else {            // frame too big -> drop and resync
          inFrame = false;
          len = 0;
        }
        if (inFrame && prev == 0xFF && b == 0xD9) { got = true; inFrame = false; }
      }
      prev = b;
    }
    if (!got) break;

    // ---- decode + draw ----
    if (firstFrame) {
      uint16_t w = 0, h = 0;
      TJpgDec.getJpgSize(&w, &h, fb, len);
      uint8_t sc = 1;
      while (((w / sc) > tft.width() || (h / sc) > tft.height()) && sc < 8) sc <<= 1;
      TJpgDec.setJpgScale(sc);
      w /= sc; h /= sc;
      offX = max(0, ((int)tft.width() - (int)w) / 2);
      offY = max(0, ((int)tft.height() - (int)h) / 2);
      firstFrame = false;
    }
    TJpgDec.drawJpg(offX, offY, fb, len);

    // ---- frame pacing ----
    next += frameMs;
    int32_t wait = (int32_t)(next - millis());
    if (wait > 0) delay(wait);
    else if (wait < -200) next = millis();   // too far behind, resync
  }

  f.close();
  free(fb);
  if (haveAudio) audioStop();
  TJpgDec.setJpgScale(1);
  tft.setRotation(0);
  btnNext.clear();
  btnOk.clear();
}

// ---------------- Navigation actions ----------------
void browserOpen() {
  if (entryCount == 0) return;
  Entry& e = entries[cursorPos];
  if (e.dir) {
    cwd = fullPath(e.name);
    scanDir();
    cursorPos = topIndex = 0;
    drawBrowser();
  } else if (e.kind == K_AUDIO) {
    if (startTrack(cursorPos)) screen = SCR_PLAYER;
    else drawBrowser();
  } else if (e.kind == K_VIDEO) {
    playVideo(fullPath(e.name));
    drawBrowser();
  }
}

void browserUp() {
  if (cwd == "/") { screen = SCR_HOME; drawHome(); return; }
  int i = cwd.lastIndexOf('/');
  String from = cwd.substring(i + 1);
  cwd = (i <= 0) ? "/" : cwd.substring(0, i);
  scanDir();
  cursorPos = topIndex = 0;
  for (int k = 0; k < entryCount; k++)
    if (entries[k].dir && from == entries[k].name) { cursorPos = k; break; }
  drawBrowser();
}

void homeSelect() {
  switch (homeIndex) {
    case 0:
      if (!sdOk) sdOk = mountSd();
      if (!sdOk) { showMessage("No SD card found"); drawHome(); break; }
      cwd = "/";
      scanDir();
      cursorPos = topIndex = 0;
      screen = SCR_BROWSER;
      drawBrowser();
      break;
    case 1:
      blIndex = (blIndex + 1) % BL_COUNT;
      backlightSet(BL_LEVELS[blIndex]);
      prefs.putUChar("bl", blIndex);
      drawHome();
      break;
    case 2:
      showMessage("Rebooting...", TFT_WHITE);
      ESP.restart();
      break;
  }
}

// ---------------- Arduino entry points ----------------
void setup() {
  Serial.begin(115200);
  btnNext.begin();
  btnOk.begin();

  prefs.begin("media", false);
  volume = min<uint8_t>(prefs.getUChar("vol", 9), 21);
  blIndex = prefs.getUChar("bl", 0) % BL_COUNT;

  ledcSetup(BL_CH, 5000, 8);
  ledcAttachPin(PIN_BL, BL_CH);
  backlightSet(BL_LEVELS[blIndex]);

  tft.init();
  tft.setRotation(0);
  tft.setSwapBytes(true);
  tft.fillScreen(COL_BG);
  tft.setTextColor(COL_ACC, COL_BG);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("ESP32-S3 Media", tft.width() / 2, tft.height() / 2, 4);

  sdOk = mountSd();
  Serial.println(sdOk ? "SD mounted" : "SD mount failed");

  audioMux = xSemaphoreCreateMutex();
  audio.setPinout(PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DOUT);
  audio.setVolume(volume);
  xTaskCreatePinnedToCore(audioTask, "audio", 10240, nullptr, 3, nullptr, 0);

  delay(800);
  drawHome();
}

void loop() {
  btnNext.update();
  btnOk.update();

  switch (screen) {
    case SCR_HOME:
      if (btnNext.pressed()) { homeIndex = (homeIndex + 1) % HOME_COUNT; drawHome(); }
      if (btnOk.pressed()) homeSelect();
      btnNext.longPressed();
      btnOk.longPressed();
      break;

    case SCR_BROWSER:
      if (btnNext.pressed() && entryCount) { cursorPos = (cursorPos + 1) % entryCount; drawBrowser(); }
      if (btnNext.longPressed() && entryCount) { cursorPos = (cursorPos + entryCount - 1) % entryCount; drawBrowser(); }
      if (btnOk.pressed()) browserOpen();
      if (btnOk.longPressed()) browserUp();
      break;

    case SCR_PLAYER: {
      if (btnOk.pressed()) { audioTogglePause(); drawPlayerDynamic(); }
      if (btnOk.longPressed()) {
        audioStop();
        cursorPos = curTrack;
        screen = SCR_BROWSER;
        drawBrowser();
        break;
      }
      if (btnNext.pressed()) {
        int n = nextAudioIndex(curTrack);
        if (n >= 0) startTrack(n);
      }
      if (btnNext.longPressed()) { volumeStep(); drawPlayerDynamic(); }

      // auto-advance when the song ends
      if (!audioPaused && millis() - audioStartedAt > 1500 && !audioRunning()) {
        int n = nextAudioIndex(curTrack);
        if (n >= 0) startTrack(n);
      }
      if (millis() - lastPlayerDraw >= 500) {
        lastPlayerDraw = millis();
        drawPlayerDynamic();
      }
      break;
    }
  }
  delay(5);
}
