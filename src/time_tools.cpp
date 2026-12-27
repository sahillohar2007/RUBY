// Unified on-device time tools: alarms, countdown timers, stopwatch.
// All timing uses the NTP-synced clock (/time_tools.json persists across reboots).
#include "time_tools.h"
#include <LittleFS.h>
#include <ArduinoJson.h>

#define TT_FILE        "/time_tools.json"
#define MAX_ALARMS     8
#define MAX_TIMERS     8
#define RING_REPEAT_MS 60000UL
#define RING_MAX_S     600L

struct AlarmItem {
  time_t at;
  int hour, minute;
  char label[24];
  bool repeatDaily;
};
struct TimerItem {
  time_t endsAt;
  char label[24];
};

static AlarmItem alarms[MAX_ALARMS];
static int alarmCount = 0;
static TimerItem timers[MAX_TIMERS];
static int timerCount = 0;
static bool swRunning = false;
static unsigned long swAccumMs = 0;
static time_t swStartEpoch = 0;

static char ringingLabel[24] = "";
static time_t ringingSince = 0;
static unsigned long lastRingSpeakMs = 0;
static time_t snoozeUntil = 0;
static char snoozeLabel[24] = "";
static char lastLapBuf[20] = "";

static bool clockOk() { return time(nullptr) > 1700000000; }

static void save() {
  JsonDocument doc;
  JsonArray a = doc["a"].to<JsonArray>();
  for (int i = 0; i < alarmCount; i++) {
    JsonObject o = a.add<JsonObject>();
    o["at"] = (long)alarms[i].at;
    o["h"] = alarms[i].hour;
    o["m"] = alarms[i].minute;
    o["l"] = alarms[i].label;
    o["r"] = alarms[i].repeatDaily;
  }
  JsonArray t = doc["t"].to<JsonArray>();
  for (int i = 0; i < timerCount; i++) {
    JsonObject o = t.add<JsonObject>();
    o["e"] = (long)timers[i].endsAt;
    o["l"] = timers[i].label;
  }
  JsonObject sw = doc["sw"].to<JsonObject>();
  sw["run"] = swRunning;
  sw["acc"] = (unsigned long)swAccumMs;
  sw["st"] = (long)swStartEpoch;
  File f = LittleFS.open(TT_FILE, "w");
  if (!f) { Serial.println("[time] could not save"); return; }
  serializeJson(doc, f);
  f.close();
}

void timeToolsBegin() {
  File f = LittleFS.open(TT_FILE, "r");
  if (!f) return;
  JsonDocument doc;
  if (!deserializeJson(doc, f)) {
    for (JsonObject o : doc["a"].as<JsonArray>()) {
      if (alarmCount >= MAX_ALARMS) break;
      alarms[alarmCount].at = (time_t)(o["at"] | 0L);
      alarms[alarmCount].hour = o["h"] | 0;
      alarms[alarmCount].minute = o["m"] | 0;
      strlcpy(alarms[alarmCount].label, (const char*)(o["l"] | "Alarm"), sizeof(alarms[0].label));
      alarms[alarmCount].repeatDaily = o["r"] | false;
      alarmCount++;
    }
    for (JsonObject o : doc["t"].as<JsonArray>()) {
      if (timerCount >= MAX_TIMERS) break;
      timers[timerCount].endsAt = (time_t)(o["e"] | 0L);
      strlcpy(timers[timerCount].label, (const char*)(o["l"] | "Timer"), sizeof(timers[0].label));
      timerCount++;
    }
    JsonObject sw = doc["sw"];
    swRunning = sw["run"] | false;
    swAccumMs = (unsigned long)(sw["acc"] | 0UL);
    swStartEpoch = (time_t)(sw["st"] | 0L);
    if (!clockOk()) swRunning = false;   // no clock after reboot; avoid bogus elapsed time
  }
  f.close();
  Serial.printf("[time] %d alarm(s), %d timer(s), stopwatch %s\n",
                alarmCount, timerCount, swRunning ? "running" : "stopped");
}

