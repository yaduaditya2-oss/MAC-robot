#include "activities.h"
#include "faces.h"
#include "sounds.h"
#include "config.h"
#include <U8g2lib.h>
#include <math.h>

// ================================================================
//  MAC plays by himself. Every game has a little "AI player" with a small chance of
//  making a mistake, so you also see game-over screens and restarts.
//  Physics uses real elapsed time, so the speed does not depend on the frame rate.
// ================================================================

static inline float frnd() { return (float)random(0, 10000) / 10000.0f; }
static inline float fclamp(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }

static unsigned long lastFrameMs = 0;
static float stepDt() {                                  // seconds since the previous frame (clamped)
  unsigned long now = millis();
  float dt = (lastFrameMs == 0) ? 0.03f : (float)(now - lastFrameMs) / 1000.0f;
  lastFrameMs = now;
  return fclamp(dt, 0.005f, 0.08f);
}

static void txt(U8G2* d, int x, int y, const char* s) { d->setFont(u8g2_font_5x7_tr); d->drawStr(x, y, s); }
static void centerTxt(U8G2* d, int y, const char* s) { d->setFont(u8g2_font_5x7_tr); d->drawStr(64 - d->getStrWidth(s) / 2, y, s); }

// ---------------------------------------------------------------
//  PONG: ball flies left <-> right, the two bars slide up and down
// ---------------------------------------------------------------
namespace pong {
  static float bx, by, vx, vy, ly, ry, errL, errR, pauseT;
  static int sl, sr;
  static const int PH = 14, TOP = 10, BOT = 62;
  static unsigned long lastWall = 0, lastHit = 0;

  static void serve(int dir) {
    bx = 64; by = 36; vx = 62.0f * dir; vy = (frnd() - 0.5f) * 70.0f; pauseT = 0.7f;
    errL = (random(0, 100) < 22) ? ((random(0, 2) ? 1 : -1) * (11 + frnd() * 6)) : (frnd() - 0.5f) * 8;   // sometimes the bar misses on purpose
    errR = (random(0, 100) < 22) ? ((random(0, 2) ? 1 : -1) * (11 + frnd() * 6)) : (frnd() - 0.5f) * 8;
  }
  static void begin() { ly = ry = 36; sl = sr = 0; serve(random(0, 2) ? 1 : -1); lastFrameMs = 0; }

  static void frame(U8G2* d, float dt) {
    if (pauseT > 0) pauseT -= dt;
    else {
      bx += vx * dt; by += vy * dt;
      if (by < TOP + 2) { by = TOP + 2; vy = -vy; if (millis() - lastWall > 120) { soundPlay(SND_PONG_WALL); lastWall = millis(); } }
      if (by > BOT - 2) { by = BOT - 2; vy = -vy; if (millis() - lastWall > 120) { soundPlay(SND_PONG_WALL); lastWall = millis(); } }
      // paddles follow the ball (with a speed limit and a built-in aiming error)
      float tl = (vx < 0 ? by + errL : 36), tr = (vx > 0 ? by + errR : 36);
      float sp = 52.0f * dt;
      ly += fclamp(tl - ly, -sp, sp); ry += fclamp(tr - ry, -sp, sp);
      ly = fclamp(ly, TOP + PH / 2, BOT - PH / 2); ry = fclamp(ry, TOP + PH / 2, BOT - PH / 2);
      // hits
      if (vx < 0 && bx < 7 && bx > 2 && fabsf(by - ly) <= PH / 2 + 2) {
        bx = 7; vx = -vx * 1.05f; vy += (by - ly) * 5.0f; soundPlay(SND_PONG_HIT);
        errL = (random(0, 100) < 22) ? ((random(0, 2) ? 1 : -1) * (11 + frnd() * 6)) : (frnd() - 0.5f) * 8;
      }
      if (vx > 0 && bx > 121 && bx < 126 && fabsf(by - ry) <= PH / 2 + 2) {
        bx = 121; vx = -vx * 1.05f; vy += (by - ry) * 5.0f; soundPlay(SND_PONG_HIT);
        errR = (random(0, 100) < 22) ? ((random(0, 2) ? 1 : -1) * (11 + frnd() * 6)) : (frnd() - 0.5f) * 8;
      }
      vx = fclamp(vx, -120, 120); vy = fclamp(vy, -80, 80);
      if (bx < -2)  { sr++; soundPlay(SND_PONG_SCORE); serve(1); }
      if (bx > 130) { sl++; soundPlay(SND_PONG_SCORE); serve(-1); }
      if (sl > 9 || sr > 9) { sl = sr = 0; }
    }
    d->clearBuffer(); d->setDrawColor(1);
    d->drawHLine(0, TOP - 1, 128); d->drawHLine(0, BOT + 1, 128);
    for (int y = TOP + 2; y < BOT; y += 6) d->drawVLine(64, y, 3);
    char b[4];
    d->setFont(u8g2_font_6x10_tr);
    snprintf(b, sizeof(b), "%d", sl); d->drawStr(46, 9, b);
    snprintf(b, sizeof(b), "%d", sr); d->drawStr(76, 9, b);
    d->drawBox(2, (int)ly - PH / 2, 3, PH); d->drawBox(123, (int)ry - PH / 2, 3, PH);
    d->drawBox((int)bx - 1, (int)by - 1, 3, 3);
    d->sendBuffer();
  }
}

