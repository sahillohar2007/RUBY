// Goal-driven agent: plan, persist, execute validated steps, verify/retry.
// Status answers come from /tasks.json (persisted state), never from a model.
#pragma once
#include <Arduino.h>

#define AGENT_MAX_GOAL_STEPS 12

enum class AgentTaskIntent { None, Goal, Status, Stop };
// Values 0,1,3,4 are kept stable for /tasks.json compatibility; 2 was the old
// AwaitingApproval state and is reset to Pending when loading.
enum class AgentStepState { Pending = 0, Done = 1, Failed = 3, Skipped = 4 };

// Deterministic intent detection — no LLM router, zero latency for ordinary chat.
AgentTaskIntent agentTaskIntent(const String& text);

void   agentTasksBegin();                  // load /tasks.json after LittleFS is mounted
void   agentTasksClear();                  // kill switch: forget goal
bool   agentTasksHasGoal();
void   agentTasksGetProgress(uint8_t& done, uint8_t& total);
String agentTasksStatusText();             // spoken status from persisted state
String agentTasksStart(const String& goalText);     // Planner call -> persisted plan
String agentSanitizeReply(String reply);            // strip invalid/reserved-pin tags

// Called from loop() while idle. Returns true with spokenOut set when Ruby should speak.
bool   agentTick(String& spokenOut);
