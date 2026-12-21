// tokenbox display firmware
// Shows Claude Code / Codex / OpenCode usage pushed by `tokenbox run` over USB.
//
// Protocol (newline-delimited JSON over USB CDC):
//   host -> device  {"t":"usage","now":<epoch>,"tz":<offset s>,"tools":[...]}
//   device -> host  {"t":"hello"} on boot / while waiting, {"t":"req"} on refresh tap
//
// Touch: tap a card for details, tap anywhere on the detail page to go back.
// BOOT button cycles brightness. The screen dims when idle and the content
// drifts by a few pixels to limit AMOLED burn-in.
#include <Arduino.h>
#include <Wire.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include "Arduino_GFX_Library.h"
#include "TouchDrvCSTXXX.hpp"
#include "SensorQMI8658.hpp"
#include "qr_code.h"
#include "ble_link.h"
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

// Bump when a release needs the display flashed again: hosts offer the new
// image to displays that report a lower number (see scripts/firmware_manifest.py).
#ifndef FW_VERSION
#define FW_VERSION 3
#endif

// A new image from an over-the-air update stays on probation until it has run
// well for a while (see loop); a crash before that boots the previous image.
extern "C" bool verifyRollbackLater() { return true; }
#define XPOWERS_CHIP_AXP2101
#include "XPowersLib.h"

// ---- board pins (Waveshare pin_config.h) ----
#define LCD_SDIO0 4
#define LCD_SDIO1 5
#define LCD_SDIO2 6
#define LCD_SDIO3 7
#define LCD_SCLK 38
#define LCD_RESET 39
#define LCD_CS 12
#define LCD_W 480
#define LCD_H 480
#define IIC_SDA 15
#define IIC_SCL 14
#define TP_INT 11
#define TP_RST 40
#define BTN_BOOT 0
#define BTN_KEY 18

Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
Arduino_CO5300 *panel = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_W, LCD_H, 0, 0, 0, 0);
// Two framebuffers (PSRAM): core 1 draws into one while core 0 pushes the
// other to the panel, so drawing and the ~45 ms QSPI transfer overlap.
Arduino_Canvas *canvases[2] = {new Arduino_Canvas(LCD_W, LCD_H, panel), new Arduino_Canvas(LCD_W, LCD_H, panel)};
Arduino_Canvas *gfx = canvases[0];  // current draw target
QueueHandle_t flushQ;
SemaphoreHandle_t bufFree[2];
SemaphoreHandle_t i2cMux;  // protects shared Wire I2C bus across imuTask & loopTask
volatile int pendingBright = -1;  // applied by the flush task (it owns the bus)
int drawIdx = 0;
TouchDrvCST92xx touch;
bool touchOk = false;
SensorQMI8658 imu;
bool imuOk = false;
volatile float lastG = 0;  // latest |accel| in g (diagnostics)
XPowersAXP2101 pmu;
bool pmuOk = false;
volatile uint32_t moveCount = 0;
volatile float maxDev = 0;

// ---- colours ----
static inline uint16_t rgb(uint32_t hex) {
  return ((hex >> 8) & 0xF800) | ((hex >> 5) & 0x07E0) | ((hex >> 3) & 0x001F);
}
const uint16_t C_BG = 0x0000;
const uint16_t C_CARD = rgb(0x111214);
const uint16_t C_TRACK = rgb(0x2A2C30);
const uint16_t C_TEXT = rgb(0xF2F2F2);
const uint16_t C_DIM = rgb(0x8A8F98);
const uint16_t C_FAINT = rgb(0x4A4E55);
const uint16_t C_OK = rgb(0x4CC38A);
const uint16_t C_WARN = rgb(0xE8B04A);
const uint16_t C_BAD = rgb(0xE5534B);

static uint16_t toolColour(const char *id) {
  if (!strcmp(id, "claude")) return rgb(0xD97757);
  if (!strcmp(id, "codex")) return rgb(0x7FA8F5);
  if (!strcmp(id, "antigravity")) return rgb(0x38D9A9);
  if (!strcmp(id, "opencode")) return rgb(0xF2C14E);
  return C_TEXT;
}

// ---- data model ----
struct Sum {
  uint64_t in = 0, out = 0, cr = 0, cw = 0;
  uint32_t n = 0;
  uint64_t fresh() const { return in + out + cw; }
};
struct Limit {
  char label[8] = "";
  float pct = 0;
  uint32_t reset = 0;
};
struct Tool {
  char id[16] = "", name[20] = "", model[24] = "";
  bool ok = false;
  Sum h5, today, d7;
  uint32_t hist[24] = {0};
  Limit lim[3];
  int nlim = 0;
  uint32_t last = 0;
};

const int MAX_TOOLS = 4;
Tool tools[MAX_TOOLS];
int ntools = 0;
uint32_t hostNow = 0, hostNowAtMs = 0, lastRxMs = 0;
int32_t tzOff = 0;
bool haveData = false;

enum Page { TOOL, DETAIL };
Page page = TOOL;
int cur = 0;  // index of the tool on screen
uint32_t pageSinceMs = 0;
uint32_t lastManualSwipeMs = 0, lastAutoSwitchMs = 0;

const uint8_t BRIGHT_LEVELS[] = {255, 180, 110, 50};
int brightIdx = 1;
uint8_t curBright = 0;
uint32_t lastActivityMs = 0;
uint64_t lastTotal = 0;
int driftX = 0, driftY = 0;
int16_t slideX = 0;  // page-switch animation offset
uint32_t lastDriftMs = 0;
bool dirty = true;
bool screenOff = false;  // panel off after OFF_MS idle

static uint32_t nowEpoch() { return hostNow ? hostNow + (millis() - hostNowAtMs) / 1000 : 0; }

// ---- formatting ----
static void fmtTokens(uint64_t v, char *buf, size_t n) {
  if (v < 1000) snprintf(buf, n, "%u", (unsigned)v);
  else if (v < 10000) snprintf(buf, n, "%.1fk", v / 1e3);
  else if (v < 1000000) snprintf(buf, n, "%uk", (unsigned)(v / 1000));
  else if (v < 10000000) snprintf(buf, n, "%.2fM", v / 1e6);
  else if (v < 1000000000) snprintf(buf, n, "%.1fM", v / 1e6);
  else snprintf(buf, n, "%.2fB", v / 1e9);
}

static void fmtHeroTokens(uint64_t v, char *buf, size_t n) {
  if (v == 0) snprintf(buf, n, "0");
  else if (v < 1000) snprintf(buf, n, "%u", (unsigned)v);
  else if (v < 1000000000ULL) snprintf(buf, n, "%.3fM", v / 1e6);
  else snprintf(buf, n, "%.3fB", v / 1e9);
}

static void fmtDuration(int32_t s, char *buf, size_t n) {
  if (s <= 0) { snprintf(buf, n, "now"); return; }
  if (s < 3600) snprintf(buf, n, "%dm", (int)(s / 60));
  else if (s < 86400) snprintf(buf, n, "%dh%02dm", (int)(s / 3600), (int)(s % 3600 / 60));
  else snprintf(buf, n, "%dd%dh", (int)(s / 86400), (int)(s % 86400 / 3600));
}

static void fmtAgo(uint32_t ts, char *buf, size_t n) {
  uint32_t now = nowEpoch();
  if (!ts || !now) { snprintf(buf, n, "-"); return; }
  int32_t d = now > ts ? now - ts : 0;
  if (d < 60) snprintf(buf, n, "just now");
  else { char t[16]; fmtDuration(d, t, sizeof t); snprintf(buf, n, "%s ago", t); }
}

// ---- drawing helpers (all coordinates go through the burn-in drift) ----
static int16_t shakeOffX(), shakeOffY();
static int16_t X(int16_t x) { return x + driftX + slideX + shakeOffX(); }
static int16_t Y(int16_t y) { return y + driftY + shakeOffY(); }

static int16_t textW(const char *s) {
  int16_t x1, y1;
  uint16_t w, h;
  gfx->getTextBounds(s, 0, 100, &x1, &y1, &w, &h);
  return w;
}

static void text(int16_t x, int16_t y, const char *s, const uint8_t *font, uint16_t c, int align = 0) {
  gfx->setFont(font);
  gfx->setTextColor(c);
  if (align) {
    int16_t w = textW(s);
    x -= (align > 0) ? w : w / 2;  // align: 1 = right, -1 = centre
  }
  gfx->setCursor(X(x), Y(y));
  gfx->print(s);
}