// ---------------------------------------------------------------
//  FLAPPY BIRD
// ---------------------------------------------------------------
namespace flappy {
  struct Pipe { float x; float gy; bool scored; };
  static Pipe pipes[3];
  static float by, vy, deadT;
  static int score, best;
  static bool dead;
  static float missOffset;
  static const float BX = 28, GAP = 25, SPEED = 38;

  static void spawn(Pipe& p, float x) { p.x = x; p.gy = 20 + frnd() * 22; p.scored = false; }
  static void begin() {
    by = 30; vy = 0; score = 0; dead = false; deadT = 0; missOffset = 0; lastFrameMs = 0;
    for (int i = 0; i < 3; i++) spawn(pipes[i], 100 + i * 58);
  }
  static void drawBird(U8G2* d, int x, int y, bool up) {
    d->drawDisc(x, y, 4);
    d->setDrawColor(0); d->drawPixel(x + 2, y - 1); d->drawLine(x - 3, y + (up ? -1 : 1), x - 1, y + (up ? -1 : 1)); d->setDrawColor(1);
    d->drawTriangle(x + 4, y - 1, x + 8, y + 1, x + 4, y + 2);
  }
  static void frame(U8G2* d, float dt) {
    static bool up = false;
    if (!dead) {
      // the bot aims for the middle of the next gap (sometimes a bit off -> crash)
      Pipe* nx = &pipes[0];
      for (int i = 0; i < 3; i++) if (pipes[i].x + 9 > BX - 5 && (pipes[i].x < nx->x || nx->x + 9 < BX - 5)) nx = &pipes[i];
      float target = nx->gy + missOffset + 3;
      if (by > target && vy > -10) { vy = -92; up = true; soundPlay(SND_FLAP); }
      vy += 255.0f * dt; by += vy * dt;
      if (vy > 0) up = false;
      for (int i = 0; i < 3; i++) {
        pipes[i].x -= SPEED * dt;
        if (!pipes[i].scored && pipes[i].x + 9 < BX - 4) {
          pipes[i].scored = true; score++; soundPlay(SND_FLAP_SCORE);
          missOffset = (random(0, 100) < 14) ? ((random(0, 2) ? 1 : -1) * (GAP / 2 + 5)) : 0;     // now and then the bot messes up
        }
        if (pipes[i].x < -12) { float far = 0; for (int k = 0; k < 3; k++) if (pipes[k].x > far) far = pipes[k].x; spawn(pipes[i], far + 58); }
        if (BX + 4 > pipes[i].x && BX - 4 < pipes[i].x + 9 && (by - 4 < pipes[i].gy - GAP / 2 || by + 4 > pipes[i].gy + GAP / 2)) dead = true;
      }
      if (by > 57) { by = 57; dead = true; }
      if (by < 2) { by = 2; vy = 0; }
      if (dead) { deadT = 0; vy = -40; soundPlay(SND_FLAP_HIT); if (score > best) best = score; }
    } else {
      deadT += dt; vy += 255.0f * dt; by += vy * dt; if (by > 57) by = 57;
      if (deadT > 1.0f && deadT - dt <= 1.0f) soundPlay(SND_GAME_OVER);
      if (deadT > 2.3f) begin();
    }
    d->clearBuffer(); d->setDrawColor(1);
    for (int i = 0; i < 3; i++) {
      int x = (int)pipes[i].x; int top = (int)(pipes[i].gy - GAP / 2), bot = (int)(pipes[i].gy + GAP / 2);
      d->drawBox(x + 1, 0, 7, top - 4); d->drawBox(x, top - 4, 9, 4);
      d->drawBox(x, bot, 9, 4); d->drawBox(x + 1, bot + 4, 7, 60 - bot);
      d->setDrawColor(0); d->drawVLine(x + 3, 2, top - 8); d->drawVLine(x + 3, bot + 6, 52 - bot); d->setDrawColor(1);
    }
    d->drawHLine(0, 61, 128);
    for (int x = -((int)(millis() / 40) % 8); x < 128; x += 8) d->drawLine(x, 63, x + 3, 61);
    drawBird(d, (int)BX, (int)by, up);
    char b[16]; snprintf(b, sizeof(b), "%d", score);
    d->setFont(u8g2_font_helvB12_tr); d->drawStr(64 - d->getStrWidth(b) / 2, 14, b);
    if (dead && deadT > 0.2f) { d->setDrawColor(0); d->drawBox(30, 24, 68, 16); d->setDrawColor(1); d->drawFrame(30, 24, 68, 16); centerTxt(d, 35, "GAME OVER"); }
    d->sendBuffer();
  }
}

