#include "ai_client.h"
#include "config.h"
#include "secrets.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include "timeweather.h"
#include "screens.h"

static const char* GROQ_HOST="api.groq.com";
static const char* const GROQ_KEYS[] = { GROQ_API_KEY_1, GROQ_API_KEY_2, GROQ_API_KEY_3, GROQ_API_KEY_4 };
static const int GROQ_KEY_COUNT = sizeof(GROQ_KEYS) / sizeof(GROQ_KEYS[0]);
static int currentGroqKey = 0;
static const int MAX_HISTORY_TURNS=AI_HISTORY_TURNS;
static String roles[MAX_HISTORY_TURNS], texts[MAX_HISTORY_TURNS];
static int historyCount=0;
static bool ttsQuotaLimited = false;
bool aiTtsQuotaLimited() { return ttsQuotaLimited; }


static bool keyLooksConfigured(const char* key) {
  if (!key) return false;
  String k(key); k.trim();
  return k.length() > 20 && k.indexOf("PASTE_GROQ_KEY_") != 0 && k.indexOf("YOUR_") != 0 && k != "";
}

static int configuredGroqKeyCount() {
  int count = 0;
  for (int i = 0; i < GROQ_KEY_COUNT; ++i) if (keyLooksConfigured(GROQ_KEYS[i])) ++count;
  return count;
}

static int configuredKeyForAttempt(int startIndex, int attempt) {
  int seen = 0;
  for (int step = 0; step < GROQ_KEY_COUNT; ++step) {
    int idx = (startIndex + step) % GROQ_KEY_COUNT;
    if (!keyLooksConfigured(GROQ_KEYS[idx])) continue;
    if (seen++ == attempt) return idx;
  }
  return -1;
}

static bool shouldRotateKey(int status, const String& body) {
  if (status == 401 || status == 403 || status == 429 || status >= 500) return true;
  String lower = body; lower.toLowerCase();
  return lower.indexOf("rate_limit") >= 0 || lower.indexOf("rate limit") >= 0 ||
         lower.indexOf("quota exceeded") >= 0 || lower.indexOf("tokens per day") >= 0 ||
         lower.indexOf("tokens per minute") >= 0 || lower.indexOf("limit reached") >= 0;
}

static bool groqLimitError(int status, String body, bool showScreen = true) {
  body.toLowerCase();
  const bool limited = (status == 429) ||
      body.indexOf("rate_limit") >= 0 ||
      body.indexOf("rate limit") >= 0 ||
      body.indexOf("quota exceeded") >= 0 ||
      body.indexOf("tokens per day") >= 0 ||
      body.indexOf("tokens per minute") >= 0 ||
      body.indexOf("limit reached") >= 0;
  if (limited) {
    Serial.println("[AI] Groq quota/rate limit detected.");
    if (showScreen) screenShowApiLimit();
  }
  return limited;
}


void aiClientInit(){ historyCount=0; }
bool aiKeyConfigured() { return configuredGroqKeyCount() > 0; }
void resetConversation(){ historyCount=0; }

static void pushHistory(const String&r,const String&t){
  if(historyCount<MAX_HISTORY_TURNS){roles[historyCount]=r;texts[historyCount]=t;historyCount++;}
  else {for(int i=1;i<MAX_HISTORY_TURNS;i++){roles[i-1]=roles[i];texts[i-1]=texts[i];}roles[MAX_HISTORY_TURNS-1]=r;texts[MAX_HISTORY_TURNS-1]=t;}
}

// Read a raw HTTPS response body, including Transfer-Encoding: chunked.
// Groq may return chunked JSON; passing the chunk framing to ArduinoJson breaks STT.
static String readResponseBody(WiFiClientSecure& client, int contentLength, bool chunked) {
  String body;
  body.reserve(contentLength > 0 && contentLength < 8192 ? contentLength : 1024);
  if (chunked) {
    while (client.connected() || client.available()) {
      String line = client.readStringUntil('\n');
      line.trim();
      int semi = line.indexOf(';');
      if (semi >= 0) line = line.substring(0, semi);
      long chunkSize = strtol(line.c_str(), nullptr, 16);
      if (chunkSize < 0) break;
      if (chunkSize == 0) {
        // Consume optional trailers through the blank line.
        while (client.connected() || client.available()) {
          String trailer = client.readStringUntil('\n');
          if (trailer == "\r" || trailer.length() == 0) break;
        }
        break;
      }
      while (chunkSize > 0) {
        uint8_t buf[256];
        size_t want = (size_t)min((long)sizeof(buf), chunkSize);
        size_t got = client.readBytes(buf, want);
        if (!got) return body;
        body.concat((const char*)buf, got);
        chunkSize -= (long)got;
      }
      // Consume the CRLF after each chunk even if the next network packet has not arrived yet.
      uint8_t crlf[2];
      if (client.readBytes(crlf, sizeof(crlf)) != sizeof(crlf)) break;
    }
  } else if (contentLength >= 0) {
    int left = contentLength;
    while (left > 0) {
      uint8_t buf[256];
      size_t want = (size_t)min((int)sizeof(buf), left);
      size_t got = client.readBytes(buf, want);
      if (!got) break;
      body.concat((const char*)buf, got);
      left -= (int)got;
    }
  } else {
    unsigned long lastDataAt = millis();
    while (client.connected() || client.available()) {
      while (client.available()) {
        char c = (char)client.read();
        body += c;
        lastDataAt = millis();
      }
      if (millis() - lastDataAt > 1200UL) break;
      delay(2);
    }
  }
  return body;
}

