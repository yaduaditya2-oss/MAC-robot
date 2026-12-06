#pragma once
#include <Arduino.h>

void wifiPortalBegin();
void wifiPortalLoop();
bool wifiPortalConnected();
String wifiPortalIP();
String wifiPortalSSID();
String wifiPortalAPName();
int wifiPortalDisconnectReason();
String wifiPortalDisconnectReasonName();
void wifiPortalStartConfig();          // bring the "MAC-xxxxxx" setup hotspot + web page up
void wifiPortalStopConfig();           // close it again (only if MAC is online; otherwise it stays so you can fix Wi-Fi)
void wifiPortalResetCredentials();     // forget every saved network

// used by the OLED Wi-Fi page
bool   wifiPortalApActive();
int    wifiPortalClients();            // phones currently joined to the hotspot
int    wifiPortalRSSI();
String wifiPortalStatus();             // short human text: "Scanning...", "Connecting: X", "Wrong password?"
int    wifiPortalSavedCount();