// ---------------------------------------------------------------
//  MARIO-style runner: pipes, goombas, pits, coins and ? blocks
// ---------------------------------------------------------------
namespace runner {
  enum { O_NONE, O_PIPE, O_GOOMBA, O_PIT, O_COINS, O_BLOCK };
  struct Obj { uint8_t type; float x; bool done; float aux; };
  static Obj obs[5];
  static float hy, hvy, nextSpawn, popT, cloudX;
  static int coins;
  static bool inAir;
  static float flashT;
  static const float HX = 30, GROUND = 52, SPEED = 46;

  static float widthOf(const Obj& o) { return o.type == O_PIPE ? 12 : o.type == O_GOOMBA ? 9 : o.type == O_PIT ? 22 : o.type == O_BLOCK ? 10 : 30; }

  static void spawn() {
    for (auto& o : obs) if (o.type == O_NONE) {
      int r = random(0, 100);
      o.type = r < 28 ? O_PIPE : r < 52 ? O_GOOMBA : r < 66 ? O_PIT : r < 84 ? O_COINS : O_BLOCK;
      o.x = 136; o.done = false; o.aux = 0; return;
    }
  }
  static void begin() {
    for (auto& o : obs) o.type = O_NONE;
    hy = GROUND; hvy = 0; coins = 0; nextSpawn = 0.2f; inAir = false; flashT = 0; popT = 0; cloudX = 90; lastFrameMs = 0;
  }
  static void jump(float v = -150) { if (!inAir) { hvy = v; inAir = true; soundPlay(SND_MARIO_JUMP); } }

  static void drawHero(U8G2* d, int x, int y, bool run) {              // x = centre, y = feet
    d->drawBox(x - 3, y - 18, 7, 3);                                    // cap
    d->drawBox(x - 2, y - 21, 5, 3); d->drawBox(x + 2, y - 17, 5, 2);  // brim
    d->drawBox(x - 2, y - 15, 5, 4);                                    // face
    d->setDrawColor(0); d->drawPixel(x + 1, y - 14); d->setDrawColor(1);
    d->drawBox(x - 3, y - 11, 7, 6);                                    // overalls
    d->drawBox(x - 5, y - 10, 2, 4); d->drawBox(x + 4, y - 10, 2, 4);  // arms
    if (inAir) { d->drawBox(x - 4, y - 5, 3, 5); d->drawBox(x + 2, y - 5, 4, 3); }
    else if (run && ((millis() / 110) & 1)) { d->drawBox(x - 4, y - 5, 3, 5); d->drawBox(x + 2, y - 3, 3, 3); }
    else { d->drawBox(x - 3, y - 5, 3, 5); d->drawBox(x + 1, y - 5, 3, 5); }
  }

