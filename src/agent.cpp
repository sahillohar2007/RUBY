#include "agent.h"
#include "remote_devices.h"
#include "scenes.h"
#include "proactive.h"
#include "time_tools.h"
#include "hardware_registry.h"
#include "rgb_led.h"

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
    if (!parsePin(f[2], pin) || isPinBlocked(pin)) return AgentTagClass::Reject;
    if (op == "attach" || op == "write" || op == "writeus" || op == "detach")
      return AgentTagClass::Allowed;
    return AgentTagClass::Reject;
  }
  return AgentTagClass::Reject;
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

String agentFinish(const String& userText, String reply, bool& hadFailure, AgentReviewFn review) {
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

    String next = review(userText, text, agentReportText(steps, n));
    if (next.indexOf("<<") < 0) return summary;   // gave up or only talked, no corrected action
    Serial.println("[agent] trying again: " + next);
    reply = next;
  }
  return summary;
}