static uint16_t pctColour(float p) { return p < 50 ? C_OK : p < 80 ? C_WARN : C_BAD; }

static void bar(int16_t x, int16_t y, int16_t w, int16_t h, float pct, uint16_t c) {
  gfx->fillRoundRect(X(x), Y(y), w, h, h / 2, C_TRACK);
  int16_t fw = constrain((int)(w * pct / 100.0f), 0, w);
  if (fw > 0) gfx->fillRoundRect(X(x), Y(y), max<int16_t>(fw, h), h, h / 2, c);
}

static void sparkline(int16_t x, int16_t y, int16_t w, int16_t h, const uint32_t *hist, uint16_t c) {
  uint32_t mx = 1;
  for (int i = 0; i < 24; i++) mx = max(mx, hist[i]);
  int16_t bw = w / 24;
  for (int i = 0; i < 24; i++) {
    int16_t bh = hist[i] ? max<int16_t>(2, (int)((uint64_t)hist[i] * h / mx)) : 1;
    gfx->fillRect(X(x + i * bw), Y(y + h - bh), bw - 2, bh, hist[i] ? c : C_TRACK);
  }
}

// ---- animation ----
// The host only knows totals per finished response, so a jump of N tokens is
// played back as a stream: the counter ticks up in small steps over ~2.5 s,
// each step throws off a "+N" that flies away, and the page shakes with the
// flow rate.
struct Anim {
  char id[16] = "";
  double shown = 0;     // value currently displayed for "today"
  uint64_t target = 0;  // latest value from the host
  double burst = 0;     // gap to cover when the latest data arrived
  float flow = 0;       // tokens/s of the most recent step (drives shake)
  uint32_t lastStepMs = 0;
  float energy = 0;  // 0..1, drives shake / glow / dot pulse
  bool init = false;
};
Anim anims[MAX_TOOLS];

static Anim &animFor(const char *id) {
  for (Anim &a : anims)
    if (a.init && !strcmp(a.id, id)) return a;
  for (Anim &a : anims)
    if (!a.init) {
      strncpy(a.id, id, sizeof a.id - 1);
      a.id[sizeof a.id - 1] = 0;
      return a;
    }
  return anims[0];
}

// Ease-out playback: every STEP_MS the counter covers EASE_K of the remaining
// gap (fast at first, slowing as it closes in), but at least MIN_STEP_FRAC of
// the burst so the tail does not crawl. ~2 s for any burst size.
static const uint32_t STEP_MS = 60;
static const double EASE_K = 0.09, MIN_STEP_FRAC = 0.012;

static void animSetTarget(const char *id, uint64_t target) {
  Anim &a = animFor(id);
  if (!a.init || target < a.shown || target - a.shown > 50e6) {
    a.shown = target;  // first data, day rollover or huge catch-up: no animation
  } else if (target > a.target) {
    a.burst = target - a.shown;  // a new burst restarts the curve from fast
    a.lastStepMs = millis() - STEP_MS;  // start right away
  }
  a.init = true;
  a.target = target;
}

static uint64_t animShown(const char *id, uint64_t fallback) {
  for (Anim &a : anims)
    if (a.init && !strcmp(a.id, id)) return (uint64_t)a.shown;
  return fallback;
}
static float animEnergy(const char *id) {
  for (Anim &a : anims)
    if (a.init && !strcmp(a.id, id)) return a.energy;
  return 0;
}

struct Particle {
  float x, y, vx, vy;  // px, px/ms
  uint32_t born = 0, life = 0;
  char txt[12];
  uint16_t colour;
  const uint8_t *font;
  bool alive = false;
};
Particle parts[48];
float shakeEnergy = 0;  // energy of the tool on screen
int16_t shakeX = 0, shakeY = 0;

static void spawnParticle(uint64_t step, uint16_t colour) {
  Particle *p = nullptr;
  uint32_t oldest = UINT32_MAX;
  for (Particle &q : parts) {
    if (!q.alive) { p = &q; break; }
    if (q.born < oldest) { oldest = q.born; p = &q; }  // recycle the oldest
  }
  char n[10];
  fmtTokens(step, n, sizeof n);
  snprintf(p->txt, sizeof p->txt, "+%s", n);
  p->x = 240 + random(-90, 91);
  p->y = 176 + random(-20, 21);
  float ang = random(-60, 61) * DEG_TO_RAD;  // mostly upwards
  float spd = 0.10f + random(0, 100) / 1000.0f;
  p->vx = sinf(ang) * spd * 1.6f;
  p->vy = -cosf(ang) * spd;
  p->born = millis();
  p->life = 700 + random(0, 500);
  p->colour = colour;
  p->font = step >= 10000 ? u8g2_font_helvB24_tr : step >= 1000 ? u8g2_font_helvB18_tr : u8g2_font_helvB14_tr;
  p->alive = true;
}

static uint16_t fade(uint16_t c, float k) {  // k = 1 full colour, 0 black
  k = constrain(k, 0.0f, 1.0f);
  uint8_t r = ((c >> 11) & 0x1F) * k, g = ((c >> 5) & 0x3F) * k, b = (c & 0x1F) * k;
  return (r << 11) | (g << 5) | b;
}

static uint16_t mix(uint16_t a, uint16_t b, float k) {  // k = 0 -> a, 1 -> b
  uint8_t r = ((a >> 11) & 0x1F) * (1 - k) + ((b >> 11) & 0x1F) * k;
  uint8_t g = ((a >> 5) & 0x3F) * (1 - k) + ((b >> 5) & 0x3F) * k;
  uint8_t bl = (a & 0x1F) * (1 - k) + (b & 0x1F) * k;
  return (r << 11) | (g << 5) | bl;
}

namespace audio { static void setTool(const char *toolId); }
namespace coins { static void spawnForTokens(uint64_t stepTokens); }

// Advance counters, particles and shake. Returns true while anything moves.
static bool animStep(uint32_t dtMs) {
  bool busy = false;
  uint32_t now = millis();
  for (int i = 0; i < MAX_TOOLS; i++) {
    Anim &a = anims[i];
    if (!a.init) continue;
    if (a.shown < a.target && now - a.lastStepMs >= STEP_MS) {
      uint32_t el = now - a.lastStepMs;
      a.lastStepMs = now;
      double rem = a.target - a.shown;
      double minStep = max(1.0, a.burst * MIN_STEP_FRAC);
      // ease out, with a little jitter so it looks like a real stream
      double step = max(minStep, rem * EASE_K * (0.7 + random(0, 600) / 1000.0));
      if (rem - step < minStep) step = rem;  // finish instead of a crawling tail
      step = floor(min(step, rem) + 0.5);
      if (step < 1) step = rem;
      a.shown += step;
      a.flow = step * 1000.0 / max<uint32_t>(el, 1);
      a.energy = max(a.energy, min(1.0f, 0.25f + a.flow / 20000.0f));
      bool onScreen = page == TOOL && cur < ntools && !strcmp(tools[cur].id, a.id);
      if (onScreen) {
        audio::setTool(a.id);
        // more labels while the gap is large: 3 at the start, 1 near the end
        int n = 1 + (int)min(2.0, 3.0 * rem / max(a.burst, 1.0));
        uint64_t each = (uint64_t)step / n;
        for (int k = 0; k < n; k++)
          spawnParticle(k == n - 1 ? (uint64_t)step - each * (n - 1) : each, toolColour(a.id));
        coins::spawnForTokens((uint64_t)step);
      }
      if (a.shown >= a.target) {
        a.shown = a.target;
        a.flow = 0;
      }
    }
    if (a.shown < a.target) busy = true;
    a.energy *= powf(0.996f, dtMs);  // ~1/e in 250 ms
    if (a.energy > 0.01f) busy = true;
    else a.energy = 0;
  }
  for (Particle &p : parts) {
    if (!p.alive) continue;
    if (now - p.born >= p.life) { p.alive = false; continue; }
    p.x += p.vx * dtMs;
    p.y += p.vy * dtMs;
    p.vy += 0.00002f * dtMs;  // a little drag back down
    busy = true;
  }
  // Shake strength follows the token rate of the tool on screen:
  // ~1 px per SHAKE_TOK_PER_PX tokens/s, capped at SHAKE_MAX_PX.
  const float SHAKE_TOK_PER_PX = 1500, SHAKE_MAX_PX = 10;
  float want = 0;
  if (ntools && page == TOOL)
    for (Anim &a : anims)
      if (a.init && !strcmp(a.id, tools[cur].id) && a.shown < a.target)
        want = min(SHAKE_MAX_PX, a.flow / SHAKE_TOK_PER_PX);  // current step, not the burst
  // jump up instantly, settle smoothly (~150 ms)
  shakeEnergy = max(want, shakeEnergy * powf(0.993f, dtMs));
  if (shakeEnergy < 0.3f) shakeEnergy = 0;
  else busy = true;
  float amp = shakeEnergy;
  shakeX = amp ? (int)roundf((random(-1000, 1001) / 1000.0f) * amp) : 0;
  shakeY = amp ? (int)roundf((random(-1000, 1001) / 1000.0f) * amp) : 0;
  return busy;
}