// ---------------------------------------------------------------------------
// Parsing helpers
// ---------------------------------------------------------------------------
static bool parseClockTime(const String& in, int& hour, int& minute) {
  String s = in;
  s.toLowerCase();
  bool pm = s.indexOf("pm") >= 0;
  bool am = s.indexOf("am") >= 0;
  String num = "";
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s[i];
    if (c >= '0' && c <= '9') num += c;
    else if (c == ':' || c == '.') num += ':';
  }
  if (!num.length()) return false;
  int a = 0, b = 0;
  if (sscanf(num.c_str(), "%d:%d", &a, &b) != 2) {
    if (sscanf(num.c_str(), "%d", &a) != 1) return false;
    b = 0;
  }
  if (a < 0 || a > 23 || b < 0 || b > 59) return false;
  if (pm && a < 12) a += 12;
  if (am && a == 12) a = 0;
  hour = a; minute = b;
  return true;
}

static time_t nextLocalEpoch(int hour, int minute, bool tomorrow) {
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  t.tm_hour = hour; t.tm_min = minute; t.tm_sec = 0; t.tm_isdst = -1;
  if (tomorrow) t.tm_mday += 1;
  time_t due = mktime(&t);
  if (!tomorrow && due <= now) {
    t.tm_mday += 1; t.tm_isdst = -1;
    due = mktime(&t);
  }
  return due;
}

// "5m", "30s", "1h30m", "1 hour 30 minutes", "1:30" (mm:ss) -> seconds
static bool parseDuration(const String& in, long& seconds) {
  String s = in;
  s.toLowerCase();
  s.replace(" ", "");
  if (!s.length()) return false;
  int colon = s.indexOf(':');
  if (colon > 0) {
    int mm = s.substring(0, colon).toInt();
    int ss = s.substring(colon + 1).toInt();
    if (mm < 0 || ss < 0 || ss > 59 || (mm == 0 && ss == 0)) return false;
    seconds = mm * 60L + ss;
  } else {
    long total = 0;
    int i = 0;
    while (i < (int)s.length()) {
      if (!(s[i] >= '0' && s[i] <= '9')) { i++; continue; }
      int start = i;
      while (i < (int)s.length() && s[i] >= '0' && s[i] <= '9') i++;
      long val = s.substring(start, i).toInt();
      String unit = (i < (int)s.length()) ? s.substring(i, i + 1) : String("m");
      if (unit == "h") total += val * 3600L;
      else if (unit == "m") total += val * 60L;
      else if (unit == "s") total += val;
      else total += val * 60L;   // bare number = minutes
      if (i < (int)s.length() && (s[i] == 'h' || s[i] == 'm' || s[i] == 's')) i++;
    }
    seconds = total;
  }
  return seconds >= 1 && seconds <= 86400L;
}

static void formatClock(time_t when, char* buf, size_t n) {
  struct tm t;
  localtime_r(&when, &t);
  snprintf(buf, n, "%02d:%02d", t.tm_hour, t.tm_min);
}

static void formatElapsed(unsigned long ms, char* buf, size_t n) {
  unsigned long totalSec = ms / 1000UL;
  unsigned long h = totalSec / 3600UL;
  unsigned long m = (totalSec % 3600UL) / 60UL;
  unsigned long s = totalSec % 60UL;
  if (h > 0) snprintf(buf, n, "%lu:%02lu:%02lu", h, m, s);
  else snprintf(buf, n, "%02lu:%02lu", m, s);
}

static unsigned long stopwatchElapsedMs() {
  unsigned long ms = swAccumMs;
  if (swRunning && clockOk()) {
    time_t now = time(nullptr);
    long long delta = (long long)(now - swStartEpoch) * 1000LL;
    if (delta > 0) ms += (unsigned long)delta;
  }
  return ms;
}

static void sortAlarms() {
  for (int i = 1; i < alarmCount; i++) {
    AlarmItem key = alarms[i];
    int j = i - 1;
    while (j >= 0 && alarms[j].at > key.at) { alarms[j + 1] = alarms[j]; j--; }
    alarms[j + 1] = key;
  }
}

