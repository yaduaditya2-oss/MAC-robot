#include "faces.h"
#include "config.h"
#include "sounds.h"
#include "activities.h"
#include <U8g2lib.h>
#include <math.h>

#if defined(ARDUINO_ARCH_ESP32)
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

static U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

// ---------------------------------------------------------------
// Layout
// ---------------------------------------------------------------
static const float EYE_CX[2] = {39.0f, 89.0f};
static const float EYE_CY    = 27.0f;
static const int   MOUTH_Y   = 53;

enum EyeStyle   { ES_NORMAL, ES_DIZZY, ES_SQUINT, ES_HEART, ES_WINK, ES_SHADES,
                  ES_LINE, ES_ARCUP, ES_ARCDOWN, ES_X, ES_STAR, ES_WINKL, ES_NINJA };
enum MouthStyle { MS_CURVE, MS_ZIGZAG, MS_WAVY, MS_DOTS, MS_BARS, MS_CAT, MS_TEETH, MS_TONGUE, MS_NONE,
                  MS_SMIRK, MS_WAVE, MS_CIRCLES, MS_EQ, MS_ROBOT, MS_AUDOTS, MS_GRIT, MS_SNARL };

// One "pose" of the whole face. computeTargets() fills it for the current
// state/time; facesUpdate() eases the live face toward it every frame.
struct Targets {
  float w[2], h[2];          // eye size
  float lidTop[2];           // flat upper lid (px)
  float slant[2];            // >0 angry brow, <0 sad brow (px)
  float lidBottom;           // cheek push-up -> happy ^ ^ eyes (px)
  float pupil;               // pupil scale
  float gx, gy;              // where the pupils look (px)
  float curve, mw, mopen;    // mouth: smile(+)/frown(-), width, openness
  float ox, oy;              // whole-face offset (bounce / shake)
  float heart;               // heart-eye scale
  EyeStyle es;
  MouthStyle ms;
  bool mfill;
};

static Targets neutral() {
  Targets T = {};
  T.w[0] = T.w[1] = 32; T.h[0] = T.h[1] = 32;
  T.pupil = 0.45f; T.curve = 0.35f; T.mw = 14;
  T.es = ES_NORMAL; T.ms = MS_CURVE; T.heart = 1.5f;
  return T;
}

// ---------------------------------------------------------------
// State
// ---------------------------------------------------------------
static FaceState currentState = FACE_SLEEPING;
static uint8_t   curVariant = 0;
static FaceState talkMood = FACE_IDLE;
static uint8_t   talkMoodVar = 0;
static uint8_t   lastVariantOf[FACE_STATE_COUNT];
static unsigned long stateStart = 0, lastFrameAt = 0, lastInteractionAt = 0;
static uint32_t animFrame = 0;
static volatile bool screenMode = false;      // a full-screen page (screens.cpp) owns the display
static unsigned long lastSnoreKey = 0;

// live (smoothed) values
struct Spring { float x = 0, v = 0; };
static Spring sw[2], sh[2], spx, spy;
static Targets cur;
static bool curInit = false;

// live inputs
static float tiltX = 0, tiltY = 0;
static float audioRaw = 0, audioSmooth = 0;
static uint8_t bars[7] = {2,2,2,2,2,2,2};
static uint8_t audHist[16] = {0};             // short loudness history (listening wave / equalizer)
static uint8_t audHistPos = 0;

// blinking
static unsigned long nextBlinkAt = 0, blinkStartAt = 0;
static bool blinkActive = false, wantDoubleBlink = false;

// idle eye wander
static float wanderX = 0, wanderY = 0;
static unsigned long nextWanderAt = 0;

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float lerpf(float a, float b, float f) { return a + (b - a) * f; }
static inline void springStep(Spring& s, float target, float k, float d) {
  s.v = (s.v + (target - s.x) * k) * d;
  s.x += s.v;
}
static inline float hash01(uint32_t n) {                  // deterministic 0..1 "random" for particles
  n = n * 2654435761u; n ^= n >> 15; n *= 2246822519u; n ^= n >> 13;
  return (float)(n & 0xFFFF) / 65535.0f;
}
static inline float tri01(float x) { float f = x - floorf(x); return f < 0.5f ? f * 2.0f : 2.0f - f * 2.0f; }

// ---------------------------------------------------------------
// Public helpers
// ---------------------------------------------------------------
uint8_t facesVariantCount(FaceState s) {
  switch (s) {
    case FACE_IDLE: return 1;
    case FACE_GAME: return GAME_COUNT;
    case FACE_SINGING: return SONG_COUNT;
    default: return FACE_VARIANTS;
  }
}

static uint8_t pickVariant(FaceState s) {
  const uint8_t n = facesVariantCount(s);
  if (n <= 1) return 0;
  uint8_t v;
  int guard = 0;
  do { v = (uint8_t)random(0, n); } while (v == lastVariantOf[s] && ++guard < 12);   // never the same twice in a row
  lastVariantOf[s] = v;
  return v;
}

void facesInit() {
  u8g2.begin();
  u8g2.setContrast(220);
  randomSeed(analogRead(PIN_BATTERY_ADC));
  unsigned long now = millis();
  lastInteractionAt = now;
  stateStart = now;
  nextBlinkAt = now + 2500;
  nextWanderAt = now + 1500;
  for (int i = 0; i < FACE_STATE_COUNT; i++) lastVariantOf[i] = 255;
  for (int i = 0; i < 2; i++) { sw[i].x = 30; sh[i].x = 2; }   // eyes start shut
}

U8G2* facesDisplay() { return &u8g2; }

void facesSetScreenMode(bool on) {
  screenMode = on;
  if (!on) {                                   // face comes back: redraw at once
    lastFrameAt = 0;
    facesMarkInteraction();
  }
}

static void enterState(FaceState state, uint8_t variant) {
  const FaceState old = currentState;
  if ((old == FACE_SINGING || old == FACE_GAME) && state != old) soundStop();   // a song / game ends with its sound
  currentState = state;
  curVariant = variant % facesVariantCount(state);
  stateStart = millis();
  animFrame = 0;
  // free-time activities must NOT reset the idle timer (the main sketch decides when MAC falls asleep)
  if (state != FACE_SLEEPING && state != FACE_SINGING && state != FACE_GAME) facesMarkInteraction();
  if (state == FACE_GAME) gameBegin(curVariant);
  lastSnoreKey = 0;
  soundForFace(state, curVariant);             // every animation has its own sound
}

void facesSetState(FaceState state) { enterState(state, pickVariant(state)); }
void facesSetStateVariant(FaceState state, uint8_t variant) {
  if (state < FACE_STATE_COUNT) lastVariantOf[state] = variant % facesVariantCount(state);
  enterState(state, variant);
}

FaceState facesGetState() { return currentState; }
uint8_t facesGetVariant() { return curVariant; }
unsigned long facesStateAgeMs() { return millis() - stateStart; }
void facesMarkInteraction() { lastInteractionAt = millis(); nextWanderAt = millis() + 1500; }
void facesWake() { facesMarkInteraction(); }

void facesSetAudioLevel(float level01) {
  level01 = clampf(level01, 0, 1);
  if (level01 > audioRaw) audioRaw = level01;     // peak-hold until next frame
}
void facesSetTilt(float x, float y) { tiltX = clampf(x, -1, 1); tiltY = clampf(y, -1, 1); }

static bool validTalkMood(FaceState m) {
  switch (m) {
    case FACE_IDLE: case FACE_HAPPY: case FACE_EXCITED: case FACE_LOVE: case FACE_ANGRY:
    case FACE_SAD: case FACE_SURPRISED: case FACE_CONFUSED: case FACE_SUSPICIOUS: case FACE_SLEEPY:
    case FACE_WINK: case FACE_LAUGHING: case FACE_COOL: case FACE_SCARED: case FACE_CRYING:
    case FACE_SHY: case FACE_BORED: case FACE_MISCHIEVOUS: case FACE_CURIOUS:
      return true;
    default: return false;
  }
}
void facesSetTalkMood(FaceState mood) {
  talkMood = validTalkMood(mood) ? mood : FACE_IDLE;
  talkMoodVar = pickVariant(talkMood);
}

// How long each reaction plays. Some variants are longer than others.
unsigned long facesReactionMs(FaceState s) {
  const uint8_t v = (s == currentState) ? curVariant : 0;
  switch (s) {
    case FACE_HAPPY:     return 1900;
    case FACE_EXCITED:   return 2400;
    case FACE_SURPRISED: return 1700;
    case FACE_ANGRY: { static const unsigned long a[5] = {2400, 2900, 2700, 2700, 2600}; return a[v % 5]; }
    case FACE_SAD:       return 2800;
    case FACE_LOVE:      return 2800;
    case FACE_SUSPICIOUS:return 2600;
    case FACE_CONFUSED:  return 2400;
    case FACE_SLEEPY:    return 3000;
    case FACE_DIZZY:     return 1600 + 2900;   // dizzy, then angry
    case FACE_HURT:      return 1000 + 2900;   // slapped, then angry
    case FACE_WAKEUP: { static const unsigned long a[5] = {3200, 3200, 3000, 3200, 3200}; return a[v % 5]; }
    case FACE_WINK:      return 1900;
    case FACE_LAUGHING:  return 2800;
    case FACE_COOL:      return 3000;
    case FACE_SCARED:    return 2600;
    case FACE_CRYING:    return 3400;
    case FACE_SHY:       return 2800;
    case FACE_BORED:     return 3000;
    case FACE_MISCHIEVOUS:return 2800;
    case FACE_CURIOUS:   return 2800;
    default:             return 1500;
  }
}

int facesPriority(FaceState s) {
  switch (s) {
    case FACE_WAKEUP: return 4;
    case FACE_ANGRY: case FACE_DIZZY: case FACE_HURT: return 3;
    case FACE_SURPRISED: case FACE_SCARED: return 2;
    case FACE_IDLE: case FACE_SLEEPING: case FACE_SINGING: case FACE_GAME: return 0;
    default: return 1;
  }
}

const char* faceName(FaceState s) {
  switch (s) {
    case FACE_IDLE: return "idle";           case FACE_LISTENING: return "listening";
    case FACE_THINKING: return "thinking";   case FACE_TALKING: return "talking";
    case FACE_HAPPY: return "happy";         case FACE_EXCITED: return "excited";
    case FACE_LOVE: return "love";           case FACE_ANGRY: return "angry";
    case FACE_CONFUSED: return "confused";   case FACE_SURPRISED: return "surprised";
    case FACE_SAD: return "sad";             case FACE_SUSPICIOUS: return "suspicious";
    case FACE_SLEEPY: return "sleepy";       case FACE_SLEEPING: return "sleeping";
    case FACE_WAKEUP: return "wakeup";       case FACE_DIZZY: return "dizzy";
    case FACE_HURT: return "hurt";
    case FACE_WINK: return "wink";           case FACE_LAUGHING: return "laughing";
    case FACE_COOL: return "cool";           case FACE_SCARED: return "scared";
    case FACE_CRYING: return "crying";       case FACE_SHY: return "shy";
    case FACE_BORED: return "bored";         case FACE_MISCHIEVOUS: return "mischievous";
    case FACE_CURIOUS: return "curious";
    case FACE_SINGING: return "singing";     case FACE_GAME: return "game";
    default: break;
  }
  return "idle";
}

FaceState faceFromName(const String& n) {
  String s = n; s.toLowerCase(); s.trim();
  if (s == "happy") return FACE_HAPPY;
  if (s == "excited") return FACE_EXCITED;
  if (s == "love") return FACE_LOVE;
  if (s == "angry" || s == "mad") return FACE_ANGRY;
  if (s == "confused") return FACE_CONFUSED;
  if (s == "surprised" || s == "shocked") return FACE_SURPRISED;
  if (s == "sad") return FACE_SAD;
  if (s == "suspicious") return FACE_SUSPICIOUS;
  if (s == "sleepy" || s == "tired") return FACE_SLEEPY;
  if (s == "sleep" || s == "sleeping" || s == "snoring") return FACE_SLEEPING;
  if (s == "wake" || s == "wakeup") return FACE_WAKEUP;
  if (s == "dizzy" || s == "shake") return FACE_DIZZY;
  if (s == "hurt" || s == "hit" || s == "slap" || s == "slapped") return FACE_HURT;
  if (s == "wink" || s == "winking") return FACE_WINK;
  if (s == "laughing" || s == "laugh" || s == "lol" || s == "haha") return FACE_LAUGHING;
  if (s == "cool" || s == "shades" || s == "sunglasses") return FACE_COOL;
  if (s == "scared" || s == "afraid" || s == "fear" || s == "frightened") return FACE_SCARED;
  if (s == "crying" || s == "cry" || s == "tears") return FACE_CRYING;
  if (s == "shy" || s == "embarrassed" || s == "blush") return FACE_SHY;
  if (s == "bored" || s == "boring") return FACE_BORED;
  if (s == "mischievous" || s == "evil" || s == "sneaky" || s == "naughty" || s == "devil") return FACE_MISCHIEVOUS;
  if (s == "curious" || s == "interested") return FACE_CURIOUS;
  if (s == "singing" || s == "sing") return FACE_SINGING;
  if (s == "game" || s == "play" || s == "playing") return FACE_GAME;
  if (s == "listening") return FACE_LISTENING;
  if (s == "thinking") return FACE_THINKING;
  if (s == "talking") return FACE_TALKING;
  return FACE_IDLE;
}

// ---------------------------------------------------------------
// Pose per state and variant  (t = ms since the state started)
// ---------------------------------------------------------------
static float singLevel(unsigned long t) {                // loudness of the song; falls back to a rhythm if muted
  if (soundsEnabled() && soundsBusy()) return clampf(audioSmooth * 1.15f, 0, 1);
  return 0.5f + 0.5f * sinf((float)t / 140.0f) * sinf((float)t / 410.0f);
}

