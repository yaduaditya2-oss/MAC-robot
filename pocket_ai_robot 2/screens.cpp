#include "screens.h"
#include "config.h"
#include "faces.h"
#include "battery.h"
#include "timeweather.h"
#include "wifi_portal.h"
#include <U8g2lib.h>
#include <WiFi.h>

static ScreenId current = SCREEN_NONE;
static unsigned long lastTouchAt = 0, lastDrawAt = 0, openedAt = 0;
static String answerScreenText;
static bool answerVoiceLimit = false;

#ifndef CLOCK_24_HOUR
#define CLOCK_24_HOUR 0          // 0 = 2:37 PM style, 1 = 14:37 style (set in config.h to override)
#endif

// ---------------------------------------------------------------
// Little icons (20x20 box with its top-left at ox, oy)
// ---------------------------------------------------------------
static void iconCloud(U8G2* d, int ox, int oy) {
  d->drawDisc(ox + 6,  oy + 13, 4);
  d->drawDisc(ox + 11, oy + 10, 5);
  d->drawDisc(ox + 15, oy + 13, 3);
  d->drawBox(ox + 6, oy + 13, 10, 5);
}

static void iconSun(U8G2* d, int cx, int cy, int r, int rays) {
  d->drawDisc(cx, cy, r);
  for (int k = 0; k < rays; k++) {
    float a = 6.2832f * (float)k / (float)rays;
    d->drawLine(cx + (int)(cosf(a) * (r + 2)), cy + (int)(sinf(a) * (r + 2)),
                cx + (int)(cosf(a) * (r + 4)), cy + (int)(sinf(a) * (r + 4)));
  }
}

static void drawWeatherIcon(U8G2* d, WeatherIcon w, int ox, int oy) {
  d->setDrawColor(1);
  switch (w) {
    case WI_SUN:   iconSun(d, ox + 10, oy + 10, 5, 8); break;
    case WI_MOON:
      d->drawDisc(ox + 9, oy + 10, 8);
      d->setDrawColor(0); d->drawDisc(ox + 14, oy + 7, 7); d->setDrawColor(1);
      break;
    case WI_PARTLY:
      iconSun(d, ox + 7, oy + 7, 4, 7);
      iconCloud(d, ox + 2, oy + 2);
      break;
    case WI_CLOUD: iconCloud(d, ox, oy); break;
    case WI_FOG:
      d->drawHLine(ox + 2, oy + 4, 16);  d->drawHLine(ox + 5, oy + 8, 14);
      d->drawHLine(ox + 2, oy + 12, 16); d->drawHLine(ox + 5, oy + 16, 12);
      break;
    case WI_RAIN:
      iconCloud(d, ox, oy - 3);
      for (int k = 0; k < 3; k++) d->drawLine(ox + 6 + k * 4, oy + 16, ox + 4 + k * 4, oy + 19);
      break;
    case WI_STORM:
      iconCloud(d, ox, oy - 3);
      d->drawLine(ox + 11, oy + 13, ox + 8, oy + 17);
      d->drawLine(ox + 8, oy + 17, ox + 12, oy + 17);
      d->drawLine(ox + 12, oy + 17, ox + 9, oy + 20);
      break;
    case WI_SNOW:
      iconCloud(d, ox, oy - 3);
      for (int k = 0; k < 3; k++) { d->drawDisc(ox + 5 + k * 5, oy + 16, 1); d->drawDisc(ox + 7 + k * 5, oy + 19, 1); }
      break;
  }
}

static void drawSignal(U8G2* d, int x, int y, int rssi, bool connected) {   // 4 growing bars, bottom at y
  int bars = !connected ? 0 : (rssi > -55 ? 4 : rssi > -65 ? 3 : rssi > -75 ? 2 : 1);
  for (int i = 0; i < 4; i++) {
    int h = 2 + i * 2;
    if (i < bars) d->drawBox(x + i * 4, y - h, 3, h);
    else          d->drawHLine(x + i * 4, y - 1, 3);
  }
}

static void drawBattery(U8G2* d, int x, int y, int pct) {                    // 20x8 icon with a nub
  d->drawFrame(x, y, 20, 8);
  d->drawBox(x + 20, y + 2, 2, 4);
  int fill = (16 * pct) / 100;
  bool low = pct < 15;
  if (!low || ((millis() / 500) & 1)) d->drawBox(x + 2, y + 2, fill < 1 ? 1 : fill, 4);   // empty battery blinks
  if (batteryCharging()) {                                                                  // little bolt while charging
    d->setDrawColor(2);
    d->drawLine(x + 11, y + 1, x + 8, y + 4); d->drawLine(x + 8, y + 4, x + 12, y + 4); d->drawLine(x + 12, y + 4, x + 9, y + 7);
    d->setDrawColor(1);
  }
}

