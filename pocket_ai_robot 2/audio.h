#pragma once
#include <Arduino.h>

// The mic and speaker share one physical I2S peripheral on the ESP32-C3,
// so only one direction is active at a time (push-to-talk style).

void audioInit();

// --- Recording (INMP441 -> LittleFS WAV file) ---
// Call startRecording() once, then recordChunk() repeatedly while the touch
// button is held, then stopRecording() when released. Recording writes
// straight to flash so it doesn't need a big RAM buffer.
bool startRecording(const char* path);
void recordChunk();                 // call often (e.g. every loop())
void stopRecording();                // finalizes the WAV header
unsigned long recordedMillis();      // how long the current/last recording is
bool recordingHitMaxLength();        // true once MAX_RECORD_SECONDS reached

// --- Playback (LittleFS WAV/PCM file -> MAX98357A) ---
// Blocking: plays the whole file before returning. Fine for a small robot
// where nothing else needs to happen mid-sentence except maybe face anim,
// which is handled by calling facesUpdate() between chunks internally.
bool playAudioFile(const char* path, uint32_t sampleRate);

// v14: plays three loud rising tones straight to the speaker pins and prints what the I2S driver did.
// quick=true is a short chirp (used at boot). Returns true if the ESP32 side worked.
bool audioSpeakerTest(bool quick);

// --- Raw speaker output used by the sound-effect synthesizer (sounds.cpp) ---
// The caller must hold audioBusLock() (see sounds.h) while using these.
bool audioTxBegin(uint32_t sampleRate);
void audioTxWrite(const int16_t* samples, size_t count);   // blocking, mono 16-bit
void audioTxEnd();

// --- Hands-free listening (v13): voice activity detection ---
// After startRecording(), call vadReset() once, then recordChunk() + vadUpdate() in a loop.
// MAC waits for you to start talking, and stops by itself when you finish.
enum VadState { VAD_WAITING, VAD_SPEAKING, VAD_DONE, VAD_TIMEOUT };
void vadReset();
VadState vadUpdate();
float recordLevelRms();            // loudness of the last chunk (raw 16-bit RMS)