static String setAlarm(int hour, int minute, bool tomorrow, bool repeatDaily, const char* label) {
  if (!clockOk()) return String("Clock isn't synced yet, please try again in a moment.");
  time_t due = nextLocalEpoch(hour, minute, tomorrow);
  for (int i = 0; i < alarmCount; i++) {
    if (alarms[i].hour == hour && alarms[i].minute == minute) {
      alarms[i].at = due;
      alarms[i].repeatDaily = repeatDaily;
      strlcpy(alarms[i].label, label, sizeof(alarms[0].label));
      sortAlarms();
      save();
      return String("Alarm updated for ") + (repeatDaily ? "every day at " : "") +
             String(hour < 10 ? "0" : "") + hour + ":" +
             (minute < 10 ? "0" : "") + minute + ".";
    }
  }
  if (alarmCount >= MAX_ALARMS) return String("Sorry, I already have the maximum number of alarms.");
  alarms[alarmCount].at = due;
  alarms[alarmCount].hour = hour;
  alarms[alarmCount].minute = minute;
  strlcpy(alarms[alarmCount].label, label, sizeof(alarms[0].label));
  alarms[alarmCount].repeatDaily = repeatDaily;
  alarmCount++;
  sortAlarms();
  save();
  return String("Alarm set for ") + (repeatDaily ? "every day at " : "") +
         String(hour < 10 ? "0" : "") + hour + ":" +
         (minute < 10 ? "0" : "") + minute + ".";
}

static String cancelAlarm(int hour, int minute, bool all) {
  if (all) {
    alarmCount = 0;
    save();
    return "All alarms cleared.";
  }
  for (int i = 0; i < alarmCount; i++) {
    if (alarms[i].hour == hour && alarms[i].minute == minute) {
      for (int j = i + 1; j < alarmCount; j++) alarms[j - 1] = alarms[j];
      alarmCount--;
      save();
      return String("Alarm at ") + (hour < 10 ? "0" : "") + hour + ":" +
             (minute < 10 ? "0" : "") + minute + " cancelled.";
    }
  }
  return "I couldn't find that alarm.";
}

static String addTimer(long seconds, const char* label) {
  if (!clockOk()) return String("Clock isn't synced yet, please try again in a moment.");
  if (timerCount >= MAX_TIMERS) {
    for (int j = 1; j < timerCount; j++) timers[j - 1] = timers[j];
    timerCount--;
  }
  timers[timerCount].endsAt = time(nullptr) + seconds;
  strlcpy(timers[timerCount].label, label, sizeof(timers[0].label));
  timerCount++;
  save();
  long m = seconds / 60, s = seconds % 60;
  char dur[24];
  if (m >= 60) snprintf(dur, sizeof(dur), "%ldh %ldm", m / 60, m % 60);
  else if (m > 0) snprintf(dur, sizeof(dur), "%ldm %lds", m, s);
  else snprintf(dur, sizeof(dur), "%lds", s);
  return String("Timer set for ") + dur + ": " + label + ".";
}

static String stopwatchCommand(const String& action) {
  if (action == "start" || action == "resume") {
    if (!swRunning) {
      swStartEpoch = time(nullptr);
      swRunning = true;
      save();
    }
    char buf[20]; formatElapsed(stopwatchElapsedMs(), buf, sizeof(buf));
    return String("Stopwatch running, ") + buf + ".";
  }
  if (action == "stop" || action == "pause") {
    if (swRunning) {
      swAccumMs = stopwatchElapsedMs();
      swRunning = false;
      save();
    }
    char buf[20]; formatElapsed(swAccumMs, buf, sizeof(buf));
    return String("Stopwatch stopped at ") + buf + ".";
  }
  if (action == "lap") {
    char buf[20]; formatElapsed(stopwatchElapsedMs(), buf, sizeof(buf));
    strlcpy(lastLapBuf, buf, sizeof(lastLapBuf));
    return String("Lap: ") + buf + ".";
  }
  if (action == "reset") {
    swRunning = false; swAccumMs = 0; swStartEpoch = 0;
    lastLapBuf[0] = 0;
    save();
    return "Stopwatch reset.";
  }
  char buf[20]; formatElapsed(stopwatchElapsedMs(), buf, sizeof(buf));
  return String("Stopwatch ") + (swRunning ? "running" : "stopped") + " at " + buf + ".";
}