static inline float hash01(uint32_t n) { n = n * 2654435761u; n ^= n >> 15; n *= 2246822519u; n ^= n >> 13; return (float)(n & 0xFFFF) / 65535.0f; }
static inline float tri01(float x) { float f = x - floorf(x); return f < 0.5f ? f * 2.0f : 2.0f - f * 2.0f; }

static String clip(const String& s, unsigned maxChars) {
  return s.length() <= maxChars ? s : s.substring(0, maxChars - 1) + "~";
}

// ---------------------------------------------------------------
// INFO page
// ---------------------------------------------------------------
static void drawInfo(U8G2* d) {
  static const char* DAYS[7]   = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char* MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  char buf[24];

  // ---- status bar: city + battery ----
  d->setFont(u8g2_font_5x7_tr);
  d->drawStr(0, 7, WEATHER_CITY);
  int pct = batteryPercent();
  snprintf(buf, sizeof(buf), "%d%%", pct);
  d->drawStr(102 - d->getStrWidth(buf), 7, buf);
  drawBattery(d, 104, 0, pct);
  d->drawHLine(0, 9, 128);

  // ---- time + date ----
  struct tm tmv;
  bool haveTime = clockNow(tmv);
  d->setFont(u8g2_font_logisoso22_tn);
  char hh[4], mm[4];
  if (haveTime) {
    int h = tmv.tm_hour;
#if CLOCK_24_HOUR
    snprintf(hh, sizeof(hh), "%02d", h);
#else
    int h12 = h % 12; if (h12 == 0) h12 = 12;
    snprintf(hh, sizeof(hh), "%d", h12);
#endif
    snprintf(mm, sizeof(mm), "%02d", tmv.tm_min);
  } else {
    strcpy(hh, "--"); strcpy(mm, "--");
  }
  const int baseY = 36;
  int x = 2;
  d->drawStr(x, baseY, hh);
  x += d->getStrWidth(hh) + 3;
  bool colon = !haveTime || ((millis() / 1000) & 1) == 0;      // blinking colon
  if (colon) { d->drawBox(x, baseY - 15, 3, 3); d->drawBox(x, baseY - 6, 3, 3); }
  x += 7;
  d->drawStr(x, baseY, mm);
  x += d->getStrWidth(mm) + 4;

  d->setFont(u8g2_font_6x10_tr);
  if (haveTime) {
    d->drawStr(x, 18, DAYS[tmv.tm_wday % 7]);
    snprintf(buf, sizeof(buf), "%d %s", tmv.tm_mday, MONTHS[tmv.tm_mon % 12]);
    d->drawStr(x, 28, buf);
#if !CLOCK_24_HOUR
    d->setFont(u8g2_font_5x7_tr);
    d->drawStr(x, 36, tmv.tm_hour >= 12 ? "PM" : "AM");
#endif
  } else {
    d->drawStr(x, 21, wifiPortalConnected() ? "syncing" : "no WiFi");
  }

  d->drawHLine(0, 40, 128);

  // ---- weather ----
  const WeatherData& w = weatherGet();
  if (!w.valid) {
    d->setFont(u8g2_font_6x10_tr);
    d->drawStr(2, 55, wifiPortalConnected() ? "Loading weather..." : "Weather needs Wi-Fi");
    return;
  }
  drawWeatherIcon(d, weatherIcon(w.code, w.isDay), 2, 43);

  d->setFont(u8g2_font_helvB12_tr);
  snprintf(buf, sizeof(buf), "%d", (int)lroundf(w.temp));
  d->drawStr(28, 56, buf);
  int tx = 28 + d->getStrWidth(buf);
  d->drawCircle(tx + 4, 46, 2);                                // degree sign
  d->drawStr(tx + 8, 56, "C");

  d->setFont(u8g2_font_5x7_tr);
  d->drawStr(28, 63, clip(String(weatherText(w.code)), 12).c_str());

  snprintf(buf, sizeof(buf), "Feels %d", (int)lroundf(w.feels));
  d->drawStr(84, 48, buf);
  snprintf(buf, sizeof(buf), "Hum %d%%", w.humidity);
  d->drawStr(84, 56, buf);
  snprintf(buf, sizeof(buf), "Wind %d", (int)lroundf(w.wind));
  d->drawStr(84, 63, buf);
  if (w.lastFailed) d->drawStr(122, 7, "!");                 // last update failed: showing old data
}