static void computeTargets(Targets& T, FaceState s, uint8_t v, unsigned long t, unsigned long now) {
  const float ft = (float)t;
  switch (s) {

    case FACE_IDLE: {
      bool tilting = fabsf(tiltX) > 0.2f || fabsf(tiltY) > 0.2f;
      T.gx = tilting ? tiltX * 9.0f : wanderX;
      T.gy = tilting ? tiltY * 6.0f : wanderY;
      T.ox = tiltX * 3.0f;
      T.oy = sinf(now / 800.0f) * 1.2f;
      break;
    }

    // ================= HAPPY =================
    case FACE_HAPPY: {
      switch (v) {
        case 0:                                                    // classic: pop, ^ ^ eyes, bounces
          if (ft < 250) { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 38; T.curve = 0.6f; }
          else          { T.lidBottom = 13; T.curve = 1.0f; T.mw = 24; }
          if (ft < 1500) T.oy = -fabsf(sinf(ft / 120.0f)) * 3.0f * (1.0f - ft / 1500.0f);
          T.gy = -1;
          break;
        case 1:                                                    // jump for joy
          T.lidBottom = 13; T.curve = 1.0f; T.mw = 24; T.mopen = 5; T.mfill = true;
          T.oy = -fabsf(sinf(ft / 170.0f)) * 9.0f;
          break;
        case 2:                                                    // happy sway + music notes
          T.lidBottom = 13; T.curve = 1.0f; T.mw = 22;
          T.ox = sinf(ft / 260.0f) * 7.0f; T.oy = -fabsf(sinf(ft / 260.0f)) * 2.0f;
          break;
        case 3:                                                    // cat smile with sparkly eyes
          T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 36; T.pupil = 0.58f;
          T.ms = MS_CAT; T.mw = 22;
          T.gx = sinf(ft / 300.0f) * 4.0f; T.oy = -fabsf(sinf(ft / 200.0f)) * 2.0f;
          break;
        default:                                                   // confetti party
          T.lidBottom = 13; T.curve = 1.0f; T.mw = 26; T.mopen = 6; T.mfill = true;
          T.oy = -fabsf(sinf(ft / 220.0f)) * 3.0f;
          break;
      }
      break;
    }

    // ================= EXCITED =================
    case FACE_EXCITED: {
      T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 34;
      T.lidBottom = 7; T.pupil = 0.5f;
      T.curve = 1.0f; T.mw = 26; T.mopen = 7; T.mfill = true;
      T.oy = -fabsf(sinf(ft / 100.0f)) * 4.0f;
      T.ox = sinf(ft / 55.0f) * 1.0f;
      switch (v) {
        case 0: break;
        case 1:                                                    // vibrating with star eyes
          T.es = ES_STAR; T.lidBottom = 0; T.ox = sinf(ft / 26.0f) * 2.0f; T.oy = sinf(ft / 31.0f) * 1.5f;
          break;
        case 2:                                                    // super fast bounce
          T.oy = -fabsf(sinf(ft / 65.0f)) * 7.0f; T.ox = 0;
          break;
        case 3:                                                    // eyes spinning round
          T.lidBottom = 0; T.pupil = 0.6f;
          T.gx = cosf(ft / 110.0f) * 8.0f; T.gy = sinf(ft / 110.0f) * 5.0f; T.ox = 0;
          break;
        default:                                                   // fireworks
          T.oy = -fabsf(sinf(ft / 160.0f)) * 2.5f; T.ox = 0; T.gy = -2;
          break;
      }
      break;
    }

    // ================= SURPRISED =================
    case FACE_SURPRISED: {
      switch (v) {
        case 0: {
          if (ft >= 120) { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 40; T.pupil = 0.26f; T.mopen = 6; T.mw = 12; T.curve = 0; }
          float amp = fmaxf(0.0f, 2.5f * (1.0f - ft / 700.0f));
          T.ox = sinf(ft / 22.0f) * amp;
          break;
        }
        case 1:                                                    // jump scare
          if (ft >= 90) {
            T.w[0] = T.w[1] = 36; T.h[0] = T.h[1] = 44; T.pupil = 0.2f; T.mopen = 9; T.mw = 14; T.curve = 0;
            T.oy = -fabsf(sinf(ft / 110.0f)) * 6.0f * clampf(1.0f - ft / 900.0f, 0, 1);
            T.ox = sinf(ft / 20.0f) * 2.0f * clampf(1.0f - ft / 900.0f, 0, 1);
          }
          break;
        case 2:                                                    // gasp
          T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 38; T.pupil = 0.3f;
          T.gx = (float)(((int)(ft / 220.0f)) % 3 - 1) * 4.0f;
          T.mopen = 4.0f + 3.0f * (0.5f + 0.5f * sinf(ft / 160.0f)); T.mw = 10; T.curve = 0;
          break;
        case 3: {                                                  // pop-out eyes
          float k = ft < 400 ? ft / 400.0f : 1.0f;
          float pulse = 3.0f * sinf(ft / 90.0f) * (ft > 400 ? 1.0f : 0.0f);
          T.w[0] = T.w[1] = 32 + 8 * k + pulse; T.h[0] = T.h[1] = 32 + 11 * k + pulse; T.pupil = 0.22f;
          T.mopen = 3; T.mw = 8; T.curve = 0;
          break;
        }
        default: {                                                 // double take
          if (ft < 500)        { T.gx = -8; T.h[0] = T.h[1] = 26; T.curve = 0; T.mw = 10; }
          else if (ft < 800)   { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 40; T.pupil = 0.26f; T.mopen = 5; T.mw = 10; T.curve = 0; }
          else if (ft < 1250)  { T.gx = 8; T.h[0] = T.h[1] = 26; T.curve = 0; T.mw = 10; }
          else                 { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 42; T.pupil = 0.24f; T.mopen = 6; T.mw = 12; T.curve = 0;
                                 T.ox = sinf(ft / 22.0f) * 2.0f * clampf(1.0f - (ft - 1250) / 600.0f, 0, 1); }
          break;
        }
      }
      break;
    }

    // ================= ANGRY =================
    case FACE_ANGRY: {
      float r   = clampf(ft / 500.0f, 0, 1);
      float endMs = (v == 1) ? 2400.0f : 1700.0f;
      float rec = ft > endMs ? clampf((ft - endMs) / 700.0f, 0, 1) : 0;   // slow calm-down
      float a   = r * (1.0f - rec);
      T.slant[0] = T.slant[1] = 13.0f * a;
      T.lidTop[0] = T.lidTop[1] = 4.0f * a;
      T.h[0] = T.h[1] = 32 - 9 * a;
      T.w[0] = T.w[1] = 32 - 2 * a;
      T.pupil = 0.5f; T.gy = a;
      T.curve = -0.9f * a; T.mw = (v == 3) ? 28 : 24;
      if (a > 0.5f) T.ms = (v == 1 || v == 3) ? MS_SNARL : MS_GRIT;   // v14: clenched teeth / snarl with fangs
      switch (v) {
        case 0:
          if (ft > 250 && ft < 1500) T.ox = (float)random(-1, 2) * 1.5f;                       // trembling
          if (ft > 1100 && ft < 1500) T.oy = -fabsf(sinf((ft - 1100) / 400.0f * 6.2832f)) * 3; // angry bounce
          break;
        case 1:                                                    // swinging a cricket bat
          T.pupil = 0.55f;
          if (ft > 300 && ft < 1300) T.ox = (float)random(-1, 2);
          if (ft >= 1350 && ft < 1900) T.ox = sinf((ft - 1350) / 22.0f) * 4.0f * (1.0f - (ft - 1350) / 550.0f);   // the impact shakes the screen
          T.gx = (ft > 1300 && ft < 1600) ? -3.0f : 0.0f;
          break;
        case 2:                                                    // boiling mad, steam from the head
          T.ox = sinf(ft / 35.0f) * 1.3f * a; T.oy = sinf(ft / 47.0f) * 1.0f * a;
          break;
        case 3:                                                    // glaring, flames on top
          T.h[0] = T.h[1] = 32 - 12 * a; T.pupil = 0.36f; T.slant[0] = T.slant[1] = 14.0f * a;
          T.oy = 1.0f * a + (float)random(-1, 2) * 0.5f;
          break;
        default:                                                   // winding up for a punch
          if (ft > 300 && ft < 700) T.ox = (float)random(-1, 2) * 1.5f;
          if (ft >= 1000 && ft < 1700) { T.ox = sinf((ft - 1000) / 18.0f) * 4.0f * (1.0f - (ft - 1000) / 700.0f); T.oy = -2.0f; }
          break;
      }
      break;
    }

    // ================= SAD =================
    case FACE_SAD: {
      float a = clampf(ft / 500.0f, 0, 1);
      T.slant[0] = T.slant[1] = -11.0f * a;
      T.lidTop[0] = T.lidTop[1] = 2.0f * a;
      T.h[0] = T.h[1] = 28;
      T.gy = 4.0f * a; T.gx = sinf(ft / 1500.0f) * 3.0f;
      T.curve = -0.8f * a; T.mw = 14; T.oy = 2.0f * a;
      switch (v) {
        case 0: break;
        case 1:                                                    // personal rain cloud
          T.oy = 4.0f * a; T.gx = 0;
          break;
        case 2:                                                    // slowly slumping
          T.oy = (2.0f + 5.0f * clampf(ft / 1500.0f, 0, 1)) + sinf(ft / 700.0f) * 0.8f;
          T.lidTop[0] = T.lidTop[1] = 2.0f + 5.0f * a; T.h[0] = T.h[1] = 26; T.curve = -1.0f * a; T.mw = 16;
          T.mopen = 0;
          break;
        case 3:                                                    // quiet sobbing
          T.h[0] = T.h[1] = 26; T.pupil = 0.5f; T.gy = 5; T.gx = 0;
          T.oy = 3.0f + ((((int)(ft / 230.0f)) & 1) ? 1.5f : 0.0f);
          T.ms = MS_CURVE; T.mopen = 1.0f + 2.5f * (0.5f + 0.5f * sinf(ft / 115.0f)); T.mw = 12;
          break;
        default:                                                   // lonely: looks around slowly, broken heart
          T.gx = sinf(ft / 900.0f) * 8.0f; T.gy = 3.0f; T.oy = 1.0f * a;
          break;
      }
      break;
    }

    // ================= LOVE =================
    case FACE_LOVE: {
      T.es = ES_HEART;
      T.heart = 1.45f + 0.14f * sinf(ft / 140.0f);
      T.oy = -fabsf(sinf(ft / 260.0f)) * 2.0f;
      T.curve = 1.0f; T.mw = 16;
      switch (v) {
        case 0: break;
        case 1: {                                                  // heartbeat: thump-thump
          float ph = fmodf(ft, 900.0f);
          float k = 0;
          if (ph < 140)                 k = sinf(ph / 140.0f * 3.1416f);
          else if (ph > 230 && ph < 370) k = 0.7f * sinf((ph - 230) / 140.0f * 3.1416f);
          T.heart = 1.2f + 0.55f * k; T.oy = 0;
          break;
        }
        case 2:                                                    // blowing kisses
          T.es = ES_ARCUP; T.lidBottom = 0; T.oy = 0;
          T.ox = sinf(ft / 500.0f) * 3.0f;
          if (ft > 250 && ft < 1500) { T.ms = MS_CURVE; T.mw = 6; T.mopen = 3.0f; T.curve = 0; }
          else { T.mw = 16; T.curve = 1; }
          break;
        case 3:                                                    // swooning
          T.heart = 1.4f + 0.1f * sinf(ft / 200.0f);
          T.ox = sinf(ft / 450.0f) * 6.0f; T.oy = sinf(ft / 450.0f + 1.5f) * 2.0f; T.mw = 18;
          break;
        default:                                                   // holding a rose
          T.heart = 1.35f + 0.1f * sinf(ft / 220.0f); T.ox = -2; T.mw = 14;
          break;
      }
      break;
    }

    // ================= SUSPICIOUS =================
    case FACE_SUSPICIOUS: {
      T.h[0] = 28; T.h[1] = 24; T.w[1] = 30;
      T.lidTop[0] = T.lidTop[1] = 9;
      T.slant[0] = T.slant[1] = 3;
      T.gx = sinf(ft / 1100.0f) * 8.0f;
      T.curve = 0; T.mw = 12;
      switch (v) {
        case 0: break;
        case 1:                                                    // spy with a magnifying glass
          T.gx = sinf(ft / 650.0f) * 9.0f; T.h[0] = 26; T.h[1] = 26; T.w[1] = 32; T.ms = MS_CURVE; T.mw = 10;
          break;
        case 2:                                                    // side-eye
          T.gx = 9.0f * clampf(ft / 300.0f, 0, 1); T.lidTop[0] = 11; T.lidTop[1] = 4; T.slant[0] = 5; T.slant[1] = 0;
          T.curve = -0.2f; T.mw = 9; T.ox = 3;
          break;
        case 3: {                                                  // peeking over a wall
          float k = clampf(ft / 350.0f, 0, 1);
          T.oy = 14.0f * k; T.h[0] = T.h[1] = 24; T.w[1] = 32; T.lidTop[0] = T.lidTop[1] = 4;
          T.gx = (float)((((int)(ft / 650.0f)) % 2) ? 8 : -8); T.ms = MS_NONE;
          break;
        }
        default:                                                   // detective with a moustache
          T.lidTop[0] = T.lidTop[1] = 5; T.slant[0] = T.slant[1] = 5; T.h[0] = T.h[1] = 28; T.w[1] = 32;
          T.gx = sinf(ft / 900.0f) * 7.0f; T.ms = MS_NONE; T.oy = sinf(ft / 400.0f) * 0.8f;
          break;
      }
      break;
    }

    // ================= CONFUSED =================
    case FACE_CONFUSED: {
      T.h[0] = 34; T.h[1] = 22;
      T.lidTop[1] = 2; T.slant[1] = -3;
      T.gx = sinf(ft / 450.0f) * 6.0f; T.gy = -1;
      T.ms = MS_WAVY; T.mw = 16;
      switch (v) {
        case 0: break;
        case 1: T.gy = -2; T.mw = 12; break;                       // question marks float up
        case 2:                                                    // head tilt
          T.h[0] = 31.0f + 5.0f * sinf(ft / 600.0f); T.h[1] = 27.0f - 5.0f * sinf(ft / 600.0f);
          T.ox = sinf(ft / 600.0f) * 3.0f; T.oy = sinf(ft / 600.0f) * 1.5f; T.gx = sinf(ft / 600.0f) * 5.0f;
          T.lidTop[1] = 0; T.slant[1] = 0; T.mw = 10;
          break;
        case 3:                                                    // eyes going round in circles
          T.h[0] = T.h[1] = 30; T.lidTop[1] = 0; T.slant[1] = 0;
          T.gx = cosf(ft / 380.0f) * 7.0f; T.gy = sinf(ft / 380.0f) * 4.0f; T.mw = 12;
          break;
        default: {                                                 // robot glitch
          bool burst = ((int)(ft / 140.0f)) % 3 != 0;
          if (burst) {
            T.ox = (float)random(-3, 4); T.oy = (float)random(-2, 3);
            T.h[0] = (float)random(14, 36); T.h[1] = (float)random(14, 36);
            T.w[0] = (float)random(26, 38); T.w[1] = (float)random(26, 38);
          } else { T.h[0] = T.h[1] = 30; }
          T.lidTop[1] = 0; T.slant[1] = 0; T.ms = MS_ZIGZAG; T.mw = 14;
          break;
        }
      }
      break;
    }

    // ================= SLEEPY =================
    case FACE_SLEEPY: {
      T.lidTop[0] = T.lidTop[1] = 15;
      T.gy = 3; T.curve = 0; T.mw = 8;
      T.oy = 2.0f + sinf(ft / 900.0f) * 2.0f;
      switch (v) {
        case 0: break;
        case 1:                                                    // big yawn
          if (ft > 500 && ft < 2000) {
            float u = sinf((ft - 500) / 1500.0f * 3.1416f);
            T.es = ES_LINE; T.ms = MS_CURVE; T.mopen = 3.0f + 8.0f * u; T.mw = 12.0f + 4.0f * u; T.curve = 0;
            T.oy = 1.0f - 2.0f * u;
          } else T.lidTop[0] = T.lidTop[1] = 12;
          break;
        case 2:                                                    // nodding off ... and JOLT
          if (ft < 1700) {
            float k = ft / 1700.0f;
            T.oy = 1.0f + 9.0f * k * k; T.lidTop[0] = T.lidTop[1] = 8.0f + 9.0f * k; T.gy = 3;
          } else if (ft < 2300) {
            T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 38; T.lidTop[0] = T.lidTop[1] = 0; T.pupil = 0.28f;
            T.oy = -3; T.mopen = 4; T.mw = 8; T.curve = 0;
          } else { T.lidTop[0] = T.lidTop[1] = 11; T.oy = 1; }
          break;
        case 3:                                                    // sleepy with a coffee
          T.lidTop[0] = T.lidTop[1] = 11; T.gx = 8; T.gy = 2; T.oy = 2.0f;
          if (((int)(ft / 900.0f)) % 2 == 1) { T.lidTop[0] = T.lidTop[1] = 8; T.curve = 0.5f; T.mw = 10; }
          break;
        default: {                                                 // slow blinks
          float c = 0.5f - 0.5f * cosf(ft / 700.0f);
          T.lidTop[0] = T.lidTop[1] = 5.0f + 14.0f * c; T.oy = 2.0f + 2.0f * c;
          break;
        }
      }
      break;
    }

    // ================= SLEEPING =================
    case FACE_SLEEPING: {
      T.w[0] = T.w[1] = 30; T.h[0] = T.h[1] = 3;
      T.curve = 0; T.mw = 8;
      T.oy = 3.0f + sinf(ft / 700.0f) * 1.2f;
      unsigned long ph = t % 3600UL;                    // snore cycle
      if (ph >= 900 && ph < 2300) {
        float u = (float)(ph - 900) / 1400.0f;
        float e = sinf(u * 3.14159f);
        T.mopen = 1.5f + 4.5f * e; T.mw = 8 + 6 * e;
        T.oy -= e * 1.5f;
      } else if (ph < 900) {
        T.oy += (float)ph / 900.0f * 1.5f;              // breathing in
      }
      switch (v) {
        case 0: break;
        case 1: break;                                          // snot bubble (drawn as an extra)
        case 2: T.oy -= 1.0f; break;                            // night sky
        case 3: T.es = ES_ARCDOWN; T.curve = 0.4f; T.mw = 10; T.mopen = 0; break;   // dreaming: peaceful ∪ ∪ eyes + smile
        default:                                                // sleep-talking + drool
          T.ox = -3.0f; T.mopen = 1.5f + 2.5f * (0.5f + 0.5f * sinf(ft / 230.0f)); T.mw = 9 + 3.0f * sinf(ft / 230.0f);
          break;
      }
      break;
    }

    // ================= WAKE-UP (5 different) =================
    case FACE_WAKEUP: {
      switch (v) {
        case 0:
          if (ft < 350) {                                   // eyes twitch under closed lids
            T.w[0] = T.w[1] = 30; T.h[0] = T.h[1] = 3;
            if (ft > 150 && ((t / 70) & 1)) T.ox = 1;
            T.oy = 3;
          } else if (ft < 800) {                            // one eye cracks open
            T.h[0] = 15; T.h[1] = 3; T.oy = 2; T.lidTop[0] = 4;
          } else if (ft < 1300) {                           // both half open
            T.h[0] = T.h[1] = 18; T.lidTop[0] = T.lidTop[1] = 8; T.oy = 1;
          } else if (ft < 2300) {                           // look around
            T.h[0] = T.h[1] = 28; T.lidTop[0] = T.lidTop[1] = 3;
            T.gx = (ft < 1800) ? -7 : 7;
          } else if (ft < 3000) {                           // stretch / excited
            T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 34; T.lidBottom = 7;
            T.curve = 1; T.mw = 26; T.mopen = 6; T.mfill = true;
            T.oy = -fabsf(sinf((ft - 2300) / 90.0f)) * 3.5f;
          } else {                                          // settle into happy
            T.lidBottom = 13; T.curve = 1; T.mw = 24;
          }
          if (ft >= 800 && ft < 1700) {                     // yawn
            T.mopen = 7; T.mw = 9; T.curve = 0; T.mfill = false;
            T.lidTop[0] = fmaxf(T.lidTop[0], 6); T.lidTop[1] = fmaxf(T.lidTop[1], 6);
          }
          break;

        case 1:                                             // ALARM CLOCK
          if (ft < 1160) {                                  // asleep, shaken by the bell
            T.w[0] = T.w[1] = 30; T.h[0] = T.h[1] = 3; T.oy = 3;
            T.ox = ((t / 45) & 1) ? 1.5f : -1.5f; T.ms = MS_ZIGZAG; T.mw = 10; T.curve = 0;
          } else if (ft < 1450) {                           // AAH!
            T.w[0] = T.w[1] = 36; T.h[0] = T.h[1] = 42; T.pupil = 0.22f; T.mopen = 8; T.mw = 12; T.curve = 0;
            T.oy = -4; T.ox = ((t / 40) & 1) ? 2.0f : -2.0f;
          } else if (ft < 2250) {                           // grumpy at the clock
            T.slant[0] = T.slant[1] = 9; T.lidTop[0] = T.lidTop[1] = 7; T.h[0] = T.h[1] = 26;
            T.gx = -8; T.ms = MS_ZIGZAG; T.mw = 16; T.curve = -0.5f;
          } else if (ft < 2700) {                           // softening
            T.lidTop[0] = T.lidTop[1] = 8; T.h[0] = T.h[1] = 26; T.curve = 0; T.mw = 10;
          } else {                                          // morning! (timed to the chirps)
            T.lidBottom = 13; T.curve = 1; T.mw = 24; T.oy = -fabsf(sinf((ft - 2700) / 120.0f)) * 2.5f;
          }
          break;

        case 2:                                             // BOOT-UP
          if (ft < 1900) {                                  // loading: the eyes are still just thin lines
            T.es = ES_LINE; T.ms = MS_NONE; T.oy = 0;
          } else if (ft < 2350) {                           // power on
            float k = clampf((ft - 1900) / 450.0f, 0, 1);
            T.h[0] = T.h[1] = 3.0f + 27.0f * k; T.w[0] = T.w[1] = 30; T.curve = 0; T.mw = 10;
          } else {
            T.lidBottom = 13; T.curve = 1; T.mw = 24; T.oy = -fabsf(sinf((ft - 2350) / 110.0f)) * 2.5f;
          }
          break;

        case 3:                                             // stretch and yawn
          if (ft < 300) { T.w[0] = T.w[1] = 30; T.h[0] = T.h[1] = 3; T.oy = 3; }
          else if (ft < 2100) {
            float u = (ft < 1200) ? (ft - 300) / 900.0f : 1.0f - (ft - 1200) / 900.0f;
            T.es = ES_SQUINT; T.oy = -4.0f * u; T.ms = MS_CURVE; T.mopen = 3.0f + 8.0f * u; T.mw = 10.0f + 6.0f * u; T.curve = 0;
            T.ox = ((t / 60) & 1) ? 0.7f : -0.7f;
          } else if (ft < 2500) {
            T.h[0] = T.h[1] = 14; T.lidTop[0] = T.lidTop[1] = 7; T.oy = 1; T.curve = 0; T.mw = 8;
          } else {
            T.lidBottom = 13; T.curve = 1; T.mw = 24; T.oy = -fabsf(sinf((ft - 2500) / 120.0f)) * 2.5f;
          }
          break;

        default:                                            // SUNRISE
          if (ft < 1500) { T.w[0] = T.w[1] = 30; T.h[0] = T.h[1] = 3; T.oy = 3; }
          else if (ft < 2400) {
            float k = (ft - 1500) / 900.0f;
            T.h[0] = T.h[1] = 3.0f + 25.0f * k; T.lidTop[0] = T.lidTop[1] = 8.0f * (1.0f - k); T.oy = 3.0f * (1.0f - k);
            T.curve = 0.4f; T.mw = 14;
          } else {
            T.lidBottom = 13; T.curve = 1; T.mw = 24; T.oy = -fabsf(sinf((ft - 2400) / 140.0f)) * 3.0f * clampf(1.0f - (ft - 2400) / 1800.0f, 0, 1);
          }
          break;
      }
      break;
    }

    // ================= DIZZY =================
    case FACE_DIZZY: {
      T.es = ES_DIZZY;
      T.ox = sinf(ft / 45.0f) * 3.0f;
      T.oy = cosf(ft / 60.0f) * 1.5f;
      T.ms = MS_WAVY; T.mw = 18;
      switch (v) {
        case 0: break;
        case 1: T.ox = sinf(ft / 70.0f) * 4.5f; T.ms = MS_CURVE; T.curve = -0.3f; T.mw = 12; break;
        case 2: T.ox = cosf(ft / 90.0f) * 3.0f; T.oy = sinf(ft / 90.0f) * 3.0f; T.ms = MS_CURVE; T.mopen = 4.0f + 2.0f * sinf(ft / 120.0f); T.mw = 10; T.curve = 0; break;
        case 3:                                                    // drunk-style sway, pupils going round
          T.es = ES_NORMAL; T.pupil = 0.55f; T.gx = cosf(ft / 150.0f) * 7.0f; T.gy = sinf(ft / 150.0f) * 5.0f;
          T.ox = sinf(ft / 250.0f) * 8.0f; T.oy = 0; T.h[0] = T.h[1] = 30;
          break;
        default:                                                   // knocked silly, sagging
          T.es = ES_X; T.ox = sinf(ft / 60.0f) * 3.0f * clampf(1.2f - ft / 1600.0f, 0, 1);
          T.oy = 6.0f * clampf(ft / 1400.0f, 0, 1); T.ms = MS_TONGUE; T.curve = -0.2f; T.mw = 14;
          break;
      }
      break;
    }

    // ================= HURT =================
    case FACE_HURT: {
      switch (v) {
        case 0:
          if (ft < 450) {                                   // the slap: jolt sideways + squint
            T.es = ES_SQUINT;
            float amp = 10.0f * (1.0f - ft / 450.0f);
            T.ox = amp * sinf(ft / 30.0f);
            T.ms = MS_ZIGZAG; T.mw = 14; T.curve = -0.4f;
          } else {                                          // teary "ow"
            T.slant[0] = T.slant[1] = -9; T.lidTop[0] = T.lidTop[1] = 4;
            T.h[0] = T.h[1] = 24; T.gy = 3;
            T.curve = -0.8f; T.mw = 14;
          }
          break;
        case 1:                                             // plaster / bandage on the cheek
          if (ft < 350) { T.es = ES_SQUINT; T.ox = 9.0f * (1.0f - ft / 350.0f) * sinf(ft / 30.0f); T.ms = MS_ZIGZAG; T.mw = 14; T.curve = -0.4f; }
          else { T.slant[0] = T.slant[1] = -7; T.lidTop[0] = T.lidTop[1] = 3; T.h[0] = T.h[1] = 26; T.gy = 3; T.curve = -0.5f; T.mw = 12; }
          break;
        case 2:                                             // BONK! seeing stars
          if (ft < 300) { T.es = ES_SQUINT; T.ox = 8.0f * (1.0f - ft / 300.0f) * sinf(ft / 28.0f); T.ms = MS_ZIGZAG; T.mw = 14; }
          else { T.es = ES_X; T.ms = MS_WAVY; T.mw = 12; T.oy = 2; T.ox = sinf(ft / 120.0f) * 1.5f; }
          break;
        case 3:                                             // squashed flat, then pops back
          if (ft < 500) {
            float k = 1.0f - ft / 500.0f;
            T.w[0] = T.w[1] = 32 + 6 * k; T.h[0] = T.h[1] = 32 - 18 * k; T.oy = 4 * k; T.ox = ((t / 35) & 1) ? 2.0f : -2.0f;
            T.ms = MS_ZIGZAG; T.mw = 16; T.curve = -0.3f;
          } else { T.slant[0] = T.slant[1] = -6; T.lidTop[0] = T.lidTop[1] = 3; T.h[0] = T.h[1] = 26; T.gy = 2; T.curve = -0.6f; T.mw = 12; }
          break;
        default:                                            // tears squirt out
          if (ft < 300) { T.es = ES_SQUINT; T.ox = 8.0f * (1.0f - ft / 300.0f) * sinf(ft / 28.0f); T.ms = MS_ZIGZAG; T.mw = 14; }
          else { T.es = ES_SQUINT; T.ms = MS_CURVE; T.mopen = 3.0f + 2.0f * sinf(ft / 100.0f); T.mw = 14; T.curve = 0; T.oy = 2; }
          break;
      }
      break;
    }

    // ================= WINK =================
    case FACE_WINK: {
      T.curve = 0.8f; T.mw = 20; T.gy = -1;
      switch (v) {
        case 0:
          if (ft < 280) { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 36; }
          else if (ft < 1250) { T.es = ES_WINK; T.curve = 1.0f; T.mw = 24; T.ox = 2; T.oy = -1; }
          break;
        case 1:                                             // wink + tongue out
          if (ft < 280) { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 36; }
          else if (ft < 1500) { T.es = ES_WINK; T.ms = MS_TONGUE; T.curve = 1.0f; T.mw = 22; T.ox = 2; }
          break;
        case 2:                                             // double wink: right, then left
          if (ft < 280) { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 36; }
          else if (ft < 750) { T.es = ES_WINK; T.curve = 1.0f; T.mw = 24; T.ox = 2; }
          else if (ft < 950) { T.curve = 0.8f; }
          else if (ft < 1450) { T.es = ES_WINKL; T.curve = 1.0f; T.mw = 24; T.ox = -2; }
          break;
        case 3:                                             // wink and send a heart
          if (ft < 280) { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 36; }
          else if (ft < 1500) { T.es = ES_WINK; T.curve = 1.0f; T.mw = 22; T.ox = 2; T.oy = -1; }
          break;
        default:                                            // wink with a sparkle
          if (ft < 280) { T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 36; }
          else if (ft < 1500) { T.es = ES_WINK; T.ms = MS_SMIRK; T.curve = 1.0f; T.mw = 22; T.ox = 1; }
          break;
      }
      break;
    }

    // ================= LAUGHING =================
    case FACE_LAUGHING: {
      T.lidBottom = 12; T.curve = 1.0f; T.mw = 30; T.mfill = true;
      T.mopen = 10.0f + 2.0f * sinf(ft / 60.0f);
      T.oy = -fabsf(sinf(ft / 70.0f)) * 4.0f;
      T.ox = sinf(ft / 33.0f) * 1.5f;
      switch (v) {
        case 0: break;
        case 1:                                                    // rolling on the floor laughing
          T.mw = 34; T.mopen = 11.0f + 2.0f * sinf(ft / 50.0f);
          T.ox = sinf(ft / 60.0f) * 3.0f; T.oy = -fabsf(sinf(ft / 45.0f)) * 6.0f;
          break;
        case 2:                                                    // giggling behind a hand
          T.lidBottom = 13; T.mw = 14; T.mopen = 2; T.mfill = false; T.oy = -fabsf(sinf(ft / 90.0f)) * 1.8f; T.ox = sinf(ft / 45.0f) * 1.0f;
          break;
        case 3: {                                                  // belly laugh: head back, head down
          bool up = ((int)(ft / 380.0f)) % 2 == 0;
          T.oy = up ? -5.0f : 2.0f; T.mopen = up ? 13.0f : 5.0f; T.mw = up ? 32.0f : 24.0f;
          if (!up) { T.es = ES_SQUINT; T.lidBottom = 0; }
          T.ox = sinf(ft / 40.0f) * 1.5f;
          break;
        }
        default:                                                   // silent wheeze
          T.es = ES_SQUINT; T.lidBottom = 0; T.mw = 20; T.mopen = 8; T.ox = sinf(ft / 25.0f) * 1.2f; T.oy = sinf(ft / 60.0f) * 1.0f;
          break;
      }
      break;
    }

    // ================= COOL =================
    case FACE_COOL: {
      T.es = ES_SHADES;
      T.curve = 0.55f; T.mw = 16;
      if (ft > 450) T.oy = sinf(ft / 900.0f) * 1.0f;
      switch (v) {
        case 0: break;
        case 1: if (ft > 450) T.oy = -fabsf(sinf(ft / 160.0f)) * 3.0f + 1.0f; T.ms = MS_SMIRK; break;
        case 2: T.ms = MS_SMIRK; T.mw = 20; T.curve = 0.8f; break;
        case 3: T.ms = MS_CURVE; T.mw = 6; T.mopen = 3; T.curve = 0; break;     // whistling
        default: T.curve = 1.0f; T.mw = 22; break;                              // beach grin
      }
      break;
    }

    // ================= SCARED =================
    case FACE_SCARED: {
      T.w[0] = T.w[1] = 30; T.h[0] = T.h[1] = 38;
      T.pupil = 0.2f;
      T.gx = sinf(ft / 160.0f) * 2.0f;
      T.ox = sinf(ft / 18.0f) * 2.0f;
      T.ms = MS_WAVY; T.mw = 14;
      switch (v) {
        case 0: break;
        case 1: T.gx = 8; T.ox = sinf(ft / 22.0f) * 1.5f; break;                // a ghost appears
        case 2: {                                                  // hiding under a blanket
          float k = clampf(ft / 400.0f, 0, 1);
          T.oy = 11.0f * k; T.h[0] = T.h[1] = 30; T.ox = sinf(ft / 18.0f) * 2.0f; T.ms = MS_NONE;
          break;
        }
        case 3:                                                    // teeth chattering
          T.ms = MS_TEETH; T.mw = 16; T.oy = ((t / 45) & 1) ? 1.0f : -1.0f; T.h[0] = T.h[1] = 34; T.pupil = 0.25f;
          break;
        default:                                                   // scream
          T.ms = MS_CURVE; T.mopen = 12.0f + 2.0f * sinf(ft / 40.0f); T.mw = 20; T.curve = 0; T.h[0] = T.h[1] = 40;
          T.ox = sinf(ft / 14.0f) * 3.0f; T.pupil = 0.18f;
          break;
      }
      break;
    }

    // ================= CRYING =================
    case FACE_CRYING: {
      float a = clampf(ft / 400.0f, 0, 1);
      T.slant[0] = T.slant[1] = -10.0f * a;
      T.lidTop[0] = T.lidTop[1] = 3.0f * a;
      T.h[0] = T.h[1] = 26;
      T.gy = 4.0f * a;
      T.curve = -0.8f * a; T.mw = 16;
      T.mopen = a * (3.0f + 2.0f * (0.5f + 0.5f * sinf(ft / 220.0f)));
      T.oy = 2.0f * a + sinf(ft / 120.0f) * 1.0f;
      switch (v) {
        case 0: break;
        case 1: T.h[0] = T.h[1] = 24; T.mopen = a * 5.0f; break;           // waterfall
        case 2:                                                            // loud wailing
          T.oy = -1.0f + sinf(ft / 100.0f) * 1.0f; T.mopen = a * (8.0f + 2.0f * sinf(ft / 170.0f)); T.mw = 22; T.curve = 0;
          T.es = ES_SQUINT; T.slant[0] = T.slant[1] = 0; T.lidTop[0] = T.lidTop[1] = 0; T.h[0] = T.h[1] = 26;
          break;
        case 3: {                                                          // hiccup sobs
          float ph = fmodf(ft, 700.0f);
          T.oy = (ph < 350) ? -3.0f * (ph / 350.0f) : 3.0f * (1.0f - (ph - 350) / 350.0f);
          T.mopen = (ph < 350) ? 1.0f : 4.0f; T.mw = 12;
          break;
        }
        default:                                                           // crying into a puddle
          T.es = ES_SQUINT; T.slant[0] = T.slant[1] = 0; T.lidTop[0] = T.lidTop[1] = 0; T.mopen = 2; T.oy = 1.0f + sinf(ft / 140.0f);
          break;
      }
      break;
    }

    // ================= SHY =================
    case FACE_SHY: {
      float a = clampf(ft / 500.0f, 0, 1);
      T.h[0] = T.h[1] = 28; T.lidTop[0] = T.lidTop[1] = 2;
      T.gx = -6.0f * a + sinf(ft / 700.0f) * 2.0f; T.gy = 5.0f * a;
      T.curve = 0.5f; T.mw = 10;
      T.oy = 2.0f * a; T.ox = sinf(ft / 900.0f) * 2.0f * a;
      switch (v) {
        case 0: break;
        case 1: T.gx = sinf(ft / 500.0f) * 4.0f; T.gy = -1.0f; T.h[0] = T.h[1] = 30; T.curve = 0.3f; T.mw = 8; break;    // peeking through fingers
        case 2: T.h[0] = T.h[1] = 24; T.gy = 6.0f * a; T.curve = 0.2f; T.ms = MS_WAVY; T.mw = 8; break;                 // blushing hard
        case 3: T.ox = -10.0f * a; T.gx = 8.0f * a; T.gy = 0; T.h[0] = T.h[1] = 30; break;                              // hiding behind the corner
        default: T.es = ES_ARCUP; T.lidBottom = 0; T.mw = 10; T.curve = 0.8f; T.ox = sinf(ft / 120.0f) * 1.2f; T.oy = sinf(ft / 160.0f) * 1.0f; break;   // shy giggle
      }
      break;
    }

    // ================= BORED =================
    case FACE_BORED: {
      T.h[0] = T.h[1] = 30; T.lidTop[0] = T.lidTop[1] = 11;
      T.gx = cosf(ft / 650.0f) * 7.0f; T.gy = -sinf(ft / 650.0f) * 4.0f + 2.0f;
      T.curve = -0.05f; T.mw = 14;
      T.oy = 3.0f + sinf(ft / 1200.0f);
      switch (v) {
        case 0: break;
        case 1:                                                    // blowing a bubble
          T.gx = 0; T.gy = -3; T.ms = MS_CURVE; T.mw = 5; T.mopen = 2.5f; T.curve = 0;
          break;
        case 2: T.gx = 0; T.gy = 3; break;                          // staring into space, tumbleweed
        case 3: T.gx = (ft > 600 && ft < 2200) ? 8.0f : 0.0f; T.gy = (ft > 600 && ft < 2200) ? -3.0f : 1.0f; break;     // watching the clock
        default: T.gx = sinf(ft / 1500.0f) * 3.0f; T.gy = 2; T.lidTop[0] = T.lidTop[1] = 12; T.mw = 8; T.mopen = 3; T.curve = 0; break;   // cheeky sigh
      }
      break;
    }

    // ================= MISCHIEVOUS =================
    case FACE_MISCHIEVOUS: {
      float a = clampf(ft / 350.0f, 0, 1);
      T.slant[0] = T.slant[1] = 7.0f * a;
      T.lidTop[0] = T.lidTop[1] = 3.0f * a;
      T.h[0] = T.h[1] = 28;
      T.gx = sinf(ft / 650.0f) * 6.0f; T.gy = 1;
      T.curve = 1.0f; T.mw = 30; T.mopen = 8.0f * a; T.mfill = true;
      T.oy = sinf(ft / 260.0f);
      switch (v) {
        case 0: break;
        case 1: T.ox = sinf(ft / 38.0f) * 2.0f; T.slant[0] = T.slant[1] = 9.0f * a; T.mopen = 9.0f * a; break;           // evil laugh
        case 2: T.mfill = false; T.mopen = 0; T.ms = MS_SMIRK; T.mw = 20; T.slant[0] = T.slant[1] = 6.0f * a; T.gx = sinf(ft / 400.0f) * 8.0f; break;   // plotting
        case 3: T.ms = MS_TONGUE; T.mfill = false; T.mopen = 0; T.mw = 22; T.lidTop[0] = 2; T.lidTop[1] = 9; break;      // tongue out
        default: T.es = ES_NINJA; T.ms = MS_NONE; T.ox = sinf(ft / 500.0f) * 9.0f; T.oy = 0; T.gx = 0; break;            // ninja sneaking
      }
      break;
    }

    // ================= CURIOUS =================
    case FACE_CURIOUS: {
      T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 36; T.pupil = 0.55f;
      T.gx = sinf(ft / 700.0f) * 8.0f; T.gy = -2.0f + sinf(ft / 450.0f) * 2.0f;
      T.ox = sinf(ft / 700.0f) * 2.0f; T.oy = sinf(ft / 500.0f) * 1.5f;
      T.mw = 7; T.mopen = 3;
      switch (v) {
        case 0: break;
        case 1: T.gx = -9.0f + 18.0f * clampf(ft / 2400.0f, 0, 1); T.gy = 0; T.ox = 0; break;                 // magnifying glass sweep
        case 2: T.h[0] = 40; T.h[1] = 30; T.pupil = 0.6f; T.ox = sinf(ft / 800.0f) * 3.0f; T.oy = sinf(ft / 800.0f) * 2.0f; T.gx = 0; T.gy = -2; break;   // head tilt
        case 3: T.gx = sinf(ft / 700.0f) * 9.0f; T.gy = sinf(ft / 430.0f) * 4.0f - 2.0f; T.ox = 0; T.oy = 0; T.mopen = 0; T.mw = 12; T.curve = 0.5f; break;   // following a butterfly
        default: T.gx = sinf(ft / 500.0f) * 10.0f; T.gy = 0; T.h[0] = T.h[1] = 34; T.ox = 0; T.oy = 0; break;                                   // robot radar scan
      }
      break;
    }

    case FACE_LISTENING: {
      T.w[0] = T.w[1] = 34; T.h[0] = T.h[1] = 34;
      T.pupil = 0.5f;
      T.gx = sinf(ft / 900.0f) * 1.5f;
      T.oy = -3.0f + sinf(ft / 600.0f);
      static const MouthStyle LS[5] = { MS_BARS, MS_WAVE, MS_CIRCLES, MS_EQ, MS_AUDOTS };
      T.ms = LS[v % 5];
      if (v == 3) { T.h[0] = 36; T.h[1] = 30; T.oy = -2; }
      if (v == 4) { T.gy = -2; }
      break;
    }

    case FACE_THINKING: {
      T.h[0] = T.h[1] = 29; T.lidTop[0] = T.lidTop[1] = 2;
      switch (v) {
        case 0: {
          unsigned long c = t % 3000UL;
          if      (c < 800)  { T.gx = -7; T.gy = -5; }
          else if (c < 1600) { T.gx =  7; T.gy = -5; }
          else if (c < 2100) { T.gx =  0; T.gy =  0; }
          else               { T.gx = -3; T.gy =  3; }
          T.curve = 0; T.mw = 10; T.ms = MS_DOTS;
          break;
        }
        case 1: T.gx = 7; T.gy = -5; T.ms = MS_NONE; break;                    // loading spinner
        case 2: T.gx = 6; T.gy = -6; T.curve = 0; T.mw = 8; break;             // waiting for an idea (lightbulb)
        case 3: T.gx = -6; T.gy = -5; T.curve = 0; T.mw = 10; T.ms = MS_ZIGZAG; break;   // gears turning
        default:                                                               // hmmm...
          T.lidTop[0] = T.lidTop[1] = 6; T.gx = -7 + sinf(ft / 700.0f) * 2.0f; T.gy = -3; T.ms = MS_WAVY; T.mw = 10;
          T.oy = sinf(ft / 500.0f) * 1.0f;
          break;
      }
      break;
    }

    case FACE_TALKING: {
      FaceState m = validTalkMood(talkMood) ? talkMood : FACE_IDLE;
      computeTargets(T, m, talkMoodVar, t, now);         // eyes keep the mood (and its own animation)
      T.ms = MS_CURVE; T.mfill = false;
      const float lv = audioSmooth;
      switch (v % 5) {
        case 0:                                          // classic round mouth
          if (lv > 0.06f) { T.mopen = 1.8f + lv * 8.5f; T.mw = 10 + lv * 7; T.curve = 0; } else T.mopen = 0;
          break;
        case 1:                                          // robot bar mouth
          T.ms = MS_ROBOT; T.mopen = lv; T.mw = 26; break;
        case 2:                                          // equalizer mouth
          T.ms = MS_EQ; T.mopen = lv; T.mw = 28; break;
        case 3:                                          // wide D-shaped mouth
          if (lv > 0.06f) { T.mopen = 2.0f + lv * 8.0f; T.mw = 20 + lv * 8; T.curve = 1.0f; T.mfill = true; } else { T.mopen = 0; T.curve = 0.6f; T.mw = 20; }
          break;
        default:                                         // small, quick mouth
          if (lv > 0.06f) { T.mopen = 1.5f + lv * 5.0f; T.mw = 6 + lv * 5; T.curve = 0; } else { T.mopen = 0; T.curve = 0.2f; T.mw = 8; }
          break;
      }
      break;
    }

    // ================= SINGING with a microphone =================
    case FACE_SINGING: {
      const float lv = singLevel(t);
      T.curve = 0; T.mfill = true;
      T.mopen = 1.0f + lv * 9.0f; T.mw = 12 + lv * 8.0f;
      switch (v % 5) {
        case 0:                                                    // pop star
          T.es = ES_ARCUP; T.ox = sinf(ft / 420.0f) * 3.0f; T.oy = -fabsf(sinf(ft / 340.0f)) * 2.0f; break;
        case 1:                                                    // rocker: head-banging
          T.es = ES_SQUINT; T.oy = -fabsf(sinf(ft / 190.0f)) * 5.0f; T.ox = sinf(ft / 380.0f) * 2.0f; T.mw = 18 + lv * 8.0f; break;
        case 2:                                                    // ballad: eyes closed, swaying
          T.es = ES_ARCDOWN; T.ox = sinf(ft / 700.0f) * 7.0f; T.oy = sinf(ft / 700.0f + 1.0f) * 1.5f; T.mopen = 1.0f + lv * 6.0f; break;
        case 3:                                                    // opera: big and dramatic, eyes up
          T.w[0] = T.w[1] = 30; T.h[0] = T.h[1] = 34; T.gy = -4; T.mopen = 2.0f + lv * 12.0f; T.mw = 12 + lv * 6.0f;
          T.ox = sinf(ft / 55.0f) * 1.2f * lv; break;
        default:                                                   // rapper: sunglasses and nodding
          T.es = ES_SHADES; T.oy = -fabsf(sinf(ft / 230.0f)) * 3.0f; T.ox = sinf(ft / 460.0f) * 2.0f; T.mopen = 1.0f + lv * 8.0f; break;
      }
      break;
    }

    default: break;
  }
}

