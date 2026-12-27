#include "groq_client.h"
#include "secrets.h"
#include <HTTPClient.h>

#ifndef GROQ_API_KEY_2
#define GROQ_API_KEY_2 ""
#endif
#ifndef GEMINI_API_KEY
#define GEMINI_API_KEY ""
#endif

#define GROQ_ENDPOINT   "https://api.groq.com/openai/v1/chat/completions"
#define GEMINI_ENDPOINT "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions"
#define GEMINI_MODEL_CHAT "gemini-3.5-flash-lite"
#define HOLD_DAILY_MS   (30UL * 60UL * 1000UL)
#define HOLD_MINUTE_MS  (60UL * 1000UL)
#define MAX_ATTEMPTS    6

// Groq developer chat models (Dec 2026). Action-capable requests include the
// ruby_action function schema; model output is validated before dispatch.
// Llama 3.1 8B / 3.3 70B are Enterprise-only now.
struct RoleConfig {
  const char* model;
  const char* reasoning;
  const char* backupModel;
  const char* backupReasoning;
  float temperature;     // < 0 = omit (Groq default)
  bool allowGemini;      // chat-only roles may overflow to Gemini on daily limits
};
static const RoleConfig ROLE_CONFIG[4] = {
  /* Converser */ { "openai/gpt-oss-20b", "low",  "qwen/qwen3.8-27b",    "none", 0.7f, true  },
  /* Planner   */ { "qwen/qwen3.8-27b",   "none", "openai/gpt-oss-120b", "low",  0.7f, false },
  /* Reviewer  */ { "qwen/qwen3.8-27b",   "none", "openai/gpt-oss-120b", "low", -1.0f, false },
  /* Proactive */ { "qwen/qwen3.8-27b",   "none", "openai/gpt-oss-20b",  "low", -1.0f, true  },
};

struct RoleState {
  bool backupKey = false;
  unsigned long backupKeyUntil = 0;
  bool backupModel = false;
  unsigned long backupModelUntil = 0;
  bool gemini = false;
  unsigned long geminiUntil = 0;
};
static RoleState roleState[4];

static const char* roleName(LlmRole role) {
  switch (role) {
    case LlmRole::Converser: return "converser";
    case LlmRole::Planner:   return "planner";
    case LlmRole::Reviewer:  return "reviewer";
    default:                 return "proactive";
  }
}

static bool holdExpired(unsigned long until) {
  return until != 0 && (long)(millis() - until) > 0;
}

static void expireRole(LlmRole role) {
  RoleState& s = roleState[(int)role];
  if (holdExpired(s.backupKeyUntil))   { s.backupKey = false;   s.backupKeyUntil = 0; }
  if (holdExpired(s.backupModelUntil)) { s.backupModel = false; s.backupModelUntil = 0; }
  if (holdExpired(s.geminiUntil))      { s.gemini = false;      s.geminiUntil = 0; }
}

static bool hasGeminiKey() { return strlen(GEMINI_API_KEY) >= 10; }
static bool hasBackupKey() { return strlen(GROQ_API_KEY_2) >= 10; }

static String authHeader(LlmRole role) {
  const RoleState& s = roleState[(int)role];
  if (s.gemini) return String("Bearer ") + GEMINI_API_KEY;
  return String("Bearer ") + (s.backupKey ? GROQ_API_KEY_2 : GROQ_API_KEY);
}

static void applyConfig(LlmRole role, JsonDocument& req, int maxCompletionTokens, float temperature) {
  const RoleConfig& cfg = ROLE_CONFIG[(int)role];
  const RoleState& s = roleState[(int)role];
  if (s.gemini) {
    // Gemini 3.5+ thinking cannot be disabled; "minimal" is the cheapest level
    // on Flash-Lite and 3.6 Flash. Temperature/top_p are silently ignored there.
    req["model"] = GEMINI_MODEL_CHAT;
    req["reasoning_effort"] = "minimal";
    req.remove("temperature");
  } else {
    req["model"] = s.backupModel ? cfg.backupModel : cfg.model;
    req["reasoning_effort"] = s.backupModel ? cfg.backupReasoning : cfg.reasoning;
    float t = temperature >= 0.0f ? temperature : cfg.temperature;
    if (t >= 0.0f) req["temperature"] = t;
    else req.remove("temperature");
  }
  req["max_completion_tokens"] = maxCompletionTokens;
}