// ---------------------------------------------------------------
// WIFI page
// ---------------------------------------------------------------
static void drawWifi(U8G2* d) {
  char buf[40];
  const bool conn = wifiPortalConnected();

  d->setFont(u8g2_font_6x10_tr);
  d->drawStr(0, 9, "Wi-Fi");
  drawSignal(d, 108, 9, wifiPortalRSSI(), conn);

  if (conn) {
    d->drawStr(0, 21, clip(wifiPortalSSID(), 21).c_str());
    snprintf(buf, sizeof(buf), "IP %s", wifiPortalIP().c_str());
    d->drawStr(0, 31, buf);
  } else {
    d->drawStr(0, 21, "Not connected");
    d->setFont(u8g2_font_5x7_tr);
    d->drawStr(0, 30, clip(wifiPortalStatus(), 25).c_str());
    d->setFont(u8g2_font_6x10_tr);
  }
  d->drawHLine(0, 34, 128);

  if (wifiPortalApActive()) {
    snprintf(buf, sizeof(buf), "Join: %s", wifiPortalAPName().c_str());
    d->drawStr(0, 45, buf);
    d->drawStr(0, 55, "then open 192.168.4.1");
  } else {
    d->drawStr(0, 45, "Hotspot is off");
    d->drawStr(0, 55, "5 taps = turn it on");
  }
  d->setFont(u8g2_font_5x7_tr);
  d->drawStr(0, 63, "1 tap: next   2 taps: back");
}


// ---------------------------------------------------------------
// CHARGING page: 6 animation styles (pick with 1 tap on this page, Serial 'B' or /api/charge?style=N)
// ---------------------------------------------------------------
static void boltShape(U8G2* d, int cx, int cy, int s) {              // lightning bolt, s = half height
  d->drawTriangle(cx + s / 3, cy - s, cx - s / 2, cy + s / 8, cx + s / 6, cy + s / 8);
  d->drawTriangle(cx - s / 6, cy - s / 8, cx + s / 2, cy - s / 8, cx - s / 3, cy + s);
}

static void chargeLabel(U8G2* d, int pct, int x, int y, bool bigFont) {
  char b[12]; snprintf(b, sizeof(b), "%d%%", pct);
  d->setFont(bigFont ? u8g2_font_helvB12_tr : u8g2_font_6x10_tr);
  d->drawStr(x, y, b);
}

