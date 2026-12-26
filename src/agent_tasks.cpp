// ============================================================================
// agent_tasks.cpp — goal planning, /tasks.json persistence, and the
// autonomous tick that advances validated steps.
//
// Role split (see groq_client.cpp):
//   Planner  (qwen3.8-27b)  - goal -> literal <<TAG>> steps
//   Reviewer (qwen3.8-27b)  - repair a failed step
//   Converser/Proactive     - ordinary chat and status wording
// Status is built deterministically from /tasks.json; no model call for it.
// ============================================================================

#include "agent_tasks.h"
#include "agent.h"
#include "groq_client.h"
#include "hardware_registry.h"
#include "rgb_led.h"
#include "remote_devices.h"
#include "scenes.h"
#include "proactive.h"
#include "schedule_logic.h"
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <time.h>

#define TASKS_FILE          "/tasks.json"
#define TICK_INTERVAL_MS    (10UL * 1000UL)

extern String getTimePromptText();
extern String getLongTermMemoryPromptText();
extern String detectedLanguageCode;
extern String languageName(const String& code);

struct GoalStep {
  String tag;
  AgentStepState state;
};

struct AgentGoal {
  String text;
  bool active = false;
  int retries = 0;                 // Reviewer calls used for this goal
  GoalStep steps[AGENT_MAX_GOAL_STEPS];
  int count = 0;
};

static AgentGoal goal;
static unsigned long lastTickMs = 0;

// ----------------------------------------------------------------------------
// Persistence: /tasks.json stores the active goal, step list and step states.
// ----------------------------------------------------------------------------
static void tasksSave() {
  JsonDocument doc;
  doc["g"] = goal.text;
  doc["a"] = goal.active;
  doc["r"] = goal.retries;
  JsonArray arr = doc["s"].to<JsonArray>();
  for (int i = 0; i < goal.count; i++) {
    JsonArray row = arr.add<JsonArray>();
    row.add(goal.steps[i].tag);
    row.add((int)goal.steps[i].state);
  }
  File f = LittleFS.open(TASKS_FILE, "w");
  if (!f) { Serial.println("[tasks] could not write " TASKS_FILE); return; }
  serializeJson(doc, f);
  f.close();
}

static void tasksLoad() {
  File f = LittleFS.open(TASKS_FILE, "r");
  if (!f) return;
  JsonDocument doc;
  if (!deserializeJson(doc, f)) {
    goal.text = (const char*)(doc["g"] | "");
    goal.active = doc["a"] | false;
    goal.retries = doc["r"] | 0;
    goal.count = 0;
    for (JsonVariant v : doc["s"].as<JsonArray>()) {
      if (goal.count >= AGENT_MAX_GOAL_STEPS) break;
      String tag = (const char*)(v[0] | "");
      int state = v[1] | 0;
      if (!tag.length()) continue;
      // Legacy AwaitingApproval state from older firmware now just runs.
      if (state == 2) state = (int)AgentStepState::Pending;
      goal.steps[goal.count].tag = tag;
      goal.steps[goal.count].state = (AgentStepState)state;
      goal.count++;
    }
    if (!goal.active || !goal.count) goal.active = false;
    Serial.printf("[tasks] loaded goal \"%s\" (%d steps, active=%d)\n",
                  goal.text.c_str(), goal.count, goal.active ? 1 : 0);
  }
  f.close();
}

void agentTasksBegin() { tasksLoad(); }

void agentTasksClear() {
  goal.text = "";
  goal.active = false;
  goal.retries = 0;
  goal.count = 0;
  LittleFS.remove(TASKS_FILE);
  Serial.println("[tasks] goal cleared.");
}

bool agentTasksHasGoal() { return goal.active && goal.count > 0; }

void agentTasksGetProgress(uint8_t& done, uint8_t& total) {
  done = 0;
  total = (uint8_t)goal.count;
  for (int i = 0; i < goal.count; i++) {
    if (goal.steps[i].state == AgentStepState::Done ||
        goal.steps[i].state == AgentStepState::Skipped) done++;
  }
}

// ----------------------------------------------------------------------------
// Deterministic intents (short phrases, checked before any model call)
// ----------------------------------------------------------------------------
static bool containsAny(String t, const char* const* list, int n) {
  t.trim();
  t.toLowerCase();
  for (int i = 0; i < n; i++) if (t.indexOf(list[i]) >= 0) return true;
  return false;
}

static bool isWholePhrase(String t, const char* const* list, int n) {
  t.trim();
  t.toLowerCase();
  if (t.length() > 40) return false;
  for (int i = 0; i < n; i++) if (t == list[i]) return true;
  return false;
}

