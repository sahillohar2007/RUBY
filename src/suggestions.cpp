// Context-aware proactive suggestions: weather advisories, ambient light,
// and a late-night lamp check. All suggestions are deterministic, logged, and
// never repeat for the same day + context bucket. Relays change only on yes.
#include "suggestions.h"
#include "ldr_sensor.h"
#include "remote_devices.h"
#include "schedule_logic.h"
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <WiFi.h>

#define SUG_FILE           "/suggestions.json"
#define MAX_LOG            32
#define MAX_OFF            12
#define MAX_HOLDS          8
#define TRIGGER_HOLD_MS    60000UL   // condition must hold 60 s before speaking
#define COOLDOWN_S         1800L     // 30 min per-key cooldown
#define WEATHER_MAX_AGE_S  7200L     // ignore weather older than 2 h
#define DAILY_CAP          4         // max proactive suggestions per day
#define DECLINE_LIMIT      3         // decline N times => stop offering for good
#define DARK_PCT           25        // LDR percent below this = dark room
#define HOT_TEMP_C         33.0f
#define COOL_DELTA_C       4.0f
#define RAIN_POP_PCT       40.0f
#define CLEAR_POP_PCT      25.0f
#define LATE_MIN           (22 * 60) // around 22:00, before quiet hours at 22:30
#define LATE_EARLY         (LATE_MIN - 15)
#define LATE_LATE          (LATE_MIN + 20)
#define NO_LAMP_ON_MIN     (21 * 60 + 30)

enum SugStatus { SUG_SPOKEN, SUG_ACCEPTED, SUG_DECLINED, SUG_IGNORED };

struct SugLog {
  String key;
  long day;
  String context;
  uint8_t status;
  time_t epoch;
};
struct SugHold { String key; unsigned long since; };

static SugLog logEntries[MAX_LOG];
static int logCount = 0;
static String offKeys[MAX_OFF];
static int offCount = 0;
static int declineCount[MAX_OFF];   // parallel to offKeys, consecutive declines
static long declineDayKey = 0;
static int dailyCount = 0;
static long dailyDayKey = 0;
static SugHold holds[MAX_HOLDS];
static int holdCount = 0;

static float gTempC = NAN;
static float gRainPop = NAN;
static String gCondition = "";
static time_t gWeatherEpoch = 0;

// Pending suggestion awaiting the user's answer in the follow-up window.
static String pendingKey = "";
static String pendingContext = "";
static String pendingTag = "";
static String pendingLabel = "";
static unsigned long pendingSpokenMs = 0;

// Serial-only test overrides (cleared on reboot or `suggest simulate off`).
static bool simActive = false, simDark = false, simRain = false, simClear = false,
             simLate = false, simHot = false;

static bool clockOk(time_t now) { return now > 1700000000; }
static long dayKeyNow() {
  time_t now = time(nullptr);
  if (!clockOk(now)) return 0;
  struct tm t;
  localtime_r(&now, &t);
  return (t.tm_year + 1900) * 1000L + t.tm_yday;
}

static void save() {
  JsonDocument doc;
  JsonArray arr = doc["log"].to<JsonArray>();
  for (int i = 0; i < logCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["k"] = logEntries[i].key;
    o["d"] = logEntries[i].day;
    o["c"] = logEntries[i].context;
    o["s"] = (int)logEntries[i].status;
    o["e"] = (long)logEntries[i].epoch;
  }
  JsonArray off = doc["off"].to<JsonArray>();
  JsonObject dec = doc["dec"].to<JsonObject>();
  for (int i = 0; i < offCount; i++) {
    off.add(offKeys[i]);
    dec[offKeys[i]] = declineCount[i];
  }
  doc["dd"] = declineDayKey;
  doc["dc"] = dailyCount;
  doc["dk"] = dailyDayKey;
  File f = LittleFS.open(SUG_FILE, "w");
  if (!f) { Serial.println("[suggest] could not save"); return; }
  serializeJson(doc, f);
  f.close();
}