static bool isDailyLimit(const String& body) {
  return body.indexOf("requests per day") >= 0 || body.indexOf("(RPD)") >= 0 ||
         body.indexOf("tokens per day") >= 0 || body.indexOf("(TPD)") >= 0;
}

static bool isMinuteLimit(const String& body) {
  return body.indexOf("per minute") >= 0 || body.indexOf("(TPM)") >= 0 ||
         body.indexOf("(ITPM)") >= 0 || body.indexOf("(RPM)") >= 0;
}

// Reads "Please try again in 19.16s" (or "1m5.2s", "250ms") from a 429 message.
static unsigned long retryAfterMs(const String& body) {
  int i = body.indexOf("try again in ");
  if (i < 0) return 0;
  String t = body.substring(i + 13, i + 13 + 16);
  int msIdx = t.indexOf("ms");
  int mIdx = t.indexOf('m');
  int sIdx = t.indexOf('s');
  if (msIdx > 0 && msIdx == mIdx) return (unsigned long)t.toFloat();
  float secs = 0;
  if (mIdx > 0 && mIdx < sIdx) {
    secs += t.substring(0, mIdx).toFloat() * 60.0f;
    t = t.substring(mIdx + 1);
    sIdx = t.indexOf('s');
  }
  if (sIdx > 0) secs += t.substring(0, sIdx).toFloat();
  return (unsigned long)(secs * 1000.0f);
}

enum class Llm429Action { WaitAndRetry, Reconfigure, GiveUp };

static Llm429Action handle429(LlmRole role, const String& body) {
  const RoleConfig& cfg = ROLE_CONFIG[(int)role];
  RoleState& s = roleState[(int)role];

  if (s.gemini) {
    unsigned long waitMs = retryAfterMs(body);
    if (waitMs == 0) waitMs = 2000;
    if (waitMs > 8000) return Llm429Action::GiveUp;
    delay(waitMs + 200);
    return Llm429Action::WaitAndRetry;
  }

  bool daily = isDailyLimit(body);
  if (daily && !s.backupKey && hasBackupKey()) {
    s.backupKey = true;
    s.backupKeyUntil = millis() + HOLD_DAILY_MS;
    Serial.printf("[llm:%s] daily limit, switching to backup key\n", roleName(role));
    return Llm429Action::Reconfigure;
  }
  if (!s.backupModel && (daily || isMinuteLimit(body))) {
    // Chat-only roles prefer Gemini on daily exhaustion: separate free quota
    // and no tool-call artifacts. Model backup remains for minute/TPM spikes.
    if (daily && cfg.allowGemini && hasGeminiKey()) {
      s.gemini = true;
      s.geminiUntil = millis() + HOLD_DAILY_MS;
      Serial.printf("[llm:%s] daily limit, overflowing to %s\n", roleName(role), GEMINI_MODEL_CHAT);
      return Llm429Action::Reconfigure;
    }
    s.backupModel = true;
    s.backupModelUntil = millis() + (daily ? HOLD_DAILY_MS : HOLD_MINUTE_MS);
    Serial.printf("[llm:%s] limit reached, switching to %s\n", roleName(role), cfg.backupModel);
    return Llm429Action::Reconfigure;
  }
  unsigned long waitMs = retryAfterMs(body);
  if (waitMs == 0) waitMs = 2000;
  if (waitMs > 8000) return Llm429Action::GiveUp;
  delay(waitMs + 200);
  return Llm429Action::WaitAndRetry;
}

