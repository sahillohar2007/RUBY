// Whole-home actions that touch several devices at once.
#pragma once
#include <Arduino.h>

String scenesProcessTags(const String& in);   // runs <<ALL_OFF>>
bool scenesAllOff(String& detail);              // LED + remote devices, explains any failure
String scenesPromptText();