void suggestionsBegin() {
  File f = LittleFS.open(SUG_FILE, "r");
  if (!f) return;
  JsonDocument doc;
  if (!deserializeJson(doc, f)) {
    for (JsonObject o : doc["log"].as<JsonArray>()) {
      if (logCount >= MAX_LOG) break;
      logEntries[logCount].key = String((const char*)(o["k"] | ""));
      logEntries[logCount].day = o["d"] | 0L;
      logEntries[logCount].context = String((const char*)(o["c"] | ""));
      logEntries[logCount].status = (uint8_t)(o["s"] | 0);
      logEntries[logCount].epoch = (time_t)(o["e"] | 0L);
      if (logEntries[logCount].key.length()) logCount++;
    }
    for (JsonVariant v : doc["off"].as<JsonArray>()) {
      String k = v.as<String>();
      if (k.length() && offCount < MAX_OFF) {
        offKeys[offCount] = k;
        declineCount[offCount] = doc["dec"][k] | 0;
        offCount++;
      }
    }
    declineDayKey = doc["dd"] | 0L;
    dailyCount = doc["dc"] | 0;
    dailyDayKey = doc["dk"] | 0L;
  }
  f.close();
  Serial.printf("[suggest] loaded %d log entries, %d disabled keys\n", logCount, offCount);
}

void suggestionsSetWeather(float tempC, float todayRainPop, const char* condition, time_t epoch) {
  gTempC = tempC;
  gRainPop = todayRainPop;
  gCondition = condition ? String(condition) : String("");
  gCondition.toLowerCase();
  gWeatherEpoch = epoch;
}

bool suggestionsWeatherFresh() {
  if (WiFi.status() != WL_CONNECTED) return false;
  time_t now = time(nullptr);
  if (!clockOk(now) || !clockOk(gWeatherEpoch)) return false;
  return (now - gWeatherEpoch) <= WEATHER_MAX_AGE_S && !isnan(gTempC);
}

static bool weatherRainy() {
  if (simActive && simClear) return false;
  if (simActive && simRain) return true;
  if (!suggestionsWeatherFresh()) return false;
  bool popHigh = !isnan(gRainPop) && gRainPop >= RAIN_POP_PCT;
  bool condRain = gCondition.indexOf("rain") >= 0 || gCondition.indexOf("drizzle") >= 0 ||
                  gCondition.indexOf("shower") >= 0 || gCondition.indexOf("thunder") >= 0;
  return popHigh || condRain;
}

static bool weatherClear() {
  if (simActive && simClear) return true;
  if (simActive && simRain) return false;
  if (!suggestionsWeatherFresh()) return false;
  bool popLow = isnan(gRainPop) || gRainPop < CLEAR_POP_PCT;
  bool condClear = gCondition.indexOf("rain") < 0 && gCondition.indexOf("drizzle") < 0 &&
                   gCondition.indexOf("shower") < 0 && gCondition.indexOf("thunder") < 0;
  return popLow && condClear;
}

static float weatherTemp() {
  if (simActive && simHot) return 36.0f;
  return gTempC;
}

static bool isOff(const String& key) {
  if (offCount == 0) return false;
  for (int i = 0; i < offCount; i++)
    if (offKeys[i] == "all" || offKeys[i] == key) return true;
  return false;
}

static int offSlot(const String& key) {
  for (int i = 0; i < offCount; i++) if (offKeys[i] == key) return i;
  return -1;
}

static void setOff(const String& key, bool off) {
  if (key != "all" && key.length() > 24) return;
  int slot = offSlot(key);
  if (off) {
    if (slot < 0 && offCount < MAX_OFF) {
      offKeys[offCount] = key;
      declineCount[offCount] = 0;
      offCount++;
    }
  } else if (slot >= 0) {
    for (int i = slot + 1; i < offCount; i++) {
      offKeys[i - 1] = offKeys[i];
      declineCount[i - 1] = declineCount[i];
    }
    offCount--;
    // Re-enabling also clears the learned decline streak.
  }
  save();
}

