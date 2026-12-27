// Role-based LLM client for Ruby.
//
// One place owns auth, model choice, reasoning_effort, temperature and 429
// failover. Roles keep independent model/key state because Groq limits are per
// model and per organization:
//   Converser - natural speech, status answers (no tag catalog)
//   Planner   - emits validated ruby_action calls for goal steps
//   Reviewer  - proposes corrected ruby_action calls after a failure
//   Proactive - unprompted spoken messages
//
// Groq is primary for all roles; chat-only roles can overflow to Gemini
// (GEMINI_API_KEY in secrets.h) when Groq's daily quota is exhausted.
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

enum class LlmRole { Converser, Planner, Reviewer, Proactive };

// `req["messages"]` must already be populated by the caller. Returns the
// assistant text, or "" on failure. `temperature < 0` uses the role default.
String llmComplete(LlmRole role, JsonDocument& req, int maxCompletionTokens, float temperature = -1.0f);

// Requests native ruby_action tool calls and returns their JSON arguments in
// `toolCallsJson` as an array; ordinary assistant text is returned separately.
String llmCompleteWithActions(LlmRole role, JsonDocument& req, int maxCompletionTokens,
                              String& toolCallsJson, float temperature = -1.0f);

// Single-turn convenience wrapper.
String llmComplete(LlmRole role, const String& systemPrompt, const String& userText,
                   int maxCompletionTokens, float temperature = -1.0f);
