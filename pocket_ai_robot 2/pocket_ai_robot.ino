#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "config.h"
#include "secrets.h"
#include "faces.h"
#include "motion.h"
#include "audio.h"
#include "ai_client.h"
#include "battery.h"
#include "wifi_portal.h"
#include "sounds.h"
#include "screens.h"
#include "timeweather.h"
#include "activities.h"

#if ENABLE_LOCAL_API
static WebServer apiServer(LOCAL_API_PORT);
#endif

// ================================================================
// MAC state machine
//   hardware -> events (touch / motion / voice) -> state -> face engine
// The AI never draws on the OLED: it only suggests an emotion, and the
// state machine decides when to show it.
// ================================================================
enum RobotState { ST_BOOT, ST_IDLE, ST_LISTENING, ST_THINKING, ST_TALKING, ST_REACTING };
static RobotState state = ST_BOOT;
static unsigned long reactUntilMs = 0;

// ---------- Touch: sampled by its own fast task so slow Wi-Fi / display work can never eat a tap ----------
static const uint8_t TQ = 16;
static volatile uint32_t tqTime[TQ];
static volatile uint8_t  tqLevel[TQ];
static volatile uint8_t  tqHead = 0, tqTail = 0;
static volatile bool     touchLevel = false;     // current debounced state

static bool pressPending = false;
static bool ignoreTouch = false;          // swallow the rest of a touch that only woke MAC up
static unsigned long pressStartedAt = 0;
static unsigned long lastTapAt = 0;
static uint8_t tapCount = 0;

static void touchTask(void*) {
  bool raw = false, stable = false;
  uint32_t changedAt = millis();
  for (;;) {
    bool r = digitalRead(PIN_TOUCH) == HIGH;
    if (!TOUCH_ACTIVE_HIGH) r = !r;
    uint32_t now = millis();
    if (r != raw) { raw = r; changedAt = now; }
    if (raw != stable && now - changedAt >= TOUCH_DEBOUNCE_MS) {
      stable = raw;
      touchLevel = stable;
      uint8_t next = (tqHead + 1) % TQ;
      if (next != tqTail) { tqTime[tqHead] = changedAt; tqLevel[tqHead] = stable ? 1 : 0; tqHead = next; }
    }
    vTaskDelay(pdMS_TO_TICKS(3));
  }
}

static bool popTouchEvent(uint32_t& ts, bool& level) {
  if (tqTail == tqHead) return false;
  ts = tqTime[tqTail]; level = tqLevel[tqTail];
  tqTail = (tqTail + 1) % TQ;
  return true;
}
static void flushTouch() { tqTail = tqHead; }

// Play a reaction once. A lower-priority event can never cut off a higher one
// (e.g. a tap can't interrupt MAC being angry), which keeps faces from flapping.
static void ensureFace();
static bool handsFree = false;            // hands-free conversation mode (7 taps)
static bool sleepArmed = false;           // the "sleepy" reaction that is playing leads to sleep

static void reactBriefly(FaceState face, int variant = -1) {
  if (state == ST_LISTENING || state == ST_THINKING || state == ST_TALKING) return;
  if (state == ST_REACTING && facesPriority(facesGetState()) > facesPriority(face)) return;
  facesWake();
  if (variant >= 0) facesSetStateVariant(face, (uint8_t)variant);
  else              facesSetState(face);          // a random one of its 5 animations
  state = ST_REACTING;
  reactUntilMs = millis() + facesReactionMs(face);
}

static void goIdle() {
  state = ST_IDLE;
  facesSetState(FACE_IDLE);
}

// ---------- v12/v13: see every emotion (and all 5 of its animations) without the AI ----------
static const FaceState TOUR[] = {
  FACE_HAPPY, FACE_EXCITED, FACE_LOVE, FACE_SAD, FACE_ANGRY, FACE_SURPRISED, FACE_CONFUSED,
  FACE_SUSPICIOUS, FACE_SLEEPY, FACE_WINK, FACE_LAUGHING, FACE_COOL, FACE_SCARED, FACE_CRYING,
  FACE_SHY, FACE_BORED, FACE_MISCHIEVOUS, FACE_CURIOUS, FACE_DIZZY, FACE_HURT, FACE_WAKEUP
};
static const uint8_t TOUR_N = sizeof(TOUR) / sizeof(TOUR[0]);
static uint16_t tourIndex = 0;                  // goes through every emotion with animation 1, then every emotion with animation 2, ...
static unsigned long lastUserActionAt = 0;      // last touch / motion / API call / voice
static unsigned long nextMoodAt = 0;
static unsigned long nextActivityAt = 0;
static bool wasActivity = false;

static void scheduleNextMood() {
  nextMoodAt = millis() + IDLE_MOOD_MIN_MS + (unsigned long)random(IDLE_MOOD_MAX_MS - IDLE_MOOD_MIN_MS + 1);
}
static void scheduleNextActivity() {
  nextActivityAt = millis() + IDLE_ACTIVITY_GAP_MIN_MS + (unsigned long)random(IDLE_ACTIVITY_GAP_MAX_MS - IDLE_ACTIVITY_GAP_MIN_MS + 1);
}

static void playNextTourEmotion() {
  FaceState f = TOUR[tourIndex % TOUR_N];
  uint8_t v = (uint8_t)((tourIndex / TOUR_N) % FACE_VARIANTS);
  tourIndex++;
  Serial.printf("[EMOTION] tour: %s, animation %u/%u\n", faceName(f), (unsigned)(v + 1), (unsigned)FACE_VARIANTS);
  goIdle();                                      // a tour step may replace whatever reaction is playing
  reactBriefly(f, v);
}