// gpt-oss sometimes wraps a normal answer in a malformed "tool call", and Groq
// then answers 400 tool_use_failed. The intended reply is still inside the error.
static String recoverFailedGeneration(const String& errBody) {
  JsonDocument doc;
  if (deserializeJson(doc, errBody)) return "";
  String gen = doc["error"]["failed_generation"] | "";
  int i = gen.indexOf("\"arguments\":");
  if (i < 0) return "";
  gen = gen.substring(i + 12);
  gen.trim();
  if (gen.endsWith("}")) gen.remove(gen.length() - 1);
  gen.trim();
  if (gen.indexOf("<|") >= 0 || gen.startsWith("{")) return "";
  return gen;
}

static bool addRubyActionTool(JsonDocument& req) {
  static const char actionToolJson[] =
    "{\"type\":\"function\",\"function\":{\"name\":\"ruby_action\","
    "\"description\":\"Perform one validated Ruby device, reminder, memory, or time-tool action.\","
    "\"parameters\":{\"type\":\"object\",\"additionalProperties\":false,"
    "\"properties\":{"
    "\"action\":{\"type\":\"string\",\"enum\":["
    "\"gpio_write\",\"gpio_pulse\",\"gpio_blink_start\",\"gpio_blink_stop\",\"gpio_pwm\","
    "\"gpio_tone\",\"gpio_read\",\"gpio_analog_read\",\"rgb_sequence_start\",\"rgb_sequence_stop\","
    "\"rgb_set_color\",\"servo_attach\",\"servo_write\",\"servo_write_microseconds\",\"servo_detach\","
    "\"remote_set\",\"all_off\",\"reminder_set\",\"reminder_cancel\",\"routine_set\",\"wake_time_set\","
    "\"suggestion_set\",\"alarm_set\",\"alarm_cancel\",\"timer_set\",\"timer_cancel\",\"stopwatch\","
    "\"remember\",\"forget\",\"forget_all\"]},"
    "\"pin\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":48},"
    "\"state\":{\"type\":\"boolean\"},"
    "\"count\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":100},"
    "\"interval_ms\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":60000},"
    "\"duty\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
    "\"frequency_hz\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":20000},"
    "\"duration_ms\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":60000},"
    "\"red\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
    "\"green\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
    "\"blue\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
    "\"sequence\":{\"type\":\"string\",\"maxLength\":128},"
    "\"name\":{\"type\":\"string\",\"maxLength\":24},"
    "\"angle\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":180},"
    "\"microseconds\":{\"type\":\"integer\",\"minimum\":400,\"maximum\":2600},"
    "\"when\":{\"type\":\"string\",\"maxLength\":24},"
    "\"text\":{\"type\":\"string\",\"maxLength\":100},"
    "\"hour\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":23},"
    "\"minute\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":59},"
    "\"daily\":{\"type\":\"boolean\"},"
    "\"duration\":{\"type\":\"string\",\"maxLength\":20},"
    "\"target\":{\"type\":\"string\",\"maxLength\":24},"
    "\"enabled\":{\"type\":\"boolean\"},"
    "\"command\":{\"type\":\"string\",\"enum\":[\"start\",\"stop\",\"lap\",\"reset\"]},"
    "\"fact\":{\"type\":\"string\",\"maxLength\":120},"
    "\"keyword\":{\"type\":\"string\",\"maxLength\":80}"
    "},\"required\":[\"action\"]}}}";
  JsonDocument doc;
  if (deserializeJson(doc, actionToolJson)) return false;
  JsonArray tools = req["tools"].to<JsonArray>();
  tools.add(doc.as<JsonVariantConst>());
  req["tool_choice"] = "auto";
  return true;
}