  static void frame(U8G2* d, float dt) {
    nextSpawn -= dt;
    if (nextSpawn <= 0) { spawn(); nextSpawn = 1.5f + frnd() * 1.6f; }
    cloudX -= 8 * dt; if (cloudX < -26) cloudX = 140;
    if (flashT > 0) flashT -= dt;

    // ---- bot: look at the nearest thing ahead ----
    Obj* nx = nullptr;
    for (auto& o : obs) if (o.type != O_NONE && !o.done && o.x + widthOf(o) > HX - 6 && (!nx || o.x < nx->x)) nx = &o;
    if (nx && !inAir) {
      float dist = nx->x - (HX + 4);
      if (nx->type == O_PIPE   && dist < 15 && dist > 0) jump(-150);
      if (nx->type == O_GOOMBA && dist < 15 && dist > 0) jump(-150);
      if (nx->type == O_PIT    && dist < 7  && dist > 0) jump(-165);
      if (nx->type == O_BLOCK  && dist < 5  && dist > -4) jump(-190);     // bonk the ? block from below
      if (nx->type == O_COINS  && dist < 12 && dist > 0) jump(-140);
    }
    // ---- physics ----
    hvy += 440.0f * dt; hy += hvy * dt;
    if (hy >= GROUND) { hy = GROUND; hvy = 0; inAir = false; }     // (the bot always jumps over pits in time)
    // ---- world ----
    for (auto& o : obs) {
      if (o.type == O_NONE) continue;
      o.x -= (SPEED + (o.type == O_GOOMBA ? 10 : 0)) * dt;
      if (o.x < -34) o.type = O_NONE;
      if (o.done && o.type != O_GOOMBA && o.type != O_BLOCK) continue;
      float hl = HX - 3, hr = HX + 4, top = hy - 21;
      if (o.type == O_GOOMBA && !o.done && hr > o.x && hl < o.x + 9 && hy > GROUND - 8 && hy < GROUND + 8 && hvy > 0 && inAir) {   // stomp!
        o.done = true; o.aux = 0.4f; hvy = -95; soundPlay(SND_STOMP);
      }
      if (o.type == O_GOOMBA && o.done) o.aux -= dt;
      if (o.type == O_COINS && !o.done && hy < GROUND - 6 && hr > o.x + 4 && hl < o.x + 28) { o.done = true; coins += 3; soundPlay(SND_COIN); }
      if (o.type == O_BLOCK && !o.done && top < GROUND - 24 && top > GROUND - 38 && hvy < 0 && hr > o.x && hl < o.x + 10) { o.done = true; coins++; popT = 0.5f; soundPlay(SND_BRICK); hvy = 20; }
    }
    if (popT > 0) popT -= dt;

    // ---- draw ----
    d->clearBuffer(); d->setDrawColor(1);
    int cx = (int)cloudX; d->drawDisc(cx + 6, 14, 4); d->drawDisc(cx + 13, 12, 5); d->drawDisc(cx + 20, 14, 4); d->drawHLine(cx + 6, 18, 15);
    // ground with brick pattern and pits
    for (int x = 0; x < 128; x++) {
      bool pit = false;
      for (auto& o : obs) if (o.type == O_PIT && x >= o.x && x < o.x + 22) pit = true;
      if (pit) continue;
      d->drawVLine(x, (int)GROUND + 1, 64 - (int)GROUND);
    }
    d->setDrawColor(0);
    for (int x = -((int)(millis() * SPEED / 1000.0f) % 12); x < 128; x += 12) { d->drawVLine(x, (int)GROUND + 6, 5); d->drawVLine(x + 6, (int)GROUND + 1, 5); }
    d->drawHLine(0, (int)GROUND + 6, 128);
    d->setDrawColor(1);
    for (auto& o : obs) {
      if (o.type == O_NONE) continue;
      int x = (int)o.x;
      if (o.type == O_PIPE) { d->drawBox(x + 1, (int)GROUND - 12, 10, 12); d->drawBox(x, (int)GROUND - 15, 12, 4); d->setDrawColor(0); d->drawVLine(x + 3, (int)GROUND - 10, 9); d->drawVLine(x + 3, (int)GROUND - 14, 2); d->setDrawColor(1); }
      if (o.type == O_GOOMBA) {
        if (!o.done) { d->drawDisc(x + 4, (int)GROUND - 4, 4); d->drawBox(x, (int)GROUND - 4, 9, 2); int f = (millis() / 150) & 1; d->drawBox(x + (f ? 0 : 1), (int)GROUND - 2, 3, 2); d->drawBox(x + 5 + (f ? 1 : 0), (int)GROUND - 2, 3, 2);
                       d->setDrawColor(0); d->drawPixel(x + 2, (int)GROUND - 5); d->drawPixel(x + 6, (int)GROUND - 5); d->setDrawColor(1); }
        else if (o.aux > 0) d->drawBox(x, (int)GROUND - 2, 9, 2);
      }
      if (o.type == O_COINS && !o.done) for (int k = 0; k < 3; k++) { int yy = (int)GROUND - 22 - (k == 1 ? 3 : 0); d->drawFilledEllipse(x + 6 + k * 10, yy, 2 + ((millis() / 120 + k) & 1), 4); }
      if (o.type == O_BLOCK) {
        int by = (int)GROUND - 32 - (popT > 0 ? 2 : 0);
        d->drawFrame(x, by, 10, 10);
        if (!o.done) { d->setFont(u8g2_font_5x7_tr); d->drawStr(x + 2, by + 8, "?"); } else d->drawBox(x + 2, by + 2, 6, 6);
        if (o.done && popT > 0) d->drawFilledEllipse(x + 5, by - 4 - (int)((0.5f - popT) * 24), 2, 3);
      }
    }
    if (flashT <= 0 || ((millis() / 80) & 1)) drawHero(d, (int)HX, (int)hy, true);
    char b[16]; snprintf(b, sizeof(b), "x%02d", coins);
    d->drawFilledEllipse(5, 5, 2, 3); txt(d, 10, 8, b);
    txt(d, 84, 8, "WORLD 1-1");
    d->sendBuffer();
  }
}

