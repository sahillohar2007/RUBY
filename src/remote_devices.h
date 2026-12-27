// Devices controlled by other ESP32 boards over ESP-NOW.
// Registry is name-based and config-driven (defaults + optional /remotes.json on LittleFS).
// To add a relay: use the serial CLI (`remote add <name> <mac> [label]`) or edit
// /remotes.json — no logic changes or recompilation needed.
#pragma once
#include <Arduino.h>

void remoteBegin();                           // call after Wi-Fi has connected
void remoteHandleSerial(const String& line);  // "remote help|list|add|remove|save|reload|reset"
String remoteProcessTags(const String& in);   // runs <<REMOTE:name|on/off>> tags
bool remoteSet(const String& name, bool on, String& detail);   // switch one device, explains any failure
int remoteState(const String& name);            // last acknowledged state: -1 unknown, 0 off, 1 on
String remoteAllOff();                        // switches every remote device off; returns "" or the name that failed
String remotePromptText();                    // tells the LLM what exists

// Registry access (for HUD / diagnostics)
int remoteCount();
const char* remoteName(int index);
const char* remoteLabel(int index);            // friendly label for HUD
int remoteStateByIndex(int index);
bool remoteReload();                           // reload /remotes.json from LittleFS