static void drawCharging(U8G2* d, uint8_t style, unsigned long t) {
  const int pct = batteryPercent();
  const bool full = batteryFull();
  const float ft = (float)t;
  d->setDrawColor(1);

  switch (style) {
    case 0: {                                                        // Classic battery with flowing stripes
      d->drawRFrame(14, 16, 84, 32, 5); d->drawRFrame(15, 17, 82, 30, 4); d->drawBox(98, 26, 5, 12);
      int fw = (78 * pct) / 100; if (fw < 2) fw = 2;
      d->drawBox(18, 21, fw, 22);
      d->setDrawColor(0);
      for (int x = 18 - 12 + (int)(fmodf(ft / 25.0f, 12.0f)); x < 18 + fw; x += 12) {
        int xa = x, xb = x + 8;
        if (xa < 18) xa = 18; if (xb > 18 + fw) xb = 18 + fw;
        if (xb > xa) { d->drawLine(xa, 42, xb, 22); }
      }
      d->setDrawColor(1);
      d->setDrawColor(2); boltShape(d, 56, 32, 9); d->setDrawColor(1);
      chargeLabel(d, pct, 106, 40, false);
      break;
    }
    case 1: {                                                        // Lightning bolt with sparks
      bool flash = fmodf(ft, 1400.0f) < 110.0f;
      boltShape(d, 64, 33, 26);
      for (int i = 0; i < 7; i++) {
        float a = i * 0.9f + ft / 500.0f; float r1 = 26 + 5.0f * tri01(ft / 300.0f + i), r2 = r1 + 4;
        d->drawLine(64 + (int)(cosf(a) * r1 * 1.6f), 33 + (int)(sinf(a) * r1), 64 + (int)(cosf(a) * r2 * 1.6f), 33 + (int)(sinf(a) * r2));
      }
      chargeLabel(d, pct, 2, 62, false);
      d->drawFrame(96, 54, 30, 8); d->drawBox(98, 56, (26 * pct) / 100, 4);
      if (flash) { d->setDrawColor(2); d->drawBox(0, 0, 128, 64); d->setDrawColor(1); }
      break;
    }
    case 2: {                                                        // MUNCH: MAC eats the battery
      d->drawLine(24, 12, 34, 7); d->drawLine(34, 7, 44, 12); d->drawLine(84, 12, 94, 7); d->drawLine(94, 7, 104, 12);   // ^ ^ eyes
      d->drawLine(24, 13, 34, 8); d->drawLine(34, 8, 44, 13); d->drawLine(84, 13, 94, 8); d->drawLine(94, 8, 104, 13);
      float ph = fmodf(ft, 3000.0f) / 3000.0f;
      float chew = (ph > 0.45f && ph < 0.9f) ? (ph - 0.45f) / 0.45f : 0.0f;
      int open = 5 + (int)(5.0f * (0.5f + 0.5f * sinf(ft / 90.0f)) * (chew > 0 ? 1.0f : 0.2f));
      if (ph < 0.45f) open = 5 + (int)(6 * ph / 0.45f);
      d->drawFilledEllipse(64, 40, 17, open + 2);
      d->setDrawColor(0); d->drawBox(46, 40 - open - 3, 36, open + 3); d->setDrawColor(1);       // upper lip: D shape
      d->drawHLine(47, 40, 35);
      if (ph < 0.9f) {
        int bx = (ph < 0.45f) ? 118 - (int)(ph / 0.45f * 66) : 52;
        int bw = (int)(24 * (1.0f - chew));
        if (bw > 1) { d->drawFrame(bx - 4, 46 + (int)(chew * 2), bw, 11); d->drawBox(bx - 4 + bw, 49, 2, 5); int fl = (bw * pct) / 100; d->drawBox(bx - 2, 48, fl > 0 ? fl : 1, 7); }
        if (chew > 0) for (int k = 0; k < 3; k++) d->drawPixel(48 + (int)(hash01(k * 5 + (int)(ft / 120)) * 32), 55 + (int)(hash01(k * 9 + (int)(ft / 120)) * 6));
      }
      d->setFont(u8g2_font_5x7_tr); if (chew > 0 && ((int)(ft / 200) & 1)) d->drawStr(2, 62, "nom nom");
      chargeLabel(d, pct, 100, 62, false);
      break;
    }
    case 3: {                                                        // Liquid tank
      d->drawRFrame(30, 4, 68, 58, 6);
      int top = 60 - (52 * pct) / 100;
      for (int x = 32; x < 96; x++) { int yt = top + (int)(sinf(x * 0.22f + ft / 260.0f) * 2.0f); d->drawVLine(x, yt, 60 - yt); }
      d->setDrawColor(0);
      for (int k = 0; k < 4; k++) { float p = fmodf(ft / 1500.0f + k * 0.27f, 1.0f); int by = 58 - (int)(p * (56 - (top - 4))); if (by > top + 4) d->drawCircle(40 + k * 14 + (int)(sinf(ft / 400.0f + k) * 3), by, 1 + (k & 1)); }
      d->setDrawColor(1);
      d->setDrawColor(2); chargeLabel(d, pct, 52, 36, true); d->setDrawColor(1);
      boltShape(d, 12, 32, 8);
      break;
    }
    case 4: {                                                        // Power ring
      const int cx = 64, cy = 33, R = 26;
      d->drawCircle(cx, cy, R + 4);
      int dots = (360 * pct) / 100;
      for (int a = 0; a < dots; a += 4) { float rad = (a - 90) * 0.017453f; d->drawDisc(cx + (int)lroundf(cosf(rad) * R), cy + (int)lroundf(sinf(rad) * R), 2); }
      float oa = ft / 700.0f; d->drawDisc(cx + (int)(cosf(oa) * (R + 4)), cy + (int)(sinf(oa) * (R + 4)), 2);
      char b[8]; snprintf(b, sizeof(b), "%d", pct);
      d->setFont(u8g2_font_helvB12_tr); d->drawStr(cx - d->getStrWidth(b) / 2, cy + 3, b);
      d->setFont(u8g2_font_5x7_tr); d->drawStr(cx - 5, cy + 14, "%");
      if ((int)(ft / 500) & 1) boltShape(d, 14, 32, 8);
      if ((int)(ft / 500) & 1) boltShape(d, 114, 32, 8);
      break;
    }
    default: {                                                       // Cozy nap
      for (int e = 0; e < 2; e++) { int cx = 26 + e * 28, cy = 28; int px = cx - 8, py = cy; for (int x = -8; x <= 8; x += 2) { float u = x / 8.0f; int y = cy - 2 + (int)(5 * (1 - u * u)); d->drawLine(px, py, cx + x, y); d->drawLine(px, py + 1, cx + x, y + 1); px = cx + x; py = y; } }
      d->drawLine(46, 44, 50, 46); d->drawLine(50, 46, 54, 44);
      for (int i = 0; i < 3; i++) { float p = fmodf(ft / 2600.0f + i / 3.0f, 1.0f); d->setFont(p < 0.3f ? u8g2_font_4x6_tr : u8g2_font_6x10_tr); d->drawStr(64 + (int)(p * 10), 22 - (int)(p * 16), "Z"); }
      d->drawRFrame(80, 20, 40, 24, 4); d->drawBox(120, 28, 4, 8);
      int fw = (34 * pct) / 100; d->drawBox(83, 23, fw < 1 ? 1 : fw, 18);
      d->setDrawColor(2); boltShape(d, 100, 32, 8); d->setDrawColor(1);
      chargeLabel(d, pct, 88, 58, false);
      d->setFont(u8g2_font_5x7_tr); d->drawStr(2, 62, "recharging...");
      break;
    }
  }
  d->setFont(u8g2_font_5x7_tr);
  if (style != 2 && style != 5) d->drawStr(0, 7, full ? "FULL!" : "CHARGING");
  if (full && style == 5) d->drawStr(2, 62, "all full!");
  char sb[4]; snprintf(sb, sizeof(sb), "%d", (int)(batteryChargeStyle() == CHARGE_STYLE_RANDOM ? 0 : style + 1));
  if (style == 1 || style == 3 || style == 4 || style == 0) d->drawStr(116, 7, sb);
}