// ---------------------------------------------------------------
// Drawing helpers (shapes and little props)
// ---------------------------------------------------------------
static void heartShape(int cx, int cy, float s) {
  int r  = (int)(4.5f * s + 0.5f);
  int dx = (int)(4.2f * s), dy = (int)(2.5f * s);
  u8g2.drawDisc(cx - dx, cy - dy, r);
  u8g2.drawDisc(cx + dx, cy - dy, r);
  u8g2.drawTriangle(cx - dx - r, cy - dy + 1, cx + dx + r, cy - dy + 1, cx, cy + (int)(8 * s));
}

static void thickLine(int x0, int y0, int x1, int y1) {
  u8g2.drawLine(x0, y0, x1, y1);
  u8g2.drawLine(x0, y0 + 1, x1, y1 + 1);
  u8g2.drawLine(x0, y0 - 1, x1, y1 - 1);
}

static void sparkle(int x, int y) {
  u8g2.drawLine(x - 2, y, x + 2, y);
  u8g2.drawLine(x, y - 2, x, y + 2);
}

static void bigSparkle(int x, int y, int r) {                     // 4-point twinkle
  u8g2.drawLine(x - r, y, x + r, y);
  u8g2.drawLine(x, y - r, x, y + r);
  int d = r / 2;
  u8g2.drawLine(x - d, y - d, x + d, y + d);
  u8g2.drawLine(x - d, y + d, x + d, y - d);
}

