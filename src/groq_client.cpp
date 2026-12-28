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
#define GEMINI_MODEL_CHAT "gemini-flash-lite-latest"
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

// One function schema per action. A single flat ruby_action schema exposed all
// 25 argument names at once, so Groq's qwen often emitted remote_set with
// target/when/enabled instead of name/state, and validation rejected the whole
// batch. Per-action schemas make the argument names unambiguous.
struct ToolArg {
  const char* name;
  const char* type;             // "integer", "boolean", "string"
  int minVal;                   // integer minimum
  int maxVal;                   // integer maximum
  int maxLen;                   // string maxLength
  const char* const* enumValues;
  int enumCount;
  bool required;
};
#define T_INT(n, lo, hi)      { n, "integer", lo, hi, 0, nullptr, 0, true }
#define T_OPT_INT(n, lo, hi)  { n, "integer", lo, hi, 0, nullptr, 0, false }
#define T_BOOL(n)             { n, "boolean", 0, 0, 0, nullptr, 0, true }
#define T_OPT_BOOL(n)         { n, "boolean", 0, 0, 0, nullptr, 0, false }
#define T_STR(n, len)         { n, "string", 0, 0, len, nullptr, 0, true }
#define T_OPT_STR(n, len)     { n, "string", 0, 0, len, nullptr, 0, false }
#define T_ENUM(n, vals)       { n, "string", 0, 0, 0, vals, (int)(sizeof(vals) / sizeof(vals[0])), true }

static const char* const ENUM_STOPWATCH[] = { "start", "stop", "lap", "reset" };
static const char* const ENUM_ROUTINE[]   = { "water", "morning", "night", "nudge" };
static const char* const ENUM_SUGGEST[]   = { "umbrella", "hot_advice", "dark_lamp",
                                              "late_lamp", "weather_change", "all" };

static const ToolArg ARG_GPIO_WRITE[]       = { T_INT("pin", 0, 48), T_BOOL("state") };
static const ToolArg ARG_GPIO_PULSE[]       = { T_INT("pin", 0, 48), T_INT("count", 1, 100), T_INT("interval_ms", 1, 60000) };
static const ToolArg ARG_GPIO_BLINK_START[] = { T_INT("pin", 0, 48), T_INT("interval_ms", 1, 60000) };
static const ToolArg ARG_GPIO_PIN[]         = { T_INT("pin", 0, 48) };
static const ToolArg ARG_GPIO_PWM[]         = { T_INT("pin", 0, 48), T_INT("duty", 0, 255) };
static const ToolArg ARG_GPIO_TONE[]        = { T_INT("pin", 0, 48), T_INT("frequency_hz", 1, 20000), T_INT("duration_ms", 1, 60000) };
static const ToolArg ARG_RGB_SEQ_START[]    = { T_INT("pin", 48, 48), T_STR("sequence", 128) };
static const ToolArg ARG_RGB_COLOR[]        = { T_INT("pin", 48, 48), T_INT("red", 0, 255),
                                                T_INT("green", 0, 255), T_INT("blue", 0, 255) };
static const ToolArg ARG_SERVO_WRITE[]      = { T_INT("pin", 0, 48), T_INT("angle", 0, 180) };
static const ToolArg ARG_SERVO_US[]         = { T_INT("pin", 0, 48), T_INT("microseconds", 400, 2600) };
static const ToolArg ARG_REMOTE_SET[]       = { T_STR("name", 15), T_BOOL("state") };
static const ToolArg ARG_REMINDER_SET[]     = { T_STR("when", 24), T_STR("text", 100) };
static const ToolArg ARG_REMINDER_CANCEL[]  = { T_STR("target", 80) };
static const ToolArg ARG_ROUTINE_SET[]      = { T_ENUM("name", ENUM_ROUTINE), T_BOOL("enabled") };
static const ToolArg ARG_WAKE[]             = { T_INT("hour", 3, 12), T_INT("minute", 0, 59) };
static const ToolArg ARG_SUGGEST_SET[]      = { T_ENUM("name", ENUM_SUGGEST), T_BOOL("enabled") };
static const ToolArg ARG_ALARM_SET[]        = { T_INT("hour", 0, 23), T_INT("minute", 0, 59),
                                                T_OPT_BOOL("daily"), T_OPT_STR("name", 23) };