static String transcribeAudioWithKey(const char* wavPath, const char* apiKey, bool& rotateKey) {
  rotateKey = false;
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[STT] Failed: Wi-Fi is not connected.");
    return "";
  }
  File f = LittleFS.open(wavPath, "r");
  if (!f) {
    Serial.printf("[STT] Failed: cannot open recording %s. Check LittleFS.", wavPath);
    Serial.println();
    return "";
  }
  size_t fileSize = f.size();
  if (fileSize <= 44) {
    Serial.printf("[STT] Recording is too short or empty (%u bytes). Hold the touch sensor and speak clearly.\n", (unsigned)fileSize);
    f.close();
    return "";
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(HTTP_TIMEOUT_MS);
  if (!client.connect(GROQ_HOST, 443)) {
    Serial.println("[STT] HTTPS connection to api.groq.com failed.");
    f.close();
    return "";
  }

  const String boundary = "MACBoundary7331a9";
  String head = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\nwhisper-large-v3-turbo\r\n";
  head += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"response_format\"\r\n\r\njson\r\n";
  head += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"mac-recording.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
  const String tail = "\r\n--" + boundary + "--\r\n";
  const size_t contentLength = head.length() + fileSize + tail.length();

  client.print("POST /openai/v1/audio/transcriptions HTTP/1.1\r\n");
  client.print("Host: api.groq.com\r\n");
  client.print(String("Authorization: Bearer ") + apiKey + "\r\n");
  client.print("Accept: application/json\r\n");
  client.print("Content-Type: multipart/form-data; boundary=" + boundary + "\r\n");
  client.print("Content-Length: " + String((unsigned long)contentLength) + "\r\n");
  client.print("Connection: close\r\n\r\n");
  client.print(head);

  uint8_t uploadBuf[512];
  while (f.available()) {
    int n = f.read(uploadBuf, sizeof(uploadBuf));
    if (n <= 0) break;
    size_t sent = client.write(uploadBuf, (size_t)n);
    if (sent != (size_t)n) {
      Serial.println("[STT] Upload interrupted while sending the WAV file.");
      f.close(); client.stop(); return "";
    }
  }
  f.close();
  client.print(tail);

  String statusLine = client.readStringUntil('\n');
  int status = 0;
  int firstSpace = statusLine.indexOf(' ');
  if (firstSpace >= 0) status = statusLine.substring(firstSpace + 1).toInt();
  int contentLen = -1;
  bool chunked = false;
  unsigned long headerStart = millis();
  while (client.connected() || client.available()) {
    if (millis() - headerStart > HTTP_TIMEOUT_MS) break;
    String line = client.readStringUntil('\n');
    if (line == "\r" || line.length() == 0) break;
    String lower = line;
    lower.toLowerCase();
    if (lower.startsWith("content-length:")) contentLen = lower.substring(15).toInt();
    if (lower.startsWith("transfer-encoding:") && lower.indexOf("chunked") >= 0) chunked = true;
  }
  String response = readResponseBody(client, contentLen, chunked);
  client.stop();

  if (status != 200) {
    Serial.printf("[STT] HTTP %d: ", status);
    Serial.println(response.substring(0, 240));
    groqLimitError(status, response, false);
    rotateKey = shouldRotateKey(status, response);
    return "";
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, response);
  if (err) {
    Serial.printf("[STT] JSON parse failed: %s; response starts: ", err.c_str());
    Serial.println(response.substring(0, 180));
    return "";
  }
  const char* transcript = doc["text"];
  if (!transcript || !strlen(transcript)) {
    Serial.println("[STT] Groq returned no transcript.");
    return "";
  }
  Serial.printf("[STT] Transcribed %u characters from %u-byte WAV.\n", (unsigned)strlen(transcript), (unsigned)fileSize);
  return String(transcript);
}