static void starShape(int cx, int cy, int r, float rot) {         // filled 5-point star
  int px[10], py[10];
  for (int i = 0; i < 10; i++) {
    float a = rot + i * 0.62832f - 1.5708f;
    float rr = (i & 1) ? r * 0.45f : (float)r;
    px[i] = cx + (int)lroundf(cosf(a) * rr);
    py[i] = cy + (int)lroundf(sinf(a) * rr);
  }
  for (int i = 0; i < 10; i++) u8g2.drawTriangle(cx, cy, px[i], py[i], px[(i + 1) % 10], py[(i + 1) % 10]);
}

static void noteSym(int x, int y) {                               // a little music note
  u8g2.drawDisc(x, y, 2);
  u8g2.drawVLine(x + 2, y - 8, 9);
  u8g2.drawLine(x + 2, y - 8, x + 5, y - 5);
}

static void cloudShape(int x, int y, int w) {                     // x,y = left/top of a cloud w px wide
  u8g2.drawDisc(x + w / 4, y + 6, 6);
  u8g2.drawDisc(x + w / 2, y + 4, 8);
  u8g2.drawDisc(x + 3 * w / 4, y + 6, 6);
  u8g2.drawBox(x + w / 4, y + 6, w / 2 + 1, 6);
}

static void bulbShape(int cx, int cy, bool on) {
  if (on) {
    u8g2.drawDisc(cx, cy, 5);
    for (int k = 0; k < 6; k++) {
      float a = -3.14159f + k * 0.62832f;
      u8g2.drawLine(cx + (int)(cosf(a) * 8), cy + (int)(sinf(a) * 8), cx + (int)(cosf(a) * 11), cy + (int)(sinf(a) * 11));
    }
  } else u8g2.drawCircle(cx, cy, 5);
  u8g2.drawBox(cx - 2, cy + 5, 5, 3);
}

static void gearShape(int cx, int cy, int r, float rot) {
  u8g2.drawDisc(cx, cy, r);
  for (int k = 0; k < 8; k++) {
    float a = rot + k * 0.7854f;
    int x = cx + (int)lroundf(cosf(a) * (r + 1)), y = cy + (int)lroundf(sinf(a) * (r + 1));
    u8g2.drawBox(x - 1, y - 1, 3, 3);
  }
  u8g2.setDrawColor(0); u8g2.drawDisc(cx, cy, r > 4 ? 2 : 1); u8g2.setDrawColor(1);
}

static void clockIcon(int cx, int cy, int r, float minA, float hourA) {
  u8g2.drawCircle(cx, cy, r);
  for (int k = 0; k < 4; k++) {
    float a = k * 1.5708f;
    u8g2.drawPixel(cx + (int)lroundf(cosf(a) * (r - 2)), cy + (int)lroundf(sinf(a) * (r - 2)));
  }
  u8g2.drawLine(cx, cy, cx + (int)(cosf(minA - 1.5708f) * (r - 2)), cy + (int)(sinf(minA - 1.5708f) * (r - 2)));
  u8g2.drawLine(cx, cy, cx + (int)(cosf(hourA - 1.5708f) * (r - 4)), cy + (int)(sinf(hourA - 1.5708f) * (r - 4)));
}

static void micShape(int hx, int hy) {                            // microphone head at (hx,hy) held by a little hand
  u8g2.setDrawColor(1);
  u8g2.drawDisc(hx, hy, 6);
  u8g2.setDrawColor(0);
  for (int k = -3; k <= 3; k += 3) u8g2.drawHLine(hx - 4, hy + k, 9);
  u8g2.drawVLine(hx, hy - 4, 9);
  u8g2.setDrawColor(1);
  thickLine(hx + 3, hy + 5, hx + 13, hy + 14);
  u8g2.drawRBox(hx + 8, hy + 8, 11, 9, 3);                         // the hand
  u8g2.setDrawColor(0);
  u8g2.drawVLine(hx + 12, hy + 9, 4); u8g2.drawVLine(hx + 15, hy + 9, 4);
  u8g2.setDrawColor(1);
}

static void drawFist(int cx, int cy, int w, int h) {
  if (w < 6 || h < 6) return;
  u8g2.setDrawColor(1);
  u8g2.drawRBox(cx - w / 2, cy - h / 2, w, h, h / 4);
  u8g2.setDrawColor(0);
  u8g2.drawVLine(cx - w / 6, cy - h / 2 + h / 8, h * 5 / 12);
  u8g2.drawVLine(cx,         cy - h / 2 + h / 8, h * 5 / 12);
  u8g2.drawVLine(cx + w / 6, cy - h / 2 + h / 8, h * 5 / 12);
  u8g2.drawHLine(cx - w / 3, cy + h / 8, w * 2 / 3);
  u8g2.setDrawColor(1);
}

static void batQuad(float ax, float ay, float bx, float by, float wa, float wb, int color) {   // thick tapered segment
  float dx = bx - ax, dy = by - ay, L = sqrtf(dx * dx + dy * dy); if (L < 1) return;
  float nx = -dy / L, ny = dx / L;
  int x0 = (int)lroundf(ax + nx * wa), y0 = (int)lroundf(ay + ny * wa), x1 = (int)lroundf(ax - nx * wa), y1 = (int)lroundf(ay - ny * wa);
  int x2 = (int)lroundf(bx + nx * wb), y2 = (int)lroundf(by + ny * wb), x3 = (int)lroundf(bx - nx * wb), y3 = (int)lroundf(by - ny * wb);
  u8g2.setDrawColor(color);
  u8g2.drawTriangle(x0, y0, x1, y1, x2, y2);
  u8g2.drawTriangle(x1, y1, x2, y2, x3, y3);
}

// ---------------------------------------------------------------
// v14: proper CRICKET BAT (willow blade, shoulders, cane handle, ribbed rubber grip, gloved hand)
// pivoting at (px,py) = the hands. ang = direction of the bat tip, len = length in pixels.
// ---------------------------------------------------------------
static void drawCricketBat(float ang, int px, int py, int len) {
  const float c = cosf(ang), s = sinf(ang), nx = -s, ny = c;     // direction + normal
  const float dHandle = len * 0.44f, dShoulder = len * 0.56f, dToe = len * 0.91f;
  const float hx = px + c * dHandle,   hy = py + s * dHandle;
  const float sx = px + c * dShoulder, sy = py + s * dShoulder;
  const float tx = px + c * dToe,      ty = py + s * dToe;
  const int   itx = (int)lroundf(tx),  ity = (int)lroundf(ty);

  // 1) black outline, so the bat stays readable on top of the white eyes
  batQuad(px, py, hx, hy, 3.8f, 3.8f, 0);
  batQuad(hx, hy, sx, sy, 3.8f, 8.0f, 0);
  batQuad(sx, sy, tx, ty, 8.0f, 8.4f, 0);
  u8g2.setDrawColor(0);
  u8g2.drawDisc(itx, ity, 8);

  // 2) the wood: thin cane handle -> shoulders -> wide flat blade with a rounded toe
  batQuad(px, py, hx, hy, 2.0f, 2.0f, 1);
  batQuad(hx, hy, sx, sy, 2.0f, 6.0f, 1);
  batQuad(sx, sy, tx, ty, 6.0f, 6.4f, 1);
  u8g2.setDrawColor(1);
  u8g2.drawDisc(itx, ity, 6);

  // 3) ribbed rubber grip on the lower handle
  u8g2.setDrawColor(0);
  for (float d = 4.0f; d < len * 0.30f; d += 3.0f) {
    const float gx = px + c * d, gy = py + s * d;
    u8g2.drawLine((int)lroundf(gx + nx * 2.4f), (int)lroundf(gy + ny * 2.4f), (int)lroundf(gx - nx * 2.4f), (int)lroundf(gy - ny * 2.4f));
  }
  // 4) blade details: centre spine, bevelled edge and the splice where the handle meets the blade
  const float d0 = len * 0.62f, d1 = len * 0.86f;
  u8g2.drawLine((int)lroundf(px + c * d0), (int)lroundf(py + s * d0), (int)lroundf(px + c * d1), (int)lroundf(py + s * d1));
  const float e0 = len * 0.60f, e1 = len * 0.84f;
  u8g2.drawLine((int)lroundf(px + c * e0 + nx * 4.0f), (int)lroundf(py + s * e0 + ny * 4.0f), (int)lroundf(px + c * e1 + nx * 4.0f), (int)lroundf(py + s * e1 + ny * 4.0f));
  const float vx = px + c * (len * 0.49f), vy = py + s * (len * 0.49f);          // splice "V"
  u8g2.drawLine((int)lroundf(vx + nx * 1.5f), (int)lroundf(vy + ny * 1.5f), (int)lroundf(sx), (int)lroundf(sy));
  u8g2.drawLine((int)lroundf(vx - nx * 1.5f), (int)lroundf(vy - ny * 1.5f), (int)lroundf(sx), (int)lroundf(sy));

  // 5) gloved hands on the grip
  u8g2.setDrawColor(0); u8g2.drawRBox(px - 8, py - 7, 16, 14, 5);
  u8g2.setDrawColor(1); u8g2.drawRBox(px - 7, py - 6, 14, 12, 4);
  u8g2.setDrawColor(0); u8g2.drawHLine(px - 5, py - 1, 10); u8g2.drawHLine(px - 5, py + 2, 10);
  u8g2.setDrawColor(1);
}

