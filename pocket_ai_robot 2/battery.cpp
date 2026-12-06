#include "battery.h"
#include "config.h"
#include "sounds.h"
#include <Preferences.h>

// Li-ion resting-voltage -> percent. A straight line between 3.3 V and 4.2 V reads far too
// high in the middle (3.75 V is really ~30 %), so this uses a typical discharge curve instead.
struct BattPoint { float v; int pct; };
static const BattPoint CURVE[] = {
  {4.20f, 100}, {4.06f, 90}, {3.98f, 80}, {3.92f, 70}, {3.87f, 60}, {3.82f, 50},
  {3.79f, 40},  {3.75f, 30}, {3.70f, 20}, {3.60f, 10}, {3.30f, 0}
};
static const int CURVE_N = sizeof(CURVE) / sizeof(CURVE[0]);

static float smoothV = 0;      // resting voltage (updated only while the speaker / mic are quiet)
static int shownPct = -1;
static unsigned long lastReadAt = 0;
static bool haveReading = false;

// ---- charging state ----
static bool charging = false, fullFlag = false, fullAnnounced = false, demo = false;
static uint8_t style = 0, activeStyle = 0;
static Preferences prefs;
static unsigned long lastPollAt = 0;
static float baseV = 0, peakV = 0;
static uint8_t riseCount = 0, dropCount = 0;
static bool lowArmed = true, critArmed = true;
static unsigned long lastLowAt = 0, lastCritAt = 0;
static BatteryEvent queued = BATT_EV_NONE;

void batteryInit() {
  analogReadResolution(12); // 0-4095
  analogSetPinAttenuation(PIN_BATTERY_ADC, ADC_11db);   // full 0-3.1 V range for the divider
#if CHARGE_DETECT_MODE == 1
  if (PIN_CHARGE_CHRG >= 0)  pinMode(PIN_CHARGE_CHRG, INPUT_PULLUP);    // TP4056 CHRG / STDBY are open-drain, active LOW
  if (PIN_CHARGE_STDBY >= 0) pinMode(PIN_CHARGE_STDBY, INPUT_PULLUP);
#endif
  prefs.begin("mac", false);
  style = prefs.getUChar("chgstyle", CHARGE_STYLE_DEFAULT);
  if (style >= CHARGE_STYLE_COUNT && style != CHARGE_STYLE_RANDOM) style = 0;
  activeStyle = (style == CHARGE_STYLE_RANDOM) ? (uint8_t)(esp_random() % CHARGE_STYLE_COUNT) : style;
}

// Battery voltage SAGS while the speaker plays (and during Wi-Fi bursts), which made the old percentage
// jump down every time MAC made a sound. Now the voltage is only sampled while MAC is quiet, so the
// reading is the real resting voltage.
float batteryVoltage() {
  const unsigned long now = millis();
  if (!haveReading || now - lastReadAt >= 250UL) {
    lastReadAt = now;
    if (!haveReading || audioQuietForMs() > 1500UL) {
      uint32_t mv = 0;
      for (int i = 0; i < 16; i++) mv += analogReadMilliVolts(PIN_BATTERY_ADC);
      float v = ((float)mv / 16.0f / 1000.0f) * BATTERY_DIVIDER_RATIO * BATTERY_CALIBRATION;
      smoothV = haveReading ? (smoothV * 0.8f + v * 0.2f) : v;
      haveReading = true;
    }
  }
  return smoothV;
}

static int rawPercent(float v) {
  if (v >= CURVE[0].v) return 100;
  if (v <= CURVE[CURVE_N - 1].v) return 0;
  for (int i = 0; i < CURVE_N - 1; i++) {
    if (v <= CURVE[i].v && v > CURVE[i + 1].v) {
      float f = (v - CURVE[i + 1].v) / (CURVE[i].v - CURVE[i + 1].v);
      return (int)((float)CURVE[i + 1].pct + f * (float)(CURVE[i].pct - CURVE[i + 1].pct) + 0.5f);
    }
  }
  return 0;
}

// The number shown on screen is steady: on battery it only goes DOWN (a small voltage wobble can no
// longer make it hop up and down); while charging it follows the voltage upward.
int batteryPercent() {
  int target = rawPercent(batteryVoltage());
  if (shownPct < 0) shownPct = target;
  else if (target < shownPct) shownPct = target;
  else if (target > shownPct && (charging || demo || target >= shownPct + 4)) shownPct = target;
  return shownPct;
}

bool batteryIsLow() { return batteryPercent() < 15; }

