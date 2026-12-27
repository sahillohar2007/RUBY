// Unified on-device time tools: alarms, countdown timers and stopwatch.
// Persisted in /time_tools.json; works without cloud services (NTP clock only).
// Alarms and timers ring even during quiet hours, like a real alarm clock.
#pragma once
#include <Arduino.h>
#include <time.h>

void timeToolsBegin();                                  // load /time_tools.json (after LittleFS mount)
bool timeToolsHandleUtterance(const String& text, String& reply);  // deterministic voice commands
bool timeToolsTick(String& spokenOut);                  // fire due alarms/timers (call when idle)
String timeToolsProcessTag(const String& body);         // ALARM:, TIMER:, STOPWATCH:, *_CANCEL:
String timeToolsPromptText();                           // function-tool guidance for the LLM
String timeToolsHudLine();                              // compact status line
int    timeToolsActiveCount();                          // active alarms + timers + running stopwatch
int    timeToolsAlarmCount();
bool   timeToolsAlarmAt(int i, char* timeBuf, size_t n, char* labelBuf, size_t ln, bool& daily);
int    timeToolsTimerCount();
bool   timeToolsTimerAt(int i, char* remainBuf, size_t n, char* labelBuf, size_t ln);
String timeToolsStopwatchText(bool& running);
String timeToolsLastLap();

// Touch UI actions (CLOCK tab)
bool   timeToolsIsRinging();
bool   timeToolsIsSnoozed();
void   timeToolsDismissAlarm();
void   timeToolsSnoozeAlarm(int minutes);
String timeToolsSetAlarmUi(int hour, int minute, bool daily);
bool   timeToolsRemoveAlarm(int index);
String timeToolsStartTimerUi(long seconds, const char* label);
bool   timeToolsRemoveTimer(int index);
String timeToolsStopwatchUi(const char* action);
void   timeToolsHandleSerial(const String& line);       // "timers help|list|reset|..."