// ---------------------------------------------------------------------------
// Tag execution (LLM or deterministic paths)
// ---------------------------------------------------------------------------
String timeToolsProcessTag(const String& body) {
  if (body.startsWith("ALARM_CANCEL:") || body.startsWith("TIMER_CANCEL:")) {
    bool isAlarm = body.startsWith("ALARM_CANCEL:");
    String arg = body.substring(isAlarm ? 13 : 13);
    arg.trim(); arg.toLowerCase();
    if (arg == "all") {
      if (isAlarm) alarmCount = 0; else timerCount = 0;
      save();
      return "";
    }
    if (isAlarm) {
      int h = 0, m = 0;
      if (!parseClockTime(arg, h, m)) return " Sorry, I could not find that alarm.";
      return " " + cancelAlarm(h, m, false);
    }
    int idx = arg.toInt() - 1;
    if (idx < 0 || idx >= timerCount) return " Sorry, I could not find that timer.";
    for (int j = idx + 1; j < timerCount; j++) timers[j - 1] = timers[j];
    timerCount--;
    save();
    return "";
  }
  if (body.startsWith("ALARM:")) {
    String arg = body.substring(6);
    arg.trim();
    int bar = arg.indexOf('|');
    String timePart = bar > 0 ? arg.substring(0, bar) : arg;
    String rest = bar > 0 ? arg.substring(bar + 1) : String("");
    int h = 0, m = 0;
    if (!parseClockTime(timePart, h, m)) return " Sorry, the alarm time was unclear.";
    rest.toLowerCase();
    bool daily = rest.indexOf("daily") >= 0 || rest.indexOf("every") >= 0;
    rest.replace("daily", ""); rest.replace("every", "");
    while (rest.length() && (rest.endsWith("|") || rest.endsWith(" "))) rest = rest.substring(0, rest.length() - 1);
    rest.trim();
    return " " + setAlarm(h, m, false, daily, rest.length() ? rest.c_str() : "Alarm");
  }
  if (body.startsWith("TIMER:")) {
    String arg = body.substring(6);
    arg.trim();
    int bar = arg.indexOf('|');
    String durPart = bar > 0 ? arg.substring(0, bar) : arg;
    String label = bar > 0 ? arg.substring(bar + 1) : String("Timer");
    long secs = 0;
    if (!parseDuration(durPart, secs)) return " Sorry, the timer duration was unclear.";
    label.trim();
    return " " + addTimer(secs, label.length() ? label.c_str() : "Timer");
  }
  if (body.startsWith("STOPWATCH:")) {
    String action = body.substring(10);
    action.trim(); action.toLowerCase();
    return " " + stopwatchCommand(action);
  }
  return "";
}