static bool hasSpokenToday(const String& key, const char* context, long day) {
  for (int i = 0; i < logCount; i++)
    if (logEntries[i].key == key && logEntries[i].day == day &&
        logEntries[i].context == String(context)) return true;
  return false;
}

// An advisory the user explicitly declined should not be "retracted" later.
static bool wasAdvisedToday(const String& key, const char* context, long day) {
  for (int i = 0; i < logCount; i++)
    if (logEntries[i].key == key && logEntries[i].day == day &&
        logEntries[i].context == String(context) &&
        logEntries[i].status != SUG_DECLINED) return true;
  return false;
}

static time_t lastEpochForKey(const String& key) {
  time_t last = 0;
  for (int i = 0; i < logCount; i++)
    if (logEntries[i].key == key && logEntries[i].epoch > last) last = logEntries[i].epoch;
  return last;
}

static void recordSpoken(const String& key, long day, const char* context, uint8_t status) {
  for (int i = 0; i < logCount; i++) {
    if (logEntries[i].key == key && logEntries[i].day == day &&
        logEntries[i].context == String(context)) {
      logEntries[i].status = status;
      logEntries[i].epoch = time(nullptr);
      save();
      return;
    }
  }
  if (logCount >= MAX_LOG) {
    // Drop the oldest entry to make room.
    for (int i = 1; i < logCount; i++) logEntries[i - 1] = logEntries[i];
    logCount--;
  }
  logEntries[logCount].key = key;
  logEntries[logCount].day = day;
  logEntries[logCount].context = String(context);
  logEntries[logCount].status = status;
  logEntries[logCount].epoch = time(nullptr);
  logCount++;
  if (dailyDayKey != day) { dailyDayKey = day; dailyCount = 0; }
  dailyCount++;
  save();
}

// Debounce: a trigger must stay true for TRIGGER_HOLD_MS before it can speak.
static bool held(const String& key, bool condition, unsigned long nowMs) {
  int slot = -1;
  for (int i = 0; i < holdCount; i++) if (holds[i].key == key) { slot = i; break; }
  if (!condition) {
    if (slot >= 0) {
      for (int i = slot + 1; i < holdCount; i++) holds[i - 1] = holds[i];
      holdCount--;
    }
    return false;
  }
  if (slot < 0) {
    if (holdCount >= MAX_HOLDS) return false;
    holds[holdCount].key = key;
    holds[holdCount].since = nowMs;
    holdCount++;
    return false;
  }
  return (nowMs - holds[slot].since) >= TRIGGER_HOLD_MS;
}

static int lampIdx() {
  for (int i = 0; i < remoteCount(); i++)
    if (String(remoteName(i)).equalsIgnoreCase("lamp")) return i;
  return -1;
}

static String lampLabel() {
  int idx = lampIdx();
  return idx >= 0 ? String(remoteLabel(idx)) : String("Desk Lamp");
}

// Morning briefing: fold today's weather into "good morning" and mark those
// advisories as already spoken so they are not repeated minutes later.
String suggestionsMorningLine(long day) {
  if (!suggestionsWeatherFresh() || isOff("all")) return "";
  String line = "";
  float temp = weatherTemp();
  if (!isnan(temp)) {
    char buf[96];
    snprintf(buf, sizeof(buf), " Current temperature is %.0f degrees Celsius.", temp);
    line += buf;
  }
  if (!isOff("umbrella") && weatherRainy()) {
    line += " Rain is likely today, so briefly advise taking an umbrella if they go outside.";
    if (day > 0) recordSpoken("umbrella", day, "rain", SUG_SPOKEN);
  } else if (!isOff("hot_advice") && !isnan(temp) && temp >= HOT_TEMP_C) {
    line += " It is a hot day, so briefly mention staying hydrated.";
    if (day > 0) recordSpoken("hot_advice", day, "hot", SUG_SPOKEN);
  }
  return line;
}

