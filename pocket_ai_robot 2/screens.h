#pragma once
#include <Arduino.h>

// ================================================================
// Full-screen pages on the OLED (not the face):
//   INFO : Delhi time + date, weather, battery %
//   WIFI : connection status + how to join the setup hotspot to add a network
//   CHARGING : one of 6 charging animations (opens by itself when the charger is connected)
//   ANSWER : MAC's text reply, paged slowly; shows a text-only note if Groq TTS quota is exhausted
// Open them with 4 taps (Info) or 5 taps (Wi-Fi). On a page: 1 tap = next page,
// 2 taps = back to the face, or just wait (auto-exit).
// ================================================================

enum ScreenId { SCREEN_NONE = 0, SCREEN_INFO, SCREEN_WIFI, SCREEN_CHARGING, SCREEN_API_LIMIT, SCREEN_ANSWER };

void screenOpen(ScreenId id);
void screenShowApiLimit();           // animated notice when Groq reports a quota/rate limit
void screenShowAnswer(const String& answer, bool voiceLimit = false); // show MAC's answer on OLED
void screenClose();
bool screenActive();
ScreenId screenCurrent();
void screenNext();            // INFO -> WIFI -> face
void screenKeepAlive();       // call on every tap so the page does not auto-exit
void screensUpdate();         // call from loop(): redraws the page ~2x per second and handles auto-exit