AgentTaskIntent agentTaskIntent(const String& text) {
  String t = text;
  t.trim();
  t.toLowerCase();

  const char* stops[] = {"stop", "stop everything", "cancel goal", "new conversation",
                         "start over", "forget this conversation", "never mind", "abort"};
  if (isWholePhrase(t, stops, 8)) return AgentTaskIntent::Stop;

  const char* statuses[] = {"status", "goal status", "what's the status", "what is the status",
                            "any progress", "progress", "how's it going", "how is it going",
                            "what are you doing", "what did you do", "what's left"};
  if (isWholePhrase(t, statuses, 11)) return AgentTaskIntent::Status;

  // Explicit goal framing only — never hijack ordinary chat or direct commands.
  const char* goals[] = {"goal:", "my goal is", "set a goal", "make a plan to",
                         "work towards", "work on", "autonomously", "on your own"};
  if (containsAny(t, goals, 8)) return AgentTaskIntent::Goal;
  if (t.startsWith("automatically ")) return AgentTaskIntent::Goal;

  return AgentTaskIntent::None;
}

// ----------------------------------------------------------------------------
// Tag helpers
// ----------------------------------------------------------------------------
static int extractTags(const String& text, String* out, int max) {
  int n = 0, i = 0;
  while (i < (int)text.length() && n < max) {
    int s = text.indexOf("<<", i);
    int e = s < 0 ? -1 : text.indexOf(">>", s + 2);
    if (e < 0) break;
    out[n++] = text.substring(s + 2, e);
    i = e + 2;
  }
  return n;
}

// Removes invented tags and tags targeting reserved pins so they can neither
// execute nor be spoken. All valid catalog tags pass through to agentFinish().
String agentSanitizeReply(String reply) {
  String out = "";
  int i = 0;
  while (i < (int)reply.length()) {
    int s = reply.indexOf("<<", i);
    int e = s < 0 ? -1 : reply.indexOf(">>", s + 2);
    if (e < 0) { out += reply.substring(i); break; }
    out += reply.substring(i, s);
    String body = reply.substring(s + 2, e);
    body.trim();
    if (agentClassifyTag(body) == AgentTagClass::Allowed) out += reply.substring(s, e + 2);
    i = e + 2;
  }
  out.trim();
  return out;
}

// ----------------------------------------------------------------------------
// Goal creation: Planner emits literal tags, code validates and persists them.
// ----------------------------------------------------------------------------
static String plannerPrompt() {
  return String("You are Ruby's action planner. Convert the user's high-level goal into a short "
    "sequence of at most 12 literal action tags that Ruby can execute autonomously. "
    "Output ONLY the tags, one per line, with no prose, no numbering and no markdown. "
    "Every tag must be copied exactly from the catalog below — never invent tag names such as "
    "rgb_led_set_color or set_timer. For future reminders use <<REMIND:...>>, for memory use "
    "<<REMEMBER:...>>. If a goal needs a physical action, emit the exact hardware tag for it. "
    "Only emit tags the user's goal actually asks for.\n" +
    getTimePromptText() + getLongTermMemoryPromptText() +
    "ACTION TAG CATALOG:\n" +
    buildActionDescriptions() + getReservedPinsPromptText() + rgbGetStatusText() +
    remotePromptText() + scenesPromptText() + proactivePromptText() +
    "Reply in " + languageName(detectedLanguageCode) + " only inside reminder or memory tag values; "
    "the tags themselves stay in English.\n");
}

String agentTasksStart(const String& goalText) {
  String cleanGoal = goalText;
  cleanGoal.trim();
  if (!cleanGoal.length()) return "I didn't catch the goal.";

  Serial.println("[tasks] planning goal: " + cleanGoal);
  String plan = llmComplete(LlmRole::Planner, plannerPrompt(), cleanGoal, 420, 0.1f);
  String tags[AGENT_MAX_GOAL_STEPS];
  int n = extractTags(plan, tags, AGENT_MAX_GOAL_STEPS);

  goal.text = cleanGoal;
  goal.active = false;
  goal.retries = 0;
  goal.count = 0;
  for (int i = 0; i < n; i++) {
    String t = tags[i];
    t.trim();
    if (agentClassifyTag(t) != AgentTagClass::Allowed) continue;
    goal.steps[goal.count].tag = t;
    goal.steps[goal.count].state = AgentStepState::Pending;
    goal.count++;
    if (goal.count >= AGENT_MAX_GOAL_STEPS) break;
  }
  if (!goal.count) {
    Serial.println("[tasks] planner produced no valid tags.");
    return "I couldn't turn that into any actions I can safely do.";
  }
  goal.active = true;
  lastTickMs = millis();
  tasksSave();
  Serial.printf("[tasks] saved %d step(s) for goal.\n", goal.count);
  return "I've got a plan with " + String(goal.count) + " steps. " +
         agentTasksStatusText();
}

// ----------------------------------------------------------------------------
// Status — deterministic from /tasks.json, no model call
// ----------------------------------------------------------------------------
static int nextStepIndex() {
  for (int i = 0; i < goal.count; i++)
    if (goal.steps[i].state == AgentStepState::Pending) return i;
  return -1;
}