// small leather ball with a seam
static void drawCricketBall(int x, int y, int r) {
  u8g2.setDrawColor(0); u8g2.drawDisc(x, y, r + 2);
  u8g2.setDrawColor(1); u8g2.drawDisc(x, y, r);
  u8g2.setDrawColor(0);
  u8g2.drawLine(x - r + 1, y - 1, x + r - 1, y + 1);                              // seam
  u8g2.setDrawColor(1);
}

// The whole "angry with a cricket bat" animation. t = ms since the animation started (about 2.7 s).
//  0-0.45 s bat held up | -1.3 s backlift, trembling, ball comes in | -1.5 s swing | WHACK, ball flies off | bat lowers
static void extrasAngryBat(unsigned long t) {
  const int px = 112, py = 62, len = 58;
  const float A_UP = -1.90f, A_BACK = -2.12f, A_HIT = -2.78f, A_END = -3.30f;
  float ang;
  if (t < 450)        ang = A_UP;
  else if (t < 1300)  ang = A_UP + (A_BACK - A_UP) * clampf((t - 450) / 850.0f, 0, 1) + sinf(t / 40.0f) * 0.03f;
  else if (t < 1480)  ang = A_BACK + (A_END - A_BACK) * clampf((t - 1300) / 180.0f, 0, 1);
  else if (t < 2100)  ang = A_END;
  else                ang = A_END + (A_UP - A_END) * clampf((t - 2100) / 500.0f, 0, 1);

  // where the ball meets the blade
  const float dHit = len * 0.74f;
  const int hx = px + (int)lroundf(cosf(A_HIT) * dHit), hy = py + (int)lroundf(sinf(A_HIT) * dHit) - 3;

  if (t >= 650 && t < 1385) {                                                    // the ball is bowled in from the left
    const float k = (t - 650) / 735.0f;
    drawCricketBall((int)lroundf(-6 + (hx + 6) * k), (int)lroundf(10 + (hy - 10) * k - sinf(k * 3.1416f) * 6.0f), 2 + (k > 0.5f ? 1 : 0));
  } else if (t >= 1385 && t < 1800) {                                            // ...and smashed away
    const float k = (t - 1385) / 415.0f;
    const int bx = hx - (int)lroundf((hx + 14) * k), by = hy - (int)lroundf((hy + 12) * k);
    drawCricketBall(bx, by, 3);
    for (int i = 1; i <= 3; i++) {                                               // speed streaks
      const int sx2 = bx + i * 7, sy2 = by + i * 5;
      u8g2.drawLine(sx2, sy2, sx2 + 4, sy2 + 3);
    }
  }
  if (t < 2700) drawCricketBat(ang, px, py, len);
  if (t >= 1385 && t < 1850) {                                                   // WHACK: impact star
    const int k = (int)((t - 1385) / 40), r = 3 + k * 2;
    for (int a = 0; a < 8; a++) {
      const float aa = a * 0.7854f + 0.3f;
      u8g2.drawLine(hx + (int)(cosf(aa) * r), hy + (int)(sinf(aa) * r), hx + (int)(cosf(aa) * (r + 7)), hy + (int)(sinf(aa) * (r + 7)));
    }
    if (t < 1500) { u8g2.setDrawColor(2); u8g2.drawBox(0, 0, 128, 64); u8g2.setDrawColor(1); }   // screen flash
  }
}

// ---------------------------------------------------------------
// v14: angry mouths that actually look good
// ---------------------------------------------------------------
// Gritted teeth: a clean white tooth-bar with a gentle frown bow (corners lower than the middle).
static void drawMouthGrit(int mx, int my, int hw, float curve) {
  const int hh = 4;                                                              // half height of the teeth
  const float bow = clampf(-curve * 2.8f, 0.0f, 2.5f);
  u8g2.setDrawColor(1);
  for (int x = -hw; x <= hw; x++) {                                              // white tooth band
    const float u = (float)x / (float)(hw > 0 ? hw : 1);
    const int yc = my + (int)lroundf(bow * u * u);
    u8g2.drawVLine(mx + x, yc - hh, 2 * hh + 1);
  }
  u8g2.setDrawColor(0);
  for (int x = -hw; x <= hw; x++) {
    const float u = (float)x / (float)(hw > 0 ? hw : 1);
    const int yc = my + (int)lroundf(bow * u * u);
    const int i = x + hw;
    u8g2.drawPixel(mx + x, yc);                                                  // the line between upper and lower teeth
    if (i > 0 && i < 2 * hw && (i % 4) == 0) u8g2.drawVLine(mx + x, yc - hh, 2 * hh + 1);   // tooth gaps (same on both rows = neat)
  }
  const int yEnd = my + (int)lroundf(bow);                                       // round the four corners
  u8g2.drawPixel(mx - hw, yEnd - hh); u8g2.drawPixel(mx - hw, yEnd + hh);
  u8g2.drawPixel(mx + hw, yEnd - hh); u8g2.drawPixel(mx + hw, yEnd + hh);
  u8g2.drawPixel(mx - hw + 1, yEnd - hh); u8g2.drawPixel(mx + hw - 1, yEnd - hh);
  u8g2.drawPixel(mx - hw + 1, yEnd + hh); u8g2.drawPixel(mx + hw - 1, yEnd + hh);
  u8g2.setDrawColor(1);
}

// Snarl: a thick frown lip with two sharp fangs
static void drawMouthSnarl(int mx, int my, int hw, float curve) {
  const float bow = clampf(-curve * 4.0f, 0.0f, 4.0f);
  u8g2.setDrawColor(1);
  int px = mx - hw, py = my + (int)lroundf(bow);
  for (int x = -hw; x <= hw; x += 2) {
    const float u = (float)x / (float)(hw > 0 ? hw : 1);
    const int y = my + (int)lroundf(bow * u * u);
    u8g2.drawLine(px, py, mx + x, y);
    u8g2.drawLine(px, py + 1, mx + x, y + 1);
    px = mx + x; py = y;
  }
  for (int sd = -1; sd <= 1; sd += 2) {                                          // fangs
    const int off = hw * 3 / 5;
    const int fx = mx + sd * off;
    const float u = (float)(sd * off) / (float)(hw > 0 ? hw : 1);
    const int fy = my + (int)lroundf(bow * u * u) + 1;
    u8g2.drawTriangle(fx - 2, fy, fx + 3, fy, fx, fy + 6);
  }
}

static void drawZs(unsigned long now, int baseX, int baseY) {
  for (int i = 0; i < 3; i++) {
    float p = fmodf(now / 2600.0f + i / 3.0f, 1.0f);
    if (p > 0.88f) continue;
    int x = baseX + (int)(p * 10 + sinf(p * 6.28f) * 2);
    int y = baseY - (int)(p * 24);
    u8g2.setFont(p < 0.25f ? u8g2_font_4x6_tr : (p < 0.6f ? u8g2_font_6x10_tr : u8g2_font_5x7_tr));
    u8g2.drawStr(x, y, "Z");
  }
}

// ---------------------------------------------------------------
// Eyes
// ---------------------------------------------------------------
static void drawEye(int i, const Targets& c, float ew, float eh, float bs, int ox, int oy,
                    int pgx, int pgy, unsigned long t) {
  int cx = (int)EYE_CX[i] + ox;
  int cy = (int)EYE_CY + oy;
  int w = (int)ew;

  if (c.es == ES_DIZZY) {                                // spinning spiral
    int R = 15;
    u8g2.setDrawColor(1);
    u8g2.drawDisc(cx, cy, R);
    u8g2.setDrawColor(0);
    float spin = (float)t * 0.011f * (i == 0 ? 1.0f : -1.0f);
    int px = cx, py = cy;
    for (float th = 0; th < 12.5f; th += 0.45f) {
      float r = 1.0f + th * (R - 3.0f) / 12.5f;
      int x = cx + (int)(cosf(th + spin) * r);
      int y = cy + (int)(sinf(th + spin) * r);
      u8g2.drawLine(px, py, x, y);
      px = x; py = y;
    }
    u8g2.setDrawColor(1);
    return;
  }

  if (c.es == ES_SQUINT) {                               // > <  (ouch / laughing / stretching)
    int d = (i == 0) ? 1 : -1;
    int xa = cx - d * 11, xb = cx + d * 11;
    thickLine(xa, cy - 10, xb, cy);
    thickLine(xa, cy + 10, xb, cy);
    return;
  }

  if (c.es == ES_HEART) {                                // love eyes
    heartShape(cx, cy - 1, c.heart);
    return;
  }

  if (c.es == ES_LINE) {                                 // closed, flat
    u8g2.drawRBox(cx - 11, cy - 1, 22, 3, 1);
    return;
  }

  if (c.es == ES_ARCUP || (c.es == ES_WINK && i == 1) || (c.es == ES_WINKL && i == 0)) {   // ^  (happy / winking eye)
    thickLine(cx - 11, cy + 5, cx, cy - 5);
    thickLine(cx, cy - 5, cx + 11, cy + 5);
    return;
  }

  if (c.es == ES_ARCDOWN) {                              // peaceful closed eye  (u)
    int px = cx - 11, py = cy - 3;
    for (int x = -11; x <= 11; x += 2) {
      float u = (float)x / 11.0f;
      int y = cy - 3 + (int)lroundf(7.0f * (1.0f - u * u));
      thickLine(px, py, cx + x, y);
      px = cx + x; py = y;
    }
    return;
  }

  if (c.es == ES_X) {                                    // knocked out  x
    thickLine(cx - 9, cy - 9, cx + 9, cy + 9);
    thickLine(cx - 9, cy + 9, cx + 9, cy - 9);
    return;
  }

  if (c.es == ES_STAR) {                                 // star-struck
    starShape(cx, cy, 15, (float)t * (i == 0 ? 0.006f : -0.006f));
    return;
  }

  if (c.es == ES_NINJA) {                                // ninja mask with a glaring slit
    u8g2.setDrawColor(1);
    u8g2.drawRBox(cx - 19, cy - 12, 38, 24, 4);
    u8g2.setDrawColor(0);
    u8g2.drawRBox(cx - 13, cy - 5, 26, 10, 4);
    int d = (i == 0) ? 1 : -1;
    u8g2.drawTriangle(cx - 14, cy - 6, cx + 14, cy - 6, cx + d * 14, cy + 1);   // angry slant
    u8g2.setDrawColor(1);
    u8g2.drawDisc(cx + pgx / 2, cy + 1, 3);
    return;
  }

  if (c.es == ES_SHADES) {                               // sunglasses that drop in from the top
    float k = t < 450 ? 1.0f - (float)t / 450.0f : 0.0f;
    int dy = -(int)(k * k * 36.0f);
    int x0 = cx - 20, y0 = cy - 13 + dy;
    u8g2.setDrawColor(1);
    u8g2.drawRFrame(x0, y0, 40, 26, 6);
    u8g2.drawRFrame(x0 + 1, y0 + 1, 38, 24, 5);
    u8g2.drawRFrame(x0 + 2, y0 + 2, 36, 22, 4);
    u8g2.drawLine(x0 + 8, y0 + 15, x0 + 16, y0 + 7);     // glints on the dark lens
    u8g2.drawLine(x0 + 12, y0 + 16, x0 + 20, y0 + 8);
    if (i == 0) {
      u8g2.drawBox(x0 + 40, y0 + 5, 10, 3);              // bridge
      u8g2.drawLine(x0, y0 + 5, x0 - 7, y0 + 2);         // arm
    } else {
      u8g2.drawLine(x0 + 39, y0 + 5, x0 + 46, y0 + 2);
    }
    return;
  }

  int h = (int)(eh * bs);
  if (h < 2) h = 2;
  int x0 = cx - w / 2, y0 = cy - h / 2;
  int r = min(8, min(w, h) / 2);
  u8g2.setDrawColor(1);
  u8g2.drawRBox(x0, y0, w, h, r);

  if (h > 12) {                                          // pupil + highlight
    int pw = (int)(w * c.pupil), ph = (int)(h * c.pupil);
    int px = cx + pgx - pw / 2, py = cy + pgy - ph / 2;
    if (px < x0 + 1) px = x0 + 1;
    if (px + pw > x0 + w - 1) px = x0 + w - 1 - pw;
    if (py < y0 + 1) py = y0 + 1;
    if (py + ph > y0 + h - 1) py = y0 + h - 1 - ph;
    u8g2.setDrawColor(0);
    u8g2.drawRBox(px, py, pw, ph, max(2, pw / 3));
    if (pw > 8) {
      u8g2.setDrawColor(1);
      u8g2.drawDisc(px + pw - 4, py + 4, 2);
    }
  }

  // lids are drawn in black on top of the white eye
  u8g2.setDrawColor(0);
  if (c.lidTop[i] > 0.5f) u8g2.drawBox(x0 - 1, y0 - 1, w + 2, (int)c.lidTop[i] + 1);
  float sl = c.slant[i];
  if (sl > 0.5f) {                                       // angry: inner corner lowered
    if (i == 0) u8g2.drawTriangle(x0 - 1, y0 - 1, x0 + w + 1, y0 - 1, x0 + w + 1, y0 + (int)sl);
    else        u8g2.drawTriangle(x0 - 1, y0 - 1, x0 + w + 1, y0 - 1, x0 - 1,     y0 + (int)sl);
  } else if (sl < -0.5f) {                               // sad: outer corner lowered
    int a = (int)(-sl);
    if (i == 0) u8g2.drawTriangle(x0 - 1, y0 - 1, x0 + w + 1, y0 - 1, x0 - 1,     y0 + a);
    else        u8g2.drawTriangle(x0 - 1, y0 - 1, x0 + w + 1, y0 - 1, x0 + w + 1, y0 + a);
  }
  if (c.lidBottom > 0.5f) {                              // cheeks push up: ^ ^
    int R = (int)(w * 0.8f);
    u8g2.drawDisc(cx, y0 + h + R - (int)c.lidBottom, R);
  }
  u8g2.setDrawColor(1);
}

// ---------------------------------------------------------------
// Mouth
// ---------------------------------------------------------------
static void drawSmileLine(int mx, int my, int hw, float curve, float skew) {
  int px = mx - hw, py = my;
  for (int x = -hw; x <= hw; x += 2) {
    float u = (float)x / (float)(hw > 0 ? hw : 1);
    int y = my + (int)(curve * 6.0f * (1.0f - u * u) - skew * u);
    u8g2.drawLine(px, py, mx + x, y);
    u8g2.drawLine(px, py + 1, mx + x, y + 1);
    px = mx + x; py = y;
  }
}

static void drawMouth(const Targets& c, int ox, int oy, unsigned long t) {
  int mx = 64 + ox, my = MOUTH_Y + oy;
  int hw = (int)(c.mw / 2);
  u8g2.setDrawColor(1);

  switch (c.ms) {
    case MS_NONE: break;
    case MS_CURVE: {
      int open = (int)c.mopen;
      if (open >= 2) {
        if (c.mfill) {                                   // open smile  (D shape)
          u8g2.drawFilledEllipse(mx, my, hw, open);
          u8g2.setDrawColor(0);
          u8g2.drawBox(mx - hw - 1, my - open - 1, 2 * hw + 3, open + 1);
          u8g2.setDrawColor(1);
          u8g2.drawHLine(mx - hw, my, 2 * hw + 1);
        } else {
          u8g2.drawEllipse(mx, my, hw, open);
        }
      } else {
        drawSmileLine(mx, my, hw, c.curve, 0);
      }
      break;
    }
    case MS_SMIRK: drawSmileLine(mx, my, hw, c.curve * 0.7f, 3.0f); break;
    case MS_TONGUE: {
      drawSmileLine(mx, my, hw, c.curve, 0);
      int tx = mx + hw / 3;
      u8g2.drawRBox(tx - 4, my + 2, 9, 9, 4);            // tongue hanging out
      u8g2.setDrawColor(0); u8g2.drawVLine(tx, my + 4, 5); u8g2.setDrawColor(1);
      break;
    }
    case MS_CAT: {                                        // w  (cat mouth)
      int r = hw / 2; if (r < 3) r = 3;
      for (int half = 0; half < 2; half++) {
        int cxm = mx + (half == 0 ? -r : r);
        float px = (float)(cxm + r), py = (float)my;
        for (float a = 0; a <= 3.1416f; a += 0.3f) {
          float x = cxm + cosf(a) * r, y = my + sinf(a) * (r * 0.8f);
          u8g2.drawLine((int)px, (int)py, (int)x, (int)y);
          u8g2.drawLine((int)px, (int)py + 1, (int)x, (int)y + 1);
          px = x; py = y;
        }
      }
      break;
    }
    case MS_GRIT:  drawMouthGrit(mx, my, hw & ~1, c.curve); break;
    case MS_SNARL: drawMouthSnarl(mx, my, hw, c.curve); break;
    case MS_TEETH: {                                      // clenched teeth
      int hh = 5;
      u8g2.drawRFrame(mx - hw, my - hh, 2 * hw + 1, 2 * hh + 1, 2);
      u8g2.drawHLine(mx - hw, my, 2 * hw + 1);
      for (int x = -hw + 4; x < hw; x += 4) u8g2.drawVLine(mx + x, my - hh, 2 * hh + 1);
      break;
    }
    case MS_ZIGZAG: {
      int px = mx - hw, py = my;
      int k = 0;
      for (int x = -hw; x <= hw; x += 3, k++) {
        float u = (float)x / (float)(hw > 0 ? hw : 1);
        int y = my + (int)(c.curve * 5.0f * (1.0f - u * u)) + ((k & 1) ? 2 : -2);
        u8g2.drawLine(px, py, mx + x, y);
        px = mx + x; py = y;
      }
      break;
    }
    case MS_WAVY: {
      int px = mx - hw, py = my;
      for (int x = -hw; x <= hw; x += 2) {
        int y = my + (int)(2.5f * sinf(x * 0.6f + t * 0.012f));
        u8g2.drawLine(px, py, mx + x, y);
        px = mx + x; py = y;
      }
      break;
    }
    case MS_DOTS: {
      int n = 1 + (int)((t / 350) % 3);
      for (int i = 0; i < n; i++) u8g2.drawDisc(mx - 12 + i * 12, my, 3);
      break;
    }
    case MS_BARS: {
      for (int i = 0; i < 13; i++) {
        int idx = abs(i - 6) > 6 ? 6 : abs(i - 6);
        int h = bars[idx];
        u8g2.drawRBox(mx - 50 + i * 8, 62 - h + oy, 4, h, 1);
      }
      break;
    }
    case MS_WAVE: {                                       // oscilloscope line that follows the voice
      float amp = 2.0f + audioSmooth * 9.0f;
      int px = 8, py = 56 + oy;
      for (int x = 8; x <= 120; x += 3) {
        int y = 56 + oy + (int)(sinf(x * 0.33f + t * 0.02f) * amp * (0.35f + 0.65f * sinf(x * 0.07f + t * 0.004f)));
        u8g2.drawLine(px, py, x, y);
        px = x; py = y;
      }
      break;
    }
    case MS_CIRCLES: {                                    // pulsing sound rings
      int base = 3 + (int)(audioSmooth * 8.0f);
      for (int k = 0; k < 3; k++) {
        float p = fmodf(t / 700.0f + k / 3.0f, 1.0f);
        u8g2.drawCircle(64 + ox, 56 + oy, base + (int)(p * 14));
      }
      u8g2.drawDisc(64 + ox, 56 + oy, 2 + (int)(audioSmooth * 3.0f));
      break;
    }
    case MS_EQ: {                                         // little equalizer
      for (int i = 0; i < 17; i++) {
        int hv = 1 + (int)audHist[(audHistPos + i) & 15] / 2;
        if (hv > 9) hv = 9;
        int x = mx - 48 + i * 6;
        u8g2.drawRBox(x, 56 + oy - hv, 3, hv * 2 + 1, 1);
      }
      break;
    }
    case MS_ROBOT: {                                      // robot speaker-grille mouth
      int hh = 2 + (int)(c.mopen * 7.0f);
      u8g2.drawFrame(mx - hw, my - hh, 2 * hw + 1, 2 * hh + 1);
      for (int x = -hw + 5; x < hw; x += 5) u8g2.drawVLine(mx + x, my - hh + 1, 2 * hh - 1);
      break;
    }
    case MS_AUDOTS: {
      for (int i = 0; i < 11; i++) {
        int rr = 1 + (int)audHist[(audHistPos + i + 3) & 15] / 4;
        if (rr > 4) rr = 4;
        u8g2.drawDisc(mx - 40 + i * 8, 56 + oy, rr);
      }
      break;
    }
  }
}

