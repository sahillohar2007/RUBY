#include "proactive.h"
#include "suggestions.h"
#include "time_tools.h"
#include "schedule_logic.h"
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <time.h>

#define PRO_FILE       "/reminders.json"
#define MAX_REMINDERS  20
#define MIN_GAP_MS     60000UL   // never two proactive messages back to back

struct Reminder { time_t due; String text; };
static Reminder rem[MAX_REMINDERS];
static int remCount = 0;
static bool morningOn = true, nightOn = true, waterOn = true, nudgeOn = true;
static long lastMorning = 0, lastNight = 0, lastNudge = 0, lastWater = 0;  // day keys, survive reboot
static int wakeMin = DEFAULT_WAKE_MIN;
static unsigned long lastSpokeMs = 0, lastCheckMs = 0;

static bool clockOk(time_t now) { return now > 1700000000; }

int proactiveWakeMinute() { return wakeMin; }

int proactiveReminderCount() { return remCount; }

bool proactiveReminderAt(int index, time_t& due, String& text) {
  if (index < 0 || index >= remCount) return false;
  due = rem[index].due;
  text = rem[index].text;
  return true;
}

bool proactiveRoutineEnabled(uint8_t index) {
  switch (index) {
    case 0: return morningOn;
    case 1: return waterOn;
    case 2: return nightOn;
    case 3: return nudgeOn;
    default: return false;
  }
}

static void save() {
  JsonDocument doc;
  JsonArray arr = doc["r"].to<JsonArray>();
  for (int i = 0; i < remCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["due"] = (long)rem[i].due;
    o["text"] = rem[i].text;
  }
  doc["wk"] = wakeMin;
  doc["mo"] = morningOn; doc["no"] = nightOn; doc["wo"] = waterOn; doc["so"] = nudgeOn;
  doc["lm"] = lastMorning; doc["ln"] = lastNight; doc["ls"] = lastNudge; doc["lw"] = lastWater;
  File f = LittleFS.open(PRO_FILE, "w");
  if (!f) { Serial.println("Proactive: could not save."); return; }
  serializeJson(doc, f);
  f.close();
}

void proactiveBegin() {
  suggestionsBegin();
  File f = LittleFS.open(PRO_FILE, "r");
  if (!f) return;
  JsonDocument doc;
  if (!deserializeJson(doc, f)) {
    for (JsonObject o : doc["r"].as<JsonArray>()) {
      if (remCount >= MAX_REMINDERS) break;
      rem[remCount].due = (time_t)(o["due"] | 0L);
      rem[remCount].text = String((const char*)(o["text"] | ""));
      remCount++;
    }
    wakeMin = doc["wk"] | DEFAULT_WAKE_MIN;
    morningOn = doc["mo"] | true; nightOn = doc["no"] | true;
    waterOn = doc["wo"] | true;   nudgeOn = doc["so"] | true;
    lastMorning = doc["lm"] | 0L; lastNight = doc["ln"] | 0L;
    lastNudge = doc["ls"] | 0L;   lastWater = doc["lw"] | 0L;
  }
  f.close();
  Serial.printf("Proactive: %d reminders loaded.\n", remCount);
}

static void removeAt(int i) {
  for (int j = i + 1; j < remCount; j++) rem[j - 1] = rem[j];
  rem[--remCount].text = "";
}

bool proactiveNext(ProactiveEvent& ev) {
  if (millis() - lastCheckMs < 1000) return false;
  lastCheckMs = millis();
  time_t now = time(nullptr);
  if (!clockOk(now)) return false;
  if (lastSpokeMs && millis() - lastSpokeMs < MIN_GAP_MS) return false;

  struct tm t;
  localtime_r(&now, &t);
  int mod = t.tm_hour * 60 + t.tm_min;
  long day = (t.tm_year + 1900) * 1000L + t.tm_yday;
  bool quiet = isQuiet(mod, wakeMin);
  bool found = false;

  // 1) reminders: drop stale or quiet-hour ones, speak the first due one
  for (int i = 0; i < remCount && !found;) {
    if (rem[i].due > now) { i++; continue; }
    if (quiet || now - rem[i].due > GRACE_MIN * 60) {
      Serial.println("Proactive: skipped reminder: " + rem[i].text);
    } else {
      ev.instruction = "A reminder the user set is due now: \"" + rem[i].text + "\". Remind them.";
      ev.fallback = "Reminder: " + rem[i].text;
      found = true;
    }
    removeAt(i);
    save();
  }

  // 2) routines
  if (!found && nightOn && lastNight != day && isDueNow(mod, NIGHT_MIN)) {
    lastNight = day; found = true;
    ev.instruction = "Say good night. Mention something for tomorrow only if the saved facts clearly show it.";
    ev.fallback = "Good night.";
  }
  if (!found && !quiet) {
    int slot = waterSlotDue(mod);
    if (morningOn && lastMorning != day && isDueNow(mod, wakeMin)) {
      lastMorning = day; found = true;
      ev.instruction = "Say good morning. Mention today's plans only if the saved facts clearly show them." +
                       suggestionsMorningLine(day);
      ev.fallback = "Good morning.";
    } else if (waterOn && slot >= 0 && lastWater != day * 1440 + slot) {
      lastWater = day * 1440 + slot; found = true;
      ev.instruction = "Ask the user whether they have had some water.";
      ev.fallback = "Did you drink water?";
    } else if (nudgeOn && lastNudge != day && isDueNow(mod, NUDGE_MIN)) {
      lastNudge = day; found = true;
      ev.instruction = "Using only the saved facts and today's date, give one useful nudge, such as preparing "
                       "for something tomorrow. If nothing is clearly useful, reply with exactly NONE.";
      ev.fallback = "";
    }
  }

  // 3) Context suggestions (weather / ambient light / late night); they obey
  //    quiet hours themselves so serial simulation can be tested at any hour.
  if (!found) found = suggestionsNext(day, mod, ev);

  if (found) { lastSpokeMs = millis(); save(); }
  return found;
}