static void drawParticles() {
  uint32_t now = millis();
  for (Particle &p : parts) {
    if (!p.alive) continue;
    // `now` can be a little later than the animStep that last checked this
    // particle, so age may pass 1: skip it rather than draw with a negative
    // fade (which wraps to a random bright colour for one frame).
    float age = (now - p.born) / (float)p.life;
    if (age >= 1.0f) continue;
    float k = age < 0.15f ? 1.0f : constrain(1.0f - (age - 0.15f) / 0.85f, 0.0f, 1.0f);
    text((int16_t)p.x, (int16_t)p.y, p.txt, p.font, fade(mix(C_TEXT, p.colour, min(1.0f, age * 3)), k), -1);
  }
}

static int16_t shakeOffX() { return shakeX; }
static int16_t shakeOffY() { return shakeY; }

// ---- pages ----
// The panel has rounded corners: keep content inside x/y 40..440 near the
// top and bottom edges; the middle rows can use a little more width.
static const int16_t L = 44, R = 436, CX = 240;

#include "audio.h"
#include "christmas.h"
#include "coins.h"

// Host is "online" until it says bye (service stop / shutdown) or misses
// 2.5 heartbeats (it sends at least every 10 s).
bool hostBye = false;
// USB link to the computer (start-of-frame packets seen). Lets the display go
// offline the moment the cable is pulled (it has a battery) instead of
// waiting for the heartbeat timeout.
bool usbPlugged = true;
bool vbusPresent = true;  // USB power (from the PMU, refreshed by pollPower)
int batteryPct = -1;      // -1: no battery / unknown
bool charging = false;
// A host on the USB cable takes priority over Bluetooth.
uint32_t usbRxMs = 0;  // last line from a USB host; 0 = none, or it said bye
static bool usbHostActive() { return usbPlugged && usbRxMs && millis() - usbRxMs < 25000; }
uint32_t offlineSinceMs = 0;  // 0 while a host is online

// Send one message line to the host on whichever links are up.
static void emit(const char *fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg - 1, fmt, ap);
  va_end(ap);
  strcat(msg, "\n");
  Serial.print(msg);
  Serial.flush();  // otherwise a reply can sit in the USB buffer until the next message
  ble::send(msg);
}
static bool hostOnline() { return haveData && (usbPlugged || ble::linked) && !hostBye && millis() - lastRxMs < 25000; }

static void drawClock(int16_t y) {
  uint32_t now = nowEpoch();
  if (haveData && !hostOnline()) {  // replace the clock with an offline banner
    char ago[16], msg[48];
    fmtDuration((millis() - lastRxMs) / 1000, ago, sizeof ago);
    snprintf(msg, sizeof msg, "host offline  -  data from %s ago", (millis() - lastRxMs) < 60000 ? "<1m" : ago);
    gfx->setFont(u8g2_font_helvB12_tr);
    int16_t w = textW(msg);
    gfx->fillRoundRect(X(CX - w / 2 - 26), Y(y - 18), w + 40, 26, 13, rgb(0x3A1412));
    gfx->fillCircle(X(CX - w / 2 - 10), Y(y - 5), 5, C_BAD);
    text(CX + 8, y, msg, u8g2_font_helvB12_tr, rgb(0xF0A49E), -1);
    return;
  }
  uint16_t dot = hostOnline() ? C_OK : C_BAD;
  char buf[16] = "--:--";
  if (now) {
    time_t lt = (time_t)(now + tzOff);
    struct tm tmv;
    gmtime_r(&lt, &tmv);
    snprintf(buf, sizeof buf, "%02d:%02d", tmv.tm_hour, tmv.tm_min);
  }
  gfx->setFont(u8g2_font_helvB12_tr);
  int16_t w = textW(buf);
  text(CX - 7, y, buf, u8g2_font_helvB12_tr, C_DIM, -1);
  gfx->fillCircle(X(CX - 7 + w / 2 + 12), Y(y - 6), 4, dot);
}

// Page indicator: fixed in place (it does not slide or shake with the page);
// on a swipe the highlight glides to the new slot and changes colour.
int dotFrom = 0;      // slot the highlight is leaving
float dotT = 1.0f;    // 0 = at dotFrom, 1 = at cur

static void drawDots(int16_t y) {
  if (ntools < 2) return;
  const int16_t gap = 22, x0 = CX - (ntools - 1) * gap / 2;
  y += driftY;  // burn-in drift only
  for (int i = 0; i < ntools; i++) {
    float e = animEnergy(tools[i].id);
    uint16_t c = e > 0.05f && i != cur ? fade(toolColour(tools[i].id), 0.4f + e * 0.6f) : C_FAINT;
    gfx->fillCircle(x0 + i * gap + driftX, y, 3 + (i != cur ? (int)(e * 3) : 0), c);
  }
  int from = constrain(dotFrom, 0, ntools - 1);
  float t = dotT * dotT * (3 - 2 * dotT);  // ease in-out
  int16_t hx = x0 + gap * (from + (cur - from) * t) + driftX;
  uint16_t hc = mix(toolColour(tools[from].id), toolColour(tools[cur].id), t);
  gfx->fillRoundRect(hx - 10, y - 4, 20, 8, 4, hc);
}

static void drawTitle(const Tool &t, int16_t y) {
  uint16_t tc = toolColour(t.id);
  gfx->setFont(u8g2_font_helvB24_tr);
  int16_t w = textW(t.name);
  gfx->fillCircle(X(CX - w / 2 - 6), Y(y - 10), 7, tc);
  text(CX + 10, y, t.name, u8g2_font_helvB24_tr, C_TEXT, -1);
}

static void drawWaiting() {
  drawClock(52);
  text(CX, 230, haveData ? "no tools found" : "waiting for host...", u8g2_font_helvB18_tr, C_DIM, -1);
  text(CX, 264, haveData ? "no Claude / Codex / Antigravity data" : "run:  tokenbox run", u8g2_font_helvR14_tr,
       C_FAINT, -1);
}

// Shown when no host is around: a QR code linking to the project, so a fresh
// board (or one plugged into another machine) explains how to get going.
static const uint32_t QR_AFTER_OFFLINE_MS = 15UL * 1000;  // long enough to switch links
bool qrRequested = false;  // shaken while offline: show the QR right away
static bool showQrPage() {
  return !haveData ||
         (!hostOnline() && (qrRequested || (offlineSinceMs && millis() - offlineSinceMs > QR_AFTER_OFFLINE_MS)));
}

static void drawQrPage() {
  if (haveData) drawClock(40);  // "host offline - data from ..." pill
  else text(CX, 52, "waiting for host", u8g2_font_helvB18_tr, C_TEXT, -1);
  char hint[64];
  snprintf(hint, sizeof hint, "install the host app  -  %s", ble::name);
  text(CX, haveData ? 74 : 80, hint, u8g2_font_helvR12_tr, C_DIM, -1);

  const int16_t m = 7, quiet = 3;  // px per module, quiet-zone modules
  const int16_t side = (QR_SIZE + 2 * quiet) * m;
  const int16_t x0 = CX - side / 2, y0 = 96;
  gfx->fillRoundRect(X(x0), Y(y0), side, side, 10, RGB565_WHITE);
  for (int y = 0; y < QR_SIZE; y++)
    for (int x = 0; x < QR_SIZE; x++)
      if (QR_BITS[y * QR_ROW_BYTES + x / 8] & (0x80 >> (x % 8)))
        gfx->fillRect(X(x0 + (quiet + x) * m), Y(y0 + (quiet + y) * m), m, m, RGB565_BLACK);

  text(CX, y0 + side + 34, QR_LABEL, u8g2_font_helvB14_tr, C_TEXT, -1);
  text(CX, y0 + side + 58, "then: tokenbox service install", u8g2_font_helvR12_tr, C_DIM, -1);
}

