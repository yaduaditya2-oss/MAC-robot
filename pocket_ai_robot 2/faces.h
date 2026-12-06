#pragma once
#include <Arduino.h>

// ================================================================
// MAC face engine (Nimo-style spring eyes on a 128x64 SH1106)  -  v13
// Every state is a time-based animation, not a static picture.
// Every expression now has FIVE different animations ("variants"). A random one is
// chosen each time, so MAC never shows the same angry / happy / wake-up twice in a row.
// ================================================================

enum FaceState {
  FACE_IDLE,
  FACE_LISTENING,
  FACE_THINKING,
  FACE_TALKING,
  FACE_HAPPY,
  FACE_EXCITED,
  FACE_LOVE,
  FACE_ANGRY,
  FACE_CONFUSED,
  FACE_SURPRISED,
  FACE_SAD,
  FACE_SUSPICIOUS,
  FACE_SLEEPY,
  FACE_SLEEPING,   // closed eyes + snoring (5 different sleeping animations)
  FACE_WAKEUP,     // 5 different wake-up animations
  FACE_DIZZY,      // chains into ANGRY by itself
  FACE_HURT,       // chains into ANGRY by itself
  // ---- v11: more expressions ----
  FACE_WINK, FACE_LAUGHING, FACE_COOL, FACE_SCARED, FACE_CRYING,
  FACE_SHY, FACE_BORED, FACE_MISCHIEVOUS, FACE_CURIOUS,
  // ---- v13: idle activities ----
  FACE_SINGING,    // holding a microphone and singing a song (variant = song 0..4)
  FACE_GAME,       // playing a game on its own (variant = 0 pong, 1 flappy, 2 mario-style, 3 dino)
  FACE_STATE_COUNT
};

#define FACE_VARIANTS 5

class U8G2;                                // (from U8g2lib.h)
U8G2* facesDisplay();                      // the OLED, shared with screens.cpp
void facesSetScreenMode(bool on);          // true = a full-screen page owns the display; the face stops drawing

void facesInit();
void facesSetState(FaceState state);                           // picks a random animation variant
void facesSetStateVariant(FaceState state, uint8_t variant);   // force one specific variant
FaceState facesGetState();
uint8_t facesGetVariant();
uint8_t facesVariantCount(FaceState state);
void facesUpdate();                       // call often; self-limits to FACE_FRAME_MS
void facesMarkInteraction();              // resets the "idle" timer
void facesWake();                         // same as MarkInteraction (kept for compatibility)
unsigned long facesStateAgeMs();          // how long the current state has been running

// Live inputs
void facesSetAudioLevel(float level01);   // mic / speaker loudness 0..1 (peak-held per frame)
void facesSetTilt(float x, float y);      // -1..1, from MPU6050; moves the eyes while idle
void facesSetTalkMood(FaceState mood);    // eyes used while TALKING (happy, sad, angry, ...)

// Helpers for the state machine
unsigned long facesReactionMs(FaceState s); // how long a reaction takes to play out
int  facesPriority(FaceState s);            // higher can interrupt lower

// Keep the face animating while the main task is blocked in network calls
void facesBackgroundStart();
void facesBackgroundStop();

const char* faceName(FaceState state);
FaceState faceFromName(const String& name);
