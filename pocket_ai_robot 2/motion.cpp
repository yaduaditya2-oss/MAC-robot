#include "motion.h"
#include "config.h"
#include "sounds.h"
#include <Wire.h>
#include <math.h>

// ================================================================
// MPU6050 motion sensing (v12: talks to the chip directly, no Adafruit library).
// Why: the Adafruit library refuses any module whose WHO_AM_I is not exactly 0x68,
// and many cheap "MPU6050" boards carry a clone / MPU6500 (0x70, 0x71, 0x72, 0x73, 0x98...).
// Those boards work fine for shake / hit / tilt, so we accept whatever answers.
// ================================================================

#define REG_SMPLRT_DIV   0x19
#define REG_CONFIG       0x1A
#define REG_ACCEL_CONFIG 0x1C
#define REG_ACCEL_XOUT_H 0x3B
#define REG_PWR_MGMT_1   0x6B
#define REG_WHO_AM_I     0x75
#define ACCEL_LSB_PER_G  8192.0f           // +-4 g range

static uint8_t mpuAddr = MPU6050_I2C_ADDR;
static uint8_t mpuWhoAmI = 0;
static bool ready = false;
static bool debugOn = false;
static unsigned long initAt = 0, lastPollAt = 0, lastReactionAt = 0, pauseUntil = 0, lastBusCheckAt = 0, lastDebugAt = 0;

static float pax = 0, pay = 0, paz = 1;       // previous raw sample (g)
static bool havePrev = false;
static unsigned long lastSampleAt = 0;
static float filtX = 0, filtY = 0;            // slow-filtered gravity direction
static float baseX = 0, baseY = 0;            // "straight ahead" reference (captured at boot)
static float tiltX = 0, tiltY = 0;
static bool tiltValid = false;
static uint32_t jerkHistory = 0;              // 1 bit per sample: was it shaky?
static uint8_t hitCount = 0;
static uint8_t badReads = 0;

// ---------- raw register access ----------
static bool mpuWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(mpuAddr);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