// ---------------------------------------------------------------------------
// Deterministic voice handling (zero LLM cost for standard phrases)
// ---------------------------------------------------------------------------
bool timeToolsHandleUtterance(const String& text, String& reply) {
  String t = text;
  t.toLowerCase();
  t.trim();
  if (!t.length()) return false;

  bool saysAlarm = t.indexOf("alarm") >= 0 || t.indexOf("अलार्म") >= 0;
  bool saysTimer = t.indexOf("timer") >= 0 || t.indexOf("countdown") >= 0 ||
                   t.indexOf("टाइमर") >= 0;
  bool saysStopwatch = t.indexOf("stopwatch") >= 0 || t.indexOf("stop watch") >= 0 ||
                       t == "lap" || t.indexOf("lap time") >= 0 ||
                       t.indexOf("split time") >= 0 || t.indexOf("स्टॉपवॉच") >= 0;
  // "stopwatch" / "stop watch" contain "stop" — strip them before looking for
  // a stop/cancel verb, otherwise "start stopwatch" is heard as "stop".
  String tNoSw = t;
  tNoSw.replace("stopwatch", " ");
  tNoSw.replace("stop watch", " ");
  bool stopWord = tNoSw.indexOf("stop") >= 0 || tNoSw.indexOf("dismiss") >= 0 ||
                  tNoSw.indexOf("turn off") >= 0 || tNoSw.indexOf("band karo") >= 0 ||
                  tNoSw.indexOf("बंद") >= 0;
  bool cancelWord = stopWord || t.indexOf("cancel") >= 0 || t.indexOf("clear") >= 0 ||
                    t.indexOf("delete") >= 0 || t.indexOf("remove") >= 0;

  // 1) Dismiss / snooze a ringing or snoozed alarm takes top priority.
  if (ringingLabel[0] || snoozeUntil > 0) {
    if (t.indexOf("snooze") >= 0) {
      long mins = 5;
      int pos = t.indexOf("snooze");
      int n = 0;
      if (sscanf(t.substring(pos + 6).c_str(), "%d", &n) == 1 && n > 0 && n <= 120) mins = n;
      strlcpy(snoozeLabel, ringingLabel[0] ? ringingLabel : snoozeLabel, sizeof(snoozeLabel));
      snoozeUntil = clockOk() ? (time(nullptr) + mins * 60) : 0;
      ringingLabel[0] = 0;
      save();
      reply = String("Snoozed for ") + mins + " minutes.";
      return true;
    }
    if (stopWord && (saysAlarm || (!saysTimer && !saysStopwatch && t.length() <= 20))) {
      ringingLabel[0] = 0; snoozeUntil = 0; ringingSince = 0;
      save();
      reply = "Alarm stopped.";
      return true;
    }
  }

  // 2) Stopwatch — check the verb explicitly, before any cancel/stop handling.
  if (saysStopwatch) {
    if (t.indexOf("reset") >= 0 || t.indexOf("zero") >= 0) {
      reply = stopwatchCommand("reset");
    } else if (t.indexOf("start") >= 0 || t.indexOf("resume") >= 0 ||
               t.indexOf("begin") >= 0) {
      reply = stopwatchCommand("start");
    } else if (t.indexOf("lap") >= 0 || t.indexOf("split") >= 0) {
      reply = stopwatchCommand("lap");
    } else if (cancelWord || t.indexOf("pause") >= 0) {
      reply = stopwatchCommand("stop");
    } else {
      reply = stopwatchCommand("status");
    }
    return true;
  }

  // 3) Timers
  if (saysTimer) {
    if (cancelWord && t.indexOf("start") < 0) {
      if (t.indexOf("all") >= 0 || t.indexOf("every") >= 0) {
        timerCount = 0; save();
        reply = "All timers cleared.";
      } else {
        if (timerCount > 0) {
          for (int j = 1; j < timerCount; j++) timers[j - 1] = timers[j];
          timerCount--;
          save();
          reply = "Timer cancelled.";
        } else reply = "There's no active timer.";
      }
      return true;
    }
    if (t.indexOf("how much") >= 0 || t.indexOf("left") >= 0 || t.indexOf("status") >= 0) {
      if (!timerCount || !clockOk()) reply = "There's no active timer.";
      else {
        long left = (long)(timers[0].endsAt - time(nullptr));
        if (left < 0) left = 0;
        char buf[24]; formatElapsed((unsigned long)left * 1000UL, buf, sizeof(buf));
        reply = String("Timer ") + timers[0].label + " has " + buf + " left.";
      }
      return true;
    }
    // Find a duration anywhere in the sentence.
    long secs = 0;
    String cand = t;
    int hpos = cand.indexOf("for ");
    if (hpos >= 0) cand = cand.substring(hpos + 4);
    bool hasDuration = parseDuration(cand, secs) ||
                       parseDuration(t, secs);
    if (hasDuration && (t.indexOf("start") >= 0 || t.indexOf("set") >= 0 ||
                        t.indexOf("timer") >= 0 || t.indexOf("countdown") >= 0)) {
      reply = addTimer(secs, "Timer");
      return true;
    }
    return false;    // let the LLM interpret unusual phrasing
  }

  // 4) Alarms
  if (saysAlarm) {
    if (t.indexOf("list") >= 0 || t.indexOf("what alarm") >= 0 || t.indexOf("show") >= 0) {
      if (!alarmCount) reply = "You have no alarms set.";
      else {
        reply = "You have " + String(alarmCount) + " alarm" + (alarmCount > 1 ? "s" : "") + ": ";
        for (int i = 0; i < alarmCount; i++) {
          char buf[8]; formatClock(alarms[i].at, buf, sizeof(buf));
          reply += String(buf) + (alarms[i].repeatDaily ? " daily" : "") + ", ";
        }
        reply = reply.substring(0, reply.length() - 2) + ".";
      }
      return true;
    }
    int h = 0, m = 0;
    bool hasTime = parseClockTime(t, h, m);
    if (cancelWord && !t.startsWith("set ")) {
      bool all = t.indexOf("all") >= 0 || t.indexOf("every alarm") >= 0;
      if (!hasTime && !all) {
        reply = "I couldn't find that alarm. Say the time, or 'cancel all alarms'.";
      } else {
        reply = cancelAlarm(h, m, all);
      }
      return true;
    }
    if (hasTime && (t.indexOf("set") >= 0 || t.indexOf("add") >= 0 ||
                    t.indexOf("create") >= 0 || t.indexOf("wake") >= 0 ||
                    t.indexOf("at ") >= 0 || t.indexOf("for ") >= 0 || t == "alarm")) {
      bool tomorrow = t.indexOf("tomorrow") >= 0;
      bool daily = t.indexOf("every day") >= 0 || t.indexOf("daily") >= 0 ||
                   t.indexOf("repeat") >= 0 || t.indexOf("each day") >= 0;
      reply = setAlarm(h, m, tomorrow, daily, "Alarm");
      return true;
    }
    return false;
  }

  // Quick "snooze"/"stop" even if the word "alarm" was omitted.
  if (t == "snooze" || t.startsWith("snooze ") || t == "stop" || t == "dismiss") {
    return timeToolsHandleUtterance(t + " alarm", reply);
  }
  return false;
}

