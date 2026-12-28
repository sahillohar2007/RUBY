#include "agent.h"
#include <ArduinoJson.h>
#include "remote_devices.h"
#include "scenes.h"
#include "proactive.h"
#include "time_tools.h"
#include "hardware_registry.h"
#include "rgb_led.h"
#include "servo_component.h"

extern bool memoryApplyTag(const String& body, String& what, String& detail);

// ----------------------------------------------------------------------------
// Tag classification: hardware is allowed directly, but reserved pins and
// invented tag names are rejected in code, not by the prompt.
// ----------------------------------------------------------------------------
static String normalizeTag(const String& body) {
  String t = body;
  t.trim();
  return t;
}

static int splitCols(const String& s, String out[], int max) {
  int n = 0, start = 0;
  while (n < max - 1) {
    int bar = s.indexOf(':', start);
    if (bar < 0) break;
    out[n++] = s.substring(start, bar);
    start = bar + 1;
  }
  out[n++] = s.substring(start);
  return n;
}

static bool parsePin(const String& s, int& pin) {
  if (s.length() == 0 || s.length() > 3) return false;
  for (int i = 0; i < (int)s.length(); i++)
    if (s[i] < '0' || s[i] > '9') return false;
  pin = s.toInt();
  return pin >= 0 && pin <= 48;
}

AgentTagClass agentClassifyTag(const String& body) {
  String t = normalizeTag(body);
  if (t == "DEVICES") return AgentTagClass::NotAnAction;
  if (t == "FORGET_ALL" || t == "ALL_OFF") return AgentTagClass::Allowed;

  String f[4];
  int n = splitCols(t, f, 4);
  if (n < 2) return AgentTagClass::Reject;

  // Non-physical actions: reminders, memory (SEARCH runs deterministically before the LLM call)
  if (f[0] == "REMIND" || f[0] == "CANCEL" || f[0] == "ROUTINE" || f[0] == "WAKE" ||
      f[0] == "SUGGEST" || f[0] == "ALARM" || f[0] == "ALARM_CANCEL" ||
      f[0] == "TIMER" || f[0] == "TIMER_CANCEL" || f[0] == "STOPWATCH" ||
      f[0] == "REMEMBER" || f[0] == "FORGET") {
    return f[1].length() ? AgentTagClass::Allowed : AgentTagClass::Reject;
  }

  if (f[0] == "REMOTE") {
    int bar = f[1].indexOf('|');
    if (bar <= 0) return AgentTagClass::Reject;
    String name = f[1].substring(0, bar);
    String value = f[1].substring(bar + 1);
    name.trim(); value.trim(); value.toLowerCase();
    return (name.length() && (value == "on" || value == "off"))
             ? AgentTagClass::Allowed : AgentTagClass::Reject;
  }

  if (n < 3) return AgentTagClass::Reject;
  String op = f[1];
  int pin = -1;

  if (f[0] == "GPIO") {
    if (!parsePin(f[2], pin) || isPinBlocked(pin)) return AgentTagClass::Reject;
    if (op == "color" || op == "seq_start" || op == "seq_stop") {
      return pin == RGB_LED_PIN ? AgentTagClass::Allowed : AgentTagClass::Reject;
    }
    if (op == "read" || op == "analogread" ||
        op == "write" || op == "pulse" || op == "blink_start" || op == "blink_stop" ||
        op == "pwm" || op == "tone") return AgentTagClass::Allowed;
    return AgentTagClass::Reject;
  }
  if (f[0] == "SERVO") {
    if (!parsePin(f[2], pin) || isPinReserved(pin)) return AgentTagClass::Reject;
    if (op == "attach" || op == "write" || op == "writeus" || op == "detach")
      return AgentTagClass::Allowed;
    return AgentTagClass::Reject;
  }
  return AgentTagClass::Reject;
}

static bool actionInt(JsonObjectConst args, const char* key, int minValue, int maxValue, int& value) {
  JsonVariantConst v = args[key];
  if (!v.is<int>()) return false;
  value = v.as<int>();
  return value >= minValue && value <= maxValue;
}

static bool actionBool(JsonObjectConst args, const char* key, bool& value) {
  JsonVariantConst v = args[key];
  if (!v.is<bool>()) return false;
  value = v.as<bool>();
  return true;
}

