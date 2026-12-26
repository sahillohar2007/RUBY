// ============================================================================
// hardware_registry.cpp
// See hardware_registry.h for the architecture explanation.
// ============================================================================

#include "hardware_registry.h"
#include "gpio_plain.h"
#include "rgb_led.h"
#include "servo_component.h"
#include "blink_task.h"
#include "color_sequence.h"

// ----------------------------------------------------------------------------
// Reserved pins — keep in sync with the actual wiring used by core firmware.
// ----------------------------------------------------------------------------
static const int RESERVED_PINS[] = {
  4, 5, 6,                    // INMP441 mic (I2S_NUM_0: WS, SCK, SD)
  15, 16, 17,                 // MAX98357A speaker (I2S_NUM_1: BCLK, LRC, DIN)
  9,                          // push-to-talk button
  14,                         // listening indicator LED (firmware only)
  7, 10, 11, 12, 13, 21,     // TFT and shared SPI bus
  38, 39, 40, 47,             // touch controller, reserved SD CS, TFT reset
  1                           // LDR ambient light sensor (ADC1_CH0, read-only)
};
static const int RESERVED_PINS_COUNT = sizeof(RESERVED_PINS) / sizeof(RESERVED_PINS[0]);

bool isPinReserved(int pin) {
  for (int i = 0; i < RESERVED_PINS_COUNT; i++) {
    if (RESERVED_PINS[i] == pin) return true;
  }
  return false;
}

bool isPinBlocked(int pin) {
  return isPinReserved(pin) || isServoAttached(pin);
}

static int parseUintAt(const String& s, int pos, int& endPos) {
  if (pos < 0 || pos >= (int)s.length() || s[pos] < '0' || s[pos] > '9') { endPos = pos; return -1; }
  int v = 0;
  int p = pos;
  while (p < (int)s.length() && s[p] >= '0' && s[p] <= '9' && (p - pos) < 3) {
    v = v * 10 + (s[p] - '0');
    p++;
  }
  endPos = p;
  return v;
}

int findReservedPinMention(const String& text) {
  String t = text;
  t.toLowerCase();
  for (int i = 0; i < (int)t.length(); i++) {
    bool isPinWord = (i + 3 <= (int)t.length() && t.substring(i, i + 3) == "pin");
    bool isGpioWord = (i + 4 <= (int)t.length() && t.substring(i, i + 4) == "gpio");
    if (!isPinWord && !isGpioWord) continue;
    int j = i + (isGpioWord ? 4 : 3);
    while (j < (int)t.length() && (t[j] == ' ' || t[j] == ':' || t[j] == '#' || t[j] == '_')) j++;
    int end = j;
    int pin = parseUintAt(t, j, end);
    if (pin < 0) continue;
    if (end < (int)t.length() && t[end] >= '0' && t[end] <= '9') continue; // part of larger number
    if (isPinReserved(pin)) return pin;
  }
  return -1;
}

String getReservedPinsPromptText() {
  String text = "Pins ";
  for (int i = 0; i < RESERVED_PINS_COUNT; i++) {
    text += String(RESERVED_PINS[i]);
    if (i < RESERVED_PINS_COUNT - 1) text += ", ";
  }
  text += " are reserved for built-in firmware peripherals — never target these pins.\n";
  return text;
}

// ----------------------------------------------------------------------------
// Component registration table
// ----------------------------------------------------------------------------
#define MAX_COMPONENTS 8
static HardwareComponent components[MAX_COMPONENTS];
static int componentCount = 0;

void registerHardwareComponent(const HardwareComponent& c) {
  if (componentCount >= MAX_COMPONENTS) {
    Serial.println("Component registry full (max " + String(MAX_COMPONENTS) + "), cannot register: " + String(c.tagNamespace));
    return;
  }
  components[componentCount++] = c;
  Serial.println("Registered hardware component: " + String(c.tagNamespace));
}

String buildActionDescriptions() {
  String all = "";
  for (int i = 0; i < componentCount; i++) {
    all += String(components[i].promptFragment);
  }
  return all;
}

void setupHardware() {
  // To add a new peripheral later: write its .h/.cpp (own state + execute +
  // init + prompt fragment, following rgb_led.cpp / servo_component.cpp as
  // templates), then add ONE line here. Nothing else in this file changes.
  registerHardwareComponent({ "GPIO",  GPIO_PROMPT_FRAGMENT,  gpioExecute,  gpioInit });
  registerHardwareComponent({ "RGB",   RGB_PROMPT_FRAGMENT,   nullptr,      rgbInit });    // state-only: tags dispatch via GPIO, but RGB owns its own color/brightness state and prompt text
  registerHardwareComponent({ "SERVO", SERVO_PROMPT_FRAGMENT, servoExecute, servoInit });

  for (int i = 0; i < componentCount; i++) {
    if (components[i].init) components[i].init();
  }

  blinkTaskInit();        // Core-0 continuous-blink task; components request blinks via startBlink()
  colorSequenceInit();    // Core-0 continuous color-sequence task; RGB requests via startColorSequence()

  Serial.println("Hardware registry ready — " + String(componentCount) + " components, blink + sequence tasks on core 0.");
}

// ----------------------------------------------------------------------------
// Generic tag dispatch — scans for every registered namespace's tags in
// order, in a single pass over the reply text. No component-specific code
// here at all; this function never needs to change when you add a component.
// ----------------------------------------------------------------------------
int parseAndExecuteActionsDetailed(String& cleaned, ActionResultFn onResult, void* ctx) {
  int executed = 0;

  for (int i = 0; i < componentCount; i++) {
    if (!components[i].execute) continue;   // state-only component (e.g. RGB) — no tags of its own to scan for

    String tagPrefix = "<<" + String(components[i].tagNamespace) + ":";
    int searchStart = 0;

    while (true) {
      int tagStart = cleaned.indexOf(tagPrefix, searchStart);
      if (tagStart == -1) break;
      int tagEnd = cleaned.indexOf(">>", tagStart);
      if (tagEnd == -1) break;

      String inner = cleaned.substring(tagStart + tagPrefix.length(), tagEnd);
      int firstColon = inner.indexOf(':');
      String op = (firstColon == -1) ? inner : inner.substring(0, firstColon);
      String args = (firstColon == -1) ? "" : inner.substring(firstColon + 1);

      String detail;
      bool ok = components[i].execute(op, args, detail);
      if (onResult) {
        String what = String(components[i].tagNamespace) + ":" + inner;
        onResult(what, ok, detail, ctx);
      }
      executed++;

      cleaned = cleaned.substring(0, tagStart) + cleaned.substring(tagEnd + 2);
      searchStart = tagStart;
    }
  }

  cleaned.trim();
  return executed;
}

String parseAndExecuteActions(const String& reply) {
  String cleaned = reply;
  parseAndExecuteActionsDetailed(cleaned, nullptr, nullptr);
  return cleaned;
}
