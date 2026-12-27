// Proactive mode: voice-set reminders, daily routines and a smart nudge.
#pragma once
#include <Arduino.h>
#include <time.h>

struct ProactiveEvent {
  String instruction;   // what to ask the LLM to say
  String fallback;      // spoken if the LLM call fails ("" = stay silent)
  String suggestionKey; // non-empty when this is a deterministic context suggestion
  String actionTag;     // "<<REMOTE:...>>" to run if the user clearly says yes
  String actionLabel;   // friendly device name for the confirmation
};

int  proactiveWakeMinute();                     // quiet hours end at this minute of day
int  proactiveReminderCount();
bool proactiveReminderAt(int index, time_t& due, String& text);
bool proactiveRoutineEnabled(uint8_t index);
void proactiveBegin();                          // call after LittleFS is mounted
bool proactiveNext(ProactiveEvent& ev);         // true when something should be spoken now
String proactiveProcessTags(const String& in);  // handles and removes REMIND / CANCEL / ROUTINE tags
String proactivePromptText();                   // rules and current list for the system prompt