// ---------------------------------------------------------------------------
// Scheduler tick — fires due alarms and timers (even during quiet hours)
// ---------------------------------------------------------------------------
bool timeToolsTick(String& spokenOut) {
  spokenOut = "";
  if (!clockOk()) return false;
  time_t now = time(nullptr);
  String out = "";

  if (ringingLabel[0]) {
    if (now - ringingSince >= RING_MAX_S) {
      ringingLabel[0] = 0;
      save();
    } else if (millis() - lastRingSpeakMs >= RING_REPEAT_MS) {
      lastRingSpeakMs = millis();
      out = String("Alarm: ") + ringingLabel + ". Say stop alarm or snooze.";
    }
  } else if (snoozeUntil > 0 && now >= snoozeUntil) {
    strlcpy(ringingLabel, snoozeLabel, sizeof(ringingLabel));
    ringingSince = now;
    snoozeUntil = 0;
    lastRingSpeakMs = millis();
    out = String("Alarm: ") + ringingLabel + ". Say stop alarm or snooze.";
    save();
  }

  for (int i = 0; i < alarmCount; ) {
    if (alarms[i].at <= now) {
      strlcpy(ringingLabel, alarms[i].label, sizeof(ringingLabel));
      ringingSince = now;
      snoozeUntil = 0;
      lastRingSpeakMs = millis();
      if (out.length()) out += " ";
      out += String("Alarm: ") + ringingLabel + ". Say stop alarm or snooze.";
      if (alarms[i].repeatDaily) {
        alarms[i].at = nextLocalEpoch(alarms[i].hour, alarms[i].minute, false);
        sortAlarms();
        i++;
      } else {
        for (int j = i + 1; j < alarmCount; j++) alarms[j - 1] = alarms[j];
        alarmCount--;
        continue;
      }
      save();
    } else i++;
  }

  for (int i = 0; i < timerCount; ) {
    if (timers[i].endsAt <= now) {
      if (out.length()) out += " ";
      out += String("Timer ") + timers[i].label + " is done.";
      for (int j = i + 1; j < timerCount; j++) timers[j - 1] = timers[j];
      timerCount--;
      save();
    } else i++;
  }

  spokenOut = out;
  return out.length() > 0;
}