String agentTasksStatusText() {
  if (!goal.active) {
    int finished = 0;
    for (int i = 0; i < goal.count; i++)
      if (goal.steps[i].state == AgentStepState::Done ||
          goal.steps[i].state == AgentStepState::Skipped) finished++;
    if (goal.count && finished == goal.count)
      return "Your last goal, " + goal.text + ", is done.";
    return "No active goal right now.";
  }
  int done = 0;
  for (int i = 0; i < goal.count; i++) {
    if (goal.steps[i].state == AgentStepState::Done ||
        goal.steps[i].state == AgentStepState::Skipped) done++;
  }
  String out = "Goal: " + goal.text + ". " + String(done) + " of " + String(goal.count) + " steps done. ";
  if (done >= goal.count)
    out += "All steps are finished.";
  else
    out += "Next step " + String(nextStepIndex() + 1) + " is queued.";
  return out;
}

// ----------------------------------------------------------------------------
// Autonomous tick — one step per tick, quiet hours respected, retry-capped.
// ----------------------------------------------------------------------------
static bool quietNow() {
  struct tm t;
  if (!getLocalTime(&t, 50)) return false;
  return isQuiet(t.tm_hour * 60 + t.tm_min, proactiveWakeMinute());
}

static String reviewFailedStep(const String& tag, const String& report) {
  JsonDocument req;
  JsonArray messages = req["messages"].to<JsonArray>();
  JsonObject sys = messages.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] =
    "You are Ruby's action reviewer. A planned step failed. Reply with ONE corrected literal "
    "<<TAG>> from the catalog below, or exactly GIVE_UP. Never invent tag names, never output "
    "prose, and never repeat the failed tag unchanged.\n" +
    buildActionDescriptions() + getReservedPinsPromptText() + rgbGetStatusText() +
    remotePromptText() + scenesPromptText() + proactivePromptText();
  JsonObject user = messages.add<JsonObject>();
  user["role"] = "user";
  user["content"] = String("Goal: ") + goal.text + "\nPlanned tag: <<" + tag +
                    ">>\nWhat happened:\n" + report;
  String reply = llmComplete(LlmRole::Reviewer, req, 120, 0.1f);
  reply.trim();
  return reply == "GIVE_UP" ? String("") : reply;
}

static bool executeGoalStep(int idx, String& spokenOut) {
  if (idx < 0 || idx >= goal.count) return false;
  GoalStep& step = goal.steps[idx];
  if (agentClassifyTag(step.tag) != AgentTagClass::Allowed) {
    step.state = AgentStepState::Failed;
    tasksSave();
    return false;
  }

  String text = "<<" + step.tag + ">>";
  AgentStep steps[AGENT_MAX_STEPS];
  int n = agentRunTags(text, steps, AGENT_MAX_STEPS);
  if (n > 0 && !agentAnyFailed(steps, n)) {
    step.state = AgentStepState::Done;
    tasksSave();
    spokenOut = "Step " + String(idx + 1) + " of " + String(goal.count) + " done.";
    Serial.println("[tasks] step ok: " + step.tag);
    if (nextStepIndex() < 0) {
      goal.active = false;
      tasksSave();
      spokenOut = "Done with your goal: " + goal.text + ".";
    }
    return true;
  }

  step.state = AgentStepState::Failed;
  spokenOut = agentHonestSummary(steps, n);
  if (!spokenOut.length()) spokenOut = "That step failed.";
  Serial.println("[tasks] step failed: " + step.tag + " | " + spokenOut);

  // One Reviewer repair attempt per failure, capped for the whole goal.
  String replacement = "";
  if (goal.retries < AGENT_MAX_RETRIES) {
    goal.retries++;
    replacement = reviewFailedStep(step.tag, agentReportText(steps, n));
    String body = "";
    int s = replacement.indexOf("<<");
    int e = s >= 0 ? replacement.indexOf(">>", s + 2) : -1;
    if (e > s) body = replacement.substring(s + 2, e);
    body.trim();
    AgentTagClass fixedCls = body.length() ? agentClassifyTag(body) : AgentTagClass::Reject;
    if (fixedCls == AgentTagClass::Allowed && body != step.tag) {
      step.tag = body;
      step.state = AgentStepState::Pending;
      tasksSave();
      spokenOut = "That didn't work, so I'm trying another way.";
      return true;
    }
  }
  goal.active = false;
  tasksSave();
  return true;
}

bool agentTick(String& spokenOut) {
  spokenOut = "";
  if (!goal.active || goal.count == 0) return false;
  if (millis() - lastTickMs < TICK_INTERVAL_MS) return false;
  if (quietNow()) return false;     // no unprompted steps or speech during quiet hours

  int idx = nextStepIndex();
  if (idx < 0) {
    goal.active = false;
    tasksSave();
    return false;
  }
  lastTickMs = millis();
  return executeGoalStep(idx, spokenOut);
}