// "+20" = in 20 minutes, "2026-12-21 17:00" = that local time. 0 = invalid.
static time_t parseWhen(const String& w) {
  time_t now = time(nullptr);
  if (!clockOk(now)) return 0;
  if (w.startsWith("+")) {
    long mins = w.substring(1).toInt();
    return mins > 0 ? now + mins * 60 : 0;
  }
  int y, mo, d, h, mi;
  if (sscanf(w.c_str(), "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5) return 0;
  struct tm t = {};
  t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d;
  t.tm_hour = h; t.tm_min = mi; t.tm_isdst = -1;
  time_t due = mktime(&t);
  return due > now ? due : 0;
}

String proactiveProcessTags(const String& in) {
  String out = "";
  bool changed = false, failed = false, badWake = false;
  int i = 0;
  while (i < (int)in.length()) {
    int s = in.indexOf("<<", i);
    int e = s < 0 ? -1 : in.indexOf(">>", s + 2);
    if (e < 0) { out += in.substring(i); break; }
    out += in.substring(i, s);
    String tag = in.substring(s + 2, e);
    i = e + 2;
    if (tag.startsWith("REMIND:")) {
      int bar = tag.indexOf('|');
      time_t due = bar > 0 ? parseWhen(tag.substring(7, bar)) : 0;
      String text = bar > 0 ? tag.substring(bar + 1) : String("");
      text.trim();
      if (due && text.length() && remCount < MAX_REMINDERS) {
        rem[remCount].due = due; rem[remCount].text = text; remCount++; changed = true;
      } else failed = true;
    } else if (tag.startsWith("CANCEL:")) {
      String key = tag.substring(7);
      key.trim(); key.toLowerCase();
      for (int k = remCount - 1; k >= 0 && key.length(); k--) {
        String low = rem[k].text;
        low.toLowerCase();
        if (key == "all" || low.indexOf(key) >= 0) { removeAt(k); changed = true; }
      }
    } else if (tag.startsWith("WAKE:")) {
      int h, m;   // accept 03:00 to 12:00 only, so a misheard time can't silence the whole day
      if (sscanf(tag.c_str() + 5, "%d:%d", &h, &m) == 2 && h >= 3 && m >= 0 && m < 60 && h * 60 + m <= 12 * 60) {
        wakeMin = h * 60 + m; changed = true;
      } else badWake = true;
    } else if (tag.startsWith("ROUTINE:")) {
      bool on = tag.endsWith("|on");
      String name = tag.substring(8, tag.indexOf('|'));
      if (name == "water") waterOn = on;
      else if (name == "morning") morningOn = on;
      else if (name == "night") nightOn = on;
      else if (name == "nudge") nudgeOn = on;
      changed = true;
    } else if (tag.startsWith("SUGGEST:")) {
      out += suggestionsProcessTag(tag.substring(8));
      changed = true;
    } else {
      out += in.substring(s, e + 2);   // hardware tag etc., keep it
    }
  }
  if (changed) save();
  out.trim();
  if (failed) out += " Sorry, I could not save that reminder.";
  if (badWake) out += " Sorry, the wake up time has to be between 3 AM and noon.";
  return out;
}

String proactivePromptText() {
  String p = "REMINDERS: Reminders are spoken notifications only — they NEVER perform hardware actions. "
             "To set one use <<REMIND:+MINUTES|what to say>> or <<REMIND:YYYY-MM-DD HH:MM|what to say>> (24-hour, "
             "next future occurrence). The reminder text must be a message to speak to the user, not an action tag. "
             "If the user asks to do a device action after a delay (for example \"turn off relay after 2 minutes\"), "
             "do NOT do the action now and do NOT schedule it as a silent action; instead set a reminder that tells the user "
             "to do it, e.g. <<REMIND:+2|turn off the relay now>> and clearly say you will remind them (you cannot perform delayed hardware actions yet). "
             "To snooze, set a new +MINUTES reminder with the same text. To cancel use "
             "<<CANCEL:keyword>> or <<CANCEL:all>>. To stop or restart a routine use <<ROUTINE:name|off>> or "
             "<<ROUTINE:name|on>>, name = water, morning, night or nudge. To change the wake up time, only when asked, use "
             "<<WAKE:HH:MM>> (24-hour). Nothing is spoken from 22:30 to the wake up time except good night, so warn "
             "the user if a reminder falls then.\n";
  p += suggestionsPromptText() + timeToolsPromptText();
  char w[48];
  snprintf(w, sizeof(w), "Wake up time: %02d:%02d\nPending reminders:\n", wakeMin / 60, wakeMin % 60);
  p += w;
  if (remCount == 0) p += "- (none)\n";
  for (int i = 0; i < remCount; i++) {
    struct tm t;
    localtime_r(&rem[i].due, &t);
    char b[24];
    strftime(b, sizeof(b), "%d %b %H:%M", &t);
    p += String("- ") + b + " " + rem[i].text + "\n";
  }
  return p;
}