// ---------------------------------------------------------------------------
// HUD / prompt / serial
// ---------------------------------------------------------------------------
String timeToolsHudLine() {
  String s = "";
  if (ringingLabel[0]) s = "ALARM RINGING!";
  else if (snoozeUntil > 0 && clockOk()) {
    long mins = (snoozeUntil - time(nullptr) + 59) / 60;
    char buf[20]; snprintf(buf, sizeof(buf), "SNZ %ldm", mins > 0 ? mins : 0);
    s = buf;
  } else if (alarmCount > 0) {
    char buf[16]; formatClock(alarms[0].at, buf, sizeof(buf));
    s = String("ALM ") + buf;
  }
  if (timerCount > 0 && clockOk()) {
    long left = timers[0].endsAt - time(nullptr);
    if (left < 0) left = 0;
    char buf[16]; formatElapsed((unsigned long)left * 1000UL, buf, sizeof(buf));
    s += (s.length() ? "  " : "") + String("TMR ") + buf;
  }
  if (swRunning || swAccumMs > 0) {
    char buf[16]; formatElapsed(stopwatchElapsedMs(), buf, sizeof(buf));
    s += (s.length() ? "  " : "") + String("SW ") + buf;
  }
  if (!s.length()) s = "TIME TOOLS IDLE";
  if (s.length() > 38) s = s.substring(0, 38);
  return s;
}

int timeToolsActiveCount() {
  return alarmCount + timerCount + (ringingLabel[0] ? 1 : 0) + (snoozeUntil > 0 ? 1 : 0);
}

int timeToolsAlarmCount() { return alarmCount; }

bool timeToolsAlarmAt(int i, char* timeBuf, size_t n, char* labelBuf, size_t ln, bool& daily) {
  if (i < 0 || i >= alarmCount) return false;
  formatClock(alarms[i].at, timeBuf, n);
  strlcpy(labelBuf, alarms[i].label, ln);
  daily = alarms[i].repeatDaily;
  return true;
}

int timeToolsTimerCount() { return timerCount; }

bool timeToolsTimerAt(int i, char* remainBuf, size_t n, char* labelBuf, size_t ln) {
  if (i < 0 || i >= timerCount) return false;
  long left = clockOk() ? (long)(timers[i].endsAt - time(nullptr)) : 0;
  if (left < 0) left = 0;
  formatElapsed((unsigned long)left * 1000UL, remainBuf, n);
  strlcpy(labelBuf, timers[i].label, ln);
  return true;
}

String timeToolsStopwatchText(bool& running) {
  running = swRunning;
  char buf[20];
  formatElapsed(stopwatchElapsedMs(), buf, sizeof(buf));
  return String(buf);
}

String timeToolsLastLap() { return String(lastLapBuf); }

bool timeToolsIsRinging() { return ringingLabel[0] != 0; }
bool timeToolsIsSnoozed() { return snoozeUntil > 0; }

void timeToolsDismissAlarm() {
  ringingLabel[0] = 0; snoozeUntil = 0; ringingSince = 0;
  save();
}

void timeToolsSnoozeAlarm(int minutes) {
  if (minutes < 1) minutes = 5;
  if (minutes > 120) minutes = 120;
  strlcpy(snoozeLabel, ringingLabel[0] ? ringingLabel : "Alarm", sizeof(snoozeLabel));
  snoozeUntil = clockOk() ? (time(nullptr) + minutes * 60L) : 0;
  ringingLabel[0] = 0;
  save();
}

String timeToolsSetAlarmUi(int hour, int minute, bool daily) {
  return setAlarm(hour, minute, false, daily, "Alarm");
}

bool timeToolsRemoveAlarm(int index) {
  if (index < 0 || index >= alarmCount) return false;
  for (int j = index + 1; j < alarmCount; j++) alarms[j - 1] = alarms[j];
  alarmCount--;
  save();
  return true;
}

String timeToolsStartTimerUi(long seconds, const char* label) {
  return addTimer(seconds, label);
}