// ---------------------------------------------------------------
// Props and effects drawn on top of the face (per state + variant)
// ---------------------------------------------------------------
static void tearStreams(unsigned long t, float speed) {
  for (int e = 0; e < 2; e++)
    for (int k = 0; k < 3; k++) {
      float p = fmodf(t * speed / 650.0f + k / 3.0f + e * 0.17f, 1.0f);
      int x = (int)EYE_CX[e] + (e == 0 ? -7 : 7);
      int y = 44 + (int)(p * 19);
      u8g2.drawDisc(x, y, p < 0.75f ? 2 : 1);
    }
}

static void extrasAngry(uint8_t v, unsigned long t) {
  switch (v) {
    case 0:
      if (t > 300 && t < 2000) {                         // pulsing anger mark  (#)
        int cx = 113, cy = 8, g = 2 + ((t / 150) & 1);
        u8g2.drawLine(cx - g, cy - 6, cx - g, cy - 2); u8g2.drawLine(cx - g, cy + 2, cx - g, cy + 6);
        u8g2.drawLine(cx + g, cy - 6, cx + g, cy - 2); u8g2.drawLine(cx + g, cy + 2, cx + g, cy + 6);
        u8g2.drawLine(cx - 6, cy - g, cx - 2, cy - g); u8g2.drawLine(cx + 2, cy - g, cx + 6, cy - g);
        u8g2.drawLine(cx - 6, cy + g, cx - 2, cy + g); u8g2.drawLine(cx + 2, cy + g, cx + 6, cy + g);
      }
      break;
    case 1:                                              // CRICKET BAT: backlift, ball bowled in, cover drive, WHACK
      extrasAngryBat(t);
      break;
    case 2:                                              // steam puffs from both sides of the head
      if (t < 2500) for (int side = 0; side < 2; side++)
        for (int k = 0; k < 3; k++) {
          float p = fmodf(t / 800.0f + k / 3.0f + side * 0.5f, 1.0f);
          int x = (side ? 116 : 12) + (int)(sinf(p * 8 + k) * 4);
          int y = 30 - (int)(p * 28);
          u8g2.drawCircle(x, y, 2 + (int)(p * 5));
        }
      break;
    case 3:                                              // flames
      if (t < 2400) for (int i = 0; i < 9; i++) {
        int x = 4 + i * 15;
        int h = 5 + (int)(9.0f * tri01(t / 210.0f + i * 0.37f));
        u8g2.drawTriangle(x - 6, 12, x + 6, 12, x + ((i & 1) ? -2 : 2), 12 - h);
      }
      break;
    default: {                                           // PUNCH: a fist flies at the screen
      if (t < 800) {
        drawFist(112 + (int)(((t / 60) & 1) ? 1 : 0), 56, 10, 9);
      } else if (t < 1150) {
        float k = (t - 800) / 350.0f;
        int s = 10 + (int)(k * k * 44);
        drawFist(112 - (int)(k * 48), 56 - (int)(k * 24), s, s * 9 / 10);
      } else if (t < 1650) {
        drawFist(64, 32, 54 - (int)((t - 1150) / 12), 48 - (int)((t - 1150) / 14));
        if (t < 1250) { u8g2.setDrawColor(2); u8g2.drawBox(0, 0, 128, 64); u8g2.setDrawColor(1); }
        for (int a = 0; a < 6; a++) {
          float aa = a * 1.0472f + 0.2f; int r = 26 + (int)((t - 1150) / 20);
          u8g2.drawLine(64 + (int)(cosf(aa) * r * 1.5f), 32 + (int)(sinf(aa) * r), 64 + (int)(cosf(aa) * (r + 8) * 1.5f), 32 + (int)(sinf(aa) * (r + 8)));
        }
      } else if (t < 2100) {
        float k = (t - 1650) / 450.0f;
        drawFist(64 + (int)(k * 48), 32 + (int)(k * 24), 20 - (int)(k * 10), 18 - (int)(k * 9));
      }
      break;
    }
  }
}

static void extrasHappyLike(FaceState s, uint8_t v, unsigned long t) {
  if (s == FACE_HAPPY) {
    switch (v) {
      case 1: for (int i = 0; i < 4; i++) { if (((t / 120 + i) % 3) == 0) continue; static const int8_t sx[4] = {10, 118, 14, 114}, sy[4] = {10, 12, 46, 48}; sparkle(sx[i], sy[i]); } break;
      case 2: for (int i = 0; i < 3; i++) { float p = fmodf(t / 1400.0f + i / 3.0f, 1.0f); noteSym((i & 1) ? 14 + (int)(sinf(p * 7 + i) * 5) : 112 + (int)(sinf(p * 7 + i) * 5), 54 - (int)(p * 44)); } break;
      case 3: if ((t / 200) & 1) { bigSparkle(14, 12, 4); bigSparkle(114, 46, 3); } else { bigSparkle(114, 12, 4); bigSparkle(14, 46, 3); } break;
      case 4:
        for (int i = 0; i < 18; i++) {
          float h1 = hash01(i * 7 + 1), h2 = hash01(i * 13 + 5);
          int x = (int)(h1 * 126) + (int)(sinf(t / 300.0f + i) * 2);
          int y = (int)fmodf(t * (0.03f + 0.04f * h2) + h2 * 64.0f, 64.0f);
          if (i % 3 == 0) u8g2.drawBox(x, y, 2, 2); else if (i % 3 == 1) u8g2.drawLine(x, y, x + 2, y + 2); else u8g2.drawPixel(x, y);
        }
        break;
      default: break;
    }
  } else if (s == FACE_EXCITED) {
    switch (v) {
      case 0: case 1: for (int i = 0; i < 4; i++) { if (((t / 120 + i) % 3) == 0) continue; static const int8_t sx[4] = {10, 118, 14, 114}, sy[4] = {10, 12, 46, 48}; sparkle(sx[i], sy[i]); } break;
      case 2: if ((t / 120) & 1) { u8g2.setFont(u8g2_font_helvB12_tr); u8g2.drawStr(2, 16, "!"); u8g2.drawStr(116, 16, "!"); } break;
      case 3: for (int i = 0; i < 4; i++) { float a = t / 260.0f + i * 1.5708f; u8g2.drawDisc(64 + (int)(cosf(a) * 58), 30 + (int)(sinf(a) * 25), 2); } break;
      default:
        for (int b = 0; b < 2; b++) {
          unsigned long tt = (t + b * 450) % 900; int r = 2 + (int)(tt / 70);
          int cx = b ? 112 : 16, cy = b ? 14 : 18;
          if (tt < 800) for (int a = 0; a < 8; a++) { float aa = a * 0.7854f; u8g2.drawLine(cx + (int)(cosf(aa) * r), cy + (int)(sinf(aa) * r), cx + (int)(cosf(aa) * (r + 3)), cy + (int)(sinf(aa) * (r + 3))); }
        }
        break;
    }
  }
}

static void extrasSurprisedConfused(FaceState s, uint8_t v, unsigned long t) {
  if (s == FACE_SURPRISED) {
    switch (v) {
      case 0: if (t > 150) { u8g2.setFont(u8g2_font_6x10_tr); u8g2.drawStr(113, 14, "!"); } break;
      case 1: if (t > 90 && ((t / 70) & 1) == 0) { u8g2.setFont(u8g2_font_helvB12_tr); u8g2.drawStr(3, 20, "!"); u8g2.drawStr(116, 20, "!"); } break;
      case 2:
        for (int k = -1; k <= 1; k++) {
          u8g2.drawLine(50, 53 + k * 5, 43, 53 + k * 8); u8g2.drawLine(78, 53 + k * 5, 85, 53 + k * 8);
        }
        break;
      case 3:
        if (t > 150) for (int e = 0; e < 2; e++) for (int k = -2; k <= 2; k++) {
          float a = (e == 0 ? 3.1416f : 0.0f) + k * 0.42f; int cx = (int)EYE_CX[e]; int r1 = 21, r2 = 26 + (int)(2 * sinf(t / 60.0f));
          u8g2.drawLine(cx + (int)(cosf(a) * r1), 27 + (int)(sinf(a) * r1), cx + (int)(cosf(a) * r2), 27 + (int)(sinf(a) * r2));
        }
        break;
      default:
        if ((t > 500 && t < 800) || (t > 1250 && t < 1900)) { u8g2.setFont(u8g2_font_helvB12_tr); u8g2.drawStr(114, 16, "!"); }
        break;
    }
  } else if (s == FACE_CONFUSED) {
    switch (v) {
      case 0: if ((t / 500) & 1) { u8g2.setFont(u8g2_font_6x10_tr); u8g2.drawStr(113, 12, "?"); } break;
      case 1:
        u8g2.setFont(u8g2_font_6x10_tr);
        for (int i = 0; i < 3; i++) { float p = fmodf(t / 1200.0f + i / 3.0f, 1.0f); int qx = 26 + i * 34 + (int)(sinf(p * 6 + i) * 3), qy = 40 - (int)(p * 32); u8g2.setDrawColor(0); u8g2.drawBox(qx - 1, qy - 9, 8, 11); u8g2.setDrawColor(1); u8g2.drawStr(qx, qy, "?"); }
        break;
      case 2: if ((t / 400) & 1) { u8g2.setFont(u8g2_font_helvB12_tr); u8g2.drawStr(110, 18, "?"); } break;
      case 3: for (int i = 0; i < 3; i++) if (((t / 300) % 4) > i) u8g2.drawDisc(100 + i * 7, 8, 2); break;
      default:
        if ((t / 250) & 1) { u8g2.setFont(u8g2_font_5x7_tr); u8g2.drawStr(2, 8, "ERR?"); }
        u8g2.setDrawColor(2);
        for (int k = 0; k < 3; k++) if (random(0, 3) == 0) u8g2.drawHLine(random(0, 90), random(0, 64), random(10, 38));
        u8g2.setDrawColor(1);
        break;
    }
  }
}

static void extrasSadLove(FaceState s, uint8_t v, unsigned long t) {
  if (s == FACE_SAD) {
    switch (v) {
      case 0: { float p = fmodf(t / 1700.0f, 1.0f); int y = 40 + (int)(p * 16); u8g2.drawDisc(48, y, 2); u8g2.drawLine(48, y - 4, 48, y - 2); break; }
      case 1:
        cloudShape(34, 0, 60);
        for (int i = 0; i < 9; i++) { float h2 = hash01(i * 11 + 3); int x = 40 + i * 6; int y = 14 + (int)fmodf(t * (0.05f + 0.04f * h2) + h2 * 50.0f, 48.0f); u8g2.drawLine(x, y, x - 1, y + 3); }
        break;
      case 2: for (int i = 0; i < 3; i++) u8g2.drawDisc(100 + i * 7, 10 + (int)(2 * sinf(t / 300.0f + i)), 2); break;
      case 3: tearStreams(t, 1.4f); break;
      default: heartShape(112, 12, 0.9f); u8g2.setDrawColor(0); u8g2.drawLine(112, 2, 110, 8); u8g2.drawLine(110, 8, 114, 12); u8g2.drawLine(114, 12, 111, 19); u8g2.setDrawColor(1); break;
    }
  } else if (s == FACE_LOVE) {
    switch (v) {
      case 0: for (int i = 0; i < 3; i++) { float p = fmodf(t / 1800.0f + i / 3.0f, 1.0f); heartShape(64 + (int)(sinf(p * 9 + i * 2) * 4), 36 - (int)(p * 34), 0.55f); } break;
      case 1: { float ph = fmodf((float)t, 900.0f); if (ph < 420) for (int i = 0; i < 4; i++) { float a = i * 1.57f + 0.7f; int r = 22 + (int)(ph / 14); heartShape(64 + (int)(cosf(a) * r * 1.8f), 30 + (int)(sinf(a) * r * 0.9f), 0.45f); } break; }
      case 2: if (t > 300 && t < 1700) for (int i = 0; i < 2; i++) { float p = fmodf((t - 300) / 700.0f + i * 0.5f, 1.0f); heartShape(72 + (int)(p * 48), 52 - (int)(p * 34), 0.5f + p * 0.4f); } break;
      case 3: for (int i = 0; i < 4; i++) { float a = t / 500.0f + i * 1.5708f; heartShape(64 + (int)(cosf(a) * 56), 30 + (int)(sinf(a) * 24), 0.5f); } break;
      default:                                                  // a rose
        u8g2.drawLine(110, 63, 108, 52); u8g2.drawLine(111, 63, 109, 52);
        u8g2.drawDisc(108, 48, 5); u8g2.setDrawColor(0); u8g2.drawCircle(108, 48, 2); u8g2.drawPixel(106, 46); u8g2.setDrawColor(1);
        u8g2.drawTriangle(110, 58, 117, 54, 112, 61);
        break;
    }
  }
}

static void extrasSuspiciousSleepy(FaceState s, uint8_t v, unsigned long t) {
  if (s == FACE_SUSPICIOUS) {
    switch (v) {
      case 1: {                                                   // magnifying glass
        int x = 64 + (int)(sinf(t / 650.0f) * 30);
        u8g2.setDrawColor(0); u8g2.drawCircle(x, 28, 14); u8g2.drawCircle(x, 28, 13); thickLine(x + 10, 38, x + 21, 49);
        u8g2.setDrawColor(1); u8g2.drawCircle(x, 28, 12); u8g2.drawCircle(x, 28, 11); thickLine(x + 9, 37, x + 19, 47);
        break;
      }
      case 2: u8g2.setFont(u8g2_font_5x7_tr); if (t > 400) u8g2.drawStr(96, 8, "hmph"); break;
      case 3:                                                     // the wall
        u8g2.setDrawColor(0); u8g2.drawBox(0, 47, 128, 17); u8g2.setDrawColor(1); u8g2.drawHLine(0, 47, 128); u8g2.drawHLine(0, 48, 128);
        for (int x = 4; x < 128; x += 16) { u8g2.drawVLine(x, 52, 5); u8g2.drawVLine(x + 8, 59, 5); }
        u8g2.drawHLine(0, 57, 128);
        break;
      case 4: u8g2.drawFilledEllipse(55, 50, 9, 3); u8g2.drawFilledEllipse(73, 50, 9, 3); u8g2.drawBox(61, 46, 6, 4); u8g2.drawLine(46, 49, 42, 46); u8g2.drawLine(82, 49, 86, 46); break;
      default: break;
    }
  } else if (s == FACE_SLEEPY) {
    switch (v) {
      case 0: { float p = fmodf(t / 2400.0f, 1.0f); u8g2.setFont(u8g2_font_5x7_tr); u8g2.drawStr(104 + (int)(p * 8), 30 - (int)(p * 18), "z"); break; }
      case 2: if (t > 1700 && t < 2400) { u8g2.setFont(u8g2_font_helvB12_tr); u8g2.drawStr(113, 16, "!"); } break;
      case 3: {
        int dy = (((int)(t / 900)) % 2 == 1) ? -5 : 0;
        u8g2.setDrawColor(1); u8g2.drawRBox(100, 46 + dy, 16, 14, 3); u8g2.drawCircle(118, 52 + dy, 3);
        u8g2.setDrawColor(0); u8g2.drawHLine(102, 49 + dy, 12); u8g2.setDrawColor(1);
        for (int k = 0; k < 2; k++) { int x = 104 + k * 7; for (int j = 0; j < 3; j++) u8g2.drawPixel(x + (int)(sinf(t / 200.0f + k + j) * 1.5f), 44 + dy - j * 3); }
        break;
      }
      case 4: drawZs(t + 800, 106, 30); break;
      default: break;
    }
  }
}