static void playRandomMood() {                   // idle moods: any emotion, any of its 5 animations, random
  FaceState f = TOUR[random(0, TOUR_N - 1)];     // (not the wake-up one)
  goIdle();
  reactBriefly(f);
}

static void wakeUp() {
  tapCount = 0;
  sleepArmed = false;
  activityStop();
  ensureFace();                                  // a charging / info page gives way to the wake-up animation
  facesSetState(FACE_WAKEUP);                    // one of 5 different wake-up animations, with its own sound
  state = ST_REACTING;
  reactUntilMs = millis() + facesReactionMs(FACE_WAKEUP);
}

// Make sure the face (not an Info / Wi-Fi page) is on the OLED
static void ensureFace() {
  if (screenActive()) screenClose();
}

static void openScreen(ScreenId id) {
  tapCount = 0;
  facesWake();
  if (state == ST_REACTING) state = ST_IDLE;     // a page replaces whatever reaction was playing
  screenOpen(id);
}

// Normal: 1 tap = happy, 2 = surprised, 3 = angry, 4 = Info page, 5 = Wi-Fi page, 6 = next emotion of the tour.
// While a page is open: 1 tap = next page, 2+ taps = back to the face.
static void startHandsFreeChat();
static void resolveTaps() {
  const uint8_t n = tapCount;
  tapCount = 0;
  if (screenActive()) {
    screenKeepAlive();
    if (n == 1) screenNext();      // (on the charging page this picks the next charging animation)
    else        screenClose();
    return;
  }
  if (n >= TAPS_FOR_CHAT)             startHandsFreeChat();
  else if (n == TAPS_FOR_EMOTION_TOUR) playNextTourEmotion();
  else if (n == TAPS_FOR_WIFI_SCREEN) openScreen(SCREEN_WIFI);
  else if (n == TAPS_FOR_INFO_SCREEN) openScreen(SCREEN_INFO);
  else if (n == 3)                    reactBriefly(FACE_ANGRY);
  else if (n == 2)                    reactBriefly(FACE_SURPRISED);
  else if (n == 1)                    reactBriefly(FACE_HAPPY);
}

static void registerTap(uint32_t ts) {
  tapCount++;
  lastUserActionAt = millis();
  lastTapAt = ts;
  Serial.printf("[TOUCH] tap #%u\n", tapCount);
  facesWake();
  screenKeepAlive();
  if (tapCount >= TAPS_FOR_CHAT) resolveTaps();            // no need to wait for more taps
}

static void handleTouchEdge(uint32_t ts, bool pressed) {
  if (pressed) {
    Serial.println("[TOUCH] press");
    lastUserActionAt = millis();
    sleepArmed = false;
    if (activityActive()) activityStop();          // touching MAC ends his game / song
    if (facesGetState() == FACE_SLEEPING) {       // first touch only wakes MAC up
      wakeUp();
      ignoreTouch = true;
      return;
    }
    facesWake();
    ignoreTouch = false;
    pressStartedAt = ts;
    pressPending = true;
    if (state == ST_REACTING) goIdle();           // touching cancels a reaction (also the wake-up animation)
  } else {
    if (ignoreTouch) { ignoreTouch = false; return; }
    const unsigned long heldFor = ts - pressStartedAt;
    Serial.printf("[TOUCH] release after %lu ms\n", heldFor);
    pressPending = false;
    if (heldFor < LISTEN_START_DELAY_MS) registerTap(ts);
    else if (state == ST_REACTING) goIdle();
  }
}

static bool beginListening(bool hands) {
  handsFree = false;
  ensureFace();
  facesWake();
  activityStop();
  tapCount = 0;
  if (!aiKeyConfigured()) {
    Serial.println("[VOICE] AI is OFF: no configured Groq API key found in secrets.h. Add at least one key and upload again.");
    reactBriefly(FACE_CONFUSED);
    return false;
  }
  if (!wifiPortalConnected()) {
    Serial.println("[VOICE] Wi-Fi is not connected: the AI needs Internet. Tap 5 times (or send A) to open the Wi-Fi setup page.");
    reactBriefly(FACE_CONFUSED);
    return false;
  }
  // "I'm listening" cue first (5 different short sounds + 5 listening animations), then the microphone opens
  facesSetState(FACE_LISTENING);
  if (soundsEnabled()) { unsigned long t0 = millis(); while (millis() - t0 < 260) { facesUpdate(); delay(10); } }
  if (startRecording("/rec.wav")) {
    state = ST_LISTENING;
    handsFree = hands;
    if (hands) vadReset();
    Serial.println(hands ? "[VOICE] Listening (hands-free)..." : "[VOICE] Listening...");
    return true;
  }
  Serial.println("[VOICE] Failed to start microphone recording.");
  handsFree = false;
  goIdle();
  reactBriefly(FACE_CONFUSED);
  return false;
}

static void startHandsFreeChat() {
  tapCount = 0;
  Serial.println("[VOICE] Hands-free conversation ON. Just talk. Say \"goodbye\" or touch MAC to stop.");
  beginListening(true);
}

// "[happy] Hello!" -> returns FACE_HAPPY and leaves "Hello!" in reply
static FaceState extractEmotion(String& reply) {
  FaceState mood = FACE_IDLE;
  reply.trim();
  if (reply.startsWith("[")) {
    int e = reply.indexOf(']');
    if (e > 0 && e < 16) {
      mood = faceFromName(reply.substring(1, e));
      reply = reply.substring(e + 1);
      reply.trim();
    }
  }
  return mood;
}