static bool actionText(JsonObjectConst args, const char* key, size_t maxLength, String& value,
                       bool allowPipe = false) {
  JsonVariantConst v = args[key];
  if (!v.is<const char*>()) return false;
  value = v.as<const char*>();
  value.trim();
  if (!value.length() || value.length() > maxLength ||
      value.indexOf('<') >= 0 || value.indexOf('>') >= 0 ||
      (!allowPipe && value.indexOf('|') >= 0)) return false;
  return true;
}

static bool onlyActionFields(JsonObjectConst args, const char* allowed) {
  String haystack = String("|") + allowed + "|";
  for (JsonPairConst pair : args) {
    String key = pair.key().c_str();
    if (key == "action") continue;
    String needle = String("|") + key + "|";
    if (haystack.indexOf(needle) < 0) return false;
  }
  return true;
}

static bool makeActionTag(JsonObjectConst args, String& tag) {
  JsonVariantConst actionValue = args["action"];
  if (!actionValue.is<const char*>()) return false;
  String action = actionValue.as<const char*>();
  int pin = -1, a = 0, b = 0, c = 0;
  bool state = false, daily = false;
  String name, value, label;
  if (action == "gpio_write") {
    if (!onlyActionFields(args, "pin|state") || !actionInt(args, "pin", 0, 48, pin) ||
        !actionBool(args, "state", state)) return false;
    tag = "GPIO:write:" + String(pin) + ":" + String(state ? 1 : 0);
  } else if (action == "gpio_pulse") {
    if (!onlyActionFields(args, "pin|count|interval_ms") || !actionInt(args, "pin", 0, 48, pin) ||
        !actionInt(args, "count", 1, 100, a) || !actionInt(args, "interval_ms", 1, 60000, b)) return false;
    tag = "GPIO:pulse:" + String(pin) + ":" + String(a) + ":" + String(b);
  } else if (action == "gpio_blink_start" || action == "gpio_blink_stop" ||
             action == "gpio_read" || action == "gpio_analog_read" ||
             action == "rgb_sequence_stop") {
    if (!onlyActionFields(args, action == "gpio_blink_start" ? "pin|interval_ms" : "pin") ||
        !actionInt(args, "pin", 0, 48, pin)) return false;
    if (action == "gpio_blink_start") {
      if (!actionInt(args, "interval_ms", 1, 60000, a)) return false;
      tag = "GPIO:blink_start:" + String(pin) + ":" + String(a);
    } else if (action == "gpio_blink_stop") tag = "GPIO:blink_stop:" + String(pin);
    else if (action == "gpio_read") tag = "GPIO:read:" + String(pin);
    else if (action == "gpio_analog_read") tag = "GPIO:analogread:" + String(pin);
    else {
      if (pin != RGB_LED_PIN) return false;
      tag = "GPIO:seq_stop:" + String(pin);
    }
  } else if (action == "gpio_pwm") {
    if (!onlyActionFields(args, "pin|duty") || !actionInt(args, "pin", 0, 48, pin) ||
        !actionInt(args, "duty", 0, 255, a)) return false;
    tag = "GPIO:pwm:" + String(pin) + ":" + String(a);
  } else if (action == "gpio_tone") {
    if (!onlyActionFields(args, "pin|frequency_hz|duration_ms") ||
        !actionInt(args, "pin", 0, 48, pin) || !actionInt(args, "frequency_hz", 1, 20000, a) ||
        !actionInt(args, "duration_ms", 1, 60000, b)) return false;
    tag = "GPIO:tone:" + String(pin) + ":" + String(a) + ":" + String(b);
  } else if (action == "rgb_sequence_start") {
    if (!onlyActionFields(args, "pin|sequence") || !actionInt(args, "pin", RGB_LED_PIN, RGB_LED_PIN, pin) ||
        !actionText(args, "sequence", 128, value, true) || value.indexOf('|') >= 0) return false;
    tag = "GPIO:seq_start:" + String(pin) + ":" + value;
  } else if (action == "rgb_set_color") {
    if (!onlyActionFields(args, "pin|red|green|blue") ||
        !actionInt(args, "pin", RGB_LED_PIN, RGB_LED_PIN, pin) ||
        !actionInt(args, "red", 0, 255, a) || !actionInt(args, "green", 0, 255, b) ||
        !actionInt(args, "blue", 0, 255, c)) return false;
    tag = "GPIO:color:" + String(pin) + ":" + String(a) + ":" + String(b) + ":" + String(c);
  } else if (action == "servo_attach" || action == "servo_detach") {
    if (!onlyActionFields(args, "pin") || !actionInt(args, "pin", 0, 48, pin)) return false;
    tag = String("SERVO:") + (action == "servo_attach" ? "attach:" : "detach:") + String(pin);
  } else if (action == "servo_write" || action == "servo_write_microseconds") {
    if (!onlyActionFields(args, action == "servo_write" ? "pin|angle" : "pin|microseconds") ||
        !actionInt(args, "pin", 0, 48, pin)) return false;
    if (action == "servo_write") {
      if (!actionInt(args, "angle", 0, 180, a)) return false;
      tag = "SERVO:write:" + String(pin) + ":" + String(a);
    } else {
      if (!actionInt(args, "microseconds", 400, 2600, a)) return false;
      tag = "SERVO:writeus:" + String(pin) + ":" + String(a);
    }
  } else if (action == "remote_set") {
    if (!onlyActionFields(args, "name|state") || !actionText(args, "name", 15, name) ||
        !actionBool(args, "state", state)) return false;
    tag = "REMOTE:" + name + (state ? "|on" : "|off");
  } else if (action == "all_off") {
    if (!onlyActionFields(args, "")) return false;
    tag = "ALL_OFF";
  } else if (action == "reminder_set") {
    if (!onlyActionFields(args, "when|text") || !actionText(args, "when", 24, value) ||
        !actionText(args, "text", 100, label)) return false;
    tag = "REMIND:" + value + "|" + label;
  } else if (action == "reminder_cancel") {
    if (!onlyActionFields(args, "target") || !actionText(args, "target", 80, value)) return false;
    tag = "CANCEL:" + value;
  } else if (action == "routine_set") {
    if (!onlyActionFields(args, "name|enabled") || !actionText(args, "name", 10, name) ||
        !actionBool(args, "enabled", state)) return false;
    name.toLowerCase();
    if (name != "water" && name != "morning" && name != "night" && name != "nudge") return false;
    tag = "ROUTINE:" + name + (state ? "|on" : "|off");
  } else if (action == "wake_time_set") {
    if (!onlyActionFields(args, "hour|minute") || !actionInt(args, "hour", 3, 12, a) ||
        !actionInt(args, "minute", 0, 59, b) || (a == 12 && b != 0)) return false;
    char time[6];
    snprintf(time, sizeof(time), "%02d:%02d", a, b);
    tag = String("WAKE:") + time;
  } else if (action == "suggestion_set") {
    if (!onlyActionFields(args, "name|enabled") || !actionText(args, "name", 20, name) ||
        !actionBool(args, "enabled", state)) return false;
    name.toLowerCase();
    if (name != "umbrella" && name != "hot_advice" && name != "dark_lamp" &&
        name != "late_lamp" && name != "weather_change" && name != "all") return false;
    tag = "SUGGEST:" + name + (state ? "|on" : "|off");
  } else if (action == "alarm_set") {
    if (!onlyActionFields(args, "hour|minute|daily|name") ||
        !actionInt(args, "hour", 0, 23, a) || !actionInt(args, "minute", 0, 59, b) ||
        !actionBool(args, "daily", daily)) return false;
    if (args["name"].isNull()) label = "Alarm";
    else if (!actionText(args, "name", 23, label)) return false;
    char time[6];
    snprintf(time, sizeof(time), "%02d:%02d", a, b);
    tag = String("ALARM:") + time + "|" + label + (daily ? "|daily" : "");
  } else if (action == "alarm_cancel") {
    if (!onlyActionFields(args, "target") || !actionText(args, "target", 24, value)) return false;
    value.toLowerCase();
    if (value != "all") {
      if (value.length() != 5 || value[2] != ':' ||
          value[0] < '0' || value[0] > '9' || value[1] < '0' || value[1] > '9' ||
          value[3] < '0' || value[3] > '9' || value[4] < '0' || value[4] > '9' ||
          value.substring(0, 2).toInt() > 23 || value.substring(3).toInt() > 59) return false;
    }
    tag = "ALARM_CANCEL:" + value;
  } else if (action == "timer_set") {
    if (!onlyActionFields(args, "duration|name") || !actionText(args, "duration", 20, value)) return false;
    if (args["name"].isNull()) label = "Timer";
    else if (!actionText(args, "name", 23, label)) return false;
    tag = "TIMER:" + value + "|" + label;
  } else if (action == "timer_cancel") {
    if (!onlyActionFields(args, "target") || !actionText(args, "target", 24, value)) return false;
    value.toLowerCase();
    if (value != "all") {
      if (value.length() > 2) return false;
      for (int i = 0; i < (int)value.length(); i++)
        if (value[i] < '0' || value[i] > '9') return false;
      if (value.toInt() < 1 || value.toInt() > 8) return false;
    }
    tag = "TIMER_CANCEL:" + value;
  } else if (action == "stopwatch") {
    if (!onlyActionFields(args, "command") || !actionText(args, "command", 6, value) ||
        (value != "start" && value != "stop" && value != "lap" && value != "reset")) return false;
    tag = "STOPWATCH:" + value;
  } else if (action == "remember") {
    if (!onlyActionFields(args, "fact") || !actionText(args, "fact", 120, value)) return false;
    tag = "REMEMBER:" + value;
  } else if (action == "forget") {
    if (!onlyActionFields(args, "keyword") || !actionText(args, "keyword", 80, value)) return false;
    tag = "FORGET:" + value;
  } else if (action == "forget_all") {
    if (!onlyActionFields(args, "")) return false;
    tag = "FORGET_ALL";
  } else {
    return false;
  }
  return agentClassifyTag(tag) == AgentTagClass::Allowed;
}