struct Candidate {
  const char* key;
  const char* context;
  String text;
  String tag;
  String label;
  int priority;
};

bool suggestionsNext(long day, int mod, ProactiveEvent& ev) {
  if (day <= 0 || isOff("all")) return false;
  time_t now = time(nullptr);
  if (!clockOk(now)) return false;
  if (dailyDayKey != day) dailyCount = 0;   // daily cap resets automatically
  if (dailyCount >= DAILY_CAP) return false;
  bool quiet = isQuiet(mod, proactiveWakeMinute());
  unsigned long ms = millis();
  int lidx = lampIdx();
  String label = lampLabel();

  Candidate c[5];
  int n = 0;

  // 1) Late night, lamp still on (~22:00, before quiet hours).
  bool lateCond = lidx >= 0 && remoteStateByIndex(lidx) == 1 &&
                  ((simActive && simLate) || (!quiet && mod >= LATE_EARLY && mod <= LATE_LATE));
  if (held("late_lamp", lateCond, ms)) {
    c[n] = {"late_lamp", "late",
            "Sir, it's late night. I recommend you get some sleep. Should I turn off " + label + "?",
            "<<REMOTE:lamp|off>>", label, 100};
    n++;
  }

  // 2) Dark room, lamp off (never suggest turning it on near bedtime).
  float ldrPct = ldrIsReady() ? (float)ldrPercent() : 100.0f;
  bool darkCond = !quiet && mod < NO_LAMP_ON_MIN && lidx >= 0 &&
                  remoteStateByIndex(lidx) == 0 &&
                  ((simActive && simDark) || (!simActive && ldrIsReady() && ldrPct < DARK_PCT));
  if (held("dark_lamp", darkCond, ms)) {
    c[n] = {"dark_lamp", "dark",
            "Sir, the room is dark. Should I turn on " + label + "?",
            "<<REMOTE:lamp|on>>", label, 80};
    n++;
  }

  // 3) Weather context changed: rain cleared, or it cooled down noticeably.
  bool clearedRain = !quiet && weatherRainy() == false && weatherClear() &&
                     !isOff("umbrella") && wasAdvisedToday("umbrella", "rain", day);
  float temp = weatherTemp();
  bool cooled = !isnan(temp) && temp < HOT_TEMP_C - COOL_DELTA_C &&
                !isOff("hot_advice") && wasAdvisedToday("hot_advice", "hot", day);
  if (held("weather_change", clearedRain || cooled, ms)) {
    if (clearedRain) {
      c[n] = {"weather_change", "cleared_rain",
              "Sir, the rain has cleared up. You won't need that umbrella after all.", "", "", 70};
    } else {
      char buf[120];
      snprintf(buf, sizeof(buf), "Sir, it's cooler now, around %.0f degrees Celsius.", temp);
      c[n] = {"weather_change", "cooled", String(buf), "", "", 70};
    }
    n++;
  }

  // 4) Rain today => umbrella advisory.
  if (held("umbrella", !quiet && weatherRainy(), ms)) {
    c[n] = {"umbrella", "rain",
            "Sir, it may rain today. Take an umbrella if you go outside.", "", "", 60};
    n++;
  }

  // 5) Hot day => weather advisory (no fan relay yet, so no device command).
  if (held("hot_advice", !quiet && !isnan(temp) && temp >= HOT_TEMP_C, ms)) {
    char buf[160];
    snprintf(buf, sizeof(buf), "Sir, it's hot today at %.0f degrees. Stay hydrated and keep the room ventilated.", temp);
    c[n] = {"hot_advice", "hot", String(buf), "", "", 50};
    n++;
  }

  // Pick the highest-priority candidate that passes all anti-annoyance rules.
  int best = -1;
  for (int i = 0; i < n; i++) {
    String key = String(c[i].key);
    if (isOff(key)) continue;
    if (hasSpokenToday(key, c[i].context, day)) continue;   // once/day per context
    time_t last = lastEpochForKey(key);
    if (last > 0 && (now - last) < COOLDOWN_S) continue;    // per-key cooldown
    if (best < 0 || c[i].priority > c[best].priority) best = i;
  }
  if (best < 0) return false;

  pendingKey = String(c[best].key);
  pendingContext = String(c[best].context);
  pendingTag = c[best].tag;
  pendingLabel = c[best].label;
  recordSpoken(pendingKey, day, c[best].context, SUG_SPOKEN);
  ev.instruction = c[best].text;
  ev.fallback = c[best].text;
  ev.suggestionKey = pendingKey;
  ev.actionTag = pendingTag;
  ev.actionLabel = pendingLabel;
  Serial.println(String("[suggest] ") + c[best].key + " (" + c[best].context + "): " + c[best].text);
  return true;
}