static bool isGoodbye(String s) {
  s.toLowerCase();
  return s.indexOf("goodbye") >= 0 || s.indexOf("good bye") >= 0 || s.indexOf("bye bye") >= 0 ||
         s.indexOf("stop listening") >= 0 || s.indexOf("stop talking") >= 0 || s.indexOf("that's all") >= 0 ||
         s.indexOf("thats all") >= 0 || s.indexOf("that is all") >= 0 || s.indexOf("end chat") >= 0 || s == "bye" || s == "bye.";
}

// returns true if MAC should keep the conversation going (hands-free mode)
static bool handleConversationTurn() {
  stopRecording();
  state = ST_THINKING;
  facesSetState(FACE_THINKING);          // 5 different thinking animations, each with its own sound
  facesBackgroundStart();                // keeps the thinking animation alive during network calls

  String heard = transcribeAudio("/rec.wav");
  LittleFS.remove("/rec.wav");

  if (!heard.length()) {
    facesBackgroundStop();
    Serial.println("[VOICE] No speech or transcription failed.");
    state = ST_IDLE;
    if (!handsFree) reactBriefly(FACE_SAD);
    else goIdle();
    return handsFree;                    // hands-free: just listen again
  }

  Serial.print("You: ");
  Serial.println(heard);
  lastUserActionAt = millis();
  const bool bye = handsFree && isGoodbye(heard);

  // Handle explicit game / music commands locally so the OLED animations start reliably.
  // This starts the built-in animated game or synthesized melody; it does not generate sung vocals.
  String activityCmd = heard; activityCmd.toLowerCase();
  bool asksForGame = activityCmd.indexOf("play a game") >= 0 || activityCmd.indexOf("start a game") >= 0 ||
                     activityCmd.indexOf("game time") >= 0 || activityCmd.indexOf("let's play") >= 0 ||
                     activityCmd.indexOf("khelo") >= 0 || activityCmd.indexOf("game chala") >= 0;
  bool asksForSong = activityCmd.indexOf("sing a song") >= 0 || activityCmd.indexOf("sing me") >= 0 ||
                     activityCmd.indexOf("play music") >= 0 || activityCmd.indexOf("play a song") >= 0 ||
                     activityCmd.indexOf("song please") >= 0 || activityCmd.indexOf("gaana") >= 0 ||
                     activityCmd.indexOf("gana") >= 0 || activityCmd.indexOf("music chala") >= 0;
  if (asksForGame || asksForSong) {
    facesBackgroundStop();             // do not let the background face task fight the game/singing animation
    activityStop();
    if (asksForGame) {
      int game = random(0, GAME_COUNT);
      Serial.printf("[ACTIVITY] Voice request: starting game %s\n", gameName((uint8_t)game));
      activityStart(game);
    } else {
      int song = random(0, 5);
      Serial.printf("[ACTIVITY] Voice request: starting melody %s\n", soundSongName((uint8_t)song));
      activityStart(GAME_COUNT + song);
    }
    state = ST_IDLE;
    lastUserActionAt = millis();
    sleepArmed = false;
    return handsFree;
  }

  // Handle volume requests locally so these still work even if the cloud model misunderstands.
  String volCmd = heard; volCmd.toLowerCase();
  int requestedVolume = -1;
  if (volCmd.indexOf("100 percent") >= 0 || volCmd.indexOf("100%") >= 0 || volCmd.indexOf("maximum volume") >= 0 || volCmd.indexOf("full volume") >= 0 || volCmd.indexOf("volume to max") >= 0) requestedVolume = 100;
  else if (volCmd.indexOf("mute") >= 0 || volCmd.indexOf("volume to zero") >= 0) requestedVolume = 0;
  else if (volCmd.indexOf("volume") >= 0) {
    int pct = volCmd.indexOf('%');
    if (pct > 0) { int j = pct - 1; while (j >= 0 && isDigit(volCmd[j])) j--; if (j + 1 < pct) requestedVolume = volCmd.substring(j + 1, pct).toInt(); }
    if (requestedVolume < 0) {
      int pos = volCmd.indexOf("volume"); String tail = volCmd.substring(pos + 6); tail.trim();
      int toPos = tail.indexOf("to ");
      if (toPos >= 0) { String num = tail.substring(toPos + 3); num.trim(); int k = 0; while (k < num.length() && isDigit(num[k])) k++; if (k > 0 && (num.indexOf("percent") >= 0 || num.indexOf('%') >= 0)) requestedVolume = constrain(num.substring(0, k).toInt(), 0, 100); }
      if (tail.startsWith("to ")) tail = tail.substring(3);
      if (tail.startsWith("up") || tail.startsWith("higher")) requestedVolume = min(100, (int)soundMasterVolume() + 10);
      else if (tail.startsWith("down") || tail.startsWith("lower")) requestedVolume = max(0, (int)soundMasterVolume() - 10);
      else if (tail.startsWith("at ")) requestedVolume = tail.substring(3).toInt();
    }
  }
  if (requestedVolume >= 0 && requestedVolume <= 100) {
    soundSetMasterVolume((uint8_t)requestedVolume);
    String reply = "[happy] Beep-boop! My speaker volume is now " + String(requestedVolume) + " percent. Bip!";
    state = ST_TALKING; facesSetTalkMood(FACE_HAPPY); facesSetState(FACE_TALKING); facesBackgroundStart();
    bool ok = textToSpeech(reply.substring(reply.indexOf(']') + 1), "/tts.wav");
    facesBackgroundStop();
    if (ok) { playAudioFile("/tts.wav", TTS_SAMPLE_RATE); LittleFS.remove("/tts.wav"); }
    goIdle();
    return handsFree;
  }
  String reply = chatWithRobot(heard);
  FaceState mood = extractEmotion(reply);
  if (!reply.length()) {
    facesBackgroundStop();
    Serial.println("[AI] No reply. Check Wi-Fi and the Groq API key.");
    state = ST_IDLE;
    reactBriefly(FACE_CONFUSED);
    return false;
  }

  Serial.printf("MAC [%s]: ", faceName(mood));
  Serial.println(reply);
  // Keep the actual answer visible on the OLED, even if the voice endpoint is rate-limited.
  screenShowAnswer(reply, false);

  static String pieces[AI_MAX_CHUNKS];
  int n = splitForSpeech(reply, pieces, AI_MAX_CHUNKS, AI_TTS_CHUNK_CHARS);
  bool spoke = false;
  for (int i = 0; i < n; i++) {
    bool ok = textToSpeech(pieces[i], "/tts.wav");
    facesBackgroundStop();               // playback updates the face itself, in step with the audio
    if (!ok) { Serial.println("[AI] TTS failed."); break; }
    if (!spoke) {
      spoke = true;
      state = ST_TALKING;
      facesSetTalkMood(mood);            // eyes show the emotion, mouth follows the audio (5 mouth styles)
      facesSetState(FACE_TALKING);
    }
    playAudioFile("/tts.wav", TTS_SAMPLE_RATE);
    LittleFS.remove("/tts.wav");
    if (i + 1 < n) facesBackgroundStart();   // fetching the next piece
  }
  facesBackgroundStop();
  if (aiTtsQuotaLimited()) {
    screenShowAnswer(reply, true);
    Serial.println("[OLED] Showing the answer as text because Groq TTS quota is exhausted.");
  }

  lastUserActionAt = millis();
  goIdle();
  if (bye) { handsFree = false; Serial.println("[VOICE] Hands-free conversation OFF."); reactBriefly(mood != FACE_IDLE ? mood : FACE_HAPPY); return false; }
  if (!handsFree && mood != FACE_IDLE) reactBriefly(mood);   // finish with the matching emotion
  return handsFree;
}

