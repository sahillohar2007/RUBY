// Context-aware proactive suggestions (weather + ambient light + late night).
// Suggestions never switch hardware without an explicit "yes" from the user.
// Spoken suggestions and their outcomes are persisted in /suggestions.json so
// the same suggestion is not repeated on the same day/context.
#pragma once
#include <Arduino.h>
#include <time.h>
#include "proactive.h"

// Push the latest cached OpenWeather snapshot for the configured home location.
void suggestionsSetWeather(float tempC, float todayRainPop, const char* condition, time_t epoch);
bool suggestionsWeatherFresh();   // Wi-Fi online and weather cache < 2 h old

void suggestionsBegin();          // load /suggestions.json (after LittleFS is mounted)

// Weather clause folded into the good-morning routine (also marks advised keys spoken).
String suggestionsMorningLine(long day);

// Called by proactiveNext() after due reminders and routines.
bool suggestionsNext(long day, int minuteOfDay, ProactiveEvent& ev);

// Called right after a suggestion is actually spoken, so the next utterance is
// interpreted as the answer to it.
void suggestionsArmReply();
void suggestionsNoteNoReply();    // follow-up window ended with silence

struct SuggestionReply {
  bool pending = false;   // a suggestion is awaiting a reply
  bool yes = false;       // clear affirmative
  bool no = false;        // clear decline
  String tag;             // "<<REMOTE:lamp|on>>" etc., only for a clear yes
  String confirm;         // spoken text for a clear yes
  String key;             // suggestion key being answered
};
SuggestionReply suggestionsEvaluateReply(const String& userText);

bool suggestionsHandleOptOut(const String& text, String& confirm);
String suggestionsProcessTag(const String& body);  // "umbrella|off" etc.
String suggestionsPromptText();
void suggestionsHandleSerial(const String& line);