bool batteryCharging() { return charging || demo; }
bool batteryFull() { return (charging && fullFlag) || (demo && batteryPercent() >= 100); }
bool batteryDemoActive() { return demo; }

void batteryDemo(bool on) {
  if (on == demo) return;
  demo = on;
  if (on && style == CHARGE_STYLE_RANDOM) activeStyle = (uint8_t)(esp_random() % CHARGE_STYLE_COUNT);
}

uint8_t batteryChargeStyle() { return style; }
uint8_t batteryActiveStyle() { return activeStyle; }

void batterySetChargeStyle(uint8_t s) {
  if (s >= CHARGE_STYLE_COUNT && s != CHARGE_STYLE_RANDOM) s = 0;
  style = s;
  activeStyle = (s == CHARGE_STYLE_RANDOM) ? (uint8_t)(esp_random() % CHARGE_STYLE_COUNT) : s;
  prefs.putUChar("chgstyle", style);
  soundPlay(SND_STYLE_CHANGE);
}

void batteryNextChargeStyle() {
  if (style == CHARGE_STYLE_RANDOM) batterySetChargeStyle(0);
  else if (style + 1 >= CHARGE_STYLE_COUNT) batterySetChargeStyle(CHARGE_STYLE_RANDOM);
  else batterySetChargeStyle(style + 1);
}

const char* batteryChargeStyleName(uint8_t s) {
  static const char* N[CHARGE_STYLE_COUNT] = {"Classic battery", "Lightning", "Munch", "Liquid tank", "Power ring", "Cozy nap"};
  if (s == CHARGE_STYLE_RANDOM) return "Random";
  return s < CHARGE_STYLE_COUNT ? N[s] : "?";
}

static void setCharging(bool on) {
  if (on == charging) return;
  charging = on;
  fullFlag = false; fullAnnounced = false;
  riseCount = dropCount = 0;
  if (on) {
    if (style == CHARGE_STYLE_RANDOM) activeStyle = (uint8_t)(esp_random() % CHARGE_STYLE_COUNT);
    queued = BATT_EV_PLUGGED;
    lowArmed = critArmed = true;
  } else {
    queued = BATT_EV_UNPLUGGED;
    baseV = batteryVoltage(); peakV = 0;
  }
}

BatteryEvent batteryPoll() {
  if (queued != BATT_EV_NONE) { BatteryEvent e = queued; queued = BATT_EV_NONE; return e; }
  const unsigned long now = millis();
  if (now - lastPollAt < 1000UL) return BATT_EV_NONE;
  lastPollAt = now;

  const float v = batteryVoltage();
  const int pct = batteryPercent();

#if CHARGE_DETECT_MODE == 1
  // ---- exact: the TP4056 tells us (CHRG low = charging, STDBY low = finished) ----
  bool chrg  = (PIN_CHARGE_CHRG  >= 0) && digitalRead(PIN_CHARGE_CHRG)  == LOW;
  bool stdby = (PIN_CHARGE_STDBY >= 0) && digitalRead(PIN_CHARGE_STDBY) == LOW;
  setCharging(chrg || stdby);
  if (charging) fullFlag = stdby;
#elif CHARGE_DETECT_MODE == 2
  // ---- estimate: a charger makes the measured voltage jump up by ~0.1 V or more ----
  // The speaker and Wi-Fi make the voltage sag and bounce back, so those moments are ignored.
  if (audioQuietForMs() > 4000UL) {
    if (baseV < 2.5f) baseV = v;
    if (!charging) {
      if (v > baseV + CHARGE_RISE_V) { if (++riseCount >= 3) setCharging(true), peakV = v; }
      else { riseCount = 0; baseV += (v - baseV) * 0.03f; }               // follows the slow natural discharge
    } else {
      if (v > peakV) peakV = v;
      if (v < peakV - CHARGE_DROP_V) { if (++dropCount >= 3) setCharging(false); }
      else dropCount = 0;
      if (v >= BATTERY_FULL_V - 0.03f && pct >= 98) fullFlag = true;
    }
  }
#endif

  if (charging && fullFlag && !fullAnnounced) { fullAnnounced = true; return BATT_EV_FULL; }

  if (!charging && !demo) {
    if (pct > 25) { lowArmed = true; critArmed = true; }
    if (pct <= 5 && (critArmed || now - lastCritAt > 120000UL)) { critArmed = false; lastCritAt = now; return BATT_EV_CRITICAL; }
    if (pct <= 15 && pct > 5 && lowArmed) { lowArmed = false; lastLowAt = now; return BATT_EV_LOW; }
  }
  return BATT_EV_NONE;
}