bool timeToolsRemoveTimer(int index) {
  if (index < 0 || index >= timerCount) return false;
  for (int j = index + 1; j < timerCount; j++) timers[j - 1] = timers[j];
  timerCount--;
  save();
  return true;
}

String timeToolsStopwatchUi(const char* action) {
  return stopwatchCommand(String(action));
}

String timeToolsPromptText() {
  return "TIME TOOLS: Alarms, countdown timers and a stopwatch are handled on-device. "
         "Use <<ALARM:HH:MM|label>> or <<ALARM:HH:MM|label|daily>>, <<ALARM_CANCEL:HH:MM>> or "
         "<<ALARM_CANCEL:all>>, <<TIMER:5m|label>> (s/m/h), <<TIMER_CANCEL:all>>, and "
         "<<STOPWATCH:start|stop|lap|reset>> only when the user asks for one of these. "
         "Use 24-hour time for alarms.\n";
}

void timeToolsHandleSerial(const String& line) {
  if (!line.startsWith("timers")) return;
  String rest = line.substring(6);
  rest.trim(); rest.toLowerCase();
  if (rest.length() == 0 || rest == "help") {
    Serial.println("[time] timers help|list|reset|alarm HH:MM [daily]|timer 5m|"
                   "sw start|sw stop|sw lap|sw reset|snooze 5|stop");
    return;
  }
  String reply = "";
  if (rest == "list") {
    Serial.printf("[time] %d alarm(s), %d timer(s), stopwatch %s (%s)\n",
                  alarmCount, timerCount, swRunning ? "running" : "stopped",
                  timeToolsHudLine().c_str());
    for (int i = 0; i < alarmCount; i++) {
      char b[8]; formatClock(alarms[i].at, b, sizeof(b));
      Serial.printf("  alarm %d: %s %s%s\n", i + 1, b, alarms[i].label,
                    alarms[i].repeatDaily ? " (daily)" : "");
    }
    for (int i = 0; i < timerCount; i++) {
      long left = clockOk() ? (timers[i].endsAt - time(nullptr)) : 0;
      if (left < 0) left = 0;
      char b[20]; formatElapsed((unsigned long)left * 1000UL, b, sizeof(b));
      Serial.printf("  timer %d: %s left (%s)\n", i + 1, b, timers[i].label);
    }
    return;
  }
  if (rest == "reset") {
    alarmCount = 0; timerCount = 0;
    swRunning = false; swAccumMs = 0; swStartEpoch = 0;
    ringingLabel[0] = 0; snoozeUntil = 0;
    LittleFS.remove(TT_FILE);
    Serial.println("[time] reset done");
    return;
  }
  if (rest == "stop") {
    ringingLabel[0] = 0; snoozeUntil = 0; save();
    Serial.println("[time] alarm stopped");
    return;
  }
  if (rest.startsWith("snooze")) {
    int n = 0; sscanf(rest.c_str() + 6, "%d", &n);
    if (n <= 0) n = 5;
    snoozeUntil = clockOk() ? (time(nullptr) + n * 60L) : 0;
    strlcpy(snoozeLabel, "Alarm", sizeof(snoozeLabel));
    ringingLabel[0] = 0; save();
    Serial.printf("[time] snoozed %d min\n", n);
    return;
  }
  if (rest.startsWith("sw ")) {
    reply = stopwatchCommand(rest.substring(3));
  } else if (rest.startsWith("alarm ")) {
    String a = rest.substring(6);
    bool daily = a.indexOf("daily") >= 0;
    a.replace("daily", ""); a.trim();
    int h = 0, m = 0;
    if (parseClockTime(a, h, m)) reply = setAlarm(h, m, false, daily, "Alarm");
    else reply = " Sorry, time format: HH:MM";
  } else if (rest.startsWith("timer ")) {
    long secs = 0;
    if (parseDuration(rest.substring(6), secs)) reply = addTimer(secs, "Timer");
    else reply = " Sorry, duration format: 5m or 30s";
  } else {
    Serial.println("[time] unknown command; try 'timers help'");
    return;
  }
  reply.trim();
  Serial.println("[time] " + reply);
}