// ---------------------------------------------------------------
//  DINO runner
// ---------------------------------------------------------------
namespace dino {
  struct Obs { uint8_t type; float x; };            // 0 none, 1 small cactus, 2 big cactus, 3 bird
  static Obs ob[3];
  static float dy, dvy, speed, spawnIn, score, deadT;
  static bool dead, ducking, air;
  static int hi;
  static const float DX = 14, GROUND = 54;

  static void begin() { for (auto& o : ob) o.type = 0; dy = 0; dvy = 0; speed = 85; spawnIn = 0.6f; score = 0; dead = false; ducking = false; air = false; deadT = 0; lastFrameMs = 0; }

  static float widthOf(const Obs& o) { return o.type == 1 ? 7 : o.type == 2 ? 15 : 14; }

  static void drawDino(U8G2* d, int x, int y, bool duck, bool legsUp, bool isDead) {   // y = feet
    if (!duck) {
      d->drawBox(x + 8, y - 20, 10, 8);                       // head
      d->drawBox(x + 13, y - 13, 5, 2);                       // chin
      d->drawBox(x + 4, y - 14, 8, 11);                       // body
      d->drawBox(x + 12, y - 11, 3, 3);                       // arm
      d->drawTriangle(x + 5, y - 13, x - 4, y - 7, x + 5, y - 5);     // tail
      d->setDrawColor(0);
      if (isDead) { d->drawLine(x + 11, y - 18, x + 13, y - 16); d->drawLine(x + 13, y - 18, x + 11, y - 16); } else d->drawPixel(x + 12, y - 17);
      d->setDrawColor(1);
      if (legsUp) { d->drawBox(x + 5, y - 3, 3, 3); d->drawBox(x + 9, y - 6, 3, 3); } else { d->drawBox(x + 5, y - 6, 3, 3); d->drawBox(x + 9, y - 3, 3, 3); }
    } else {                                                  // ducking: long and low
      d->drawBox(x + 12, y - 11, 10, 7); d->drawBox(x + 2, y - 10, 12, 7);
      d->drawTriangle(x + 3, y - 9, x - 6, y - 6, x + 3, y - 4);
      d->setDrawColor(0); d->drawPixel(x + 18, y - 9); d->setDrawColor(1);
      if (legsUp) { d->drawBox(x + 4, y - 3, 3, 3); } else { d->drawBox(x + 9, y - 3, 3, 3); }
    }
  }