bool agentDecodeToolCalls(const String& toolCallsJson, String* outActions, int maxActions,
                          int& actionCount, String& error, bool allowHardware) {
  actionCount = 0;
  error = "";
  JsonDocument calls;
  if (deserializeJson(calls, toolCallsJson) || !calls.is<JsonArray>()) {
    error = "malformed tool call list";
    return false;
  }
  JsonArrayConst array = calls.as<JsonArrayConst>();
  if ((int)array.size() > maxActions) {
    error = "too many requested actions";
    return false;
  }
  String decoded[AGENT_MAX_TOOL_CALLS];
  if (maxActions > AGENT_MAX_TOOL_CALLS) {
    error = "action limit exceeds validator capacity";
    return false;
  }
  for (JsonObjectConst call : array) {
    String toolName = call["name"] | "";
    JsonVariantConst rawArgs = call["arguments"];
    JsonDocument argDoc;
    JsonObjectConst args;
    if (toolName == "ruby_action") {
      // Legacy wrapper format: action name is inside arguments.
      if (!rawArgs.is<JsonObjectConst>()) {
        error = "unsupported or malformed tool call";
        return false;
      }
      args = rawArgs.as<JsonObjectConst>();
    } else {
      // Per-action function: the function name is the action. "action" in
      // arguments is ignored so model text cannot override the validated name.
      JsonObject obj = argDoc.to<JsonObject>();
      obj["action"] = toolName.c_str();
      JsonObjectConst supplied;
      if (rawArgs.is<JsonObjectConst>()) {
        supplied = rawArgs.as<JsonObjectConst>();
      } else if (rawArgs.is<const char*>()) {
        JsonDocument parsed;
        if (deserializeJson(parsed, rawArgs.as<const char*>()) || !parsed.is<JsonObjectConst>()) {
          error = "malformed function arguments";
          return false;
        }
        supplied = parsed.as<JsonObjectConst>();
      } else {
        error = "malformed function arguments";
        return false;
      }
      for (JsonPairConst p : supplied) {
        if (String(p.key().c_str()) != "action") obj[p.key()] = p.value();
      }
      args = obj;
    }
    String tag;
    if (!makeActionTag(args, tag)) {
      error = "action arguments failed validation";
      return false;
    }
    if (!allowHardware &&
        (tag.startsWith("GPIO:") || tag.startsWith("SERVO:") ||
         tag.startsWith("REMOTE:") || tag == "ALL_OFF")) {
      error = "hardware action was not enabled for this request";
      return false;
    }
    decoded[actionCount++] = tag;
  }
  for (int i = 0; i < actionCount; i++) outActions[i] = decoded[i];
  return true;
}