static void drawToolPage() {
  const Tool &t = tools[cur];
  uint16_t tc = toolColour(t.id);
  char buf[48], a[16], b[16];
  uint32_t now = nowEpoch();

  drawClock(52);
  drawTitle(t, 104);
  if (t.model[0]) text(CX, 132, t.model, u8g2_font_helvR14_tr, C_DIM, -1);

  // hero: tokens today (in M with 3 decimal places so 1k increments tick visibly)
  uint64_t shown = animShown(t.id, t.today.fresh());
  uint64_t lag = t.today.fresh() > shown ? t.today.fresh() - shown : 0;  // not yet played back
  float e = animEnergy(t.id);
  fmtHeroTokens(shown, buf, sizeof buf);
  text(CX, 216, buf, u8g2_font_logisoso58_tr, !hostOnline() ? C_DIM : shown ? mix(C_TEXT, tc, min(1.0f, e * 1.5f)) : C_FAINT, -1);
  text(CX, 244, "tokens today", u8g2_font_helvR14_tr, C_DIM, -1);
  fmtHeroTokens(t.h5.fresh() - min(lag, t.h5.fresh()), a, sizeof a);
  fmtHeroTokens(t.d7.fresh() - min(lag, t.d7.fresh()), b, sizeof b);
  snprintf(buf, sizeof buf, "5h  %s      7d  %s", a, b);
  text(CX, 276, buf, u8g2_font_helvB14_tr, C_TEXT, -1);

  // plan limits
  const int16_t lx = 40, lw = 400;
  if (t.nlim == 0) {
    text(CX, 322, "no plan limit data", u8g2_font_helvR12_tr, C_FAINT, -1);
  }
  for (int k = 0; k < min(t.nlim, 2); k++) {
    const Limit &l = t.lim[k];
    int16_t ly = 296 + k * 38;
    snprintf(buf, sizeof buf, "%s  %.0f%%", l.label, l.pct);
    text(lx, ly + 14, buf, u8g2_font_helvB12_tr, C_TEXT);
    if (l.reset && now) {
      char d[16];
      fmtDuration((int32_t)l.reset - (int32_t)now, d, sizeof d);
      snprintf(a, sizeof a, "resets %s", d);
      text(lx + lw, ly + 14, a, u8g2_font_helvR12_tr, C_DIM, 1);
    }
    bar(lx, ly + 20, lw, 10, l.pct, pctColour(l.pct));
  }

  // last 24h
  sparkline(60, 380, 360, 40, t.hist, tc);
  drawDots(452);
  coins::draw();
  drawParticles();
}

static void drawDetail() {
  const Tool &t = tools[cur];
  uint16_t tc = toolColour(t.id);
  char buf[48], a[16];
  uint32_t now = nowEpoch();

  if (!hostOnline()) drawClock(34);
  drawTitle(t, 66);
  if (t.model[0]) text(CX, 92, t.model, u8g2_font_helvR12_tr, C_DIM, -1);

  // table: rows = windows, cols = input/output/cache rd/cache wr/requests
  const int16_t cx[] = {178, 244, 316, 388, 444};
  const char *hdr[] = {"in", "out", "c.read", "c.write", "reqs"};
  for (int c = 0; c < 5; c++) text(cx[c], 128, hdr[c], u8g2_font_helvR12_tr, C_DIM, 1);
  const Sum *rows[] = {&t.h5, &t.today, &t.d7};
  const char *rn[] = {"5 hours", "today", "7 days"};
  for (int r = 0; r < 3; r++) {
    int16_t y = 158 + r * 30;
    text(36, y, rn[r], u8g2_font_helvB14_tr, C_TEXT);
    uint64_t v[] = {rows[r]->in, rows[r]->out, rows[r]->cr, rows[r]->cw, rows[r]->n};
    for (int c = 0; c < 5; c++) {
      fmtTokens(v[c], a, sizeof a);
      text(cx[c], y, a, u8g2_font_helvR14_tr, C_TEXT, 1);
    }
  }

  // limits with reset times
  int16_t y = 236;
  if (t.nlim == 0) {
    text(CX, y + 16, !strcmp(t.id, "claude") ? "no limit data: set up tokenbox statusline" : "no limit data",
         u8g2_font_helvR12_tr, C_FAINT, -1);
    y += 34;
  }
  for (int k = 0; k < min(t.nlim, 2); k++) {
    const Limit &l = t.lim[k];
    snprintf(buf, sizeof buf, "%s limit  %.1f%%", l.label, l.pct);
    text(40, y + 16, buf, u8g2_font_helvB14_tr, C_TEXT);
    if (l.reset && now) {
      char d[16];
      fmtDuration((int32_t)l.reset - (int32_t)now, d, sizeof d);
      snprintf(buf, sizeof buf, "resets in %s", d);
      text(440, y + 16, buf, u8g2_font_helvR12_tr, C_DIM, 1);
    }
    bar(40, y + 24, 400, 10, l.pct, pctColour(l.pct));
    y += 46;
  }

  // 24h histogram
  int16_t hy = max<int16_t>(y + 14, 344);
  sparkline(48, hy, 384, 412 - hy, t.hist, tc);
  text(48, 430, "-24h", u8g2_font_helvR10_tr, C_FAINT);
  text(432, 430, "now", u8g2_font_helvR10_tr, C_FAINT, 1);
  fmtAgo(t.last, a, sizeof a);
  snprintf(buf, sizeof buf, "last activity %s", a);
  text(CX, 430, buf, u8g2_font_helvR10_tr, C_DIM, -1);
  drawDots(452);
}

// ---- toast (short message pill, e.g. after a shake) ----
char toastMsg[48] = "";
uint32_t toastUntil = 0;
static void showToast(const char *msg, uint32_t ms = 2500) {
  strncpy(toastMsg, msg, sizeof toastMsg - 1);
  toastMsg[sizeof toastMsg - 1] = 0;
  toastUntil = millis() + ms;
  dirty = true;
}
static void drawToast() {
  if (!toastMsg[0] || (int32_t)(toastUntil - millis()) <= 0) return;
  gfx->setFont(u8g2_font_helvB18_tr);
  int16_t w = textW(toastMsg);
  gfx->fillRoundRect(X(240 - w / 2 - 22), Y(352), w + 44, 44, 22, rgb(0x26282C));
  text(240, 382, toastMsg, u8g2_font_helvB18_tr, C_TEXT, -1);
}

volatile uint32_t renderUs = 0, flushUs = 0, frames = 0;

// Flush-queue items: 0/1 = framebuffer to send, CMD_* = panel power.
static const int CMD_PANEL_OFF = 10, CMD_PANEL_ON = 11;

static void flushTask(void *) {
  for (;;) {
    int k;
    xQueueReceive(flushQ, &k, portMAX_DELAY);
    if (k == CMD_PANEL_OFF) { panel->setBrightness(0); panel->displayOff(); continue; }
    if (k == CMD_PANEL_ON) { panel->displayOn(); continue; }
    if (pendingBright >= 0) {
      panel->setBrightness(pendingBright);
      pendingBright = -1;
    }
    uint32_t t = micros();
    canvases[k]->flush();
    flushUs = micros() - t;
    frames++;
    xSemaphoreGive(bufFree[k]);
    vTaskDelay(pdMS_TO_TICKS(4));  // keep Core 0 IDLE & BLE healthy between QSPI flushes
  }
}

// ---- power (AXP2101 PMU, PWR button) ----
// On battery, holding PWR opens a "Hold to shut down" popup; keep holding for
// HOLD_OFF_MS (or tap the popup) and the PMU switches everything off. The PMU
// powers back on when USB is plugged in, or when PWR is held for its on-time
// (2 s, the longest it supports); setup() then requires the button to stay
// down until ~3 s or switches straight back off.
static const uint32_t POPUP_IN_MS = 250, HOLD_OFF_MS = 2000, POPUP_LINGER_MS = 5000;
bool pkeyDown = false;
uint32_t pkeyDownMs = 0, pkeyUpMs = 0;
bool popupOpen = false;
float popT = 0;  // popup animation, 0 hidden .. 1 shown
bool shuttingDown = false;

static bool onBattery() { return pmuOk && !pmu.isVbusIn(); }

static void powerOff() {
  if (i2cMux) xSemaphoreTake(i2cMux, pdMS_TO_TICKS(100));
  pmu.clearIrqStatus();
  pmu.shutdown();
  if (i2cMux) xSemaphoreGive(i2cMux);
  for (;;) delay(1000);  // the PMU cuts our power
}