static const ToolArg ARG_ALARM_CANCEL[]     = { T_STR("target", 24) };
static const ToolArg ARG_TIMER_SET[]        = { T_STR("duration", 20), T_OPT_STR("name", 23) };
static const ToolArg ARG_TIMER_CANCEL[]     = { T_STR("target", 24) };
static const ToolArg ARG_STOPWATCH[]        = { T_ENUM("command", ENUM_STOPWATCH) };
static const ToolArg ARG_REMEMBER[]         = { T_STR("fact", 120) };
static const ToolArg ARG_FORGET[]           = { T_STR("keyword", 80) };

#define ACTION_TOOL(name, desc, args) { name, desc, args, (int)(sizeof(args) / sizeof(args[0])) }
#define ACTION_TOOL_0(name, desc)     { name, desc, nullptr, 0 }

struct ActionToolSpec {
  const char* name;
  const char* description;
  const ToolArg* args;
  int argCount;
};
static const ActionToolSpec ACTION_TOOLS[] = {
  ACTION_TOOL("gpio_write", "Set a GPIO pin high (state=true) or low (state=false).", ARG_GPIO_WRITE),
  ACTION_TOOL("gpio_pulse", "Pulse a GPIO pin count times at interval_ms.", ARG_GPIO_PULSE),
  ACTION_TOOL("gpio_blink_start", "Start blinking a GPIO pin every interval_ms.", ARG_GPIO_BLINK_START),
  ACTION_TOOL("gpio_blink_stop", "Stop blinking a GPIO pin.", ARG_GPIO_PIN),
  ACTION_TOOL("gpio_pwm", "Set PWM duty (0-255) on a GPIO pin.", ARG_GPIO_PWM),
  ACTION_TOOL("gpio_tone", "Play a tone on a GPIO pin.", ARG_GPIO_TONE),
  ACTION_TOOL("gpio_read", "Read a digital GPIO pin.", ARG_GPIO_PIN),
  ACTION_TOOL("gpio_analog_read", "Read an analog GPIO pin.", ARG_GPIO_PIN),
  ACTION_TOOL("rgb_sequence_start", "Start an RGB LED color sequence on pin 48.", ARG_RGB_SEQ_START),
  ACTION_TOOL_0("rgb_sequence_stop", "Stop the RGB LED sequence on pin 48."),
  ACTION_TOOL("rgb_set_color", "Set the RGB LED on pin 48 to red, green, blue values.", ARG_RGB_COLOR),
  ACTION_TOOL("servo_attach", "Attach a servo on a pin.", ARG_GPIO_PIN),
  ACTION_TOOL("servo_write", "Move an attached servo to angle (0-180 degrees).", ARG_SERVO_WRITE),
  ACTION_TOOL("servo_write_microseconds", "Move an attached servo using pulse width in microseconds.", ARG_SERVO_US),
  ACTION_TOOL("servo_detach", "Detach a servo on a pin.", ARG_GPIO_PIN),
  ACTION_TOOL("remote_set", "Switch a registered remote device (exact name) on (state=true) or off (state=false).", ARG_REMOTE_SET),
  ACTION_TOOL_0("all_off", "Turn every remote device and local light off."),
  ACTION_TOOL("reminder_set", "Set a reminder at when (HH:MM or duration) with text.", ARG_REMINDER_SET),
  ACTION_TOOL("reminder_cancel", "Cancel a reminder matching target.", ARG_REMINDER_CANCEL),
  ACTION_TOOL("routine_set", "Enable or disable a named routine.", ARG_ROUTINE_SET),
  ACTION_TOOL("wake_time_set", "Set the wake up time.", ARG_WAKE),
  ACTION_TOOL("suggestion_set", "Enable or disable a suggestion category.", ARG_SUGGEST_SET),
  ACTION_TOOL("alarm_set", "Set an alarm at hour and minute, optionally daily and named.", ARG_ALARM_SET),
  ACTION_TOOL("alarm_cancel", "Cancel an alarm by target time or all.", ARG_ALARM_CANCEL),
  ACTION_TOOL("timer_set", "Start a timer with duration (e.g. 5m, 30s), optionally named.", ARG_TIMER_SET),
  ACTION_TOOL("timer_cancel", "Cancel a timer by one-based number or all.", ARG_TIMER_CANCEL),
  ACTION_TOOL("stopwatch", "Control the stopwatch.", ARG_STOPWATCH),
  ACTION_TOOL("remember", "Save a long-term fact about the user.", ARG_REMEMBER),
  ACTION_TOOL("forget", "Forget saved facts matching keyword.", ARG_FORGET),
  ACTION_TOOL_0("forget_all", "Forget all saved long-term facts."),
};
static const int ACTION_TOOL_COUNT = sizeof(ACTION_TOOLS) / sizeof(ACTION_TOOLS[0]);