static String llmCompleteInternal(LlmRole role, JsonDocument& req, int maxCompletionTokens,
                                  float temperature, String* toolCallsJson) {
  if (toolCallsJson) {
    *toolCallsJson = "[]";
    if (!addRubyActionTool(req)) {
      Serial.println("[llm] failed to construct action tool schema");
      return "";
    }
  }
  expireRole(role);
  Serial.printf("[llm:%s] requesting\n", roleName(role));

  for (int attempt = 0; attempt < MAX_ATTEMPTS; attempt++) {
    applyConfig(role, req, maxCompletionTokens, temperature);
    String reqBody;
    serializeJson(req, reqBody);

    HTTPClient http;
    http.begin(roleState[(int)role].gemini ? GEMINI_ENDPOINT : GROQ_ENDPOINT);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", authHeader(role));
    http.setTimeout(20000);

    int code = http.POST(reqBody);
    String body429;
    bool reconfigure = false;
    for (int retry = 0; retry < 3 && code == 429; retry++) {
      body429 = http.getString();
      Serial.printf("[llm:%s] rate limit reached\n", roleName(role));
      Llm429Action action = handle429(role, body429);
      if (action == Llm429Action::GiveUp) break;
      if (action == Llm429Action::Reconfigure) { reconfigure = true; break; }
      code = http.POST(reqBody);
    }
    String response = (code == 429) ? body429 : http.getString();
    http.end();
    if (reconfigure) continue;   // fresh client for possibly new endpoint/headers

    if (code == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, response)) {
        String reply = doc["choices"][0]["message"]["content"] | "";
        JsonArrayConst calls = doc["choices"][0]["message"]["tool_calls"].as<JsonArrayConst>();
        if (toolCallsJson && !calls.isNull() && calls.size()) {
          JsonDocument normalized;
          JsonArray out = normalized.to<JsonArray>();
          for (JsonObjectConst call : calls) {
            JsonObject item = out.add<JsonObject>();
            item["name"] = call["function"]["name"] | "";
            JsonVariantConst args = call["function"]["arguments"];
            if (args.is<const char*>()) {
              JsonDocument parsedArgs;
              if (!deserializeJson(parsedArgs, args.as<const char*>())) {
                item["arguments"].set(parsedArgs.as<JsonVariantConst>());
              } else {
                item["arguments"] = args.as<const char*>();
              }
            } else {
              item["arguments"].set(args);
            }
          }
          toolCallsJson->clear();
          serializeJson(out, *toolCallsJson);
        }
        if (toolCallsJson &&
            String(doc["choices"][0]["finish_reason"] | "") == "tool_calls" &&
            (calls.isNull() || calls.size() == 0)) {
          *toolCallsJson = "[{}]";
        }
        reply.trim();
        return reply;
      }
      Serial.printf("[llm:%s] JSON parse failed: %s\n", roleName(role), response.c_str());
      return "";
    }

    Serial.printf("[llm:%s] HTTP error: %d\n", roleName(role), code);
    if (response.length()) Serial.println(response);
    if (code == 400 && response.indexOf("tool_use_failed") >= 0) {
      String recovered = recoverFailedGeneration(response);
      if (recovered.length()) return recovered;
    }
    return "";
  }
  return "";
}

String llmComplete(LlmRole role, JsonDocument& req, int maxCompletionTokens, float temperature) {
  return llmCompleteInternal(role, req, maxCompletionTokens, temperature, nullptr);
}

String llmCompleteWithActions(LlmRole role, JsonDocument& req, int maxCompletionTokens,
                              String& toolCallsJson, float temperature) {
  return llmCompleteInternal(role, req, maxCompletionTokens, temperature, &toolCallsJson);
}

String llmComplete(LlmRole role, const String& systemPrompt, const String& userText,
                   int maxCompletionTokens, float temperature) {
  JsonDocument req;
  JsonArray messages = req["messages"].to<JsonArray>();
  JsonObject sys = messages.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] = systemPrompt;
  JsonObject user = messages.add<JsonObject>();
  user["role"] = "user";
  user["content"] = userText;
  return llmComplete(role, req, maxCompletionTokens, temperature);
}