String agentActionPromptText() {
  return
    "Use the matching action function for every requested action; never write action markup in message text. "
    "Each function call performs exactly one action. Available actions: gpio_write (pin,state), "
    "gpio_pulse (pin,count,interval_ms), gpio_blink_start (pin,interval_ms), gpio_blink_stop (pin), "
    "gpio_pwm (pin,duty), gpio_tone (pin,frequency_hz,duration_ms), gpio_read (pin), gpio_analog_read (pin), "
    "rgb_set_color (pin=48,red,green,blue), rgb_sequence_start (pin=48,sequence), rgb_sequence_stop (pin=48), "
    "servo_attach/write/write_microseconds/detach (pin; attach before write; write uses angle, "
    "write_microseconds uses microseconds), "
    "remote_set (name,state), all_off, reminder_set (when,text), reminder_cancel (target), "
    "routine_set (name,enabled), wake_time_set (hour,minute), suggestion_set (name,enabled), "
    "alarm_set (hour,minute,daily,name), alarm_cancel (target time or all), timer_set (duration,name), "
    "timer_cancel (one-based timer number or all), stopwatch (command=start/stop/lap/reset), "
    "remember (fact), forget (keyword), forget_all. GPIO state uses gpio_write; blink_start continues until "
    "blink_stop, while gpio_pulse stops after its requested count. RGB pin 48 remembers its color: use "
    "rgb_set_color for a named color, and pair it with the requested on/blink/pulse action when both are asked "
    "for in the same turn. Common RGB values: red 255,0,0; green 0,255,0; blue 0,0,255; "
    "yellow 255,255,0; purple 143,0,255; orange 255,140,0; white 255,255,255. "
    "RGB sequences use up to eight semicolon-separated R,G,B,MS steps, for example "
    "\"255,0,0,1000;0,0,255,1000\". Use only a finite requested pulse count; never turn a one-shot request "
    "into continuous blinking. Only call actions explicitly requested by the user. "
    "Never use GPIO control for a remote device; use remote_set with an exact registered name. "
    "The configured default servo pin is " + String(DEFAULT_SERVO_PIN) + ".";
}