String transcribeAudio(const char* wavPath) {
  int count = configuredGroqKeyCount();
  if (!count) { Serial.println("[STT] Add at least one key in secrets.h."); return ""; }
  int start = currentGroqKey;
  for (int attempt = 0; attempt < count; ++attempt) {
    int idx = configuredKeyForAttempt(start, attempt); if (idx < 0) break;
    bool rotate = false;
    Serial.printf("[STT] Trying configured Groq key slot %d/%d.\n", idx + 1, GROQ_KEY_COUNT);
    String result = transcribeAudioWithKey(wavPath, GROQ_KEYS[idx], rotate);
    if (result.length()) { currentGroqKey = idx; return result; }
    if (!rotate) return "";
    Serial.println("[STT] Key was limited/unauthorized/server-failed; trying next configured key.");
  }
  screenShowApiLimit();
  Serial.println("[STT] All configured Groq keys failed or were limited.");
  return "";
}

// Extra facts so MAC can answer "what time is it?" / "how's the weather?"
static String liveContext(){
  String c="";
  struct tm t; static const char* D[7]={"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};
  if(clockNow(t)){ char b[64]; snprintf(b,sizeof(b),"%s %02d/%02d/%04d, %02d:%02d",D[t.tm_wday%7],t.tm_mday,t.tm_mon+1,t.tm_year+1900,t.tm_hour,t.tm_min); c+=String(" Current date and time in Delhi, India: ")+b+".";}
  const WeatherData& w=weatherGet();
  if(w.valid){ c+=String(" Current weather in Delhi: ")+String(w.temp,0)+" degrees Celsius, "+weatherText(w.code)+", humidity "+String(w.humidity)+" percent."; }
  return c;
}

static String chatOnce(const String& userText, const char* model, const char* apiKey, int& status) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(client, "https://api.groq.com/openai/v1/chat/completions")) {
    status = -1;
    Serial.println("[AI] Could not initialize HTTPS client.");
    return "";
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + apiKey);
  http.addHeader("Accept", "application/json");

  JsonDocument doc;
  doc["model"] = model;
  // GPT-OSS uses max_completion_tokens. max_tokens can cause an HTTP 400.
  doc["max_completion_tokens"] = AI_MAX_TOKENS;
  doc["reasoning_effort"] = AI_REASONING_EFFORT;
  doc["include_reasoning"] = false;
  JsonArray messages = doc["messages"].to<JsonArray>();
  JsonObject sys = messages.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] = String(ROBOT_SYSTEM_PROMPT) + liveContext();
  for (int i = 0; i < historyCount; i++) {
    JsonObject m = messages.add<JsonObject>();
    m["role"] = roles[i];
    m["content"] = texts[i];
  }
  JsonObject um = messages.add<JsonObject>();
  um["role"] = "user";
  um["content"] = userText;

  String requestBody;
  serializeJson(doc, requestBody);
  status = http.POST(requestBody);
  String response = http.getString();
  String reply;
  if (status == 200) {
    JsonDocument rd;
    DeserializationError err = deserializeJson(rd, response);
    if (!err) {
      const char* txt = rd["choices"][0]["message"]["content"];
      if (txt) reply = String(txt);
      else Serial.println("[AI] HTTP 200, but the response contained no message content.");
    } else {
      Serial.printf("[AI] Response JSON parse failed: %s\n", err.c_str());
    }
  } else {
    Serial.printf("[AI] Chat HTTP %d using %s: ", status, model);
    Serial.println(response.substring(0, 300));
    groqLimitError(status, response, false);
  }
  http.end();
  reply.trim();
  return reply;
}

String chatWithRobot(const String& userText){
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[AI] Chat blocked: Wi-Fi is not connected.");
    return "";
  }
  int count = configuredGroqKeyCount();
  if (!count) {
    Serial.println("[AI] Add at least one Groq API key in secrets.h.");
    return "";
  }
  String reply;
  int start = currentGroqKey;
  for (int attempt = 0; attempt < count && !reply.length(); ++attempt) {
    int idx = configuredKeyForAttempt(start, attempt); if (idx < 0) break;
    int status = 0;
    Serial.printf("[AI] Trying Groq key slot %d/%d.\n", idx + 1, GROQ_KEY_COUNT);
    reply = chatOnce(userText, AI_CHAT_MODEL, GROQ_KEYS[idx], status);
    if (!reply.length() && shouldRotateKey(status, "")) {
      Serial.printf("[AI] Switching from key slot %d after HTTP %d.\n", idx + 1, status);
      continue;
    }
    if (!reply.length()) {
      Serial.println("[AI] Primary model failed; trying fallback model on the same key.");
      reply = chatOnce(userText, AI_CHAT_MODEL_FALLBACK, GROQ_KEYS[idx], status);
      if (!reply.length() && shouldRotateKey(status, "")) continue;
    }
    if (reply.length()) currentGroqKey = idx;
  }
  if(reply.length()>AI_MAX_REPLY_CHARS){
    String cut=reply.substring(0,AI_MAX_REPLY_CHARS); int e=max(cut.lastIndexOf('.'),max(cut.lastIndexOf('!'),cut.lastIndexOf('?')));
    reply = e>AI_MAX_REPLY_CHARS/2 ? cut.substring(0,e+1) : cut;
  }
  if(reply.length()){pushHistory("user",userText);pushHistory("assistant",reply);}
  else Serial.println("[AI] All configured keys/models failed. Check quotas and key validity.");
  return reply;
}