static void extrasSleeping(uint8_t v, unsigned long t, unsigned long now) {
  const unsigned long ph = t % 3600UL;
  switch (v) {
    case 0: drawZs(now, 106, 26); break;
    case 1: {                                                    // snot bubble
      int r = 0;
      if (ph >= 900 && ph < 2300) r = 2 + (int)(8.0f * (ph - 900) / 1400.0f);
      else if (ph < 900) r = 2 + (int)(7.0f * (1.0f - ph / 900.0f));
      if (ph >= 2300 && ph < 2450) { for (int a = 0; a < 6; a++) { float aa = a * 1.047f; u8g2.drawLine(80 + (int)(cosf(aa) * 10), 46 + (int)(sinf(aa) * 10), 80 + (int)(cosf(aa) * 14), 46 + (int)(sinf(aa) * 14)); } }
      else { u8g2.drawCircle(80, 46, r); if (r > 5) u8g2.drawPixel(78, 44); }
      u8g2.setFont(u8g2_font_4x6_tr); u8g2.drawStr(106, 14, "z");
      break;
    }
    case 2:                                                      // moon and stars
      u8g2.drawDisc(14, 13, 9); u8g2.setDrawColor(0); u8g2.drawDisc(19, 10, 8); u8g2.setDrawColor(1);
      for (int i = 0; i < 5; i++) if (((t / 400 + i) % 4) != 0) { static const int8_t sx[5] = {34, 116, 122, 8, 104}, sy[5] = {6, 8, 44, 40, 58}; sparkle(sx[i], sy[i]); }
      drawZs(now, 108, 30);
      break;
    case 3: {                                                    // dream bubble
      u8g2.drawCircle(116, 12, 10); u8g2.drawDisc(105, 26, 2); u8g2.drawDisc(101, 32, 1);
      switch ((t / 1800) % 4) {
        case 0: heartShape(116, 11, 0.8f); break;
        case 1: starShape(116, 12, 7, t / 400.0f); break;
        case 2: noteSym(114, 16); break;
        default: u8g2.drawFilledEllipse(114, 12, 5, 3); u8g2.drawTriangle(118, 12, 124, 8, 124, 16); break;
      }
      break;
    }
    default: {                                                   // drool + sleep talking
      float p = fmodf(t / 1800.0f, 1.0f);
      int y = 55 + (int)(p * 8);
      u8g2.drawDisc(70, y, p < 0.8f ? 2 : 1);
      if (ph >= 900 && ph < 2300) { u8g2.drawLine(84, 47, 88, 45); u8g2.drawLine(84, 52, 90, 52); u8g2.drawLine(84, 57, 88, 59); }
      u8g2.setFont(u8g2_font_6x10_tr); u8g2.drawStr(100, 18 - (int)(2 * sinf(t / 500.0f)), "Z");
      break;
    }
  }
}

static void extrasWake(uint8_t v, unsigned long t) {
  switch (v) {
    case 1:                                                      // alarm clock
      if (t < 2400) {
        int sx = (t < 1160) ? (((t / 40) & 1) ? 1 : -1) : 0;
        int cx = 112 + sx, cy = 14;
        u8g2.drawCircle(cx, cy, 8); u8g2.drawDisc(cx - 6, cy - 9, 3); u8g2.drawDisc(cx + 6, cy - 9, 3);
        u8g2.drawLine(cx, cy, cx, cy - 5); u8g2.drawLine(cx, cy, cx + 3, cy + 1);
        u8g2.drawLine(cx - 6, cy + 8, cx - 8, cy + 11); u8g2.drawLine(cx + 6, cy + 8, cx + 8, cy + 11);
        if (t < 1160 && ((t / 80) & 1)) { u8g2.drawLine(cx - 12, cy - 4, cx - 15, cy - 7); u8g2.drawLine(cx - 13, cy + 1, cx - 17, cy + 1); u8g2.drawLine(cx + 12, cy - 4, cx + 15, cy - 7); u8g2.drawLine(cx + 13, cy + 1, cx + 17, cy + 1); }
      }
      if (t >= 1160 && t < 1450) { u8g2.setFont(u8g2_font_helvB12_tr); u8g2.drawStr(3, 20, "!"); u8g2.drawStr(60, 12, "!"); }
      break;
    case 2:                                                      // boot-up screen
      if (t < 1900) {
        u8g2.setFont(u8g2_font_5x7_tr); u8g2.drawStr(34, 14, "MAC OS v13");
        u8g2.drawFrame(24, 40, 80, 8);
        int steps = (int)(t / 237); if (steps > 8) steps = 8;
        u8g2.drawBox(26, 42, steps * 9 + (steps ? 0 : 0), 4);
        u8g2.drawStr(34, 60, (t / 300) & 1 ? "LOADING.." : "LOADING...");
      } else if (t > 2300 && t < 3100) { bigSparkle(18, 14, 4); bigSparkle(110, 46, 3); }
      break;
    case 3:                                                      // stretching
      if (t > 300 && t < 2100) {
        u8g2.setFont(u8g2_font_5x7_tr); if ((t / 250) & 1) u8g2.drawStr(46, 8, "aaah~");
        u8g2.drawLine(4, 8, 12, 0); u8g2.drawLine(124, 8, 116, 0); u8g2.drawLine(2, 20, 8, 20); u8g2.drawLine(126, 20, 120, 20);
      } else if (t > 2500 && t < 3300) bigSparkle(112, 12, 4);
      break;
    case 4: {                                                    // sunrise + birds
      float k = clampf(t / 2400.0f, 0, 1);
      int sy = 70 - (int)(k * 24);
      u8g2.setDrawColor(2);
      u8g2.drawDisc(12, sy, 8);
      for (int a = 0; a < 8; a++) { float aa = a * 0.7854f + t / 900.0f; u8g2.drawLine(12 + (int)(cosf(aa) * 11), sy + (int)(sinf(aa) * 11), 12 + (int)(cosf(aa) * 15), sy + (int)(sinf(aa) * 15)); }
      u8g2.setDrawColor(1);
      for (int b = 0; b < 2; b++) {
        int x = (int)fmodf(t * 0.05f + b * 60, 150.0f) - 10, y = 8 + b * 9 + (int)(sinf(t / 300.0f + b) * 2);
        int up = ((t / 140 + b) & 1) ? -2 : 2;
        u8g2.drawLine(x, y, x + 3, y + up); u8g2.drawLine(x + 3, y + up, x + 6, y);
      }
      break;
    }
    default: break;
  }
}

static void extrasDizzyHurt(FaceState s, uint8_t v, unsigned long t) {
  if (s == FACE_DIZZY) {
    switch (v) {
      case 0: for (int i = 0; i < 3; i++) { float a = t * 0.008f + i * 2.09f; sparkle(64 + (int)(cosf(a) * 24), 5 + (int)(sinf(a) * 3)); } break;
      case 1: for (int i = 0; i < 5; i++) { float a = t * 0.009f + i * 1.2566f; starShape(64 + (int)(cosf(a) * 32), 5 + (int)(sinf(a) * 4), 3, a); } break;
      case 2: for (int i = 0; i < 6; i++) { float a = t * 0.012f + i * 1.0472f; int r = 20 + i * 5; u8g2.drawDisc(64 + (int)(cosf(a) * r * 1.5f), 30 + (int)(sinf(a) * r * 0.6f), 1 + (i & 1)); } break;
      case 3: if ((t > 500 && t < 900) || (t > 1150 && t < 1550)) { u8g2.setFont(u8g2_font_6x10_tr); u8g2.drawStr(96, 10, "hic!"); } break;
      default: for (int i = 0; i < 3; i++) { float a = t * 0.01f + i * 2.09f; starShape(64 + (int)(cosf(a) * 20), 6 + (int)(sinf(a) * 3), 3, a); } u8g2.drawDisc(108, 12 + (int)((t / 100) % 14), 2); break;
    }
  } else {
    switch (v) {
      case 0:
        if (t < 350) { for (int k = 0; k < 5; k++) { float a = 0.2f + k * 0.35f; u8g2.drawLine(12 + (int)(cosf(a) * 5), 12 + (int)(sinf(a) * 5), 12 + (int)(cosf(a) * 11), 12 + (int)(sinf(a) * 11)); } }
        else { float p = fmodf(t / 1400.0f, 1.0f); int y = 40 + (int)(p * 16); u8g2.drawDisc(48, y, 2); u8g2.drawDisc(80, y, 2); }
        break;
      case 1:
        if (t > 350) {                                           // plaster across the eye
          u8g2.setDrawColor(0); for (int k = -4; k <= 4; k++) u8g2.drawLine(84, 8 + k, 108, 22 + k);
          u8g2.setDrawColor(1); for (int k = -3; k <= 3; k++) u8g2.drawLine(85, 9 + k, 107, 21 + k);
          u8g2.setDrawColor(0); for (int k = 0; k < 3; k++) u8g2.drawPixel(93 + k * 4, 13 + k * 2); u8g2.drawLine(96, 12, 99, 18); u8g2.setDrawColor(1);
        }
        break;
      case 2: for (int i = 0; i < 3; i++) { float a = t * 0.012f + i * 2.09f; starShape(64 + (int)(cosf(a) * 22), 6 + (int)(sinf(a) * 3), 3, a); } if (t < 300) { for (int k = 0; k < 6; k++) { float a = k * 1.047f; u8g2.drawLine(64 + (int)(cosf(a) * 12), 30 + (int)(sinf(a) * 8), 64 + (int)(cosf(a) * 20), 30 + (int)(sinf(a) * 14)); } } break;
      case 3:
        if (t < 350) { bigSparkle(14, 12, 6); u8g2.drawLine(112, 6, 118, 14); u8g2.drawLine(118, 14, 112, 18); }
        else { for (int k = 0; k < 4; k++) u8g2.drawPixel(96 + k * 3, 46 + (k & 1) * 2); }
        break;
      default:
        if (t > 300) for (int e = 0; e < 2; e++) for (int k = 0; k < 4; k++) {
          float p = fmodf(t / 600.0f + k / 4.0f, 1.0f); int dir = e == 0 ? -1 : 1;
          u8g2.drawDisc((int)EYE_CX[e] + dir * (8 + (int)(p * 26)), 36 - (int)(16 * p) + (int)(40 * p * p), p < 0.7f ? 2 : 1);
        }
        break;
    }
  }
}

static void extrasFun(FaceState s, uint8_t v, unsigned long t) {
  switch (s) {
    case FACE_WINK:
      switch (v) {
        case 0: if (t > 300 && ((t / 150) & 1) == 0) sparkle(112, 9); break;
        case 2: if (t > 280 && t < 750 && ((t / 100) & 1) == 0) sparkle(112, 9); if (t > 950 && t < 1450 && ((t / 100) & 1) == 0) sparkle(16, 9); break;
        case 3: if (t > 300) { float p = clampf((t - 300) / 1100.0f, 0, 1); heartShape(102 + (int)(p * 20), 26 - (int)(p * 20), 0.4f + p * 0.7f); } break;
        case 4: if (t > 300) { bigSparkle(112, 12, 3 + (int)(3 * tri01(t / 500.0f))); bigSparkle(24, 46, 3); } break;
        default: break;
      }
      break;
    case FACE_LAUGHING:
      switch (v) {
        case 0: u8g2.setFont(u8g2_font_6x10_tr); if ((t / 220) & 1) u8g2.drawStr(2, 10, "ha!"); else u8g2.drawStr(104, 10, "ha!"); break;
        case 1: case 4:
          for (int e = 0; e < 2; e++) for (int k = 0; k < 3; k++) {
            float p = fmodf(t / 500.0f + k / 3.0f, 1.0f); int dir = e == 0 ? -1 : 1;
            u8g2.drawDisc((int)EYE_CX[e] + dir * (14 + (int)(p * 18)), 34 - (int)(p * 14) + (int)(p * p * 28), 1 + (p < 0.5f));
          }
          if (v == 4) { u8g2.setFont(u8g2_font_5x7_tr); if ((t / 200) & 1) u8g2.drawStr(54, 8, "hh hh"); }
          break;
        case 2:
          u8g2.drawRBox(50, 49, 28, 12, 4); u8g2.setDrawColor(0); u8g2.drawVLine(57, 50, 5); u8g2.drawVLine(64, 50, 5); u8g2.drawVLine(71, 50, 5); u8g2.setDrawColor(1);
          u8g2.setFont(u8g2_font_5x7_tr); if ((t / 250) & 1) u8g2.drawStr(96, 8, "hehe");
          break;
        default: u8g2.setFont(u8g2_font_5x7_tr); u8g2.drawStr(((t / 380) % 2) ? 70 : 20, 7, "HO HO"); break;
      }
      break;
    case FACE_COOL:
      switch (v) {
        case 0: if (t > 450 && (t / 300) % 8 == 0) sparkle(30, 18); break;
        case 1: case 3: for (int i = 0; i < 2; i++) { float p = fmodf(t / 1300.0f + i * 0.5f, 1.0f); noteSym(v == 1 ? 8 + i * 108 : 84 + i * 14, 56 - (int)(p * 44)); } break;
        case 2: { int gx = (int)fmodf(t / 16.0f, 70.0f) - 10; u8g2.setDrawColor(2); for (int e = 0; e < 2; e++) { int x0 = (int)EYE_CX[e] - 20; if (gx > 3 && gx < 30) { u8g2.drawLine(x0 + gx, 33, x0 + gx + 7, 20); u8g2.drawLine(x0 + gx + 3, 33, x0 + gx + 10, 20); } } u8g2.setDrawColor(1); break; }
        default:
          u8g2.drawDisc(114, 8, 4);
          for (int a = 0; a < 8; a++) { float aa = a * 0.7854f + t / 700.0f; u8g2.drawLine(114 + (int)(cosf(aa) * 6), 8 + (int)(sinf(aa) * 6), 114 + (int)(cosf(aa) * 9), 8 + (int)(sinf(aa) * 9)); }
          for (int x = 0; x < 128; x += 2) u8g2.drawPixel(x, 62 + (int)(sinf(x * 0.25f + t / 250.0f) * 1.5f));
          break;
      }
      break;
    default: break;
  }
}

static void extrasScaredCrying(FaceState s, uint8_t v, unsigned long t) {
  if (s == FACE_SCARED) {
    switch (v) {
      case 0: { float p = fmodf(t / 1300.0f, 1.0f); int x = 110, y = 8 + (int)(p * 22); u8g2.drawDisc(x, y, 2); u8g2.drawTriangle(x - 2, y, x + 2, y, x, y - 5); break; }
      case 1: {                                                  // a ghost floats in
        int gx = 128 - (int)fminf(t / 7.0f, 22.0f) + (int)(sinf(t / 200.0f) * 2), gy = 24 + (int)(sinf(t / 260.0f) * 3);
        u8g2.drawDisc(gx, gy, 8); u8g2.drawBox(gx - 8, gy, 17, 12);
        u8g2.setDrawColor(0); u8g2.drawDisc(gx - 3, gy - 2, 1); u8g2.drawDisc(gx + 3, gy - 2, 1); u8g2.drawDisc(gx, gy + 3, 2);
        for (int k = -1; k <= 1; k++) u8g2.drawDisc(gx + k * 6, gy + 13, 2);
        u8g2.setDrawColor(1);
        break;
      }
      case 2:                                                    // under the blanket
        u8g2.setDrawColor(0); u8g2.drawHLine(0, 45, 128); u8g2.setDrawColor(1); u8g2.drawBox(0, 46, 128, 18);
        u8g2.setDrawColor(0); for (int y = 51; y < 64; y += 8) for (int x = ((y / 8) & 1) ? 6 : 0; x < 128; x += 12) u8g2.drawDisc(x, y, 2);
        u8g2.setDrawColor(1);
        break;
      case 3: u8g2.setFont(u8g2_font_5x7_tr); if ((t / 150) & 1) { u8g2.drawStr(2, 8, "brrr"); u8g2.drawStr(104, 8, "brrr"); } for (int k = 0; k < 3; k++) { int o = ((t / 60) & 1) ? 1 : 0; u8g2.drawLine(4 + o, 22 + k * 8, 8 + o, 26 + k * 8); u8g2.drawLine(124 - o, 22 + k * 8, 120 - o, 26 + k * 8); } break;
      default: for (int k = 0; k < 3; k++) { float p = fmodf(t / 450.0f + k / 3.0f, 1.0f); int d = 6 + (int)(p * 14); u8g2.drawLine(40 - d, 30 + (k - 1) * 8, 36 - d, 30 + (k - 1) * 11); u8g2.drawLine(88 + d, 30 + (k - 1) * 8, 92 + d, 30 + (k - 1) * 11); } break;
    }
  } else {
    switch (v) {
      case 0: case 2: tearStreams(t, 1.0f); break;
      case 1:
        for (int e = 0; e < 2; e++) for (int k = 0; k < 8; k++) {
          float p = fmodf(t / 700.0f + k / 8.0f, 1.0f); int dir = e == 0 ? -1 : 1;
          u8g2.drawDisc((int)EYE_CX[e] + dir * (6 + (int)(p * 22)), 40 + (int)(p * p * 24), p < 0.7f ? 2 : 1);
        }
        break;
      case 3: u8g2.setFont(u8g2_font_5x7_tr); if (fmodf((float)t, 700.0f) > 350) u8g2.drawStr(96, 8, "sniff"); tearStreams(t, 0.8f); break;
      default: {
        int hgt = 2 + (int)(10.0f * clampf(t / 3000.0f, 0, 1));
        for (int x = 0; x < 128; x++) { int yt = 63 - hgt + (int)(sinf(x * 0.2f + t * 0.006f) * 1.3f); u8g2.drawVLine(x, yt, 64 - yt); }
        tearStreams(t, 1.0f);
        break;
      }
    }
  }
}