void suggestionsArmReply() {
  if (pendingKey.length() == 0) return;
  pendingSpokenMs = millis();
}

void suggestionsNoteNoReply() {
  if (pendingKey.length() == 0) return;
  long day = dayKeyNow();
  if (day > 0) recordSpoken(pendingKey, day, pendingContext.c_str(), SUG_IGNORED);
  Serial.println("[suggest] no reply, marked ignored: " + pendingKey);
  pendingKey = ""; pendingContext = ""; pendingTag = ""; pendingLabel = "";
}

struct SuggestionReply suggestionsEvaluateReply(const String& userText) {
  SuggestionReply r;
  if (pendingKey.length() == 0) return r;
  // Stale pending state (e.g. user used the button much later) is discarded.
  if (millis() - pendingSpokenMs > 10UL * 60UL * 1000UL) {
    suggestionsNoteNoReply();
    return r;
  }
  r.pending = true;
  r.key = pendingKey;

  String t = userText;
  t.toLowerCase();
  t.trim();
  bool hasNo = t.indexOf("no") >= 0 || t.indexOf("nope") >= 0 || t.indexOf("nah") >= 0 ||
               t.indexOf("not now") >= 0 || t.indexOf("no need") >= 0 ||
               t.indexOf("don't") >= 0 || t.indexOf("dont ") >= 0 || t.indexOf("leave it") >= 0 ||
               t.indexOf("skip") >= 0 || t.indexOf("later") >= 0 ||
               t.indexOf("nahi") >= 0 || t.indexOf("nahin") >= 0 || t.indexOf("mat karo") >= 0 ||
               t.indexOf("नहीं") >= 0 || t.indexOf("मत करो") >= 0;
  bool hasYes = t.indexOf("yes") >= 0 || t.indexOf("yeah") >= 0 || t.indexOf("yep") >= 0 ||
                t.indexOf("yup") >= 0 || t.indexOf("sure") >= 0 || t.indexOf("okay") >= 0 ||
                t.indexOf("ok ") >= 0 || t == "ok" || t.indexOf("please") >= 0 ||
                t.indexOf("do it") >= 0 || t.indexOf("kar do") >= 0 || t.indexOf("karo") >= 0 ||
                t.indexOf("haan") >= 0 || t.indexOf("ji haan") >= 0 || t.indexOf("theek hai") >= 0 ||
                t.indexOf("thik hai") >= 0 || t.indexOf("हाँ") >= 0 || t.indexOf("हां") >= 0 ||
                t.indexOf("ठीक है") >= 0 || t.indexOf("कर दो") >= 0;

  long day = dayKeyNow();
  if (hasNo && !hasYes) r.no = true;
  else if (hasYes && !hasNo && t.length() <= 60) r.yes = true;
  else r.no = false;   // ambiguous => ignored, never switch hardware