static void render();
static void shutdownNow() {
  shuttingDown = true;
  render();  // "shutting down" frame
  delay(600);
  int cmd = CMD_PANEL_OFF;
  xQueueSend(flushQ, &cmd, portMAX_DELAY);
  delay(300);
  powerOff();
}

static const int16_t POP_W = 320, POP_H = 200, POP_Y = 140;

static bool inPopup(int16_t x, int16_t y) {
  return x >= CX - POP_W / 2 && x < CX + POP_W / 2 && y >= POP_Y && y < POP_Y + POP_H;
}

static void drawPowerPopup() {
  if (shuttingDown) {
    gfx->fillScreen(C_BG);
    text(CX, 250, "shutting down", u8g2_font_helvB18_tr, C_DIM, -1);
    return;
  }
  if (popT < 0.02f) return;
  float e = popT;
  const uint16_t card = rgb(0x1C1D21);
  int16_t x0 = CX - POP_W / 2, y0 = POP_Y + (int16_t)((1 - e) * 70);  // slides up while fading in
  gfx->fillRoundRect(X(x0), Y(y0), POP_W, POP_H, 24, fade(card, e));
  gfx->drawRoundRect(X(x0), Y(y0), POP_W, POP_H, 24, fade(rgb(0x3C3F46), e));
  // power icon
  int16_t ix = CX, iy = y0 + 54;
  uint16_t ic = fade(C_BAD, e);
  for (int r = 18; r <= 21; r++) gfx->drawCircle(X(ix), Y(iy), r, ic);
  gfx->fillRect(X(ix - 8), Y(iy - 24), 16, 14, fade(card, e));
  gfx->fillRoundRect(X(ix - 2), Y(iy - 28), 5, 24, 2, ic);
  text(CX, y0 + 116, "Hold to shut down", u8g2_font_helvB18_tr, fade(C_TEXT, e), -1);
  text(CX, y0 + 142, "or tap here", u8g2_font_helvR12_tr, fade(C_DIM, e), -1);
  float p = 0;
  if (pkeyDown) p = constrain(((int32_t)(millis() - pkeyDownMs) - (int32_t)POPUP_IN_MS) / (float)HOLD_OFF_MS, 0.0f, 1.0f);
  bar(x0 + 40, y0 + 166, POP_W - 80, 8, p * 100, fade(C_BAD, e));
}

static void pollPower() {
  if (!pmuOk) {
    vbusPresent = usbPlugged;  // no PMU: fall back to the USB data link
    return;
  }
  if (shuttingDown) return;
  static uint32_t last = 0, lastVbus = 0;
  if (millis() - last < 30) return;
  last = millis();
  if (!i2cMux || xSemaphoreTake(i2cMux, pdMS_TO_TICKS(20)) != pdTRUE) return;
  if (millis() - lastVbus > 500) {
    lastVbus = millis();
    vbusPresent = pmu.isVbusIn();
    int pct = pmu.isBatteryConnect() ? pmu.getBatteryPercent() : -1;
    bool chg = pmu.isCharging();
    if (pct != batteryPct || chg != charging) dirty = true;
    batteryPct = pct;
    charging = chg;
  }
  pmu.getIrqStatus();
  bool pressed = pmu.isPekeyNegativeIrq(), released = pmu.isPekeyPositiveIrq();
  bool vbusChanged = pmu.isVbusInsertIrq() || pmu.isVbusRemoveIrq();
  pmu.clearIrqStatus();
  xSemaphoreGive(i2cMux);
  if (pressed) {
    pkeyDown = true;
    pkeyDownMs = millis();
    lastActivityMs = millis();  // also wakes the screen
    dirty = true;
    if (onBattery()) popupOpen = true;
    else showToast("unplug USB to shut down");
  }
  if (released) {
    pkeyDown = false;
    pkeyUpMs = millis();
  }
  if (vbusChanged && popupOpen && !onBattery()) popupOpen = false;  // plugged in: nothing to shut down
  if (popupOpen && pkeyDown && millis() - pkeyDownMs >= POPUP_IN_MS + HOLD_OFF_MS) shutdownNow();
  if (popupOpen && !pkeyDown && millis() - pkeyUpMs > POPUP_LINGER_MS) popupOpen = false;
}

// Returns true while the popup is moving or open (needs frames).
static bool animPopup(uint32_t dt) {
  float target = popupOpen ? 1.0f : 0.0f;
  popT += (target - popT) * min(1.0f, dt / 70.0f);
  if (fabsf(target - popT) < 0.01f) popT = target;
  return popupOpen || popT > 0;
}

static void initPower() {
  pmuOk = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (!pmuOk) return;
  pmu.setPowerKeyPressOnTime(XPOWERS_POWERON_2S);    // hold to power on (max the PMU supports)
  pmu.setPowerKeyPressOffTime(XPOWERS_POWEROFF_10S);  // hardware force-off, well past our 2 s hold
  pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
  pmu.enableIRQ(XPOWERS_AXP2101_PKEY_POSITIVE_IRQ | XPOWERS_AXP2101_PKEY_NEGATIVE_IRQ |
                XPOWERS_AXP2101_VBUS_INSERT_IRQ | XPOWERS_AXP2101_VBUS_REMOVE_IRQ);
  // Powered on by the PWR button (not USB, not a reset/flash)? Then it must
  // stay held until ~3 s in total, else go straight back off.
  bool keyBoot = esp_reset_reason() == ESP_RST_POWERON && pmu.isPwronLowOnSource() && !pmu.isVbusIn();
  pmu.getIrqStatus();
  bool releasedEarly = pmu.isPekeyPositiveIrq();
  pmu.clearIrqStatus();
  if (!keyBoot) return;
  while (!releasedEarly && millis() < 800) {  // PMU on-time (2 s) + boot + this ≈ 3 s
    delay(20);
    pmu.getIrqStatus();
    releasedEarly = pmu.isPekeyPositiveIrq();
    pmu.clearIrqStatus();
  }
  if (releasedEarly) powerOff();
}

// Top right, inside the rounded corner. The percentage is left out while the
// wide "host offline" banner is up.
static void drawBattery() {
  if (batteryPct < 0) return;
  const int16_t x = 392, y = 38, w = 30, h = 14;
  uint16_t fill = charging ? C_OK : batteryPct <= 15 ? C_BAD : C_DIM;
  gfx->drawRoundRect(X(x), Y(y), w, h, 3, C_DIM);
  gfx->fillRect(X(x + w), Y(y + 4), 3, h - 8, C_DIM);
  gfx->fillRect(X(x + 2), Y(y + 2), (w - 4) * min(batteryPct, 100) / 100, h - 4, fill);
  if (hostOnline()) {
    char buf[8];
    snprintf(buf, sizeof buf, "%d%%", batteryPct);
    text(x - 6, y + 13, buf, u8g2_font_helvR12_tr, C_DIM, 1);
  }
}

// ---- over-the-air firmware update (host pushes an app image in chunks) ----
// A flash write disables the cache and interrupts for a moment. An I2C
// transaction in flight then loses its completion interrupt and the bus hangs
// for good, so nothing else may use I2C while an update runs: the IMU task
// pauses (it checks ota.active) and the loop skips touch and power polling.
struct Ota {
  bool active = false;
  uint32_t size = 0, off = 0, lastMs = 0;
  char want[65] = "";
  mbedtls_sha256_context sha;
} ota;

static void drawOta() {
  int pct = ota.size ? (int)((uint64_t)ota.off * 100 / ota.size) : 0;
  char buf[24];
  snprintf(buf, sizeof buf, "%d%%", pct);
  text(CX, 190, "Updating firmware", u8g2_font_helvB18_tr, C_TEXT, -1);
  text(CX, 226, "keep the display powered", u8g2_font_helvR14_tr, C_DIM, -1);
  bar(90, 262, 300, 12, pct, C_OK);
  text(CX, 316, buf, u8g2_font_helvB18_tr, C_TEXT, -1);
}

static void drawPairing() {
  char key[8];
  snprintf(key, sizeof key, "%06lu", (unsigned long)ble::passkey);
  text(CX, 150, "Bluetooth pairing", u8g2_font_helvB18_tr, C_TEXT, -1);
  text(CX, 190, "enter this code on your computer", u8g2_font_helvR14_tr, C_DIM, -1);
  text(CX, 272, key, u8g2_font_logisoso42_tn, C_TEXT, -1);
  text(CX, 330, ble::name, u8g2_font_helvR12_tr, C_FAINT, -1);
}