// Animated notice shown when a Groq endpoint reports a rate/quota limit.
static void drawApiLimit(U8G2* d, unsigned long elapsed) {
  const int bob = (int)lroundf(sinf((float)elapsed / 180.0f) * 2.0f);
  d->drawRFrame(1, 1, 126, 62, 5);
  d->setFont(u8g2_font_5x7_tr);
  d->drawStr(19, 10, "GROQ LIMIT REACHED");

  // Tiny animated robot face: bobbing head, blinking eyes, changing mouth.
  d->drawRFrame(49, 14 + bob, 30, 25, 5);
  const bool blink = (elapsed % 2600UL) > 2420UL;
  if (blink) {
    d->drawHLine(55, 23 + bob, 6);
    d->drawHLine(67, 23 + bob, 6);
  } else {
    d->drawDisc(58, 23 + bob, 2);
    d->drawDisc(70, 23 + bob, 2);
  }
  const int mouthW = 7 + (int)((elapsed / 180UL) % 4UL) * 2;
  d->drawHLine(64 - mouthW / 2, 31 + bob, mouthW);
  d->drawVLine(47, 23 + bob, 5);
  d->drawVLine(81, 23 + bob, 5);

  d->setFont(u8g2_font_5x7_tr);
  d->drawStr(31, 47, "AI QUOTA USED");
  d->drawStr(27, 59, "TRY AGAIN LATER");
  const int dotCount = 1 + (int)((elapsed / 260UL) % 3UL);
  for (int i = 0; i < dotCount; ++i) {
    d->drawDisc(108 + i * 5, 56, 1);
  }
}