  if (r.yes && pendingTag.length()) {
    r.tag = pendingTag;
    r.confirm = String("Sure, ") + (pendingTag.endsWith("|on") ? "turning on " : "turning off ") +
                pendingLabel + ".";
  }
  if (day > 0) {
    recordSpoken(pendingKey, day, pendingContext.c_str(),
                 r.yes ? SUG_ACCEPTED : (r.no ? SUG_DECLINED : SUG_IGNORED));
  }
  if (r.yes) {
    int slot = offSlot(pendingKey);
    if (slot >= 0) declineCount[slot] = 0;   // accepted resets the learned decline streak
    save();
  } else if (r.no) {
    // Three declines across days = stop offering this suggestion altogether.
    int slot = offSlot(pendingKey);
    if (slot < 0 && offCount < MAX_OFF) {
      offKeys[offCount] = pendingKey;
      declineCount[offCount] = 1;
      offCount++;
      save();
    } else if (slot >= 0) {
      if (declineDayKey != day) { declineDayKey = day; declineCount[slot] = 0; }
      declineCount[slot]++;
      if (declineCount[slot] >= DECLINE_LIMIT) {
        setOff(pendingKey, true);
        Serial.println("[suggest] learned decline, disabling: " + pendingKey);
      } else save();
    }
  }
  Serial.printf("[suggest] reply to %s: %s\n", pendingKey.c_str(),
                r.yes ? "yes" : (r.no ? "no" : "ignored"));
  pendingKey = ""; pendingContext = ""; pendingTag = ""; pendingLabel = "";
  return r;
}

// Deterministic voice opt-outs ("don't give me weather updates", etc.).
bool suggestionsHandleOptOut(const String& text, String& confirm) {
  String t = text;
  t.toLowerCase();
  bool stop = t.indexOf("stop") >= 0 || t.indexOf("don't") >= 0 || t.indexOf("dont ") >= 0 ||
              t.indexOf("no more") >= 0 || t.indexOf("never") >= 0 || t.indexOf("disable") >= 0 ||
              t.indexOf("turn off") >= 0 || t.indexOf("बंद") >= 0;
  // Require wording about Ruby's suggestions/updates, so "turn off the lamp"
  // is never mistaken for an opt-out.
  bool meta = t.indexOf("suggest") >= 0 || t.indexOf("update") >= 0 || t.indexOf("nudge") >= 0 ||
              t.indexOf("ask") >= 0 || t.indexOf("remind") >= 0 || t.indexOf("alert") >= 0 ||
              t.indexOf("bring up") >= 0 || t.indexOf("tell me") >= 0 || t.indexOf("सुझाव") >= 0;
  if (!stop || !meta) return false;
  bool weather = t.indexOf("weather") >= 0 || t.indexOf("umbrella") >= 0 ||
                 t.indexOf("rain") >= 0 || t.indexOf("forecast") >= 0 || t.indexOf("मौसम") >= 0;
  bool lamp = t.indexOf("lamp") >= 0 || t.indexOf("light") >= 0 || t.indexOf("room is dark") >= 0 ||
              t.indexOf("लैंप") >= 0 || t.indexOf("लाइट") >= 0;
  bool all = t.indexOf("suggestion") >= 0 && (t.indexOf("all") >= 0 || t.indexOf("every") >= 0);
  if (all || (weather && lamp)) {
    setOff("all", true);
    confirm = "Okay, I'll stop all context suggestions.";
  } else if (weather) {
    setOff("umbrella", true);
    setOff("hot_advice", true);
    setOff("weather_change", true);
    confirm = "Okay, I won't give weather updates anymore.";
  } else if (lamp) {
    setOff("dark_lamp", true);
    setOff("late_lamp", true);
    confirm = "Okay, I won't ask about the lamp anymore.";
  } else if (t.indexOf("suggestion") >= 0 || t.indexOf("update") >= 0 || t.indexOf("nudge") >= 0) {
    setOff("all", true);
    confirm = "Okay, I'll stop all context suggestions.";
  } else {
    return false;
  }
  Serial.println("[suggest] opt-out: " + confirm);
  return true;
}

String suggestionsProcessTag(const String& body) {
  int bar = body.indexOf('|');
  String key = bar > 0 ? body.substring(0, bar) : body;
  String val = bar > 0 ? body.substring(bar + 1) : String("");
  key.trim(); key.toLowerCase();
  val.trim(); val.toLowerCase();
  if (!key.length() || (val != "on" && val != "off")) return " Sorry, I could not change that suggestion.";
  setOff(key, val == "off");
  return "";
}

