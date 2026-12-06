#pragma once
#include <Arduino.h>

void aiClientInit();
bool aiKeyConfigured();            // false while secrets.h still has the placeholder key
void resetConversation();
String transcribeAudio(const char* wavPath);
String chatWithRobot(const String& userText);
bool textToSpeech(const String& text, const char* outPath);
bool aiTtsQuotaLimited();
// Cuts a long answer into pieces of at most maxChars (at sentence ends where possible). Returns the piece count.
int splitForSpeech(const String& text, String* out, int maxPieces, int maxChars);
