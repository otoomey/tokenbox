// 3D spinning gold coin shower triggered when tokens are burned.
// Included by main.cpp after christmas.h so coins obey the same 360° IMU gravity.
#pragma once

namespace coins {

struct Coin {
  float x, y;
  float vx, vy;
  float spin, spinVel;
  int8_t r;
  uint8_t bounces;
  uint32_t born = 0, life = 0;
  bool alive = false;
};

struct Glint {
  float x, y, vx, vy;
  uint32_t born = 0, life = 0;
  bool alive = false;
};

static const int MAX_COINS = 42;
static const int MAX_GLINTS = 40;
static Coin pool[MAX_COINS];
static Glint glints[MAX_GLINTS];

static Coin *allocCoin() {
  Coin *oldest = &pool[0];
  uint32_t minBorn = UINT32_MAX;
  for (Coin &c : pool) {
    if (!c.alive) return &c;
    if (c.born < minBorn) { minBorn = c.born; oldest = &c; }
  }
  return oldest;
}

static void spawnGlints(int16_t cx, int16_t cy, int count = 4) {
  uint32_t now = millis();
  for (int i = 0; i < count; i++) {
    Glint *g = nullptr;
    uint32_t minBorn = UINT32_MAX;
    for (Glint &q : glints) {
      if (!q.alive) { g = &q; break; }
      if (q.born < minBorn) { minBorn = q.born; g = &q; }
    }
    if (!g) continue;
    float ang = random(0, 628) / 100.0f;
    float spd = 0.06f + random(0, 120) / 1000.0f;
    g->x = cx;
    g->y = cy;
    g->vx = cosf(ang) * spd;
    g->vy = sinf(ang) * spd - 0.05f;
    g->born = now;
    g->life = 280 + random(0, 260);
    g->alive = true;
  }
}

static void spawnOne(int16_t x, int16_t y, int8_t radius, float boost = 1.0f) {
  Coin *c = allocCoin();
  c->x = x;
  c->y = y;
  c->vx = (random(-230, 231) / 1000.0f) * boost;
  c->vy = (-0.16f - random(0, 240) / 1000.0f) * boost;  // fountain pop upward first
  c->spin = random(0, 628) / 100.0f;
  c->spinVel = (random(0, 2) ? 1.0f : -1.0f) * (0.009f + random(0, 90) / 10000.0f);
  c->r = radius;
  c->bounces = 0;
  c->born = millis();
  c->life = 2400 + random(0, 900);
  c->alive = true;
}

// Fountain coins from the hero token counter proportional to burned tokens
static void spawnForTokens(uint64_t stepTokens) {
  int count = stepTokens >= 20000 ? 3 : stepTokens >= 3000 ? 2 : 1;
  int8_t rad = stepTokens >= 20000 ? 15 : stepTokens >= 3000 ? 12 : 10;
  for (int i = 0; i < count; i++) {
    int16_t sx = 240 + random(-115, 116);
    int16_t sy = 186 + random(-22, 23);
    spawnOne(sx, sy, rad + random(-1, 2));
  }
  if (stepTokens >= 15000) audio::playCoinCascade(5);
  else audio::playCoinSpawn((uint8_t)rad);
}

static void spawnBurst(int count = 14) {
  for (int i = 0; i < count; i++) {
    int16_t sx = 240 + random(-110, 111);
    int16_t sy = 175 + random(-30, 31);
    spawnOne(sx, sy, random(10, 16), 1.15f);
  }
  audio::playCoinCascade(7);
}

static bool step(uint32_t dtMs) {
  bool any = false;
  uint32_t now = millis();

  // Pull live 360° gravity from xmas (normalized to snappy coin fall acceleration)
  float gx, gy;
  xmas::screenGravity(gx, gy);
  float gMag = sqrtf(gx * gx + gy * gy);
  float ax = gMag > 0.01f ? (gx / gMag) * 0.00125f : 0.0f;
  float ay = gMag > 0.01f ? (gy / gMag) * 0.00125f : 0.00125f;

  for (Coin &c : pool) {
    if (!c.alive) continue;
    if (now - c.born >= c.life) { c.alive = false; continue; }

    c.vx += ax * dtMs;
    c.vy += ay * dtMs;
    c.x += c.vx * dtMs;
    c.y += c.vy * dtMs;
    c.spin += c.spinVel * dtMs;

    // Bounce off screen boundaries (up to 2 bounces with golden clink glints)
    const float margin = 16.0f + c.r;
    bool hit = false;
    if (c.y > LCD_H - margin && c.vy > 0.05f && c.bounces < 2) {
      c.y = LCD_H - margin;
      c.vy = -c.vy * 0.48f;
      c.vx *= 0.85f;
      c.spinVel *= 0.85f;
      hit = true;
    } else if (c.y < margin && c.vy < -0.05f && c.bounces < 2) {
      c.y = margin;
      c.vy = -c.vy * 0.48f;
      hit = true;
    }
    if (c.x < margin && c.vx < -0.05f && c.bounces < 2) {
      c.x = margin;
      c.vx = -c.vx * 0.55f;
      hit = true;
    } else if (c.x > LCD_W - margin && c.vx > 0.05f && c.bounces < 2) {
      c.x = LCD_W - margin;
      c.vx = -c.vx * 0.55f;
      hit = true;
    }
    if (hit) {
      c.bounces++;
      spawnGlints((int16_t)c.x, (int16_t)c.y, 4);
      audio::playCoinBounce(c.bounces);
    }

    if (c.x < -30 || c.x > LCD_W + 30 || c.y < -30 || c.y > LCD_H + 30) {
      c.alive = false;
      continue;
    }
    any = true;
  }

  for (Glint &g : glints) {
    if (!g.alive) continue;
    if (now - g.born >= g.life) { g.alive = false; continue; }
    g.x += g.vx * dtMs;
    g.y += g.vy * dtMs;
    g.vx *= powf(0.995f, dtMs);
    g.vy *= powf(0.995f, dtMs);
    any = true;
  }

  return any;
}

// Vector '$' glyph scaled to coin face width (fast, crisp, zero font overhead)
static void drawDollarMark(int16_t cx, int16_t cy, int16_t rx, int16_t ry, uint16_t col) {
  int16_t w = max<int16_t>(2, (rx * 45) / 100);
  int16_t h = max<int16_t>(4, (ry * 52) / 100);
  // Center vertical stem
  gfx->drawFastVLine(cx, cy - h - 1, h * 2 + 3, col);
  // S top, mid, bottom bars
  gfx->drawFastHLine(cx - w + 1, cy - h + 1, w * 2 - 1, col);
  gfx->drawFastHLine(cx - w + 1, cy, w * 2 - 1, col);
  gfx->drawFastHLine(cx - w + 1, cy + h - 1, w * 2 - 1, col);
  // Left upper vertical & right lower vertical
  gfx->drawFastVLine(cx - w + 1, cy - h + 1, h, col);
  gfx->drawFastVLine(cx + w - 1, cy, h, col);
}

static void draw() {
  uint32_t now = millis();
  for (const Coin &c : pool) {
    if (!c.alive) continue;
    float age = (now - c.born) / (float)c.life;
    if (age >= 1.0f) continue;
    float alpha = age < 0.75f ? 1.0f : constrain((1.0f - age) / 0.25f, 0.0f, 1.0f);

    int16_t px = (int16_t)c.x + driftX;
    int16_t py = (int16_t)c.y + driftY;
    float cs = cosf(c.spin);
    float facing = fabsf(cs);  // 0 = edge-on, 1 = face-on
    int16_t rx = max<int16_t>(2, (int16_t)roundf(facing * c.r));
    int16_t ry = c.r;

    // 1. 3D metallic edge thickness (burnished deep gold offset behind face)
    int16_t edgeDx = (cs >= 0.0f ? 3 : -3);
    uint16_t edgeCol = fade(rgb(0x9E5A06), alpha);
    gfx->fillEllipse(px + edgeDx, py, rx, ry, edgeCol);

    // 2. Main gold coin face (brightens with specular sheen when face-on)
    uint16_t faceBase = mix(rgb(0xE08E0B), rgb(0xFFD54F), facing);
    uint16_t faceCol = fade(faceBase, alpha);
    gfx->fillEllipse(px, py, rx, ry, faceCol);

    // 3. Bright specular rim & inner stamped ring
    if (rx >= 4) {
      gfx->drawEllipse(px, py, rx, ry, fade(rgb(0xFFF3B0), alpha));
    }
    if (rx >= 6 && ry >= 8) {
      gfx->drawEllipse(px, py, rx - 3, ry - 3, fade(rgb(0xB86A08), alpha * 0.85f));
      drawDollarMark(px, py, rx, ry, fade(rgb(0x8C4B04), alpha));
      drawDollarMark(px - 1, py - 1, rx, ry, fade(rgb(0xFFF7CC), alpha * 0.9f));
    } else if (rx <= 3) {
      // Bright metallic glint when spinning edge-on!
      gfx->drawFastVLine(px, py - ry + 2, ry * 2 - 4, fade(0xFFFF, alpha));
    }
  }

  for (const Glint &g : glints) {
    if (!g.alive) continue;
    float age = (now - g.born) / (float)g.life;
    if (age >= 1.0f) continue;
    float k = 1.0f - age;
    int16_t px = (int16_t)g.x + driftX;
    int16_t py = (int16_t)g.y + driftY;
    int16_t r = age < 0.4f ? 3 : 2;
    uint16_t col = fade(rgb(0xFFE57F), k);
    gfx->drawFastHLine(px - r, py, r * 2 + 1, col);
    gfx->drawFastVLine(px, py - r, r * 2 + 1, col);
    gfx->drawPixel(px, py, fade(0xFFFF, k));
  }
}

}  // namespace coins