static void render() {
  xSemaphoreTake(bufFree[drawIdx], portMAX_DELAY);  // wait until this buffer was sent
  gfx = canvases[drawIdx];
  uint32_t t0 = micros();
  gfx->fillScreen(C_BG);
  if (ota.active) drawOta();
  else if (ble::passkey) drawPairing();
  else if (xmas::showingGlobe(hostOnline(), showQrPage())) xmas::drawGlobePage(hostOnline());
  else if (showQrPage()) drawQrPage();
  else if (ntools == 0) drawWaiting();
  else {
    if (xmas::mode == xmas::FESTIVE) xmas::drawOverlayBack();
    if (page == DETAIL) drawDetail();
    else drawToolPage();
    if (xmas::mode == xmas::FESTIVE) xmas::drawOverlayFront();
  }
  drawBattery();
  drawToast();
  drawPowerPopup();
  renderUs = micros() - t0;
  xQueueSend(flushQ, &drawIdx, portMAX_DELAY);
  drawIdx ^= 1;
}

// Slide the newly selected page in from the side (dir = +1: from the right).
static void slideIn(int dir) {
  const int16_t steps[] = {300, 170, 90, 40, 12};
  const float dots[] = {0.25f, 0.5f, 0.72f, 0.88f, 0.96f};
  for (int k = 0; k < 5; k++) {
    esp_task_wdt_reset();
    slideX = dir * steps[k];
    dotT = dots[k];
    render();
  }
  slideX = 0;
  dotT = 1.0f;
}

// ---- protocol ----
static void copyStr(char *dst, size_t n, JsonVariantConst v) {
  const char *s = v | "";
  strncpy(dst, s, n - 1);
  dst[n - 1] = 0;
}

static void readSum(Sum &s, JsonObjectConst o) {
  s.in = o["in"] | 0ULL;
  s.out = o["out"] | 0ULL;
  s.cr = o["cr"] | 0ULL;
  s.cw = o["cw"] | 0ULL;
  s.n = o["n"] | 0U;
}

static void otaFail(const char *why) {
  if (ota.active) Update.abort();
  ota.active = false;
  emit("{\"t\":\"ota\",\"err\":\"%s\"}", why);
  showToast("update failed");
}

