#pragma once
#include <Arduino.h>
#include <time.h>

// ================================================================
// Delhi time (NTP, IST = UTC+5:30) and Delhi weather (Open-Meteo, free, no API key).
// Everything is fetched in the background and never blocks the face.
// ================================================================

enum WeatherIcon { WI_SUN, WI_MOON, WI_PARTLY, WI_CLOUD, WI_FOG, WI_RAIN, WI_STORM, WI_SNOW };

struct WeatherData {
  bool  valid = false;          // true once at least one update succeeded
  bool  lastFailed = false;     // the most recent attempt failed
  float temp = 0, feels = 0, wind = 0;   // deg C, deg C, km/h
  int   humidity = 0;           // %
  int   code = 0;               // WMO weather code
  bool  isDay = true;
  unsigned long updatedAt = 0;  // millis() of the last good update
};

void timeWeatherLoop(bool networkAllowed);     // call from loop(); networkAllowed=false while MAC is talking to the AI
void weatherRefreshNow();                      // ask for an update at the next opportunity
bool weatherBusy();

bool clockValid();                             // true once NTP has set the clock
bool clockNow(struct tm& out);                 // local (Delhi) time

const WeatherData& weatherGet();
const char* weatherText(int wmoCode);          // short text, 12 chars max
WeatherIcon weatherIcon(int wmoCode, bool isDay);