static bool addRubyActionTool(JsonDocument& req) {
  JsonArray tools = req["tools"].to<JsonArray>();
  for (int i = 0; i < ACTION_TOOL_COUNT; i++) {
    const ActionToolSpec& spec = ACTION_TOOLS[i];
    JsonObject tool = tools.add<JsonObject>();
    tool["type"] = "function";
    JsonObject fn = tool["function"].to<JsonObject>();
    fn["name"] = spec.name;
    fn["description"] = spec.description;
    JsonObject params = fn["parameters"].to<JsonObject>();
    params["type"] = "object";
    params["additionalProperties"] = false;
    JsonObject props = params["properties"].to<JsonObject>();
    JsonArray required = params["required"].to<JsonArray>();
    for (int j = 0; j < spec.argCount; j++) {
      const ToolArg& a = spec.args[j];
      JsonObject p = props[a.name].to<JsonObject>();
      p["type"] = a.type;
      if (a.type == "integer") {
        p["minimum"] = a.minVal;
        p["maximum"] = a.maxVal;
      } else if (a.type == "string") {
        if (a.maxLen) p["maxLength"] = a.maxLen;
        if (a.enumValues) {
          JsonArray en = p["enum"].to<JsonArray>();
          for (int k = 0; k < a.enumCount; k++) en.add(a.enumValues[k]);
        }
      }
      if (a.required) required.add(a.name);
    }
  }
  req["tool_choice"] = "auto";
  return tools.size() == ACTION_TOOL_COUNT;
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
    Serial.printf("[llm:%s] model=%s tools=%d\n", roleName(role),
                  String(req["model"] | "").c_str(), toolCallsJson ? 1 : 0);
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
        bool hasCalls = !calls.isNull() && calls.size() > 0;
        if (toolCallsJson && hasCalls) {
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
        String finishReason = doc["choices"][0]["finish_reason"] | "";
        if (toolCallsJson && finishReason == "tool_calls" && !hasCalls) {
          *toolCallsJson = "[{}]";
        }
        reply.trim();
        if (reply.length() == 0 && !hasCalls) {
          // Seen in the wild: HTTP 200 but no usable content/tool call. Treat as a
          // failure so callers can retry/fallback instead of speaking a generic limit message.
          String snippet = response;
          snippet.replace("\n", " ");
          if (snippet.length() > 220) snippet = snippet.substring(0, 220) + "...";
          Serial.printf("[llm:%s] empty 200 (model=%s finish=%s) body=%s\n",
                        roleName(role), String(req["model"] | "").c_str(),
                        finishReason.c_str(), snippet.c_str());
          RoleState& s = roleState[(int)role];
          const RoleConfig& cfg = ROLE_CONFIG[(int)role];
          if (!s.backupModel) {
            s.backupModel = true;
            s.backupModelUntil = millis() + HOLD_MINUTE_MS;
            Serial.printf("[llm:%s] empty response, switching to %s\n", roleName(role), cfg.backupModel);
            continue;
          }
          if (cfg.allowGemini && hasGeminiKey() && !s.gemini) {
            s.gemini = true;
            s.geminiUntil = millis() + HOLD_MINUTE_MS;
            Serial.printf("[llm:%s] empty response, overflowing to %s\n", roleName(role), GEMINI_MODEL_CHAT);
            continue;
          }
          return "";
        }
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
