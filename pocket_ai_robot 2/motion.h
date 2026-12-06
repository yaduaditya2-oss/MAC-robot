#pragma once
#include <Arduino.h>

enum MotionEvent {
  MOTION_NONE,
  MOTION_SHAKE,   // shaken        -> dizzy, then angry
  MOTION_HIT      // slapped/bumped -> hurt, then angry
};

bool motionInit();
MotionEvent motionPoll();                    // call every loop while idle; filtered + cooldown

// Smoothed tilt, -1..1 on each axis (x: +right, y: +forward). Returns false while
// the sensor is moving/unavailable so the eyes simply stay put.
bool motionTilt(float& x, float& y);

bool motionReady();                          // false if the sensor was not found at boot
void motionToggleDebug();                    // prints jerk values to Serial for tuning