static bool addStep(AgentStep* steps, int& n, int maxSteps, const String& what, bool ok, const String& detail) {
  if (n >= maxSteps) return false;
  steps[n].what = what;
  steps[n].ok = ok;
  steps[n].detail = detail;
  n++;
  return true;
}

struct HardwareStepCtx {
  AgentStep* steps;
  int* n;
  int maxSteps;
  bool* overflow;
};

static void onHardwareStep(const String& what, bool ok, const String& detail, void* rawCtx) {
  HardwareStepCtx* ctx = static_cast<HardwareStepCtx*>(rawCtx);
  if (!addStep(ctx->steps, *ctx->n, ctx->maxSteps, what, ok, detail)) *ctx->overflow = true;
}

int agentRunTags(String& text, AgentStep* steps, int maxSteps) {
  int n = 0;
  String out = "";
  int i = 0;
  bool overflow = false;
  while (i < (int)text.length()) {
    int s = text.indexOf("<<", i);
    int e = s < 0 ? -1 : text.indexOf(">>", s + 2);
    if (e < 0) { out += text.substring(i); break; }
    out += text.substring(i, s);
    String body = text.substring(s + 2, e);
    body.trim();
    i = e + 2;

    if (body.startsWith("REMOTE:")) {
      int bar = body.indexOf('|');
      String name = bar > 0 ? body.substring(7, bar) : String("");
      String value = bar > 0 ? body.substring(bar + 1) : String("");
      name.trim(); value.trim(); value.toLowerCase();
      if (!name.length() || (value != "on" && value != "off")) {
        if (!addStep(steps, n, maxSteps, "send a remote command", false, "the device or the on/off state was unclear: " + body)) overflow = true;
      } else {
        String detail;
        bool ok = remoteSet(name, value == "on", detail);
        if (!addStep(steps, n, maxSteps, "switch " + name + " " + value, ok, detail)) overflow = true;
      }
    } else if (body == "ALL_OFF") {
      String detail;
      bool ok = scenesAllOff(detail);
      if (!addStep(steps, n, maxSteps, "turn everything off", ok, detail)) overflow = true;
    } else if (body.startsWith("REMIND:") || body.startsWith("CANCEL:") || body.startsWith("ROUTINE:") ||
               body.startsWith("WAKE:") || body.startsWith("SUGGEST:")) {
      String res = proactiveProcessTags("<<" + body + ">>");
      // proactiveProcessTags() prepends a space before its "Sorry, ..." failure text
      bool ok = res.indexOf("Sorry") < 0;
      String what = body.startsWith("REMIND:")  ? "set the reminder"
                  : body.startsWith("CANCEL:")  ? "cancel the reminder"
                  : body.startsWith("ROUTINE:") ? "change the routine"
                  : body.startsWith("SUGGEST:") ? "change the suggestion setting" : "change the wake up time";
      if (!addStep(steps, n, maxSteps, what, ok, ok ? String("saved") : String("it could not be saved, the time or wording may be unclear"))) overflow = true;
    } else if (body.startsWith("ALARM:") || body.startsWith("ALARM_CANCEL:") ||
               body.startsWith("TIMER:") || body.startsWith("TIMER_CANCEL:") ||
               body.startsWith("STOPWATCH:")) {
      String res = timeToolsProcessTag(body);
      String what = body.startsWith("ALARM_CANCEL:") ? "cancel the alarm"
                  : body.startsWith("ALARM:")        ? "set the alarm"
                  : body.startsWith("TIMER_CANCEL:") ? "cancel the timer"
                  : body.startsWith("TIMER:")        ? "set the timer" : "control the stopwatch";
      bool ok = res.indexOf("Sorry") < 0;
      if (!addStep(steps, n, maxSteps, what, ok, ok ? String("saved") : res)) overflow = true;
    } else if (body.startsWith("REMEMBER:") || body.startsWith("FORGET:") || body == "FORGET_ALL") {
      String what, detail;
      bool ok = memoryApplyTag(body, what, detail);
      if (!addStep(steps, n, maxSteps, what, ok, detail)) overflow = true;
    } else {
      out += text.substring(s, e + 2);   // hardware and other tags continue down the pipeline
    }
  }

  // Dispatch GPIO / SERVO tags with real per-tag success/failure reporting.
  HardwareStepCtx hwCtx{ steps, &n, maxSteps, &overflow };
  parseAndExecuteActionsDetailed(out, onHardwareStep, &hwCtx);

  // Never report success when there were more actions than slots to verify them
  if (overflow && maxSteps > 0) {
    steps[maxSteps - 1].what = "check all requested actions";
    steps[maxSteps - 1].ok = false;
    steps[maxSteps - 1].detail = "there were more action tags than could be checked";
  }

  text = out;
  return n;
}