int splitForSpeech(const String& text,String* out,int maxPieces,int maxChars){
  String rest=text; rest.trim(); int n=0;
  while(rest.length() && n<maxPieces){
    if((int)rest.length()<=maxChars){ out[n++]=rest; rest=""; break; }
    int cut=-1;
    for(int i=maxChars;i>maxChars/3;i--){ char ch=rest[i-1]; if((ch=='.'||ch=='!'||ch=='?'||ch==';')&&(i>=(int)rest.length()||rest[i]==' ')){cut=i;break;} }
    if(cut<0){ for(int i=maxChars;i>maxChars/3;i--){ if(rest[i]==' '||rest[i-1]==','){cut=i;break;} } }
    if(cut<0) cut=maxChars;
    out[n++]=rest.substring(0,cut); rest=rest.substring(cut); rest.trim();
  }
  for(int i=0;i<n;i++) out[i].trim();
  return n;
}

static bool textToSpeechWithKey(const String& text, const char* outPath, const char* apiKey, bool& rotateKey) {
  rotateKey = false;
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[TTS] Failed: Wi-Fi is not connected.");
    return false;
  }
  String input = text;
  input.trim();
  if (!input.length()) return false;
  if (input.length() > 200) {
    Serial.printf("[TTS] Refusing %u-character chunk; Orpheus input limit is 200.\n", (unsigned)input.length());
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(client, "https://api.groq.com/openai/v1/audio/speech")) {
    Serial.println("[TTS] Could not initialize HTTPS client.");
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + apiKey);
  http.addHeader("Accept", "audio/wav");

  JsonDocument doc;
  doc["model"] = "canopylabs/orpheus-v1-english";
  doc["voice"] = "troy";
  doc["input"] = input;
  doc["response_format"] = "wav";
  doc["sample_rate"] = TTS_SAMPLE_RATE;
  doc["speed"] = 0.92;
  String requestBody;
  serializeJson(doc, requestBody);
  int status = http.POST(requestBody);
  if (status != 200) {
    String err = http.getString();
    Serial.printf("[TTS] HTTP %d: ", status);
    Serial.println(err.substring(0, 300));
    ttsQuotaLimited = groqLimitError(status, err, false) || ttsQuotaLimited;
    rotateKey = shouldRotateKey(status, err);
    http.end();
    return false;
  }

  File out = LittleFS.open(outPath, "w");
  if (!out) {
    Serial.println("[TTS] Could not create output file in LittleFS.");
    http.end();
    return false;
  }
  int written = http.writeToStream(&out);
  out.flush();
  out.close();
  http.end();
  if (written <= 44) {
    Serial.printf("[TTS] Audio response too small (%d bytes); WAV may be incomplete.\n", written);
    LittleFS.remove(outPath);
    return false;
  }
  Serial.printf("[TTS] Saved %d bytes of speech audio.\n", written);
  return true;
}



bool textToSpeech(const String& text, const char* outPath) {
  ttsQuotaLimited = false;
  int count = configuredGroqKeyCount();
  if (!count) { Serial.println("[TTS] Add at least one Groq API key in secrets.h."); return false; }
  int start = currentGroqKey;
  for (int attempt = 0; attempt < count; ++attempt) {
    int idx = configuredKeyForAttempt(start, attempt); if (idx < 0) break;
    bool rotate = false;
    Serial.printf("[TTS] Trying Groq key slot %d/%d.\n", idx + 1, GROQ_KEY_COUNT);
    if (textToSpeechWithKey(text, outPath, GROQ_KEYS[idx], rotate)) { currentGroqKey = idx; return true; }
    if (!rotate) return false;
    Serial.println("[TTS] Key was limited/unauthorized/server-failed; trying next configured key.");
  }
  Serial.println("[TTS] All configured Groq keys failed or were limited; keeping the text answer available.");
  return false;
}
