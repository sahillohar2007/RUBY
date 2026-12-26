// Devices controlled by other ESP32 boards over ESP-NOW.
// To add one, add a line to the table in remote_devices.cpp.
#pragma once
#include <Arduino.h>

void remoteBegin();                           // call after Wi-Fi has connected
String remoteProcessTags(const String& in);   // runs <<REMOTE:name|on/off>> tags
bool remoteSet(const String& name, bool on, String& detail);   // switch one device, explains any failure
int remoteState(const String& name);            // last acknowledged state: -1 unknown, 0 off, 1 on
String remoteAllOff();                        // switches every remote device off; returns "" or the name that failed
String remotePromptText();                    // tells the LLM what exists