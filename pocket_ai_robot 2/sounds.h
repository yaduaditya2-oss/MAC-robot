#pragma once
#include <Arduino.h>
#include "faces.h"

// ================================================================
// MAC sound effects (v13): every animation has its OWN sound, and every expression
// has 5 different sound variants that match its 5 animation variants.
// Everything is synthesized on the ESP32 (no files, no Internet) by a background task,
// so the face never freezes.
// ================================================================

// Sound categories. Each one has SOUND_VARIANTS different sounds (see sounds.cpp).
enum SoundCat : uint8_t {
  SC_HAPPY, SC_EXCITED, SC_LOVE, SC_SAD, SC_ANGRY, SC_SURPRISED, SC_CONFUSED, SC_SUSPICIOUS,
  SC_SLEEPY, SC_SNORE, SC_WAKEUP, SC_DIZZY, SC_HURT, SC_THINK, SC_WINK, SC_LAUGH, SC_COOL,
  SC_SCARED, SC_CRY, SC_SHY, SC_BORED, SC_MISCHIEF, SC_CURIOUS, SC_LISTEN,
  SC_COUNT
};
#define SOUND_VARIANTS 5

// One-off sounds: game effects, battery events, songs.
enum SoundId : uint8_t {
  SND_NONE = 0,
  SND_GAME_START, SND_GAME_OVER,
  SND_PONG_HIT, SND_PONG_WALL, SND_PONG_SCORE,
  SND_FLAP, SND_FLAP_SCORE, SND_FLAP_HIT,
  SND_MARIO_JUMP, SND_COIN, SND_STOMP, SND_BRICK,
  SND_DINO_JUMP, SND_DINO_POINT, SND_DINO_DIE,
  SND_PLUG_IN, SND_UNPLUG, SND_BATT_FULL, SND_BATT_LOW, SND_BATT_CRITICAL, SND_STYLE_CHANGE, SND_BEEP,
  SND_SONG_0, SND_SONG_1, SND_SONG_2, SND_SONG_3, SND_SONG_4,
  SND_COUNT
};
#define SONG_COUNT 5

void soundsInit();
void soundPlay(SoundId id);                         // returns at once; latest sound wins
void soundPlayCat(SoundCat cat, uint8_t variant);   // variant 0..4
void soundForFace(FaceState face, uint8_t variant); // plays the sound that belongs to an animation
void soundSnore(uint8_t variant);                   // snore sound for the current sleeping animation
void soundSong(uint8_t song);                       // 0..SONG_COUNT-1
uint32_t soundSongMs(uint8_t song);                 // length of a song in ms
const char* soundSongName(uint8_t song);
void soundStop();                                   // abort whatever is playing (non-blocking)
void soundsSetEnabled(bool on);
bool soundsEnabled();
bool soundsBusy();
uint8_t soundMasterVolume();             // 0..100, persisted in ESP32 NVS
void soundSetMasterVolume(uint8_t volume);

// The microphone, the TTS voice and the sound effects share ONE I2S peripheral.
// Whoever uses it takes this lock first (audio.cpp does it for you).
bool audioBusLock(uint32_t waitMs);
void audioBusUnlock();

// "Was the speaker / mic busy recently?"  (battery voltage sags while the speaker plays, so the
// charger detection ignores those moments)
void audioNoteActivity();
unsigned long audioQuietForMs();
