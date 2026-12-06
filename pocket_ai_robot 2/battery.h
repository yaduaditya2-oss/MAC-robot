#pragma once
#include <Arduino.h>

// ================================================================
// Battery + charging (v13)
//  * percentage / voltage (as before)
//  * charger detection: from the TP4056 CHRG/STDBY pins (best) or by watching the voltage jump
//  * SIX different charging animations. Pick one (it is remembered after a reboot) or let MAC choose randomly:
//      0 Classic battery   1 Lightning   2 Munch (MAC eats the battery)
//      3 Liquid tank       4 Power ring  5 Cozy nap
//    Change it: on the charging page 1 tap = next style, Serial 'B', or http://<MAC-IP>:8080/api/charge?style=3
// ================================================================

#define CHARGE_STYLE_COUNT   6
#define CHARGE_STYLE_RANDOM  255

enum BatteryEvent {
  BATT_EV_NONE = 0,
  BATT_EV_PLUGGED,      // charger connected
  BATT_EV_UNPLUGGED,    // charger removed
  BATT_EV_FULL,         // finished charging
  BATT_EV_LOW,          // 15 %
  BATT_EV_CRITICAL      // 5 %
};

void batteryInit();
float batteryVoltage();       // approximate pack voltage in volts
int batteryPercent();          // rough 0-100 estimate, clamped
bool batteryIsLow();            // true below ~15%

BatteryEvent batteryPoll();    // call from loop(); returns one event at a time
bool batteryCharging();        // charger connected (or demo mode)
bool batteryFull();            // charger connected and the battery is full

uint8_t batteryChargeStyle();                  // 0..5 or CHARGE_STYLE_RANDOM
uint8_t batteryActiveStyle();                  // the style used right now (random already resolved)
void batterySetChargeStyle(uint8_t style);     // saved to flash
void batteryNextChargeStyle();                 // 0,1,2,3,4,5,random,0,...
const char* batteryChargeStyleName(uint8_t style);
void batteryDemo(bool on);                     // pretend the charger is connected (to look at the animations)
bool batteryDemoActive();