  static void frame(U8G2* d, float dt) {
    static unsigned long lastPt = 0;
    if (!dead) {
      score += speed * dt * 0.1f; speed = fminf(speed + 1.6f * dt, 130.0f);
      if ((int)score / 100 != (int)(score - speed * dt * 0.1f) / 100 && (int)score > 0 && millis() - lastPt > 500) { soundPlay(SND_DINO_POINT); lastPt = millis(); }
      spawnIn -= dt;
      if (spawnIn <= 0) {
        for (auto& o : ob) if (o.type == 0) { int r = random(0, 100); o.type = r < 45 ? 1 : r < 75 ? 2 : 3; o.x = 134; break; }
        spawnIn = 1.0f + frnd() * 1.1f + 55.0f / speed;
      }
      // bot
      Obs* nx = nullptr;
      for (auto& o : ob) if (o.type && o.x + widthOf(o) > DX && (!nx || o.x < nx->x)) nx = &o;
      ducking = false;
      if (nx) {
        float dist = nx->x - (DX + 17);
        if (nx->type != 3 && !air && dist < speed * 0.2f && dist > -2) { dvy = -205; air = true; soundPlay(SND_DINO_JUMP); }
        if (nx->type == 3 && dist < 28 && dist > -16 && !air) ducking = true;
      }
      if (air) { dvy += 760.0f * dt; dy += dvy * dt; if (dy >= 0) { dy = 0; dvy = 0; air = false; } }
      for (auto& o : ob) {
        if (!o.type) continue;
        o.x -= speed * dt; if (o.x < -20) o.type = 0;
        float l = DX + 2, r = DX + (ducking ? 22 : 17);
        float top = ducking ? (GROUND - 11 + dy) : (GROUND - 20 + dy), bot = GROUND + dy;
        float ol = o.x + 1, orr = o.x + widthOf(o) - 1;
        float otop = o.type == 1 ? GROUND - 13 : o.type == 2 ? GROUND - 18 : GROUND - 24 + 0;
        float obot = o.type == 3 ? GROUND - 13 : GROUND;
        if (r > ol && l < orr && bot > otop && top < obot) {
          dead = true; deadT = 0; soundPlay(SND_DINO_DIE); if ((int)score > hi) hi = (int)score;
        }
      }
      // the bot occasionally "forgets" to jump: after a while it crashes on purpose
      if (!dead && score > 40 && random(0, 4000) < 6) { for (auto& o : ob) if (o.type && o.type != 3 && o.x > 40 && o.x < 70) { o.x = DX + 8; } }
    } else {
      deadT += dt;
      if (deadT > 0.5f && deadT - dt <= 0.5f) soundPlay(SND_GAME_OVER);
      if (deadT > 2.2f) begin();
    }

    d->clearBuffer(); d->setDrawColor(1);
    d->drawHLine(0, (int)GROUND + 1, 128);
    for (int x = -((int)(millis() * speed / 1000.0f) % 24); x < 128; x += 24) d->drawHLine(x + 5, (int)GROUND + 4, 4);
    for (int x = -((int)(millis() * speed / 3000.0f) % 60); x < 128; x += 60) d->drawHLine(x + 20, (int)GROUND + 7, 2);
    for (auto& o : ob) {
      if (!o.type) continue;
      int x = (int)o.x;
      if (o.type == 1) { d->drawBox(x + 2, (int)GROUND - 13, 3, 14); d->drawBox(x, (int)GROUND - 9, 2, 5); d->drawBox(x + 5, (int)GROUND - 11, 2, 5); }
      if (o.type == 2) { d->drawBox(x + 6, (int)GROUND - 18, 3, 19); d->drawBox(x + 1, (int)GROUND - 12, 2, 6); d->drawBox(x + 1, (int)GROUND - 7, 6, 2); d->drawBox(x + 12, (int)GROUND - 14, 2, 6); d->drawBox(x + 9, (int)GROUND - 9, 5, 2); }
      if (o.type == 3) { int y = (int)GROUND - 22; d->drawFilledEllipse(x + 7, y + 4, 6, 2); d->drawTriangle(x, y + 3, x - 3, y + 5, x, y + 6); d->drawBox(x + 11, y + 1, 4, 2);
                         if ((millis() / 140) & 1) d->drawTriangle(x + 4, y + 3, x + 9, y + 3, x + 7, y - 4); else d->drawTriangle(x + 4, y + 5, x + 9, y + 5, x + 7, y + 11); }
    }
    drawDino(d, (int)DX, (int)(GROUND + dy), ducking && !air, ((millis() / 100) & 1), dead);
    char b[24];
    snprintf(b, sizeof(b), "HI %05d  %05d", hi, (int)score);
    txt(d, 56, 8, b);
    if (dead && deadT > 0.4f) { centerTxt(d, 28, "G A M E  O V E R"); d->drawFrame(34, 31, 14, 12); d->drawLine(38, 35, 44, 40); d->drawLine(44, 35, 38, 40); }
    d->sendBuffer();
  }
}

