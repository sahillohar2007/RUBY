// Closed-loop actions: run what Ruby decided, check what really happened,
// and let her fix a failed step before she tells you the result.
#pragma once
#include <Arduino.h>

struct AgentStep { String what; bool ok; String detail; };

#define AGENT_MAX_STEPS    8
#define AGENT_MAX_RETRIES  2    // extra model requests per spoken request, at most

// Code-enforced tag validation. Reserved pins and invented tag names are
// rejected; all valid catalog tags (including hardware) are allowed directly.
enum class AgentTagClass { Allowed, Reject, NotAnAction };

AgentTagClass agentClassifyTag(const String& body);  // text between << and >>

// Asks the model what to do about failed steps. Returns corrected action tags, or "" to give up.
typedef String (*AgentReviewFn)(const String& userText, const String& draft, const String& report);

// Runs the action tags in `text` (and removes them), recording a result for each.
int agentRunTags(String& text, AgentStep* steps, int maxSteps);

bool   agentAnyFailed(const AgentStep* steps, int n);
String agentFailureSignature(const AgentStep* steps, int n);
String agentReportText(const AgentStep* steps, int n);       // what the model is shown
String agentHonestSummary(const AgentStep* steps, int n);    // what Ruby says if it could not be fixed

// The whole loop. Returns the text to speak. hadFailure becomes true if any step ever failed,
// so the caller can correct the conversation memory (the first draft claimed success).
String agentFinish(const String& userText, String reply, bool& hadFailure, AgentReviewFn review);