static String timeString() {
  struct tm t;
  if (!clockNow(t)) return String("--:--");
  char b[24];
  snprintf(b, sizeof(b), "%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
  return String(b);
}

#if ENABLE_LOCAL_API
static void apiHome() {
  String html = R"MACHTML(<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1"><title>MAC Control</title><style>body{font-family:system-ui;background:#101522;color:#f5f7ff;max-width:520px;margin:24px auto;padding:18px}section{background:#1b2435;border-radius:18px;padding:20px;margin:14px 0}h1{margin-bottom:4px}input{width:100%;accent-color:#8ee8ff}button{padding:12px 16px;border:0;border-radius:12px;margin:5px;background:#8ee8ff;color:#101522;font-weight:700}small{color:#aebbd0}</style></head><body><h1>🤖 MAC Control</h1><small>Your tiny robot, on your Wi-Fi</small><section><h2>Speaker volume: <span id="v">90</span>%</h2><input id="vol" type="range" min="0" max="100" value="90" oninput="v.textContent=this.value" onchange="fetch('/api/volume?value='+this.value)"><p><button onclick="setv(100)">100%</button><button onclick="setv(75)">75%</button><button onclick="setv(50)">50%</button><button onclick="setv(25)">25%</button><button onclick="setv(0)">Mute</button></p><small>Volume is saved on MAC and applies to speech and animation sounds.</small></section><section><h2>Make MAC speak</h2><input id="saytext" placeholder="Type a message for MAC"><button onclick="fetch('/api/say?text='+encodeURIComponent(saytext.value)).then(r=>r.text()).then(alert)">Say it</button><button onclick="fetch('/api/chat')">Start listening</button></section><section><h2>Expressions</h2><button onclick="fetch('/api/face?name=happy')">Happy</button><button onclick="fetch('/api/face?name=love')">Love</button><button onclick="fetch('/api/face?name=curious')">Curious</button><button onclick="fetch('/api/face?name=sleeping')">Sleep</button></section><p><small>Keep your phone and MAC on the same Wi-Fi. Open this page using the IP printed in Serial Monitor, port 8080.</small></p><script>fetch('/api/volume').then(r=>r.text()).then(n=>{vol.value=n;v.textContent=n});function setv(n){vol.value=n;v.textContent=n;fetch('/api/volume?value='+n)}</script></body></html>)MACHTML";
  apiServer.send(200, "text/html", html);
}
static void apiVolume() {
  if (!apiServer.hasArg("value")) { apiServer.send(200, "text/plain", String(soundMasterVolume())); return; }
  int v = apiServer.arg("value").toInt();
  if (v < 0 || v > 100) { apiServer.send(400, "text/plain", "volume must be 0..100"); return; }
  soundSetMasterVolume((uint8_t)v);
  apiServer.send(200, "text/plain", String("volume=") + v);
}

static void apiStatus() {
  const WeatherData& w = weatherGet();
  String json = "{\"face\":\"" + String(faceName(facesGetState())) +
                "\",\"battery\":" + String(batteryPercent()) +
                ",\"battery_v\":" + String(batteryVoltage(), 2) +
                ",\"time\":\"" + timeString() +
                "\",\"weather\":" + (w.valid ? ("{\"temp\":" + String(w.temp, 1) + ",\"feels\":" + String(w.feels, 1) +
                                                 ",\"humidity\":" + String(w.humidity) + ",\"wind\":" + String(w.wind, 1) +
                                                 ",\"text\":\"" + String(weatherText(w.code)) + "\"}") : String("null")) +
                ",\"variant\":" + String(facesGetVariant()) +
                ",\"activity\":\"" + String(activityActive() ? "playing" : "none") + "\"" +
                ",\"charging\":" + String(batteryCharging() ? "true" : "false") +
                ",\"charge_style\":\"" + String(batteryChargeStyleName(batteryChargeStyle())) + "\"" +
                ",\"sound\":" + String(soundsEnabled() ? "true" : "false") + ",\"volume\":" + String(soundMasterVolume()) +
                ",\"wifi_connected\":" + String(wifiPortalConnected() ? "true" : "false") +
                ",\"wifi_ssid\":\"" + wifiPortalSSID() +
                "\",\"wifi_ip\":\"" + wifiPortalIP() +
                "\",\"wifi_reason\":" + String(wifiPortalDisconnectReason()) +
                ",\"wifi_reason_name\":\"" + wifiPortalDisconnectReasonName() +
                "\",\"ap\":\"" + wifiPortalAPName() + "\"}";
  apiServer.send(200, "application/json", json);
}

static void apiFace() {
  if (!apiServer.hasArg("name")) {
    apiServer.send(400, "text/plain",
      "use /api/face?name=happy|excited|love|sad|angry|surprised|confused|suspicious|sleepy|sleeping|wakeup|dizzy|hurt|"
      "wink|laughing|cool|scared|crying|shy|bored|mischievous|curious|idle");
    return;
  }
  FaceState f = faceFromName(apiServer.arg("name"));
  if (state == ST_LISTENING || state == ST_THINKING || state == ST_TALKING) {
    apiServer.send(409, "text/plain", "MAC is busy talking");
    return;
  }
  ensureFace();
  facesWake();
  lastUserActionAt = millis();
  activityStop();
  if (apiServer.hasArg("variant")) facesSetStateVariant(f, (uint8_t)apiServer.arg("variant").toInt());   // variant = 0..4
  else facesSetState(f);
  if (f == FACE_SLEEPING) {
    state = ST_IDLE;                     // stays asleep until touched
  } else {
    state = ST_REACTING;
    reactUntilMs = millis() + facesReactionMs(f);
  }
  apiServer.send(200, "text/plain", "OK");
}

static void apiWifi() {
  openScreen(SCREEN_WIFI);
  apiServer.send(200, "text/plain", "Wi-Fi page opened, setup hotspot requested");
}

static void apiScreen() {                                 // /api/screen?name=info|wifi|none
  String n = apiServer.hasArg("name") ? apiServer.arg("name") : String("none");
  n.toLowerCase();
  if (n == "info") openScreen(SCREEN_INFO);
  else if (n == "wifi") openScreen(SCREEN_WIFI);
  else ensureFace();
  apiServer.send(200, "text/plain", "OK");
}

static void apiGame() {                                   // /api/game?name=pong|flappy|mario|dino   or  /api/game  (random)
  if (state == ST_LISTENING || state == ST_THINKING || state == ST_TALKING) { apiServer.send(409, "text/plain", "MAC is busy talking"); return; }
  ensureFace(); int id = -1;
  if (apiServer.hasArg("name")) { String n = apiServer.arg("name"); n.toLowerCase(); id = n == "pong" ? 0 : n == "flappy" ? 1 : (n == "mario" || n == "runner") ? 2 : n == "dino" ? 3 : -1; }
  state = ST_IDLE; lastUserActionAt = millis(); activityStart(id);
  apiServer.send(200, "text/plain", activityName(id < 0 ? 0 : id));
}

static void apiSing() {                                   // /api/sing?song=0..4   (or no argument = random song)
  if (state == ST_LISTENING || state == ST_THINKING || state == ST_TALKING) { apiServer.send(409, "text/plain", "MAC is busy talking"); return; }
  ensureFace(); state = ST_IDLE; lastUserActionAt = millis();
  int song = apiServer.hasArg("song") ? apiServer.arg("song").toInt() % SONG_COUNT : (int)random(0, SONG_COUNT);
  activityStart(GAME_COUNT + song);
  apiServer.send(200, "text/plain", soundSongName((uint8_t)song));
}

static void apiCharge() {                                 // /api/charge?style=0..5|random   &demo=1|0
  if (apiServer.hasArg("style")) {
    String v = apiServer.arg("style"); v.toLowerCase();
    batterySetChargeStyle(v == "random" ? CHARGE_STYLE_RANDOM : (uint8_t)v.toInt());
  }
  if (apiServer.hasArg("demo")) {
    bool on = apiServer.arg("demo") != "0";
    batteryDemo(on);
    if (on) { activityStop(); openScreen(SCREEN_CHARGING); } else if (screenCurrent() == SCREEN_CHARGING) screenClose();
  }
  apiServer.send(200, "text/plain", String("charging style: ") + batteryChargeStyleName(batteryChargeStyle()) + (batteryCharging() ? " (charging)" : ""));
}

static void apiChat() {                                   // /api/chat  -> starts hands-free conversation
  if (state != ST_IDLE && state != ST_REACTING) { apiServer.send(409, "text/plain", "MAC is busy"); return; }
  startHandsFreeChat();
  apiServer.send(200, "text/plain", state == ST_LISTENING ? "listening" : "could not start (AI key / Wi-Fi?)");
}

static void apiMute() {                                   // /api/mute?on=1  (1 = silent, 0 = sounds on)
  bool mute = apiServer.hasArg("on") ? (apiServer.arg("on") != "0") : soundsEnabled();
  soundsSetEnabled(!mute);
  apiServer.send(200, "text/plain", mute ? "muted" : "sound on");
}

static void apiSay() {
  if (!apiServer.hasArg("text")) {
    apiServer.send(400, "text/plain", "use /api/say?text=hello (optional &mood=happy)");
    return;
  }
  String text = apiServer.arg("text");
  if (text.length() > AI_MAX_REPLY_CHARS) text = text.substring(0, AI_MAX_REPLY_CHARS);
  FaceState mood = apiServer.hasArg("mood") ? faceFromName(apiServer.arg("mood")) : FACE_IDLE;
  ensureFace();
  state = ST_TALKING;
  facesSetTalkMood(mood);
  facesSetState(FACE_TALKING);
  facesBackgroundStart();
  bool ok = textToSpeech(text, "/api_tts.wav");
  facesBackgroundStop();
  ok = ok && playAudioFile("/api_tts.wav", TTS_SAMPLE_RATE);
  LittleFS.remove("/api_tts.wav");
  goIdle();
  apiServer.send(ok ? 200 : 500, "text/plain", ok ? "OK" : "TTS failed");
}

static void setupLocalApi() {
  apiServer.on("/", HTTP_GET, apiHome);
  apiServer.on("/api/volume", HTTP_GET, apiVolume);
  apiServer.on("/api/status", HTTP_GET, apiStatus);
  apiServer.on("/api/face", HTTP_GET, apiFace);
  apiServer.on("/api/wifi", HTTP_GET, apiWifi);
  apiServer.on("/api/say", HTTP_GET, apiSay);
  apiServer.on("/api/screen", HTTP_GET, apiScreen);
  apiServer.on("/api/mute", HTTP_GET, apiMute);
  apiServer.on("/api/game", HTTP_GET, apiGame);
  apiServer.on("/api/sing", HTTP_GET, apiSing);
  apiServer.on("/api/charge", HTTP_GET, apiCharge);
  apiServer.on("/api/chat", HTTP_GET, apiChat);
  apiServer.begin();
  if (wifiPortalConnected()) {
    Serial.printf("[API] Local control: http://%s:%u/api/status\n", wifiPortalIP().c_str(), LOCAL_API_PORT);
  } else {
    Serial.println("[API] Local control waiting for Wi-Fi; server is listening on port 8080.");
  }
}
#endif

static void printSystemStatus() {
  Serial.println("----- MAC STATUS -----");
  Serial.printf("Wi-Fi: %s\n", wifiPortalConnected() ? "CONNECTED" : "NOT CONNECTED");
  Serial.printf("SSID: %s\n", wifiPortalSSID().c_str());
  Serial.printf("IP: %s\n", wifiPortalIP().c_str());
  Serial.printf("AP: %s\n", wifiPortalAPName().c_str());
  Serial.printf("Disconnect reason: %d (%s)\n",
                wifiPortalDisconnectReason(), wifiPortalDisconnectReasonName().c_str());
  Serial.printf("Face: %s\n", faceName(facesGetState()));
  Serial.printf("Groq keys: %s | motion sensor: %s | sound: %s\n", aiKeyConfigured() ? "configured" : "NOT SET (edit secrets.h)", motionReady() ? "OK" : "NOT FOUND", soundsEnabled() ? "on" : "muted");
  Serial.printf("Battery: %d%% (%.2f V) %s | charging style: %s\n", batteryPercent(), batteryVoltage(), batteryCharging() ? "CHARGING" : "on battery", batteryChargeStyleName(batteryChargeStyle()));
  Serial.printf("Time (Delhi): %s\n", timeString().c_str());
  const WeatherData& w = weatherGet();
  if (w.valid) Serial.printf("Weather: %.1f C, feels %.1f C, humidity %d%%, wind %.1f km/h, %s\n",
                             w.temp, w.feels, w.humidity, w.wind, weatherText(w.code));
  else Serial.println("Weather: not loaded yet");
  Serial.printf("Saved Wi-Fi networks: %d | sounds: %s\n", wifiPortalSavedCount(), soundsEnabled() ? "on" : "muted");
  Serial.println("----------------------");
}

static void handleSerialCommands() {
  while (Serial.available()) {
    const char c = (char)Serial.read();
    if (c == 'w' || c == 'W') {
      printSystemStatus();
    } else if (c == 'c' || c == 'C') {
      wifiPortalResetCredentials();
      Serial.println("[WiFi] Credentials cleared. Restart the board to retry defaults.");
    } else if (c == 'a' || c == 'A') {
      openScreen(SCREEN_WIFI);
      Serial.printf("[WiFi] AP requested. Connect to %s and open http://192.168.4.1\n", wifiPortalAPName().c_str());
    } else if (c == 'm' || c == 'M') {
      motionToggleDebug();
    } else if (c == 'i' || c == 'I') {
      openScreen(SCREEN_INFO);
    } else if (c == 's' || c == 'S') {
      soundsSetEnabled(!soundsEnabled());
      Serial.printf("[SOUND] %s\n", soundsEnabled() ? "on" : "muted");
    } else if (c == 'b' || c == 'B') {                  // charging animations: B = open the page / next style
      if (screenCurrent() == SCREEN_CHARGING) batteryNextChargeStyle();
      else { batteryDemo(true); activityStop(); openScreen(SCREEN_CHARGING); }
      Serial.printf("[CHARGE] style: %s  (B = next style, X = close the demo)\n", batteryChargeStyleName(batteryChargeStyle()));
    } else if (c == 'x' || c == 'X') {
      batteryDemo(false); if (screenCurrent() == SCREEN_CHARGING) screenClose();
    } else if (c == 'g' || c == 'G') {                  // MAC plays a game / sings now
      if (state == ST_IDLE || state == ST_REACTING) { ensureFace(); state = ST_IDLE; lastUserActionAt = millis(); activityStart(); }
    } else if (c == 'v' || c == 'V') {                  // hands-free conversation
      if (state == ST_IDLE || state == ST_REACTING) startHandsFreeChat();
    } else if (c == 'p' || c == 'P') {                    // v14: raw speaker test, bypasses sound effects / AI
      if (state == ST_IDLE || state == ST_REACTING) audioSpeakerTest(false);
      else Serial.println("[AUDIO] MAC is busy right now - try P again when he is idle.");
    } else if (c == 't' || c == 'T') {
      Serial.printf("[SOUND] test beep (sound %s, volume %d). If you hear nothing: check amp VIN/GND, DIN=GPIO7, BCLK=GPIO5, LRC=GPIO4, speaker on SPK+/SPK-.\n",
                    soundsEnabled() ? "on" : "MUTED - send S to unmute", SOUND_VOLUME);
      soundPlayCat(SC_EXCITED, 0);
    } else if (c == 'e' || c == 'E') {
      lastUserActionAt = millis();
      if (state == ST_LISTENING || state == ST_THINKING || state == ST_TALKING) Serial.println("[EMOTION] MAC is busy talking.");
      else { ensureFace(); playNextTourEmotion(); }
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);

  // TTP223 output is actively driven by the module; don't rely on a floating GPIO.
  pinMode(PIN_TOUCH, INPUT);
  xTaskCreate(touchTask, "touch", 2048, NULL, 2, NULL);

  Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
  Wire.setClock(100000);
  Wire.setTimeOut(25);

  // Show what is really on the I2C bus: expect 0x3C (OLED) and 0x68 or 0x69 (MPU6050).
  Serial.print("[I2C] devices found:");
  int found = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) { Serial.printf(" 0x%02X", addr); found++; }
  }
  Serial.println(found ? "" : " NONE (check SDA/SCL wiring)");

  facesInit();
  audioInit();
  soundsInit();
  batteryInit();
  aiClientInit();

  if (!motionInit()) {
    Serial.println("[MOTION] Motion reactions disabled until MPU6050 responds.");
  }

  wifiPortalBegin();

#if ENABLE_LOCAL_API
  setupLocalApi();
#endif

  Serial.println("[SYSTEM] MAC startup complete.");
  Serial.println("[SYSTEM] Serial commands: W=status, A=Wi-Fi page+hotspot, I=info page, C=clear saved Wi-Fi, M=motion debug, S=mute/unmute, T=test sound effect, P=raw speaker test, E=next emotion/animation, G=game or song, B=charging styles, X=end demo, V=hands-free chat.");
  Serial.printf("[WiFi] Compiled default SSID='%s' (case-sensitive)\n", DEFAULT_WIFI_SSID);

  Serial.printf("[SYSTEM] Groq keys: %s | motion sensor: %s\n", aiKeyConfigured() ? "configured" : "NOT SET - edit secrets.h (AI and speech stay off until then)", motionReady() ? "OK" : "NOT FOUND");
  randomSeed(esp_random());
  lastUserActionAt = millis();
  scheduleNextMood();
  scheduleNextActivity();
#if AUDIO_BOOT_TEST
  audioSpeakerTest(true);                // v14: quick speaker chirp + I2S report (so a silent speaker is obvious in the log)
#endif
  wakeUp();                              // MAC wakes up on power-on (one of 5 wake-up animations)
}

// ---------- charger / battery events ----------
static void handleBattery(unsigned long now) {
  BatteryEvent e = batteryPoll();
  switch (e) {
    case BATT_EV_PLUGGED:
      Serial.printf("[BATTERY] charger connected (%d%%). Charging animation: %s\n", batteryPercent(), batteryChargeStyleName(batteryChargeStyle()));
      activityStop(); lastUserActionAt = now; sleepArmed = false;
      if (state == ST_REACTING) state = ST_IDLE;
      openScreen(SCREEN_CHARGING);
      soundPlay(SND_PLUG_IN);
      break;
    case BATT_EV_UNPLUGGED:
      Serial.println("[BATTERY] charger removed.");
      soundPlay(SND_UNPLUG);
      if (screenCurrent() == SCREEN_CHARGING) screenClose();
      break;
    case BATT_EV_FULL:
      Serial.println("[BATTERY] fully charged.");
      soundPlay(SND_BATT_FULL);
      break;
    case BATT_EV_LOW:
      Serial.printf("[BATTERY] low: %d%%\n", batteryPercent());
      ensureFace(); reactBriefly(FACE_SAD); soundPlay(SND_BATT_LOW);
      break;
    case BATT_EV_CRITICAL:
      Serial.printf("[BATTERY] CRITICAL: %d%%\n", batteryPercent());
      ensureFace(); reactBriefly(FACE_SCARED); soundPlay(SND_BATT_CRITICAL);
      break;
    default: break;
  }
#if CHARGE_SCREEN_STAYS
  // while charging, bring the charging page back after 20 s of nobody touching MAC
  if (batteryCharging() && !screenActive() && state == ST_IDLE &&
      (facesGetState() == FACE_IDLE || facesGetState() == FACE_SLEEPING) && now - lastUserActionAt > 20000UL) {
    openScreen(SCREEN_CHARGING);
  }
#endif
}

// ---------- MAC's free time: games, singing, sleeping ----------
static void handleFreeTime(unsigned long now) {
  const unsigned long idleFor = now - lastUserActionAt;
  if (activityActive() && idleFor >= DISPLAY_SLEEP_AFTER_MS) activityStop();      // time to sleep: stop the game / song
  activityTick();
  const bool act = activityActive();
  if (wasActivity && !act) scheduleNextActivity();
  wasActivity = act;
  if (state != ST_IDLE || screenActive() || tapCount > 0 || touchLevel) return;
  if (facesGetState() != FACE_IDLE) return;
  if (idleFor >= DISPLAY_SLEEP_AFTER_MS) {                                         // yawn first, then fall asleep
    sleepArmed = true;
    reactBriefly(FACE_SLEEPY, 3); // use the coffee/yawn animation for a deliberate 3-second wind-down
    return;
  }
  if (idleFor >= IDLE_ACTIVITY_START_MS && now >= nextActivityAt) {
    activityStart();                                                               // random game or song
    wasActivity = true;
  }
}

void loop() {
  // Wi-Fi + control API are skipped while recording: a scan or HTTP request could glitch the microphone.
  if (state != ST_LISTENING) {
    wifiPortalLoop();
#if ENABLE_LOCAL_API
    apiServer.handleClient();
#endif
  }
  timeWeatherLoop(state == ST_IDLE || state == ST_REACTING);   // Delhi clock + weather, fetched in the background

  handleSerialCommands();

  const unsigned long now = millis();

  if (state == ST_IDLE || state == ST_REACTING) {
    handleBattery(now);

    // ---- motion: filtered, debounced, cooled-down; each event = one explicit reaction ----
    MotionEvent ev = motionPoll();
    if (ev != MOTION_NONE) { ensureFace(); lastUserActionAt = now; sleepArmed = false; }     // shaking MAC leaves any page
    if (ev == MOTION_SHAKE) { facesWake(); reactBriefly(FACE_DIZZY); }   // dizzy -> angry
    if (ev == MOTION_HIT)   { facesWake(); reactBriefly(FACE_HURT);  }   // slapped -> angry

    // ---- tilt moves the eyes (only while calmly idle) ----
    float tx = 0, ty = 0;
    if (!screenActive() && state == ST_IDLE && facesGetState() == FACE_IDLE && motionTilt(tx, ty)) facesSetTilt(tx, ty);
    else facesSetTilt(0, 0);

    // ---- touch events (timestamps come from the fast touch task) ----
    uint32_t ts; bool lvl;
    while (popTouchEvent(ts, lvl)) handleTouchEdge(ts, lvl);

    if (!ignoreTouch && pressPending && touchLevel && now - pressStartedAt >= LISTEN_START_DELAY_MS) {
      pressPending = false;
      beginListening(false);             // HOLD = listen (also leaves any page)
    }

    if (tapCount > 0 && !touchLevel && now - lastTapAt >= TAP_GAP_MS) resolveTaps();

    if (state == ST_REACTING && now >= reactUntilMs) {
      const bool toSleep = sleepArmed && facesGetState() == FACE_SLEEPY && (now - lastUserActionAt >= DISPLAY_SLEEP_AFTER_MS);
      goIdle();
      sleepArmed = false;
      if (toSleep) facesSetState(FACE_SLEEPING);       // one of 5 different sleeping animations
    }

#if IDLE_RANDOM_EMOTIONS
    // ---- idle moods: MAC shows a random emotion now and then while you are around ----
    if (state == ST_IDLE && now >= nextMoodAt) {
      scheduleNextMood();
      if (!screenActive() && facesGetState() == FACE_IDLE && tapCount == 0 && !touchLevel &&
          now - lastUserActionAt < IDLE_MOOD_WINDOW_MS) {
        playRandomMood();
      }
    }
#endif
    handleFreeTime(now);
  } else if (state == ST_LISTENING) {
    facesSetTilt(0, 0);
    uint32_t ts; bool lvl; bool endChat = false;
    while (popTouchEvent(ts, lvl)) { if (lvl && handsFree) endChat = true; }    // edges during recording are not taps (except: touch ends a hands-free chat)
    recordChunk();
    if (handsFree) {
      VadState vs = vadUpdate();
      if (endChat || vs == VAD_TIMEOUT) {
        stopRecording(); LittleFS.remove("/rec.wav");
        handsFree = false;
        Serial.println(endChat ? "[VOICE] Hands-free conversation stopped by touch." : "[VOICE] Nobody is talking - hands-free conversation OFF.");
        goIdle();
        ignoreTouch = touchLevel;
        flushTouch();
        reactBriefly(endChat ? FACE_HAPPY : FACE_BORED);
      } else if (vs == VAD_DONE || recordingHitMaxLength()) {
        bool keep = handleConversationTurn();
        flushTouch();
        if (keep) { delay(300); beginListening(true); }      // MAC listens again, no touch needed
        else handsFree = false;
      }
    } else if (!touchLevel || recordingHitMaxLength()) {
      handleConversationTurn();
      flushTouch();                      // drop anything pressed while MAC was busy
    }
  }

  screensUpdate();                       // Info / Wi-Fi / Charging page (only draws while one is open)
  facesUpdate();                         // the face (skips drawing while a page is open)
}