static void drawAnswer(U8G2* d, unsigned long elapsed) {
  d->drawHLine(0, 10, 128);
  d->setFont(u8g2_font_5x7_tr);
  d->drawStr(1, 7, answerVoiceLimit ? "MAC SAYS (VOICE LIMIT)" : "MAC SAYS");
  const int page = (int)(elapsed / 5000UL);
  // Build a short page of six wrapped lines. Keep the OLED font ASCII-friendly;
  // Hindi replies are requested in Romanized Hindi/Hinglish for compatibility.
  String rest = answerScreenText;
  int skipLines = page * 6;
  char lineBuf[26];
  for (int lineNo = 0; lineNo < skipLines && rest.length(); ++lineNo) {
    rest.trim();
    int cut = rest.length() > 24 ? rest.lastIndexOf(' ', 24) : rest.length();
    if (cut <= 0) cut = min(24, (int)rest.length());
    rest.remove(0, cut);
  }
  for (int row = 0; row < 6; ++row) {
    rest.trim();
    if (!rest.length()) break;
    int cut = rest.length() > 24 ? rest.lastIndexOf(' ', 24) : rest.length();
    if (cut <= 0) cut = min(24, (int)rest.length());
    String part = rest.substring(0, cut);
    part.toCharArray(lineBuf, sizeof(lineBuf));
    d->drawStr(1, 20 + row * 7, lineBuf);
    rest.remove(0, cut);
  }
  if (answerVoiceLimit) {
    d->drawHLine(0, 62, 128);
    d->drawStr(1, 63, "TTS quota used - text shown");
  } else {
    const int pages = max(1, (int)((answerScreenText.length() + 143) / 144));
    char pageText[18];
    snprintf(pageText, sizeof(pageText), "PAGE %d/%d", (page % pages) + 1, pages);
    d->drawStr(94, 63, pageText);
  }
}

// ---------------------------------------------------------------
// Public API
// ---------------------------------------------------------------
bool screenActive() { return current != SCREEN_NONE; }
ScreenId screenCurrent() { return current; }
void screenKeepAlive() { lastTouchAt = millis(); }

void screenShowApiLimit() { screenOpen(SCREEN_API_LIMIT); }
void screenShowAnswer(const String& answer, bool voiceLimit) {
  answerScreenText = answer; answerScreenText.trim(); answerVoiceLimit = voiceLimit;
  if (!answerScreenText.length()) return;
  screenOpen(SCREEN_ANSWER);
}

void screenOpen(ScreenId id) {
  if (id == SCREEN_NONE) { screenClose(); return; }
  const bool wasActive = screenActive();
  current = id;
  openedAt = millis();
  lastTouchAt = millis();
  lastDrawAt = 0;
  if (!wasActive) facesSetScreenMode(true);
  if (id == SCREEN_WIFI) wifiPortalStartConfig();               // the Wi-Fi page always brings the setup hotspot up
  if (id == SCREEN_INFO) {
    const WeatherData& w = weatherGet();
    if (!w.valid || millis() - w.updatedAt > 5UL * 60UL * 1000UL) weatherRefreshNow();
  }
}

void screenClose() {
  if (!screenActive()) return;
  const bool wasWifi = (current == SCREEN_WIFI);
  current = SCREEN_NONE;
  facesSetScreenMode(false);
  if (wasWifi && wifiPortalClients() == 0) wifiPortalStopConfig();   // leaving the page closes the hotspot if nobody is using it (and MAC is online)
}

void screenNext() {
  if (current == SCREEN_INFO) screenOpen(SCREEN_WIFI);
  else if (current == SCREEN_CHARGING) batteryNextChargeStyle();
  else screenClose();
}

void screensUpdate() {
  if (!screenActive()) return;
  const unsigned long now = millis();
  if (current == SCREEN_WIFI && wifiPortalClients() > 0) lastTouchAt = now;   // someone is setting up Wi-Fi: stay on this page
  if (current == SCREEN_CHARGING && !batteryCharging()) { screenClose(); return; }
  unsigned long limit = (current == SCREEN_WIFI) ? 90000UL : SCREEN_AUTO_EXIT_MS;
  if (current == SCREEN_API_LIMIT) limit = 9000UL;
  if (current == SCREEN_ANSWER) limit = answerVoiceLimit ? 45000UL : 30000UL;
  if (current == SCREEN_CHARGING) limit = CHARGE_SCREEN_STAYS ? 0xFFFFFFFFUL : 20000UL;
  if (now - lastTouchAt > limit) { screenClose(); return; }
  if (now - lastDrawAt < ((current == SCREEN_CHARGING || current == SCREEN_API_LIMIT || current == SCREEN_ANSWER) ? 100UL : SCREEN_REFRESH_MS)) return;
  lastDrawAt = now;

  U8G2* d = facesDisplay();
  d->clearBuffer();
  d->setDrawColor(1);
  if (current == SCREEN_INFO) drawInfo(d);
  else if (current == SCREEN_CHARGING) drawCharging(d, batteryActiveStyle(), now - openedAt);
  else if (current == SCREEN_API_LIMIT) drawApiLimit(d, now - openedAt);
  else if (current == SCREEN_ANSWER) drawAnswer(d, now - openedAt);
  else drawWifi(d);
  d->sendBuffer();
}