static void extrasMoods(FaceState s, uint8_t v, unsigned long t) {
  const int ox = (int)roundf(cur.ox), oy = (int)roundf(cur.oy);
  switch (s) {
    case FACE_SHY:
      switch (v) {
        case 0: case 4:
          if (t > 250) for (int e = 0; e < 2; e++) for (int k = 0; k < 3; k++) { int x = (int)EYE_CX[e] - 8 + k * 6 + ox; u8g2.drawLine(x, 49, x + 3, 45); }
          if (v == 4) { u8g2.setFont(u8g2_font_5x7_tr); if ((t / 250) & 1) u8g2.drawStr(96, 8, "hehe"); bigSparkle(14, 10, 3); }
          break;
        case 1:
          for (int e = 0; e < 2; e++) {
            int cx = (int)EYE_CX[e] + ox, cy = 27 + oy;
            u8g2.setDrawColor(0); u8g2.drawBox(cx - 17, cy, 34, 22); u8g2.setDrawColor(1);
            u8g2.drawRBox(cx - 15, cy + 2, 30, 15, 5);
            u8g2.setDrawColor(0); u8g2.drawVLine(cx - 6, cy + 3, 7); u8g2.drawVLine(cx, cy + 3, 7); u8g2.drawVLine(cx + 6, cy + 3, 7); u8g2.setDrawColor(1);
          }
          break;
        case 2:
          for (int e = 0; e < 2; e++) { int cx = (int)EYE_CX[e] + ox; for (int y = 42 + oy; y < 53 + oy; y++) for (int x = cx - 11; x <= cx + 11; x++) { float dx = (x - cx) / 11.0f, dy = (y - 47 - oy) / 5.5f; if (dx * dx + dy * dy < 1.0f && ((x + y) & 1)) u8g2.drawPixel(x, y); } }
          break;
        case 3: u8g2.setDrawColor(0); u8g2.drawBox(0, 0, 14, 64); u8g2.setDrawColor(1); u8g2.drawVLine(14, 0, 64); u8g2.drawVLine(15, 0, 64); for (int y = 6; y < 64; y += 12) u8g2.drawHLine(0, y, 14); break;
        default: break;
      }
      break;
    case FACE_BORED:
      switch (v) {
        case 1: {
          int r = 0;
          if (t > 400 && t < 1700) r = 2 + (int)(13.0f * (t - 400) / 1300.0f);
          if (t >= 1700 && t < 1900) { for (int a = 0; a < 8; a++) { float aa = a * 0.7854f; u8g2.drawLine(64 + (int)(cosf(aa) * 15), 54 + (int)(sinf(aa) * 10), 64 + (int)(cosf(aa) * 20), 54 + (int)(sinf(aa) * 13)); } }
          else if (r > 0) { u8g2.setDrawColor(0); u8g2.drawDisc(64 + ox, 54 + oy, r + 1); u8g2.setDrawColor(1); u8g2.drawCircle(64 + ox, 54 + oy, r); u8g2.drawPixel(64 + ox - r / 2, 54 + oy - r / 2); }
          break;
        }
        case 2: {
          int x = -10 + (int)(t * 0.055f); float rot = t / 110.0f;
          u8g2.drawCircle(x, 56, 6);
          for (int k = 0; k < 3; k++) { float a = rot + k * 1.047f; u8g2.drawLine(x + (int)(cosf(a) * 6), 56 + (int)(sinf(a) * 6), x - (int)(cosf(a) * 6), 56 - (int)(sinf(a) * 6)); }
          for (int k = 0; k < 3; k++) u8g2.drawHLine(x - 14 - k * 4, 60 + k, 4);
          for (int xx = 0; xx < 128; xx += 4) u8g2.drawPixel(xx, 63);
          break;
        }
        case 3: clockIcon(112, 12, 9, t / 60.0f, t / 720.0f); break;
        case 4: if (t > 600 && t < 1900) for (int k = 0; k < 3; k++) { float p = fmodf(t / 450.0f + k / 3.0f, 1.0f); int x = 78 + (int)(p * 14); u8g2.drawLine(x, 50 + k * 4, x + 4, 50 + k * 4); } break;
        default: break;
      }
      break;
    case FACE_MISCHIEVOUS:
      switch (v) {
        case 0: case 1: case 3:
          if (t > 250) { u8g2.drawTriangle(19, 9, 29, 9, 20, 0); u8g2.drawTriangle(109, 9, 99, 9, 108, 0); }
          if (v == 1) { u8g2.setFont(u8g2_font_5x7_tr); if ((t / 160) & 1) u8g2.drawStr(40, 7, "MWAHAHA"); }
          if (v == 3 && t > 300) { u8g2.setFont(u8g2_font_5x7_tr); u8g2.drawStr(98, 62, "pbbt!"); }
          break;
        case 2: bulbShape(112, 10, t > 1200 && ((t / 150) & 1)); break;
        default: {
          u8g2.setDrawColor(1); u8g2.drawBox(58 + ox, 20, 14, 14);                 // band between the eyes
          u8g2.drawLine(122, 18, 127, 10); u8g2.drawLine(122, 22, 127, 28);       // flowing tails
          starShape((int)fmodf(t * 0.08f, 140.0f) - 6, 58, 5, t / 60.0f);
          break;
        }
      }
      break;
    case FACE_CURIOUS:
      switch (v) {
        case 0: u8g2.setFont(u8g2_font_6x10_tr); u8g2.drawStr(3, 11 - (int)((t / 400) & 1), "?"); break;
        case 1: { int x = 20 + (int)(88 * clampf(t / 2400.0f, 0, 1)); u8g2.setDrawColor(0); u8g2.drawCircle(x, 30, 14); u8g2.drawCircle(x, 30, 13); thickLine(x + 10, 40, x + 21, 51); u8g2.setDrawColor(1); u8g2.drawCircle(x, 30, 12); u8g2.drawCircle(x, 30, 11); thickLine(x + 9, 39, x + 19, 49); break; }
        case 2: if ((t / 350) & 1) { u8g2.setFont(u8g2_font_helvB12_tr); u8g2.drawStr(110, 18, "?"); } bigSparkle(14, 12, 3); break;
        case 3: {
          int bx = 64 + (int)(sinf(t / 700.0f) * 50), by = 14 + (int)(sinf(t / 430.0f) * 8);
          int w = 2 + (int)(3 * fabsf(sinf(t / 60.0f)));
          u8g2.setDrawColor(0); u8g2.drawDisc(bx, by, w + 6);
          u8g2.setDrawColor(1);
          u8g2.drawTriangle(bx, by, bx - w - 3, by - 4, bx - w - 3, by + 3); u8g2.drawTriangle(bx, by, bx + w + 3, by - 4, bx + w + 3, by + 3);
          u8g2.drawLine(bx, by - 3, bx, by + 3);
          break;
        }
        default: {
          u8g2.drawVLine(64, 0, 6); if ((t / 300) & 1) u8g2.drawDisc(64, 2, 2); else u8g2.drawCircle(64, 2, 2);
          float p = fmodf(t / 900.0f, 1.0f);
          int rr = 6 + (int)(p * 40); u8g2.setDrawColor(0); u8g2.drawCircle(64, 2, rr + 1); u8g2.drawCircle(64, 2, rr - 1); u8g2.setDrawColor(1); u8g2.drawCircle(64, 2, rr);
          break;
        }
      }
      break;
    default: break;
  }
}

static void extrasThinkSing(FaceState s, uint8_t v, unsigned long t) {
  if (s == FACE_THINKING) {
    switch (v) {
      case 1: for (int i = 0; i < 8; i++) { float a = i * 0.7854f; int r = 1 + (int)((t / 90 + i) % 8) / 3; u8g2.drawDisc(64 + (int)(cosf(a) * 8), 54 + (int)(sinf(a) * 8), r); } break;
      case 2: bulbShape(110, 10, t > 900 && ((t / 170) % 7) > 3); break;
      case 3: gearShape(112, 12, 7, t / 400.0f); gearShape(99, 6, 4, -t / 400.0f); break;
      case 4: u8g2.setFont(u8g2_font_5x7_tr); { int n = 1 + (int)((t / 350) % 3); char b[8] = "hmm"; b[3] = 0; u8g2.drawStr(98, 8, b); for (int i = 0; i < n; i++) u8g2.drawPixel(116 + i * 3, 8); } break;
      default: break;
    }
    return;
  }
  // ---- singing ----
  const int v5 = v % 5;
  micShape(84, 50);
  for (int i = 0; i < 3; i++) {
    float p = fmodf(t / 1700.0f + i / 3.0f, 1.0f);
    int x = 14 + i * 50 + (int)(sinf(p * 7 + i) * 6), y = 44 - (int)(p * 40);
    if (v5 == 2) heartShape(x, y + 4, 0.45f); else noteSym(x, y);
  }
  switch (v5) {
    case 1: u8g2.drawBox(22, 5, 84, 3); u8g2.drawBox(104, 5, 5, 6); u8g2.drawLine(108, 8, 114, 14); u8g2.drawLine(109, 5, 116, 6);
            if ((t / 150) & 1) { u8g2.drawLine(6, 34, 2, 42); u8g2.drawLine(2, 42, 8, 42); u8g2.drawLine(8, 42, 3, 52); } break;
    case 3: if ((t / 200) & 1) bigSparkle(12, 14, 4); else bigSparkle(116, 14, 4); break;
    case 4: u8g2.setFont(u8g2_font_5x7_tr); if ((t / 400) & 1) u8g2.drawStr(2, 62, "yo!"); break;
    default: break;
  }
}

static void drawExtras(FaceState s, uint8_t v, unsigned long t, unsigned long now) {
  u8g2.setDrawColor(1);
  switch (s) {
    case FACE_SLEEPING: extrasSleeping(v, t, now); break;
    case FACE_SLEEPY: case FACE_SUSPICIOUS: extrasSuspiciousSleepy(s, v, t); break;
    case FACE_EXCITED: case FACE_HAPPY: extrasHappyLike(s, v, t); break;
    case FACE_ANGRY: extrasAngry(v, t); break;
    case FACE_SAD: case FACE_LOVE: extrasSadLove(s, v, t); break;
    case FACE_SURPRISED: case FACE_CONFUSED: extrasSurprisedConfused(s, v, t); break;
    case FACE_WAKEUP: extrasWake(v, t); break;
    case FACE_DIZZY: case FACE_HURT: extrasDizzyHurt(s, v, t); break;
    case FACE_WINK: case FACE_LAUGHING: case FACE_COOL: extrasFun(s, v, t); break;
    case FACE_SCARED: case FACE_CRYING: extrasScaredCrying(s, v, t); break;
    case FACE_SHY: case FACE_BORED: case FACE_MISCHIEVOUS: case FACE_CURIOUS: extrasMoods(s, v, t); break;
    case FACE_THINKING: case FACE_SINGING: extrasThinkSing(s, v, t); break;
    default: break;
  }
  u8g2.setDrawColor(1);
}

// ---------------------------------------------------------------
// Main frame
// ---------------------------------------------------------------
static bool blinkAllowed(FaceState s, uint8_t v) {
  switch (s) {
    case FACE_SLEEPING: case FACE_WAKEUP: case FACE_DIZZY: case FACE_HURT:
    case FACE_LOVE: case FACE_SURPRISED: case FACE_WINK: case FACE_LAUGHING: case FACE_COOL:
    case FACE_SCARED: case FACE_SINGING: case FACE_GAME: case FACE_SLEEPY: case FACE_CRYING:
      return false;
    case FACE_SHY: return v != 1;
    default: return true;
  }
}

static float blinkScale(unsigned long now, bool allowed) {
  if (!blinkActive) {
    if (allowed && now >= nextBlinkAt) {
      blinkActive = true; blinkStartAt = now;
      wantDoubleBlink = (random(0, 100) < 18);
    } else return 1.0f;
  }
  float p = (float)(now - blinkStartAt) / 150.0f;
  if (p >= 1.0f) {
    blinkActive = false;
    if (wantDoubleBlink) { wantDoubleBlink = false; nextBlinkAt = now + 130; }
    else nextBlinkAt = now + random(IDLE_BLINK_MIN_MS, IDLE_BLINK_MAX_MS);
    return 1.0f;
  }
  return 1.0f - 0.93f * sinf(p * 3.14159f);
}

void facesUpdate() {
  if (screenMode) return;                                // an Info / Wi-Fi page is on the display
  unsigned long now = millis();
  if (curInit && now - lastFrameAt < FACE_FRAME_MS) return;
  lastFrameAt = now; animFrame++;

  // reactions that flow into each other on their own
  if (currentState == FACE_DIZZY && now - stateStart > 1600) enterState(FACE_ANGRY, pickVariant(FACE_ANGRY));
  if (currentState == FACE_HURT  && now - stateStart > 1000) enterState(FACE_ANGRY, pickVariant(FACE_ANGRY));
  unsigned long t = now - stateStart;

  // audio level: fast attack, slower release
  float in = audioRaw; audioRaw = 0;
  audioSmooth += (in - audioSmooth) * (in > audioSmooth ? 0.75f : 0.30f);
  audHist[audHistPos] = (uint8_t)clampf(audioSmooth * 16.0f, 0, 16);
  audHistPos = (audHistPos + 1) & 15;
  if ((currentState == FACE_LISTENING)) {
    for (int i = 6; i > 0; i--) bars[i] = bars[i - 1];
    float jitter = 0.55f + 0.45f * (random(0, 100) / 100.0f);
    bars[0] = (uint8_t)clampf(2 + audioSmooth * 16.0f * jitter, 2, 16);
  }

  // snoring: one snore per breathing cycle, timed to the open mouth (a different snore for every sleeping animation)
#if SOUND_SNORE
  if (currentState == FACE_SLEEPING) {
    unsigned long key = stateStart + (t / 3600UL) * 3600UL;
    if ((t % 3600UL) >= 900UL && key != lastSnoreKey) { lastSnoreKey = key; soundSnore(curVariant); }
  }
#endif

  // a game takes over the whole display
  if (currentState == FACE_GAME) { gameFrame(curVariant, t); curInit = true; return; }

  // idle eye wander (only chooses a target; never changes the face state)
  if (now >= nextWanderAt) {
    if (random(0, 10) < 4) { wanderX = 0; wanderY = 0; }
    else { wanderX = (float)random(-8, 9); wanderY = (float)random(-4, 4); }
    nextWanderAt = now + random(1600, 4200);
  }

  const bool talking = (currentState == FACE_TALKING);
  FaceState vis = talking ? (validTalkMood(talkMood) ? talkMood : FACE_IDLE) : currentState;
  uint8_t visVar = talking ? talkMoodVar : curVariant;
  Targets T = neutral();
  computeTargets(T, currentState, curVariant, t, now);

  // ---- ease the live face toward the target pose ----
  for (int i = 0; i < 2; i++) {
    springStep(sw[i], T.w[i], 0.22f, 0.60f);
    springStep(sh[i], T.h[i], 0.22f, 0.60f);
  }
  springStep(spx, T.gx, 0.25f, 0.55f);
  springStep(spy, T.gy, 0.25f, 0.55f);

  if (!curInit) { cur = T; curInit = true; for (int i = 0; i < 2; i++) { cur.lidTop[i] = 0; cur.slant[i] = 0; } }
  const float f = 0.30f;
  for (int i = 0; i < 2; i++) {
    cur.lidTop[i] = lerpf(cur.lidTop[i], T.lidTop[i], f);
    cur.slant[i]  = lerpf(cur.slant[i],  T.slant[i],  f);
  }
  cur.lidBottom = lerpf(cur.lidBottom, T.lidBottom, f);
  cur.pupil     = lerpf(cur.pupil,     T.pupil,     f);
  cur.curve     = lerpf(cur.curve,     T.curve,     f);
  cur.mw        = lerpf(cur.mw,        T.mw,        f);
  cur.mopen     = lerpf(cur.mopen,     T.mopen,     (talking || currentState == FACE_SINGING) ? 0.6f : f);
  cur.heart     = T.heart;
  cur.es = T.es; cur.ms = T.ms; cur.mfill = T.mfill;
  cur.ox = T.ox; cur.oy = T.oy;

  float bs = blinkScale(now, blinkAllowed(vis, visVar));
  int ox = (int)roundf(cur.ox), oy = (int)roundf(cur.oy);

  u8g2.clearBuffer();
  for (int i = 0; i < 2; i++)
    drawEye(i, cur, sw[i].x, sh[i].x, bs, ox, oy, (int)roundf(spx.x), (int)roundf(spy.x), t);
  drawMouth(cur, ox, oy, t);
  drawExtras(vis, visVar, t, now);
  u8g2.sendBuffer();
}

// ---------------------------------------------------------------
// Keep animating while the main task is stuck in blocking HTTPS calls.
// Only used while nothing else touches the I2C bus (THINKING phase).
// ---------------------------------------------------------------
#if defined(ARDUINO_ARCH_ESP32)
static volatile bool bgRun = false, bgDone = true;

static void faceTask(void*) {
  while (bgRun) { facesUpdate(); vTaskDelay(pdMS_TO_TICKS(10)); }
  bgDone = true;
  vTaskDelete(NULL);
}

void facesBackgroundStart() {
  if (bgRun || !bgDone) return;
  bgRun = true; bgDone = false;
  if (xTaskCreate(faceTask, "face", 5120, NULL, 1, NULL) != pdPASS) { bgRun = false; bgDone = true; }
}

void facesBackgroundStop() {
  if (!bgRun) return;
  bgRun = false;
  unsigned long t0 = millis();
  while (!bgDone && millis() - t0 < 300) delay(5);
}
#else
void facesBackgroundStart() {}
void facesBackgroundStop() {}
#endif
