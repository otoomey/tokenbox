// Christmas Aurora Snow Globe & Festive Overlay for tokenbox (480x480 AMOLED).
// Features:
//  - True 360-degree gravity + inertial slosh physics (Waveshare 2.16" QMI8658:
//    screen X = -accelX, screen Y = +accelY)
//  - Animated Aurora Borealis curtains, crescent moon, twinkling stars & shooting stars
//  - 3D spiraling 52-light luminous Christmas tree + rotating starburst topper
//  - 96-particle gravity-obeying AMOLED fireworks & touch/shake bursts
//  - 140 multi-layer snowflakes with crystal rendering
#pragma once

namespace xmas {

enum Mode : uint8_t {
  FESTIVE = 0,  // Online: Tokenbox + 360° snow & fairy lights; Offline: Fullscreen Snow Globe
  GLOBE = 1,    // Always Fullscreen Christmas Snow Globe (gift showcase mode)
  OFF = 2,      // Classic clean Tokenbox (no holiday effects)
};

static Mode mode = FESTIVE;
static bool qrOverride = false;  // Offline tap toggles QR setup page

// Fast-response IMU state fed from imuTask at 100 Hz
static volatile float axFast = 0.0f, ayFast = 1.0f, azFast = 0.0f;
static volatile float axBase = 0.0f, ayBase = 1.0f;
static volatile float sloshX = 0.0f, sloshY = 0.0f;
static volatile float imuKick = 0.0f;

static float blizzard = 0.0f;  // 0..1 storm intensity
static uint32_t nextAutoFireworkMs = 0;
static uint8_t queuedBursts = 0;
static uint32_t nextQueuedBurstMs = 0;

// ---- 140-flake 360° gravity snow ----
struct Flake {
  float x, y;
  float vx, vy;
  float phase;
  uint8_t layer;  // 0 = far speck, 1 = mid soft disc, 2 = near crystal, 3 = magic gold speck
};

static const int MAX_FLAKES = 140;
static const int OVERLAY_FLAKES = 42;
static Flake flakes[MAX_FLAKES];
static bool snowInit = false;

// ---- 96-particle fireworks & magic sparks ----
struct Spark {
  float x, y, px, py;  // current & previous pos for glowing motion trails
  float vx, vy;
  uint32_t born = 0, life = 0;
  uint16_t colour = 0xFFFF;
  uint8_t kind = 0;  // 0 = firework trail, 1 = touch diamond sparkle, 2 = star ember
  bool alive = false;
};

static const int MAX_SPARKS = 96;
static Spark sparks[MAX_SPARKS];

// ---- shooting star ----
struct Meteor {
  float x, y, vx, vy;
  uint32_t born = 0, life = 0;
  bool alive = false;
};
static Meteor meteor;
static uint32_t nextMeteorMs = 0;

struct Star {
  int16_t x, y;
  uint8_t size;
  uint8_t phase;
};

static const Star SKY_STARS[] = {
    {58, 52, 2, 10},   {116, 36, 1, 55},  {152, 68, 2, 90},  {198, 40, 1, 140},
    {290, 42, 2, 180}, {336, 72, 1, 220}, {382, 48, 2, 35},  {418, 92, 1, 125},
    {48, 122, 1, 195}, {96, 146, 2, 70},  {142, 118, 1, 15}, {352, 130, 2, 160},
    {404, 152, 1, 240},{62, 192, 1, 88},  {112, 218, 1, 210},{378, 202, 2, 115},
    {426, 236, 1, 45}, {54, 266, 1, 175}, {98, 294, 1, 20},  {396, 282, 1, 150},
    {428, 316, 1, 230},{72, 336, 1, 105}, {204, 96, 1, 64},  {278, 92, 1, 192},
};

static const uint32_t FESTIVE_PAL[] = {
    0xFFD166,  // warm gold
    0xFF3366,  // ruby rose
    0x00F5D4,  // aurora mint
    0x38C6FF,  // electric ice
    0xFF70A6,  // vibrant coral-pink
    0xFFF4D6,  // warm champagne white
};

static const uint32_t GARLAND_HEX[] = {
    0xFF3366, 0xFFD166, 0x00F5D4, 0x38C6FF, 0xFFF4D6,
    0xFF3366, 0xFFD166, 0x00F5D4, 0xFF70A6,
};

static inline void resetFlake(Flake &f, bool randomPos) {
  f.x = (float)random(0, LCD_W);
  f.y = randomPos ? (float)random(0, LCD_H) : (float)random(-20, 0);
  f.phase = random(0, 628) / 100.0f;
  f.vx = random(-25, 26) / 1000.0f;
  f.vy = 0.04f + random(0, 40) / 1000.0f;
}

static void initSnow() {
  if (snowInit) return;
  for (int i = 0; i < MAX_FLAKES; i++) {
    if (i < 58) flakes[i].layer = 0;
    else if (i < 108) flakes[i].layer = 1;
    else if (i < 130) flakes[i].layer = 2;
    else flakes[i].layer = 3;  // magic golden stardust
    resetFlake(flakes[i], true);
  }
  nextMeteorMs = millis() + 3500;
  nextAutoFireworkMs = millis() + 9000;
  snowInit = true;
}

// Called from imuTask at 100 Hz (pure math, zero I2C)
static void feedImu(float ax, float ay, float az, float devFrom1g) {
  // Fast low-pass for snappy 360-degree tilt (< 40 ms response)
  axFast += (ax - axFast) * 0.35f;
  ayFast += (ay - ayFast) * 0.35f;
  azFast += (az - azFast) * 0.35f;
  // Slower baseline to extract linear jerk/slosh
  axBase += (ax - axBase) * 0.06f;
  ayBase += (ay - ayBase) * 0.06f;

  // Screen coordinates on Waveshare 2.16" (MADCTL=0xA0):
  //   +screenX = -accelX,  +screenY = +accelY
  float jx = -(ax - axBase);
  float jy = (ay - ayBase);
  if (fabsf(jx) > 0.16f || fabsf(jy) > 0.16f) {
    // Snow sloshes opposite to hand acceleration
    sloshX = constrain(sloshX - jx * 0.25f, -0.8f, 0.8f);
    sloshY = constrain(sloshY - jy * 0.25f, -0.8f, 0.8f);
  }
  if (devFrom1g > 0.32f) {
    float k = min(1.0f, (devFrom1g - 0.30f) * 0.85f);
    if (k > imuKick) imuKick = k;
  }
}

static Spark *allocSpark() {
  Spark *best = nullptr;
  uint32_t oldest = UINT32_MAX;
  for (Spark &q : sparks) {
    if (!q.alive) return &q;
    if (q.born < oldest) { oldest = q.born; best = &q; }
  }
  return best;
}

// Explosive radial AMOLED firework burst with glowing trails
static void spawnFirework(int16_t cx, int16_t cy, int count = 28, int palOffset = -1) {
  audio::playFirework();
  uint32_t now = millis();
  int base = (palOffset >= 0) ? palOffset : random(0, 6);
  uint16_t c1 = rgb(FESTIVE_PAL[base % 6]);
  uint16_t c2 = rgb(FESTIVE_PAL[(base + 1) % 6]);
  uint16_t cWhite = rgb(0xFFF9E6);
  for (int n = 0; n < count; n++) {
    Spark *s = allocSpark();
    if (!s) continue;
    float ang = (n * (2.0f * PI / count)) + random(-14, 15) / 100.0f;
    float ring = (n % 3 == 0) ? 0.62f : 1.0f;
    float spd = (0.14f + random(0, 140) / 1000.0f) * ring;
    s->x = s->px = cx;
    s->y = s->py = cy;
    s->vx = cosf(ang) * spd;
    s->vy = sinf(ang) * spd;
    s->born = now;
    s->life = 680 + random(0, 520);
    s->colour = (n % 5 == 0) ? cWhite : (n & 1) ? c1 : c2;
    s->kind = 0;
    s->alive = true;
  }
}

static void spawnSparkleBurst(int16_t cx, int16_t cy, int count = 16) {
  spawnFirework(cx, cy, count);
  uint32_t now = millis();
  for (int n = 0; n < 6; n++) {
    Spark *s = allocSpark();
    if (!s) continue;
    float ang = random(0, 628) / 100.0f;
    float spd = 0.04f + random(0, 75) / 1000.0f;
    s->x = s->px = cx + random(-8, 9);
    s->y = s->py = cy + random(-8, 9);
    s->vx = cosf(ang) * spd;
    s->vy = sinf(ang) * spd - 0.04f;
    s->born = now;
    s->life = 600 + random(0, 400);
    s->colour = rgb(0xFFF4D6);
    s->kind = 1;
    s->alive = true;
  }
}

static void spawnMeteor() {
  meteor.x = (float)random(60, 260);
  meteor.y = (float)random(24, 95);
  meteor.vx = 0.42f + random(0, 180) / 1000.0f;
  meteor.vy = 0.14f + random(0, 100) / 1000.0f;
  meteor.born = millis();
  meteor.life = 520 + random(0, 260);
  meteor.alive = true;
}

static void triggerBlizzard(float strength = 1.0f, bool withFireworks = true) {
  initSnow();
  blizzard = max(blizzard, constrain(strength, 0.35f, 1.0f));
  for (int i = 0; i < MAX_FLAKES; i++) {
    float ang = random(0, 628) / 100.0f;
    float spd = (0.20f + random(0, 260) / 1000.0f) * strength;
    flakes[i].vx += cosf(ang) * spd;
    flakes[i].vy += sinf(ang) * spd;
  }
  if (withFireworks) {
    spawnFirework(random(110, 190), random(85, 165), 28);
    queuedBursts = 2;
    nextQueuedBurstMs = millis() + 260;
    spawnMeteor();
  } else {
    spawnSparkleBurst(240, 170, 12);
  }
}

static const char *cycleMode() {
  mode = (Mode)((mode + 1) % 3);
  qrOverride = false;
  if (mode != OFF) initSnow();
  if (mode == GLOBE) triggerBlizzard(0.9f, true);
  return mode == FESTIVE ? "Festive Mode" : mode == GLOBE ? "Snow Globe" : "Classic Mode";
}

static bool showingGlobe(bool hostUp, bool qrActive) {
  if (mode == GLOBE) return true;
  if (mode == FESTIVE && !hostUp && qrActive && !qrOverride) return true;
  return false;
}

static bool snowActive(bool hostUp, bool qrActive) {
  if (mode == OFF) return false;
  if (showingGlobe(hostUp, qrActive)) return true;
  return mode == FESTIVE && hostUp;
}

// Compute live 360° gravity vector in screen pixels/ms
static void screenGravity(float &gx, float &gy) {
  // Waveshare 2.16" (MADCTL=0xA0): screen +X = -accelX, screen +Y = +accelY
  float rx = -axFast;
  float ry = ayFast;
  float mag = sqrtf(rx * rx + ry * ry);
  // Lying flat on desk (mag small): smoothly blend gentle downward drift so snow keeps falling
  if (mag < 0.25f) {
    float flatWeight = (0.25f - mag) / 0.25f;
    ry += 0.42f * flatWeight;
  }
  // Strong, responsive speed: ~0.34 px/ms at 1g tilt (traverses 480 px screen in ~1.4 s)
  gx = constrain(rx * 0.34f, -0.42f, 0.42f);
  gy = constrain(ry * 0.34f, -0.42f, 0.42f);
}

static void step(uint32_t dtMs, bool active, bool globeMode) {
  if (!active) return;
  initSnow();

  uint32_t now = millis();
  float kick = imuKick;
  if (kick > 0.01f) {
    imuKick = 0.0f;
    if (kick > 0.22f) blizzard = max(blizzard, min(0.95f, blizzard + kick * 0.55f));
  }

  float sx = sloshX, sy = sloshY;
  sloshX *= powf(0.990f, dtMs);
  sloshY *= powf(0.990f, dtMs);

  float gx, gy;
  screenGravity(gx, gy);

  // Staggered fireworks after a shake
  if (globeMode && queuedBursts > 0 && now >= nextQueuedBurstMs) {
    queuedBursts--;
    nextQueuedBurstMs = now + 280;
    int16_t fx = (queuedBursts == 1) ? random(295, 375) : random(180, 300);
    int16_t fy = random(75, 165);
    spawnFirework(fx, fy, 26);
  }

  // Occasional ambient shooting star & gentle magic firework in Snow Globe mode
  if (globeMode) {
    if (!meteor.alive && now >= nextMeteorMs) {
      spawnMeteor();
      nextMeteorMs = now + 6500 + random(0, 7000);
    }
    if (now >= nextAutoFireworkMs && queuedBursts == 0) {
      spawnFirework(random(90, 390), random(75, 165), 22);
      nextAutoFireworkMs = now + 11000 + random(0, 7000);
    }
    // Soft continuous golden ember drifting off the tree-top star
    static uint32_t lastEmberMs = 0;
    if (now - lastEmberMs > 160) {
      lastEmberMs = now;
      Spark *e = allocSpark();
      if (e) {
        e->x = e->px = 240 + random(-6, 7);
        e->y = e->py = 66 + random(-4, 5);
        e->vx = (random(-35, 36) / 1000.0f) + gx * 0.25f;
        e->vy = -0.04f - random(0, 35) / 1000.0f;
        e->born = now;
        e->life = 750 + random(0, 450);
        e->colour = rgb((now & 1) ? 0xFFD166 : 0xFFF4D6);
        e->kind = 2;
        e->alive = true;
      }
    }
  }

  float tSec = now / 1000.0f;
  int nActive = globeMode ? MAX_FLAKES : OVERLAY_FLAKES;
  float kVel = min(1.0f, dtMs / 95.0f);  // snappy ~95ms response to tilt changes!

  for (int i = 0; i < nActive; i++) {
    Flake &f = flakes[i];
    float depth = f.layer == 0 ? 0.55f : f.layer == 1 ? 0.95f : f.layer == 2 ? 1.35f : 1.15f;

    // Gentle flutter perpendicular to gravity
    float flutter = sinf(tSec * (1.8f + f.layer * 0.6f) + f.phase) * 0.032f * depth;

    // Swirling vortex during blizzard shake
    float swirlX = 0.0f, swirlY = 0.0f;
    if (blizzard > 0.02f) {
      float dx = f.x - 240.0f, dy = f.y - 230.0f;
      float r = sqrtf(dx * dx + dy * dy) + 12.0f;
      swirlX = blizzard * (-dy / r * 0.34f + sinf(tSec * 6.0f + f.phase) * 0.16f) * depth;
      swirlY = blizzard * (dx / r * 0.34f + cosf(tSec * 5.2f + f.phase) * 0.16f) * depth;
    }

    float targetVx = gx * depth + flutter + swirlX + sx * depth;
    float targetVy = gy * depth + swirlY + sy * depth;
    f.vx += (targetVx - f.vx) * kVel;
    f.vy += (targetVy - f.vy) * kVel;

    f.x += f.vx * dtMs;
    f.y += f.vy * dtMs;

    // Seamless 360-degree wrap on all 4 edges (supports upside-down & sideways snow!)
    if (f.y > LCD_H + 12) { f.y = -10; f.x = (float)random(0, LCD_W); }
    else if (f.y < -12) { f.y = LCD_H + 10; f.x = (float)random(0, LCD_W); }
    if (f.x > LCD_W + 12) { f.x = -10; f.y = (float)random(0, LCD_H); }
    else if (f.x < -12) { f.x = LCD_W + 10; f.y = (float)random(0, LCD_H); }
  }

  blizzard *= powf(0.9990f, dtMs);
  if (blizzard < 0.01f) blizzard = 0.0f;

  // Update fireworks & sparks (they also bend with real 360° gravity!)
  for (Spark &s : sparks) {
    if (!s.alive) continue;
    if (now - s.born >= s.life) { s.alive = false; continue; }
    s.px = s.x;
    s.py = s.y;
    s.x += s.vx * dtMs;
    s.y += s.vy * dtMs;
    if (s.kind == 0) {
      s.vx = s.vx * powf(0.9975f, dtMs) + gx * 0.00055f * dtMs;
      s.vy = s.vy * powf(0.9975f, dtMs) + gy * 0.00055f * dtMs;
    } else {
      s.vx *= powf(0.996f, dtMs);
      s.vy *= powf(0.996f, dtMs);
    }
  }

  // Update shooting star
  if (meteor.alive) {
    if (now - meteor.born >= meteor.life) meteor.alive = false;
    else {
      meteor.x += meteor.vx * dtMs;
      meteor.y += meteor.vy * dtMs;
    }
  }
}

static void drawSnowCrystal(int16_t x, int16_t y, int16_t r, uint16_t c) {
  gfx->drawFastHLine(x - r, y, r * 2 + 1, c);
  gfx->drawFastVLine(x, y - r, r * 2 + 1, c);
  int16_t d = (r * 7) / 10;
  if (d >= 1) {
    gfx->drawLine(x - d, y - d, x + d, y + d, c);
    gfx->drawLine(x - d, y + d, x + d, y - d, c);
  }
}

static void drawFlakeRange(int i0, int i1, float alphaScale) {
  initSnow();
  int end = min(i1, MAX_FLAKES);
  float t = millis() / 1000.0f;
  for (int i = i0; i < end; i++) {
    const Flake &f = flakes[i];
    int16_t px = (int16_t)f.x + driftX;
    int16_t py = (int16_t)f.y + driftY;
    if (px < -6 || px > LCD_W + 6 || py < -6 || py > LCD_H + 6) continue;
    if (f.layer == 0) {
      gfx->drawPixel(px, py, fade(rgb(0x9EC8F0), 0.65f * alphaScale));
    } else if (f.layer == 1) {
      gfx->fillCircle(px, py, 2, fade(rgb(0xEAF5FF), 0.90f * alphaScale));
    } else if (f.layer == 2) {
      drawSnowCrystal(px, py, 4, fade(0xFFFF, alphaScale));
      gfx->drawPixel(px, py, fade(rgb(0xBCE4FF), alphaScale));
    } else {
      // Magic shimmering golden stardust flake
      float tw = 0.55f + 0.45f * sinf(t * 5.0f + f.phase);
      uint16_t gc = fade(rgb(0xFFE082), tw * alphaScale);
      gfx->drawFastHLine(px - 2, py, 5, gc);
      gfx->drawFastVLine(px, py - 2, 5, gc);
      gfx->drawPixel(px, py, fade(0xFFFF, tw * alphaScale));
    }
  }
}

static void drawSparks() {
  uint32_t now = millis();
  for (const Spark &s : sparks) {
    if (!s.alive) continue;
    float age = (now - s.born) / (float)s.life;
    if (age >= 1.0f) continue;
    float k = age < 0.15f ? 1.0f : constrain(1.0f - (age - 0.15f) / 0.85f, 0.0f, 1.0f);
    int16_t x1 = (int16_t)s.x + driftX, y1 = (int16_t)s.y + driftY;
    if (x1 < -8 || x1 > LCD_W + 8 || y1 < -8 || y1 > LCD_H + 8) continue;
    if (s.kind == 0) {
      // Glowing firework streak (tail + hot core)
      int16_t tx = (int16_t)(s.x - s.vx * 55.0f) + driftX;
      int16_t ty = (int16_t)(s.y - s.vy * 55.0f) + driftY;
      gfx->drawLine(tx, ty, x1, y1, fade(s.colour, k * 0.72f));
      gfx->fillCircle(x1, y1, age < 0.45f ? 2 : 1, fade(mix(0xFFFF, s.colour, age * 0.8f), k));
    } else if (s.kind == 1) {
      int16_t r = age < 0.5f ? 5 : 3;
      uint16_t c = fade(s.colour, k);
      gfx->drawFastHLine(x1 - r, y1, r * 2 + 1, c);
      gfx->drawFastVLine(x1, y1 - r, r * 2 + 1, c);
      gfx->drawPixel(x1, y1, fade(0xFFFF, k));
    } else {
      gfx->fillCircle(x1, y1, 1, fade(s.colour, k * 0.85f));
    }
  }
}

static void drawGlowBulb(int16_t cx, int16_t cy, uint32_t hex, float pulse, int16_t coreR) {
  uint16_t col = rgb(hex);
  gfx->fillCircle(cx, cy, coreR + 5, fade(col, 0.14f + 0.18f * pulse));
  gfx->fillCircle(cx, cy, coreR + 2, fade(col, 0.36f + 0.30f * pulse));
  gfx->fillCircle(cx, cy, coreR, mix(fade(col, 0.65f), col, pulse));
  if (pulse > 0.35f) gfx->fillCircle(cx - 1, cy - 1, 1, fade(0xFFFF, pulse));
}

// Animated Northern Lights (Aurora Borealis) curtains over pure-black AMOLED sky
static void drawAurora(float t) {
  const uint16_t cMint = rgb(0x00F5B8);
  const uint16_t cCyan = rgb(0x00B4FF);
  const uint16_t cViolet = rgb(0xA44DFF);
  const uint16_t cPink = rgb(0xFF4DA6);

  for (int16_t sx = 24; sx <= 456; sx += 4) {
    float u = sx / 480.0f;
    float edgeFade = sinf(u * PI);  // fade softly toward curved screen edges
    if (edgeFade < 0.05f) continue;

    // Ribbon 1: emerald-cyan wave
    float w1 = sinf(sx * 0.017f + t * 1.15f) * 26.0f + sinf(sx * 0.037f - t * 0.75f) * 14.0f;
    int16_t y1 = 104 + (int16_t)w1;
    float intensity1 = (0.35f + 0.65f * (0.5f + 0.5f * sinf(sx * 0.025f - t * 1.6f))) * edgeFade;
    int16_t h1 = 44 + (int16_t)(intensity1 * 48.0f);
    uint16_t col1 = mix(cMint, cCyan, 0.5f + 0.5f * sinf(sx * 0.012f + t * 0.6f));
    int16_t px = X(sx);
    // Core bright ribbon + soft upward fade
    gfx->drawFastVLine(px, Y(y1 - h1 / 2), h1 / 2, fade(col1, 0.10f * intensity1));
    gfx->drawFastVLine(px, Y(y1), h1 / 3, fade(col1, 0.24f * intensity1));
    gfx->drawFastVLine(px, Y(y1 + h1 / 3), h1 / 5, fade(col1, 0.14f * intensity1));

    // Ribbon 2: violet-magenta upper shimmer
    float w2 = sinf(sx * 0.021f - t * 0.9f + 2.0f) * 22.0f + cosf(sx * 0.013f + t * 0.5f) * 14.0f;
    int16_t y2 = 66 + (int16_t)w2;
    float intensity2 = (0.30f + 0.70f * (0.5f + 0.5f * cosf(sx * 0.029f + t * 1.3f))) * edgeFade;
    int16_t h2 = 28 + (int16_t)(intensity2 * 34.0f);
    uint16_t col2 = mix(cViolet, cPink, 0.5f + 0.5f * sinf(sx * 0.019f - t * 0.8f));
    gfx->drawFastVLine(px + 2, Y(y2 - h2 / 2), h2, fade(col2, 0.16f * intensity2));
  }
}

static void drawMoon() {
  int16_t mx = X(84), my = Y(82);
  gfx->fillCircle(mx, my, 32, fade(rgb(0xFFE699), 0.08f));
  gfx->fillCircle(mx, my, 24, fade(rgb(0xFFE699), 0.16f));
  gfx->fillCircle(mx, my, 17, rgb(0xFFF3C4));
  // Carve crescent shadow
  gfx->fillCircle(mx + 8, my - 5, 15, C_BG);
}

static void drawMeteor() {
  if (!meteor.alive) return;
  float age = (millis() - meteor.born) / (float)meteor.life;
  if (age >= 1.0f) return;
  float k = sinf(age * PI);
  int16_t hx = (int16_t)meteor.x + driftX;
  int16_t hy = (int16_t)meteor.y + driftY;
  int16_t tx = (int16_t)(meteor.x - meteor.vx * 115.0f) + driftX;
  int16_t ty = (int16_t)(meteor.y - meteor.vy * 115.0f) + driftY;
  gfx->drawLine(tx, ty, hx, hy, fade(rgb(0x88D8FF), k * 0.55f));
  gfx->drawLine((tx + hx) / 2, (ty + hy) / 2, hx, hy, fade(rgb(0xFFF6D6), k * 0.90f));
  gfx->fillCircle(hx, hy, 2, fade(0xFFFF, k));
}

// Delicate top fairy-light string for online Tokenbox Festive Mode
static void drawTopGarland() {
  float t = millis() / 1000.0f;
  const int N = 9;
  const int16_t x0 = 84, x1 = 396;
  int16_t prevX = 0, prevY = 0;
  uint16_t wireCol = rgb(0x1E5636);
  for (int i = 0; i < N; i++) {
    float u = i / (float)(N - 1);
    int16_t bx = X(x0 + (int16_t)((x1 - x0) * u));
    int16_t by = Y(12 + (int16_t)(sinf(u * PI) * 10.0f));
    if (i > 0) gfx->drawLine(prevX, prevY, bx, by, wireCol);
    prevX = bx;
    prevY = by;
  }
  for (int i = 0; i < N; i++) {
    float u = i / (float)(N - 1);
    int16_t bx = X(x0 + (int16_t)((x1 - x0) * u));
    int16_t by = Y(15 + (int16_t)(sinf(u * PI) * 10.0f));
    float p = 0.5f + 0.5f * sinf(t * 2.5f + i * 0.85f);
    drawGlowBulb(bx, by, GARLAND_HEX[i], p, 2);
  }
}

static void drawOverlayBack() {
  drawFlakeRange(0, OVERLAY_FLAKES, 0.52f);
}

static void drawOverlayFront() {
  drawTopGarland();
  drawSparks();
}

static void drawFivePointStar(int16_t cx, int16_t cy, int16_t rOut, int16_t rIn, uint16_t col) {
  int16_t px[10], py[10];
  for (int i = 0; i < 10; i++) {
    float a = -PI / 2.0f + i * (PI / 5.0f);
    float r = (i & 1) ? rIn : rOut;
    px[i] = cx + (int16_t)roundf(cosf(a) * r);
    py[i] = cy + (int16_t)roundf(sinf(a) * r);
  }
  for (int i = 0; i < 10; i++) {
    int j = (i + 1) % 10;
    gfx->fillTriangle(cx, cy, px[i], py[i], px[j], py[j], col);
  }
}

static void drawGiftBox(int16_t x, int16_t y, int16_t w, int16_t h, uint32_t boxHex, uint32_t ribHex) {
  uint16_t box = rgb(boxHex);
  uint16_t dark = fade(box, 0.60f);
  uint16_t rib = rgb(ribHex);
  // Subtle colored bounce light onto the snow below
  gfx->fillRoundRect(x - 4, y + h - 2, w + 8, 6, 3, fade(box, 0.25f));
  gfx->fillRoundRect(x, y, w, h, 3, box);
  gfx->fillRoundRect(x - 1, y - 4, w + 2, 6, 2, mix(box, 0xFFFF, 0.18f));
  gfx->drawFastHLine(x, y + 2, w, dark);
  gfx->fillRect(x + w / 2 - 2, y - 4, 4, h + 4, rib);
  gfx->fillRect(x, y + h / 2 - 2, w, 3, rib);
  gfx->fillCircle(x + w / 2 - 4, y - 6, 3, rib);
  gfx->fillCircle(x + w / 2 + 4, y - 6, 3, rib);
}

// 3D cone helix lights wrapping smoothly around the Christmas tree
static void drawSpiralLights(float t, bool frontPass) {
  const int COUNT = 52;
  const float TURNS = 4.5f;
  const float yTop = 86.0f, yBot = 334.0f;
  float rotSpeed = 1.35f + blizzard * 3.0f;

  for (int i = 0; i < COUNT; i++) {
    float u = i / (float)(COUNT - 1);  // 0 = top, 1 = bottom
    float ang = u * TURNS * 2.0f * PI - t * rotSpeed;
    float depth = cosf(ang);  // +1 = closest to viewer, -1 = behind tree
    if (frontPass ? (depth < -0.08f) : (depth >= -0.08f)) continue;

    float radius = 12.0f + powf(u, 0.92f) * 114.0f;
    int16_t lx = X(240 + (int16_t)(sinf(ang) * radius));
    int16_t ly = Y((int16_t)(yTop + u * (yBot - yTop) + depth * (5.0f + u * 8.0f)));
    uint32_t hex = FESTIVE_PAL[i % 6];

    if (frontPass) {
      float vis = constrain((depth + 0.1f) / 1.1f, 0.0f, 1.0f);
      float twinkle = 0.55f + 0.45f * sinf(t * (3.2f + blizzard * 4.0f) + i * 0.7f);
      float p = vis * twinkle;
      int16_t r = (i % 4 == 0) ? 4 : 3;
      drawGlowBulb(lx, ly, hex, p, r);
    } else {
      // Dim glowing rim peeks on the back side of the tree
      uint16_t c = fade(rgb(hex), 0.25f);
      gfx->fillCircle(lx, ly, 2, c);
    }
  }
}

static void drawGlobePage(bool hostUp) {
  initSnow();
  float t = millis() / 1000.0f;

  // 1. Shimmering Aurora Borealis + Crescent Moon + Stars + Shooting Star
  drawAurora(t);
  drawMoon();
  for (const Star &st : SKY_STARS) {
    float p = 0.30f + 0.70f * (0.5f + 0.5f * sinf(t * 2.4f + st.phase * 0.1f));
    int16_t sx = X(st.x), sy = Y(st.y);
    uint16_t c = fade(rgb(0xE6F4FF), p);
    if (st.size >= 2) {
      gfx->drawFastHLine(sx - 2, sy, 5, fade(c, 0.55f));
      gfx->drawFastVLine(sx, sy - 2, 5, fade(c, 0.55f));
      gfx->drawPixel(sx, sy, c);
    } else {
      gfx->drawPixel(sx, sy, c);
    }
  }
  drawMeteor();

  // 2. Back snow layer + back-side fireworks
  drawFlakeRange(0, 58, 0.75f);
  drawSparks();

  // 3. Soft moonlit snowy horizon hills
  gfx->fillCircle(X(135), Y(545), 220, rgb(0x132234));
  gfx->fillCircle(X(360), Y(550), 220, rgb(0x182A3E));
  gfx->fillCircle(X(240), Y(598), 260, rgb(0x21364C));
  // Subtle warm tree glow reflected onto snowbank
  gfx->fillCircle(X(240), Y(384), 68, fade(rgb(0xFFAE33), 0.08f));
  for (int16_t dx = -224; dx <= 224; dx += 2) {
    int16_t rx = X(240 + dx);
    int16_t ry = Y(368 + (dx * dx) / 1450);
    gfx->fillRect(rx, ry, 2, 3, rgb(0xA6CCE8));
  }

  // 4. Back pass of 3D helical tree lights
  drawSpiralLights(t, false);

  // 5. Tree trunk
  gfx->fillRoundRect(X(226), Y(330), 28, 40, 3, rgb(0x5E3A22));
  gfx->fillRect(X(242), Y(330), 12, 40, rgb(0x3D2314));

  // 6. Lush 6-tier evergreen Christmas tree with emerald-teal lit boughs & snow tips
  struct Tier { int16_t topY, botY, halfW; };
  const Tier tiers[6] = {
      {266, 344, 128},
      {222, 298, 110},
      {180, 252, 92},
      {142, 208, 74},
      {106, 166, 54},
      {76, 126, 34},
  };
  const uint16_t pineDeep = rgb(0x072E1C);
  const uint16_t pineMid = rgb(0x0F5E38);
  const uint16_t pineBright = rgb(0x1E9258);
  const uint16_t pineAurora = rgb(0x28B884);
  const uint16_t snowHi = rgb(0xE2F3FF);

  for (int i = 0; i < 6; i++) {
    const Tier &tr = tiers[i];
    int16_t cx = X(240);
    int16_t ty = Y(tr.topY), by = Y(tr.botY);
    gfx->fillTriangle(cx, ty, cx - tr.halfW, by, cx + tr.halfW, by, pineDeep);
    gfx->fillTriangle(cx, ty + 2, cx - tr.halfW + 4, by - 2, cx + tr.halfW - 10, by - 2, pineMid);
    gfx->fillTriangle(cx, ty + 4, cx - tr.halfW + 10, by - 5, cx + 6, by - 6, pineBright);
    gfx->fillTriangle(cx, ty + 6, cx - tr.halfW + 14, by - 8, cx - 10, by - 8, pineAurora);
    // Frosted snow-draped bough tips
    gfx->fillCircle(cx - tr.halfW + 7, by - 2, 4, snowHi);
    gfx->fillCircle(cx - tr.halfW + 15, by - 1, 3, rgb(0xBCE0F8));
    gfx->fillCircle(cx + tr.halfW - 7, by - 2, 3, rgb(0x8BB2CC));
  }

  // 7. Front pass of 52 glowing 3D spiral lights sweeping across the tree!
  drawSpiralLights(t, true);

  // 8. Wrapped gift boxes tucked beneath the tree
  drawGiftBox(X(150), Y(340), 34, 28, 0xE02D52, 0xFFD166);
  drawGiftBox(X(286), Y(342), 32, 26, 0x2680EB, 0xFFF4D6);
  drawGiftBox(X(192), Y(350), 22, 18, 0x16B885, 0xFF4D6D);

  // 9. Blazing Tree-Top Starburst with rotating 8-ray diffraction spikes
  int16_t starX = X(240), starY = Y(68);
  float sp = 0.65f + 0.35f * sinf(t * (3.0f + blizzard * 4.0f));
  gfx->fillCircle(starX, starY, 30, fade(rgb(0xFF9F1C), 0.14f * sp));
  gfx->fillCircle(starX, starY, 20, fade(rgb(0xFFD166), 0.28f * sp));
  // Rotating diagonal light rays
  float rAng = t * 0.65f;
  int16_t rLong = 24 + (int16_t)(sp * 10);
  int16_t rShort = 14 + (int16_t)(sp * 6);
  uint16_t rayCol = fade(rgb(0xFFE9A8), 0.70f * sp);
  for (int k = 0; k < 4; k++) {
    float a = rAng + k * (PI / 4.0f);
    int16_t len = (k & 1) ? rShort : rLong;
    int16_t dx = (int16_t)roundf(cosf(a) * len);
    int16_t dy = (int16_t)roundf(sinf(a) * len);
    gfx->drawLine(starX - dx, starY - dy, starX + dx, starY + dy, rayCol);
  }
  drawFivePointStar(starX, starY, 16, 6, mix(rgb(0xFFD166), 0xFFFF, sp * 0.7f));
  gfx->fillCircle(starX, starY, 4, 0xFFFF);

  // 10. Subtle frosted snow-globe glass highlight glint (top-left)
  for (int k = 0; k < 18; k++) {
    float a = 2.15f + k * 0.032f;
    int16_t gx = 240 + (int16_t)(cosf(a) * 212.0f);
    int16_t gy = 240 - (int16_t)(sinf(a) * 212.0f);
    gfx->fillCircle(gx, gy, 1, fade(rgb(0xC8EAFF), 0.28f * sinf(k / 17.0f * PI)));
  }

  // 11. Festive greeting typography
  text(CX + 1, 422, "Merry Christmas", u8g2_font_helvB24_tr, rgb(0x3E260A), -1);
  text(CX, 420, "Merry Christmas", u8g2_font_helvB24_tr, rgb(0xFFF6DC), -1);
  if (hostUp) {
    text(CX, 448, "tilt & shake  -  tap for fireworks  -  KEY to switch", u8g2_font_helvR10_tr, rgb(0x88AEC8), -1);
  } else {
    text(CX, 448, "tilt & shake for blizzard  -  tap for setup", u8g2_font_helvR10_tr, rgb(0x88AEC8), -1);
  }

  // 12. Foreground snow crystals + magic gold stardust
  drawFlakeRange(58, MAX_FLAKES, 1.0f);
}

}  // namespace xmas