static bool mpuRead(uint8_t reg, uint8_t* buf, uint8_t n) {
  Wire.beginTransmission(mpuAddr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;           // repeated start
  if ((int)Wire.requestFrom((int)mpuAddr, (int)n) != (int)n) return false;
  for (uint8_t i = 0; i < n; i++) buf[i] = (uint8_t)Wire.read();
  return true;
}

static bool readAccelG(float& ax, float& ay, float& az) {
  uint8_t b[6];
  if (!mpuRead(REG_ACCEL_XOUT_H, b, 6)) return false;
  ax = (int16_t)((b[0] << 8) | b[1]) / ACCEL_LSB_PER_G;
  ay = (int16_t)((b[2] << 8) | b[3]) / ACCEL_LSB_PER_G;
  az = (int16_t)((b[4] << 8) | b[5]) / ACCEL_LSB_PER_G;
  return true;
}

static bool busAlive() {
  Wire.beginTransmission(mpuAddr);
  return Wire.endTransmission() == 0;
}

static void recoverI2CBus() {
  // Clock recovery if SDA was left low by a stalled slave.
  // v12: release the Wire peripheral first. Without Wire.end() the pin changes below silently
  // detached the I2C peripheral and the later Wire.begin() did nothing, killing the OLED too.
  Wire.end();
  pinMode(PIN_I2C_SDA, INPUT_PULLUP);
  pinMode(PIN_I2C_SCL, OUTPUT_OPEN_DRAIN);
  digitalWrite(PIN_I2C_SCL, HIGH);
  delayMicroseconds(5);
  for (int i = 0; i < 9; ++i) {
    digitalWrite(PIN_I2C_SCL, LOW);  delayMicroseconds(5);
    digitalWrite(PIN_I2C_SCL, HIGH); delayMicroseconds(5);
  }
  pinMode(PIN_I2C_SDA, OUTPUT_OPEN_DRAIN);
  digitalWrite(PIN_I2C_SDA, LOW);  delayMicroseconds(5);
  digitalWrite(PIN_I2C_SCL, HIGH); delayMicroseconds(5);
  digitalWrite(PIN_I2C_SDA, HIGH); delayMicroseconds(5);

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(100000);
  Wire.setTimeOut(25);
  delay(5);
}

static bool initializeMPU() {
  // 0x68 normally; 0x69 if the module's AD0 pin is pulled high.
  const uint8_t candidates[2] = { 0x68, 0x69 };
  bool found = false;
  for (uint8_t i = 0; i < 2 && !found; i++) {
    mpuAddr = candidates[i];
    uint8_t id = 0;
    if (mpuRead(REG_WHO_AM_I, &id, 1)) {
      mpuWhoAmI = id;
      found = true;
    }
  }
  if (!found) return false;

  mpuWrite(REG_PWR_MGMT_1, 0x80);              // device reset
  delay(100);
  mpuWrite(REG_PWR_MGMT_1, 0x01);              // wake up, PLL clock
  delay(20);
  mpuWrite(REG_SMPLRT_DIV, 0x00);
  mpuWrite(REG_CONFIG, 0x03);                  // ~44 Hz low-pass, fast enough to see a slap
  mpuWrite(REG_ACCEL_CONFIG, 0x08);            // +-4 g
  delay(20);

  float ax, ay, az;
  if (!readAccelG(ax, ay, az)) return false;
  filtX = baseX = ax;
  filtY = baseY = ay;
  havePrev = false;
  return true;
}

bool motionInit() {
  ready = false;
  delay(30);
  if (!initializeMPU()) {
    Serial.println("[MOTION] No motion chip answered at 0x68 or 0x69.");
    Serial.println("[MOTION] Check: VCC on 3V3, GND, SDA=GPIO21, SCL=GPIO20 on the MPU board. The [I2C] line above lists what really answers.");
    return false;
  }
  ready = true;
  initAt = millis();
  lastPollAt = initAt;
  lastBusCheckAt = initAt;
  lastReactionAt = initAt + REACTION_COOLDOWN_MS;
  badReads = 0; hitCount = 0; jerkHistory = 0;
  Serial.printf("[MOTION] Motion chip online at 0x%02X (WHO_AM_I=0x%02X%s).\n", mpuAddr, mpuWhoAmI,
                mpuWhoAmI == 0x68 ? "" : " - not a genuine MPU6050 ID, but it answers, so it is used");
  Serial.println("[MOTION] Keep MAC still for a few seconds (tilt calibration). Send M in the Serial Monitor to watch live values.");
  return true;
}

bool motionReady() { return ready; }

void motionToggleDebug() {
  debugOn = !debugOn;
  Serial.printf("[MOTION] debug %s (ready=%s)\n", debugOn ? "ON (prints x/y/z and jerk twice a second)" : "OFF", ready ? "yes" : "NO - sensor not found");
}

bool motionTilt(float& x, float& y) {
  if (!ready || !tiltValid) { x = 0; y = 0; return false; }
  x = tiltX; y = tiltY;
  return true;
}

static float shapeTilt(float v) {
  float a = fabsf(v) / TILT_FULL_G;
  if (a < TILT_DEADZONE / TILT_FULL_G) return 0;
  if (a > 1) a = 1;
  return v < 0 ? -a : a;
}

MotionEvent motionPoll() {
  if (!ready) return MOTION_NONE;
  const unsigned long now = millis();
  if (now - lastPollAt < MOTION_POLL_MS) return MOTION_NONE;
  lastPollAt = now;

  if (now < pauseUntil) { tiltValid = false; return MOTION_NONE; }

  // v13: MAC's own speaker shakes the board. While a sound plays (and for a moment after) the
  // sensor is ignored, otherwise every animation sound would be read as a shake / slap.
  if (audioQuietForMs() < 300UL) {
    jerkHistory = 0; hitCount = 0; havePrev = false; tiltValid = false;
    return MOTION_NONE;
  }

  // Cheap bus health check a few times per second, with recovery.
  if (now - lastBusCheckAt > 400) {
    lastBusCheckAt = now;
    if (!busAlive()) {
      badReads++;
      tiltValid = false; hitCount = 0; jerkHistory = 0;
      if (badReads == 1 || badReads == 3) Serial.printf("[MOTION] I2C bus busy/unavailable (bad=%u); pausing motion.\n", badReads);
      if (badReads >= 3) {
        recoverI2CBus();
        bool ok = initializeMPU();
        Serial.printf("[MOTION] I2C recovery: %s\n", ok ? "OK" : "FAILED");
        pauseUntil = millis() + MOTION_BAD_READ_PAUSE_MS;
        if (ok) { badReads = 0; initAt = millis(); }
      }
      return MOTION_NONE;
    }
  }

  float ax, ay, az;
  if (!readAccelG(ax, ay, az)) {
    if (++badReads >= 3) badReads = 3;            // the next bus check (<= 400 ms) starts the recovery
    tiltValid = false;
    return MOTION_NONE;
  }

  if (!isfinite(ax) || !isfinite(ay) || !isfinite(az)) return MOTION_NONE;
  if (ax == 0 && ay == 0 && az == 0) {           // all-zero = failed read, not real data
    badReads++;
    tiltValid = false;
    return MOTION_NONE;
  }
  badReads = 0;

  // If the main loop was busy (drawing a frame, network...) the gap between samples is long and the
  // difference would look like a violent jolt. Skip such samples.
  if (havePrev && now - lastSampleAt > 120UL) havePrev = false;
  lastSampleAt = now;
  const float jerk = havePrev ? (fabsf(ax - pax) + fabsf(ay - pay) + fabsf(az - paz)) : 0;
  pax = ax; pay = ay; paz = az; havePrev = true;
  if (debugOn && now - lastDebugAt >= 500) {
    lastDebugAt = now;
    Serial.printf("[MOTION] x=%.2f y=%.2f z=%.2f g  jerk=%.2f  (shake>%.2f, hit>%.2f)\n", ax, ay, az, jerk, SHAKE_JERK_G, HIT_JERK_G);
  }

  // ---- tilt: slow low-pass, referenced to the boot pose that slowly re-centres ----
  filtX += 0.08f * (ax - filtX);
  filtY += 0.08f * (ay - filtY);
  baseX += 0.0005f * (filtX - baseX);
  baseY += 0.0005f * (filtY - baseY);
  const float mag = sqrtf(ax * ax + ay * ay + az * az);

  jerkHistory = (jerkHistory << 1) | (jerk >= SHAKE_JERK_G ? 1u : 0u);

  const bool settled = (now - initAt >= MOTION_STARTUP_IGNORE_MS);
  tiltValid = settled && mag > 0.7f && mag < 1.3f && (jerkHistory & 0xFFu) == 0;
  if (tiltValid) {
    tiltX = shapeTilt(filtX - baseX) * TILT_X_SIGN;
    tiltY = shapeTilt(filtY - baseY) * TILT_Y_SIGN;
  }

  if (!settled) return MOTION_NONE;
  if (now - lastReactionAt < REACTION_COOLDOWN_MS) { hitCount = 0; return MOTION_NONE; }

  // SHAKE first: many shaky samples inside the last ~600 ms. (Before v13 the slap test ran first, so a hard
  // shake - which also has strong consecutive jumps - was wrongly reported as a HIT / slap.)
  if (__builtin_popcount(jerkHistory & 0xFFFFFu) >= SHAKE_MIN_HITS) {
    jerkHistory = 0; hitCount = 0; lastReactionAt = now;
    Serial.println("[MOTION] SHAKE");
    return MOTION_SHAKE;
  }

  // HIT: a slap is one short burst: two strong jumps in a row (spike up, spike back down),
  // with calm before it (so it cannot be the start of a shake).
  if (jerk >= HIT_JERK_G) {
    if (++hitCount >= 2 && __builtin_popcount(jerkHistory & 0xFFFFFu) <= 4) {
      hitCount = 0; jerkHistory = 0; lastReactionAt = now;
      Serial.println("[MOTION] HIT");
      return MOTION_HIT;
    }
  } else {
    hitCount = 0;
  }

  return MOTION_NONE;
}
