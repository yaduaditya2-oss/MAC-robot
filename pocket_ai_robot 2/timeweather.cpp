#include "timeweather.h"
#include "config.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static WeatherData weather;
static volatile bool fetching = false;
static bool ntpStarted = false;
static unsigned long lastNtpKick = 0;
static unsigned long nextWeatherAt = 0;
static bool refreshRequested = true;

static bool netUp() { return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0); }

bool clockValid() { return time(nullptr) > 1700000000L; }      // later than Nov 2023 = NTP has set it

bool clockNow(struct tm& out) {
  if (!clockValid()) return false;
  time_t t = time(nullptr);
  localtime_r(&t, &out);
  return true;
}

const WeatherData& weatherGet() { return weather; }
bool weatherBusy() { return fetching; }
void weatherRefreshNow() { refreshRequested = true; nextWeatherAt = 0; }

const char* weatherText(int c) {
  switch (c) {
    case 0:  return "Clear";
    case 1:  return "Mostly clear";
    case 2:  return "Part cloudy";
    case 3:  return "Overcast";
    case 45: case 48: return "Fog / Haze";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Frzg drizzle";
    case 61: return "Light rain";
    case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: case 67: return "Frzg rain";
    case 71: case 73: case 75: case 77: return "Snow";
    case 80: case 81: return "Showers";
    case 82: return "Heavy shower";
    case 85: case 86: return "Snow shower";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Storm + hail";
    default: return "Unknown";
  }
}

WeatherIcon weatherIcon(int c, bool isDay) {
  if (c == 0 || c == 1) return isDay ? WI_SUN : WI_MOON;
  if (c == 2) return WI_PARTLY;
  if (c == 3) return WI_CLOUD;
  if (c == 45 || c == 48) return WI_FOG;
  if (c >= 51 && c <= 67) return WI_RAIN;
  if (c >= 71 && c <= 77) return WI_SNOW;
  if (c >= 80 && c <= 82) return WI_RAIN;
  if (c == 85 || c == 86) return WI_SNOW;
  if (c >= 95) return WI_STORM;
  return WI_CLOUD;
}

// One-shot background task: HTTPS needs a big stack, and the face must keep animating meanwhile.
static void weatherTask(void*) {
  bool ok = false;
  {
    WiFiClientSecure client;
    client.setInsecure();                         // same approach as the Groq client in ai_client.cpp
    client.setTimeout(10);
    HTTPClient http;
    http.setTimeout(10000);
    String url = String("https://api.open-meteo.com/v1/forecast?latitude=") + WEATHER_LAT +
                 "&longitude=" + WEATHER_LON +
                 "&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,weather_code,wind_speed_10m"
                 "&timezone=Asia%2FKolkata";
    if (http.begin(client, url)) {
      int status = http.GET();
      if (status == 200) {
        String body = http.getString();
        JsonDocument doc;
        if (!deserializeJson(doc, body) && doc["current"].is<JsonObject>()) {
          JsonObject cur = doc["current"].as<JsonObject>();
          weather.temp     = cur["temperature_2m"] | 0.0f;
          weather.feels    = cur["apparent_temperature"] | 0.0f;
          weather.humidity = cur["relative_humidity_2m"] | 0;
          weather.wind     = cur["wind_speed_10m"] | 0.0f;
          weather.code     = cur["weather_code"] | 0;
          weather.isDay    = (cur["is_day"] | 1) != 0;
          weather.updatedAt = millis();
          weather.valid = true;
          ok = true;
          Serial.printf("[WEATHER] %s: %.1fC feels %.1fC hum %d%% wind %.1f km/h code %d (%s)\n",
                        WEATHER_CITY, weather.temp, weather.feels, weather.humidity, weather.wind,
                        weather.code, weatherText(weather.code));
        }
      } else {
        Serial.printf("[WEATHER] HTTP %d\n", status);
      }
      http.end();
    }
  }
  weather.lastFailed = !ok;
  nextWeatherAt = millis() + (ok ? WEATHER_REFRESH_MS : WEATHER_RETRY_MS);
  refreshRequested = false;
  fetching = false;
  vTaskDelete(NULL);
}

void timeWeatherLoop(bool networkAllowed) {
  const unsigned long now = millis();
  if (!netUp()) { ntpStarted = false; return; }

  // (re)start NTP once the network is up; retry every minute until the clock is set
  if (!ntpStarted || (!clockValid() && now - lastNtpKick > 60000UL)) {
    configTzTime(CLOCK_TZ, CLOCK_NTP_1, CLOCK_NTP_2);
    ntpStarted = true;
    lastNtpKick = now;
    Serial.println("[CLOCK] NTP requested (Delhi, IST UTC+5:30)");
  }

  if (!networkAllowed || fetching) return;
  if (refreshRequested || now >= nextWeatherAt) {
    fetching = true;
    if (xTaskCreate(weatherTask, "weather", 10240, NULL, 1, NULL) != pdPASS) {
      fetching = false;
      refreshRequested = false;
      nextWeatherAt = now + WEATHER_RETRY_MS;
    }
  }
}
