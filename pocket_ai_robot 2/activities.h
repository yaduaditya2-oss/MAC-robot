#pragma once
#include <Arduino.h>

// ================================================================
// MAC's free time (v13)
// When nobody touches / talks to MAC for a while he does something on his own:
//   * plays a game by himself on the OLED  (Pong, Flappy Bird, a Mario-style runner, the Dino game)
//     with the proper game sound effects, or
//   * grabs a microphone and SINGS a song (the mouth moves with the music), or
//   * falls asleep (5 different sleeping animations).
// Touch / talk / shake MAC and he stops at once.
// ================================================================

enum GameId { GAME_PONG = 0, GAME_FLAPPY, GAME_MARIO, GAME_DINO, GAME_COUNT };

// ---- the games (called by the face engine while the state is FACE_GAME) ----
void gameBegin(uint8_t game);                       // reset a game
void gameFrame(uint8_t game, unsigned long t);      // advance + draw + send one frame to the OLED
const char* gameName(uint8_t game);

// ---- the free-time scheduler (called by the main sketch) ----
// activity ids: 0..3 = games, 4..8 = songs (4 + song number)
#define ACTIVITY_COUNT  (GAME_COUNT + 5)
bool activityActive();                              // a game or a song is on right now
void activityStart(int id = -1);                    // -1 = pick a random one (never the same twice in a row)
void activityStop();                                // back to the normal face
void activityTick();                                // call from loop(): ends the activity when its time is up
const char* activityName(int id);