bool agentAnyFailed(const AgentStep* steps, int n) {
  for (int i = 0; i < n; i++) if (!steps[i].ok) return true;
  return false;
}

String agentFailureSignature(const AgentStep* steps, int n) {
  String sig = "";
  for (int i = 0; i < n; i++) if (!steps[i].ok) sig += steps[i].what + ";";
  return sig;
}

String agentReportText(const AgentStep* steps, int n) {
  String r = "";
  for (int i = 0; i < n; i++)
    r += String("- ") + steps[i].what + ": " + (steps[i].ok ? "OK" : "FAILED") + " (" + steps[i].detail + ")\n";
  return r;
}

String agentHonestSummary(const AgentStep* steps, int n) {
  String good = "", bad = "";
  for (int i = 0; i < n; i++) {
    if (steps[i].ok) good += (good.length() ? ", " : "") + steps[i].what;
    else bad += (bad.length() ? " Also, " : "") + String("I couldn't ") + steps[i].what + ": " + steps[i].detail + ".";
  }
  if (!good.length()) return "Sorry. " + bad;
  return "I managed to " + good + ". But " + bad;
}

String agentFinish(const String& userText, String reply, bool& hadFailure, AgentReviewFn review,
                   bool allowHardware) {
  hadFailure = false;
  AgentStep steps[AGENT_MAX_STEPS];
  String tried = "";
  String summary = "";

  for (int attempt = 0; attempt <= AGENT_MAX_RETRIES; attempt++) {
    String text = reply;
    int n = agentRunTags(text, steps, AGENT_MAX_STEPS);
    text.trim();

    if (n == 0) {
      if (attempt == 0) return reply;   // ordinary conversation, nothing to check
      return summary;                    // the reviewer gave up or only talked, so tell the truth
    }
    if (!agentAnyFailed(steps, n)) {
      if (attempt > 0) Serial.println("[agent] fixed on retry");
      return text.length() ? text : String("Done.");
    }

    hadFailure = true;
    summary = agentHonestSummary(steps, n);
    String sig = agentFailureSignature(steps, n);
    Serial.println("[agent] a step failed:\n" + agentReportText(steps, n));
    if (attempt == AGENT_MAX_RETRIES || tried.indexOf(sig) >= 0 || !review) return summary;   // never repeat a failure twice
    tried += sig + "|";

    String next = review(userText, text, agentReportText(steps, n), allowHardware);
    if (next.indexOf("<<") < 0) return summary;   // gave up or only talked, no corrected action
    Serial.println("[agent] trying again: " + next);
    reply = next;
  }
  return summary;
}