// ---------------------------------------------------------------
//  Public game API
// ---------------------------------------------------------------
void gameBegin(uint8_t game) {
  switch (game) {
    case GAME_PONG:   pong::begin(); break;
    case GAME_FLAPPY: flappy::begin(); break;
    case GAME_MARIO:  runner::begin(); break;
    default:          dino::begin(); break;
  }
}

void gameFrame(uint8_t game, unsigned long t) {
  (void)t;
  U8G2* d = facesDisplay();
  float dt = stepDt();
  switch (game) {
    case GAME_PONG:   pong::frame(d, dt); break;
    case GAME_FLAPPY: flappy::frame(d, dt); break;
    case GAME_MARIO:  runner::frame(d, dt); break;
    default:          dino::frame(d, dt); break;
  }
}

const char* gameName(uint8_t g) {
  static const char* N[GAME_COUNT] = {"pong", "flappy", "mario", "dino"};
  return g < GAME_COUNT ? N[g] : "?";
}

// ---------------------------------------------------------------
//  Scheduler
// ---------------------------------------------------------------
static int activeId = -1, lastId = -1;
static unsigned long startedAt = 0, durationMs = 0;

const char* activityName(int id) {
  static char buf[32];
  if (id >= 0 && id < GAME_COUNT) return gameName((uint8_t)id);
  if (id >= GAME_COUNT && id < ACTIVITY_COUNT) { snprintf(buf, sizeof(buf), "sing: %s", soundSongName((uint8_t)(id - GAME_COUNT))); return buf; }
  return "none";
}

bool activityActive() { return activeId >= 0; }

void activityStart(int id) {
  if (id < 0 || id >= ACTIVITY_COUNT) {
    do { id = random(0, ACTIVITY_COUNT); } while (id == lastId);
  }
  activeId = id; lastId = id; startedAt = millis();
  if (id < GAME_COUNT) {
    durationMs = 20000UL + (unsigned long)random(0, 9000);
    facesSetStateVariant(FACE_GAME, (uint8_t)id);
  } else {
    uint8_t song = (uint8_t)(id - GAME_COUNT);
    durationMs = soundSongMs(song) + 1500UL;
    facesSetStateVariant(FACE_SINGING, song);
  }
  Serial.printf("[ACTIVITY] %s (%lu s)\n", activityName(id), durationMs / 1000UL);
}

void activityStop() {
  if (activeId < 0) return;
  activeId = -1;
  if (facesGetState() == FACE_GAME || facesGetState() == FACE_SINGING) facesSetState(FACE_IDLE);
}

void activityTick() {
  if (activeId < 0) return;
  FaceState s = facesGetState();
  if (s != FACE_GAME && s != FACE_SINGING) { activeId = -1; return; }   // something else took over (touch, shake...)
  if (millis() - startedAt > durationMs) activityStop();
}