static void handleOta(JsonDocument &doc) {
  const char *op = doc["op"] | "";
  ota.lastMs = millis();
  lastActivityMs = millis();  // keep the screen on
  dirty = true;
  if (!strcmp(op, "begin")) {
    if (ota.active) Update.abort();
    ota.active = false;
    uint32_t size = doc["size"] | 0U;
    const char *sha = doc["sha"] | "";
    if (!vbusPresent && batteryPct < 30) return otaFail("battery low");
    if (!size || strlen(sha) != 64) return otaFail("bad request");
    ota.size = size;
    ota.off = 0;
    ota.active = true;
    delay(30);  // an IMU read already under way finishes before the first flash write
    if (!Update.begin(size)) return otaFail("no space");
    mbedtls_sha256_init(&ota.sha);
    mbedtls_sha256_starts(&ota.sha, 0);
    strcpy(ota.want, sha);
    emit("{\"t\":\"ota\",\"ok\":1,\"off\":0}");
  } else if (!strcmp(op, "data")) {
    static uint8_t buf[4608];
    const char *b64 = doc["b"] | "";
    size_t n = 0;
    if (!ota.active || (doc["off"] | 0U) != ota.off) return otaFail("out of sync");
    if (mbedtls_base64_decode(buf, sizeof buf, &n, (const uint8_t *)b64, strlen(b64)) || !n || ota.off + n > ota.size)
      return otaFail("bad data");
    if (Update.write(buf, n) != n) return otaFail("flash write failed");
    mbedtls_sha256_update(&ota.sha, buf, n);
    ota.off += n;
    emit("{\"t\":\"ota\",\"ok\":1,\"off\":%u}", (unsigned)ota.off);
  } else if (!strcmp(op, "end")) {
    uint8_t hash[32];
    char hex[65];
    if (!ota.active || ota.off != ota.size) return otaFail("incomplete");
    mbedtls_sha256_finish(&ota.sha, hash);
    mbedtls_sha256_free(&ota.sha);
    for (int i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", hash[i]);
    if (strcasecmp(hex, ota.want)) return otaFail("checksum mismatch");
    if (!Update.end(true)) return otaFail("image rejected");
    ota.active = false;
    emit("{\"t\":\"ota\",\"ok\":1,\"done\":1}");
    delay(500);  // let the reply out
    ESP.restart();
  } else if (!strcmp(op, "abort")) {
    if (ota.active) Update.abort();
    ota.active = false;
  }
}

static void handleLine(const char *line) {
  JsonDocument doc;
  if (deserializeJson(doc, line)) return;
  const char *type = doc["t"] | "";
  if (!strcmp(type, "ota")) return handleOta(doc);
  if (!strcmp(type, "bye")) {
    hostBye = true;
    lastActivityMs = millis();  // wake the screen so it is noticed
    dirty = true;
    return;
  }
  if (!strcmp(type, "toast")) {
    showToast(doc["msg"] | "");
    return;
  }
  if (strcmp(type, "usage") != 0) return;
  hostBye = false;
  qrRequested = false;
  hostNow = doc["now"] | 0U;
  hostNowAtMs = millis();
  tzOff = doc["tz"] | 0;
  JsonArrayConst arr = doc["tools"];
  char curId[16];
  strcpy(curId, ntools ? tools[cur].id : "");
  ntools = 0;
  uint64_t total = 0;
  for (JsonObjectConst o : arr) {
    if (ntools >= MAX_TOOLS) break;
    if (!(o["ok"] | false)) continue;  // hide tools not found on the host
    Tool &t = tools[ntools++];
    copyStr(t.id, sizeof t.id, o["id"]);
    copyStr(t.name, sizeof t.name, o["name"]);
    copyStr(t.model, sizeof t.model, o["model"]);
    t.ok = o["ok"] | false;
    readSum(t.h5, o["h5"]);
    readSum(t.today, o["today"]);
    readSum(t.d7, o["d7"]);
    JsonArrayConst h = o["hist"];
    for (int i = 0; i < 24; i++) t.hist[i] = h[i] | 0U;
    t.nlim = 0;
    for (JsonObjectConst l : o["limits"].as<JsonArrayConst>()) {
      if (t.nlim >= 3) break;
      Limit &L = t.lim[t.nlim++];
      copyStr(L.label, sizeof L.label, l["label"]);
      L.pct = l["pct"] | 0.0f;
      L.reset = l["reset"] | 0U;
    }
    t.last = o["last"] | 0U;
    total += t.d7.fresh() + t.d7.cr;
  }
  int burstIdx = -1;
  uint64_t burstMax = 0;
  for (int i = 0; i < ntools; i++) {
    Anim &a = animFor(tools[i].id);
    uint64_t nextVal = tools[i].today.fresh();
    if (haveData && a.init && nextVal > a.target) {
      uint64_t d = nextVal - a.target;
      if (d > burstMax) { burstMax = d; burstIdx = i; }
    }
    animSetTarget(tools[i].id, nextVal);
  }
  cur = 0;  // stay on the same tool if it is still listed
  if (haveData) {
    for (int i = 0; i < ntools; i++)
      if (!strcmp(tools[i].id, curId)) cur = i;
  } else if (ntools > 1) {
    // On first connect, open to the most recently active tool
    for (int i = 1; i < ntools; i++)
      if (tools[i].last > tools[cur].last) cur = i;
  }
  const char *sel = doc["select"] | "";
  if (sel[0]) {
    for (int i = 0; i < ntools; i++)
      if (!strcmp(tools[i].id, sel)) cur = i;
  } else if (haveData && burstIdx >= 0 && burstIdx != cur && ntools >= 2 && page == TOOL &&
             !xmas::showingGlobe(hostOnline(), showQrPage()) &&
             (!lastManualSwipeMs || millis() - lastManualSwipeMs > 15000) &&
             (!lastAutoSwitchMs || millis() - lastAutoSwitchMs > 2500)) {
    // Auto-slide to whichever tool just burned new tokens!
    int diff = (burstIdx - cur + ntools) % ntools;
    int dir = (diff <= ntools / 2) ? 1 : -1;
    dotFrom = cur;
    cur = burstIdx;
    lastAutoSwitchMs = millis();
    if (!screenOff) slideIn(dir);
  }
  if (total != lastTotal) {  // new usage counts as activity (wakes the screen)
    if (haveData) lastActivityMs = millis();
    lastTotal = total;
  }
  if (!haveData && ntools > 0) {
    audio::setTool(tools[cur].id);
    coins::spawnBurst(12);  // welcome gold-coin splash on connect
  }
  haveData = true;
  lastRxMs = millis();
  dirty = true;
  emit("{\"t\":\"ack\",\"tools\":%d,\"claude_today\":%llu,\"render_us\":%u,\"flush_us\":%u,\"frames\":%u,\"imu\":%d,\"g\":%.2f,\"ax\":%.2f,\"ay\":%.2f,\"az\":%.2f,\"moves\":%u,\"maxdev\":%.3f,\"off\":%d,\"idle_s\":%u,\"pmu\":%d,\"vbus\":%d,\"bat\":%d,\"pwron_src\":%d,\"fw\":%d,\"ble\":\"%s\"}", ntools,
                ntools ? tools[0].today.fresh() : 0ULL, renderUs, flushUs, frames, imuOk, lastG,
                (float)xmas::axFast, (float)xmas::ayFast, (float)xmas::azFast,
                moveCount, sqrtf(maxDev),
                screenOff, (millis() - lastActivityMs) / 1000, pmuOk, pmuOk && pmu.isVbusIn(),
                pmuOk ? pmu.getBatteryPercent() : -1, pmuOk ? (int)pmu.getPowerOnSource() : -1, FW_VERSION, ble::name);
  maxDev = 0;
}

// Assembles lines from one link.
struct LineBuf {
  char buf[8192];
  size_t len = 0;
  bool push(char c) {  // true when a line was handled
    if (c == '\n') {
      buf[len] = 0;
      bool got = len > 0;
      if (got) handleLine(buf);
      len = 0;
      return got;
    } else if (len < sizeof buf - 1) {
      buf[len++] = c;
    } else {
      len = 0;  // overlong line, drop
    }
    return false;
  }
};

static void pollHost() {
  static LineBuf usb, air;
  // One message per call, so the loop gets to redraw between update chunks.
  while (Serial.available())
    if (usb.push(Serial.read())) {
      usbRxMs = strstr(usb.buf, "\"bye\"") ? 0 : millis();
      return;
    }
  for (int c; (c = ble::read()) >= 0;)
    if (air.push(c)) return;
}

// ---- input ----
static bool wakeOnly() {
  bool dimmed = curBright < BRIGHT_LEVELS[brightIdx];
  lastActivityMs = millis();
  if (dimmed) dirty = true;
  return dimmed;  // the first touch on a dimmed screen only wakes it
}

static void onTap(int16_t x, int16_t y) {
  if (popupOpen) {  // power popup: tap it to shut down, tap elsewhere to dismiss
    lastActivityMs = millis();
    if (inPopup(x, y)) shutdownNow();
    popupOpen = false;
    return;
  }
  if (wakeOnly()) return;
  bool globeNow = xmas::showingGlobe(hostOnline(), showQrPage());
  if (globeNow) {
    if (!hostOnline() && y > 410) {
      xmas::qrOverride = true;  // tap bottom hint while offline -> QR setup page
    } else {
      xmas::spawnSparkleBurst(x, y, 24);  // tap anywhere on sky/tree -> instant fireworks!
    }
    dirty = true;
    return;
  }
  if (xmas::mode == xmas::FESTIVE && !hostOnline() && showQrPage() && xmas::qrOverride) {
    xmas::qrOverride = false;  // QR setup page -> back to Snow Globe
    dirty = true;
    return;
  }
  if (y < 72) {
    emit("{\"t\":\"req\"}");  // tap the clock: refresh now
  } else if (ntools) {
    page = page == DETAIL ? TOOL : DETAIL;
    pageSinceMs = millis();
  }
  dirty = true;
}

static void onSwipe(int dir) {  // dir = +1: finger moved left (next tool)
  if (wakeOnly()) return;
  if (xmas::showingGlobe(hostOnline(), showQrPage())) {
    xmas::triggerBlizzard(0.85f, true);
    dirty = true;
    return;
  }
  if (ntools < 2) return;
  dotFrom = cur;
  cur = (cur + dir + ntools) % ntools;
  pageSinceMs = millis();
  lastManualSwipeMs = millis();
  slideIn(dir);
  dirty = true;
}

static void pollTouch() {
  if (!touchOk) return;
  static bool down = false;
  static int16_t x0, y0, x1, y1;
  static uint32_t lastRead = 0;
  if (millis() - lastRead < 15) return;
  lastRead = millis();
  int16_t x[5], y[5];
  if (!i2cMux || xSemaphoreTake(i2cMux, pdMS_TO_TICKS(15)) != pdTRUE) return;
  uint8_t n = touch.getPoint(x, y, touch.getSupportTouchPoint());
  xSemaphoreGive(i2cMux);
  if (n) {
    if (!down) { x0 = x1 = x[0]; y0 = y1 = y[0]; }
    else { x1 = x[0]; y1 = y[0]; }
    down = true;
    return;
  }
  if (!down) return;
  down = false;
  int16_t dx = x1 - x0, dy = y1 - y0;
  if (abs(dx) > 60 && abs(dx) > 2 * abs(dy)) onSwipe(dx < 0 ? 1 : -1);
  else if (abs(dx) < 30 && abs(dy) < 30) onTap(x0, y0);
}

static void pollButton() {
  static bool wasBoot = false, wasKey = false, keyLongFired = false;
  static uint32_t keyDownMs = 0;
  bool downBoot = digitalRead(BTN_BOOT) == LOW;
  if (downBoot && !wasBoot) {
    brightIdx = (brightIdx + 1) % sizeof(BRIGHT_LEVELS);
    lastActivityMs = millis();
    dirty = true;
  }
  wasBoot = downBoot;

  bool downKey = digitalRead(BTN_KEY) == LOW;
  if (downKey && !wasKey) {
    keyDownMs = millis();
    keyLongFired = false;
    lastActivityMs = millis();
  } else if (downKey && !keyLongFired && millis() - keyDownMs >= 600) {
    keyLongFired = true;
    showToast(audio::cycleVolume(), 1800);
    dirty = true;
  } else if (!downKey && wasKey && !keyLongFired) {
    lastActivityMs = millis();
    showToast(xmas::cycleMode(), 1800);
    dirty = true;
  }
  wasKey = downKey;
}

// Idle policy: dim after DIM_MS, panel off (display off + sleep) after OFF_MS;
// much sooner on battery. Activity = touch, picking the board up / moving it,
// BOOT/KEY/PWR buttons, new usage.
static const uint32_t DIM_MS = 5UL * 60 * 1000, OFF_MS = 15UL * 60 * 1000;
static const uint32_t DIM_BATT_MS = 20UL * 1000, OFF_BATT_MS = 45UL * 1000;

static void updateBrightness() {
  uint32_t idle = millis() - lastActivityMs;
  uint32_t dimMs = vbusPresent ? DIM_MS : DIM_BATT_MS, offMs = vbusPresent ? OFF_MS : OFF_BATT_MS;
  if (idle > offMs) {
    if (!screenOff) {
      screenOff = true;
      audio::setSleeping(true);
      int cmd = CMD_PANEL_OFF;
      xQueueSend(flushQ, &cmd, portMAX_DELAY);
      curBright = 0;
    }
    return;
  }
  if (screenOff) {  // wake: panel back on, then redraw at the right brightness
    screenOff = false;
    audio::setSleeping(false);
    int cmd = CMD_PANEL_ON;
    xQueueSend(flushQ, &cmd, portMAX_DELAY);
    curBright = 0;
  }
  uint8_t target = BRIGHT_LEVELS[brightIdx];
  if (idle > dimMs) target = min<uint8_t>(target, 40);
  if (target != curBright) {
    pendingBright = target;
    dirty = true;  // the flush task applies it with the next frame
    curBright = target;
  }
}

// ---- shake to launch ----
// Samples the accelerometer at 100 Hz. A "jolt" is |a| deviating from 1 g by
// more than JOLT_G; SHAKE_JOLTS jolts within SHAKE_WINDOW_MS count as a shake.
// Normal handling, taps and setting it down stay well below that.
static const float JOLT_G = 0.9f;
static const int SHAKE_JOLTS = 4;
static const uint32_t SHAKE_WINDOW_MS = 1200, SHAKE_COOLDOWN_MS = 4000;
volatile bool shakeEvent = false;
volatile bool moveEvent = false;
static const float MOVE_G = 0.12f;

static void imuTask(void *) {
  uint32_t jolts[SHAKE_JOLTS] = {0};
  int ji = 0;
  uint32_t lastJolt = 0, lastShake = 0;
  bool above = false;
  float bx = 0, by = 0, bz = 0;  // slow baseline of the accel vector (gravity)
  bool haveBase = false;
  int settle = 100;
  for (;;) {
    if (ota.active) {  // see the note above the OTA code
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    float x, y, z;
    bool got = false;
    if (i2cMux && xSemaphoreTake(i2cMux, pdMS_TO_TICKS(20)) == pdTRUE) {
      got = imu.getAccelerometer(x, y, z);
      xSemaphoreGive(i2cMux);
    }
    if (got) {
      float g = sqrtf(x * x + y * y + z * z);
      lastG = g;
      xmas::feedImu(x, y, z, fabsf(g - 1.0f));
      // Movement = accel departs from its slow baseline (picked up, tilted,
      // nudged). Typing on the same desk stays well under MOVE_G.
      if (!haveBase) { bx = x; by = y; bz = z; haveBase = true; }
      if (settle) settle--;  // ignore the first second while the sensor settles
      float dx = x - bx, dy = y - by, dz = z - bz;
      float dev2 = dx * dx + dy * dy + dz * dz;
      if (dev2 > maxDev) maxDev = dev2;
      if (!settle && dev2 > MOVE_G * MOVE_G) { moveEvent = true; moveCount++; }
      bx += (x - bx) * 0.02f; by += (y - by) * 0.02f; bz += (z - bz) * 0.02f;
      bool hi = fabsf(g - 1.0f) > JOLT_G;
      uint32_t now = millis();
      if (hi && !above && now - lastJolt > 60) {  // rising edge = one jolt
        lastJolt = now;
        jolts[ji] = now;
        ji = (ji + 1) % SHAKE_JOLTS;
        uint32_t oldest = jolts[ji];  // after advancing, this is the oldest of the last N
        if (oldest && now - oldest < SHAKE_WINDOW_MS && now - lastShake > SHAKE_COOLDOWN_MS) {
          lastShake = now;
          shakeEvent = true;
          memset(jolts, 0, sizeof jolts);
        }
      }
      above = hi;
    }
    vTaskDelay(pdMS_TO_TICKS(15));
  }
}

static void pollMove() {
  if (!moveEvent) return;
  moveEvent = false;
  if (millis() - lastActivityMs > 1000) dirty = true;
  lastActivityMs = millis();
}

static void pollShake() {
  if (!shakeEvent) return;
  shakeEvent = false;
  lastActivityMs = millis();
  if (xmas::mode != xmas::OFF) xmas::triggerBlizzard(1.0f, xmas::showingGlobe(hostOnline(), showQrPage()));
  if (xmas::showingGlobe(hostOnline(), showQrPage())) {
    shakeEnergy = 6;
    dirty = true;
    return;  // in Snow Globe mode, shaking triggers a snowstorm + fireworks without launching a terminal
  }
  shakeEnergy = 10;  // shake the screen back
  const char *id = ntools ? tools[cur].id : "claude";
  if (!hostOnline()) {
    qrRequested = true;  // no host to launch anything: show how to set one up
    dirty = true;
    return;
  }
  emit("{\"t\":\"shake\",\"tool\":\"%s\"}", id);
  showToast("launching...");
}

// ---- main ----
void setup() {
#ifdef FW_CRASH_TEST
  abort();  // test build: checks that a bad update rolls back
#endif
  Serial.setRxBufferSize(8192);
  Serial.begin(115200);
  pinMode(BTN_BOOT, INPUT_PULLUP);
  pinMode(BTN_KEY, INPUT_PULLUP);
  Wire.begin(IIC_SDA, IIC_SCL);
  Wire.setTimeOut(50);
  i2cMux = xSemaphoreCreateMutex();
  initPower();  // first: may switch straight back off (button released before ~3 s)
  audio::begin();  // init ES8311 & I2S before imuTask starts (zero I2C during playback)

  if (!canvases[0]->begin()) Serial.println("display init failed");
  canvases[1]->begin(GFX_SKIP_OUTPUT_BEGIN);
  bus->writeC8D8(0x36, 0xA0);  // MADCTL, as in Waveshare's examples
  gfx->fillScreen(C_BG);
  gfx->flush();
  flushQ = xQueueCreate(1, sizeof(int));
  for (auto &b : bufFree) {
    b = xSemaphoreCreateBinary();
    xSemaphoreGive(b);
  }
  xTaskCreatePinnedToCore(flushTask, "flush", 6144, nullptr, 2, nullptr, 0);

  imuOk = imu.begin(Wire, QMI8658_L_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (imuOk) {
    imu.configAccelerometer(SensorQMI8658::ACC_RANGE_8G, SensorQMI8658::ACC_ODR_250Hz, SensorQMI8658::LPF_MODE_0);
    imu.enableAccelerometer();
    xTaskCreatePinnedToCore(imuTask, "imu", 6144, nullptr, 2, nullptr, 1);
  }

  touch.setPins(TP_RST, TP_INT);
  touchOk = touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (touchOk) {
    touch.setMaxCoordinates(LCD_W, LCD_H);
    touch.setSwapXY(true);
    touch.setMirrorXY(true, false);
  }

  lastActivityMs = millis();
  ble::begin();
  esp_task_wdt_add(NULL);  // auto-recover if loopTask ever stalls > WDT timeout
  emit("{\"t\":\"hello\",\"fw\":%d,\"ble\":\"%s\"}", FW_VERSION, ble::name);
}

void loop() {
  esp_task_wdt_reset();
  static uint32_t lastUsbCheck = 0;
  if (millis() - lastUsbCheck > 100) {
    lastUsbCheck = millis();
    bool plugged = HWCDC::isPlugged();
    if (plugged != usbPlugged) {
      usbPlugged = plugged;
      if (!plugged) lastActivityMs = millis();  // wake the screen so it is noticed
      dirty = true;
    }
  }
  pollHost();
  ble::poll(!usbHostActive());
  if (hostOnline()) offlineSinceMs = 0;
  else if (!offlineSinceMs) offlineSinceMs = millis();
  static uint32_t shownKey = 0;
  if (ble::passkey != shownKey) {  // pairing started or ended: wake and redraw
    shownKey = ble::passkey;
    lastActivityMs = millis();
    dirty = true;
  }
  if (!ota.active) pollTouch();
  pollButton();
  pollShake();
  pollMove();
  if (!ota.active) pollPower();

  if (ota.active && millis() - ota.lastMs > 30000) otaFail("timed out");
  static bool confirmed = false;
  if (!confirmed && millis() > 20000) {  // healthy for 20 s: keep this image
    confirmed = true;
    esp_ota_mark_app_valid_cancel_rollback();
  }

  static uint32_t lastHello = 0;
  if (!hostOnline() && millis() - lastHello > 5000) {
    lastHello = millis();
    emit("{\"t\":\"hello\",\"fw\":%d,\"ble\":\"%s\"}", FW_VERSION, ble::name);
  }

  if (page == DETAIL && millis() - pageSinceMs > 60000 && millis() - lastActivityMs > 60000) {
    page = TOOL;
    dirty = true;
  }

  if (millis() - lastDriftMs > 120000) {  // burn-in: drift content by a few px
    lastDriftMs = millis();
    driftX = random(-4, 5);
    driftY = random(-3, 4);
    dirty = true;
  }

  static uint32_t lastTick = 0;
  if (millis() - lastTick > 1000) {  // clock / countdowns / live dot
    lastTick = millis();
    dirty = true;
  }

  static uint32_t lastFrame = 0;
  static bool animating = false;
  bool globeNow = !screenOff && !ota.active && !ble::passkey && xmas::showingGlobe(hostOnline(), showQrPage());
  bool snowOn = !screenOff && !ota.active && !ble::passkey && xmas::snowActive(hostOnline(), showQrPage());
  uint32_t frameInterval = animating ? 40 : snowOn ? 55 : 40;
  if (millis() - lastFrame >= frameInterval) {  // ~18-25 fps: never outruns ~45ms QSPI flush
    uint32_t dt = millis() - lastFrame;
    lastFrame = millis();
    bool was = animating;
    animating = animStep(min<uint32_t>(dt, 100));
    animating = animPopup(dt) || animating;
    animating = coins::step(min<uint32_t>(dt, 100)) || animating;
    xmas::step(min<uint32_t>(dt, 100), snowOn, globeNow);
    if (animating || was || snowOn) dirty = true;
  }

  updateBrightness();
  if (dirty && !screenOff) {
    dirty = false;
    render();
  }
  delay(animating ? 2 : 5);
}