static const char* const SUGGEST_KEYS[] = {
  "umbrella", "hot_advice", "dark_lamp", "late_lamp", "weather_change", "all"
};

String suggestionsPromptText() {
  String p = "CONTEXT SUGGESTIONS: You sometimes speak first with a short weather precaution or a question "
             "before turning a lamp on/off. Never switch a relay without the user's explicit consent. "
             "Only when the user explicitly asks to stop or restart these suggestions, use "
             "<<SUGGEST:name|off>> or <<SUGGEST:name|on>>, where name is umbrella, hot_advice, dark_lamp, "
             "late_lamp, weather_change, or all.\n";
  if (offCount) {
    p += "Disabled suggestions: ";
    for (int i = 0; i < offCount; i++) p += String(offKeys[i]) + (i + 1 < offCount ? ", " : "");
    p += "\n";
  }
  return p;
}

String suggestionsStatusText() {
  char buf[160];
  float temp = weatherTemp();
  snprintf(buf, sizeof(buf), "[suggest] daily=%d/%d weather=%s temp=%.1f rainPop=%.0f%% sim=%s\n",
           dailyCount, DAILY_CAP, suggestionsWeatherFresh() ? "fresh" : "stale",
           isnan(temp) ? -99.0f : temp, isnan(gRainPop) ? -1.0f : gRainPop,
           simActive ? "on" : "off");
  String out = buf;
  for (int i = 0; i < logCount; i++) {
    out += String("  ") + logEntries[i].key + " day=" + logEntries[i].day +
           " ctx=" + logEntries[i].context + " status=" + logEntries[i].status + "\n";
  }
  out += "[suggest] disabled: ";
  if (!offCount) out += "(none)";
  for (int i = 0; i < offCount; i++) out += String(offKeys[i]) + (i + 1 < offCount ? ", " : "");
  out += "\n";
  return out;
}

void suggestionsHandleSerial(const String& line) {
  if (!line.startsWith("suggest")) return;
  String rest = line.substring(7);
  rest.trim();
  rest.toLowerCase();
  if (rest.length() == 0 || rest == "help") {
    Serial.println("[suggest] commands: list | reset | off <key|all> | on <key|all> | "
                   "simulate dark|rain|clear|hot|late|off");
    Serial.println("[suggest] keys: umbrella, hot_advice, dark_lamp, late_lamp, weather_change, all");
  } else if (rest == "list") {
    Serial.print(suggestionsStatusText());
  } else if (rest == "reset") {
    logCount = 0; offCount = 0; dailyCount = 0; dailyDayKey = 0; declineDayKey = 0;
    holdCount = 0;
    pendingKey = ""; pendingTag = ""; pendingLabel = "";
    LittleFS.remove(SUG_FILE);
    Serial.println("[suggest] reset done");
  } else if (rest.startsWith("off ") || rest.startsWith("on ")) {
    bool on = rest.startsWith("on ");
    String key = rest.substring(3);
    key.trim();
    bool known = key == "all";
    for (const char* k : SUGGEST_KEYS) if (key == k) known = true;
    if (!known) Serial.println("[suggest] unknown key: " + key);
    else { setOff(key, !on); Serial.printf("[suggest] %s %s\n", on ? "enabled" : "disabled", key.c_str()); }
  } else if (rest.startsWith("simulate")) {
    String s = rest.substring(8);
    s.trim();
    simActive = s != "off";
    simDark = simRain = simClear = simHot = simLate = false;
    if (s == "dark") simDark = true;
    else if (s == "rain") simRain = true;
    else if (s == "clear") simClear = true;
    else if (s == "hot") simHot = true;
    else if (s == "late") simLate = true;
    else if (s != "off") Serial.println("[suggest] unknown simulation: " + s);
    Serial.println(String("[suggest] simulate: ") + (simActive ? s : "off"));
  }
}
