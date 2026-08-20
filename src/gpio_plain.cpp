// ============================================================================
// gpio_plain.cpp
// See gpio_plain.h for the delegation-to-RGB rationale.
// ============================================================================

#include "gpio_plain.h"
#include "rgb_led.h"
#include "blink_task.h"
#include "color_sequence.h"
#include "hardware_registry.h"
#include "esp32-hal-ledc.h"

namespace {
constexpr uint8_t MAX_LEDC_CHANNELS = 8;
int8_t ledcChannelByPin[48];
uint8_t nextLedcChannel = 0;

uint8_t ensureLedcChannel(uint8_t pin, uint32_t frequency) {
  if (pin >= sizeof(ledcChannelByPin)) return 0;
  int8_t& channel = ledcChannelByPin[pin];
  if (channel < 0) {
    channel = nextLedcChannel++ % MAX_LEDC_CHANNELS;
    ledcAttachPin(pin, channel);
  }
  ledcSetup(channel, frequency, 8);
  return static_cast<uint8_t>(channel);
}
}

const char* GPIO_PROMPT_FRAGMENT =
  "<<GPIO:write:PIN:VALUE>> - sets PIN HIGH(1) or LOW(0), e.g. <<GPIO:write:10:1>>\n"
  "<<GPIO:pulse:PIN:COUNT:MS>> - toggles PIN a FIXED number of COUNT times, MS ms apart, then stops. Use only for a specific count (\"blink 3 times\"). e.g. <<GPIO:pulse:10:3:200>>\n"
  "<<GPIO:blink_start:PIN:MS>> - starts blinking PIN forever every MS ms, until blink_stop. Use for \"blink until I say stop\" / \"keep blinking\" on a SINGLE color/state. e.g. <<GPIO:blink_start:10:1000>>\n"
  "<<GPIO:blink_stop:PIN>> - stops continuous blinking (and any running color sequence) on PIN (PIN=0 stops ALL). e.g. <<GPIO:blink_stop:0>>\n"
  "<<GPIO:pwm:PIN:DUTY>> - sets PWM duty cycle 0-255 on PIN (dimming/motor speed), e.g. <<GPIO:pwm:10:128>>\n"
  "<<GPIO:tone:PIN:FREQ:MS>> - plays a tone of FREQ Hz on PIN (a buzzer) for MS milliseconds, e.g. <<GPIO:tone:11:1000:300>>\n"
  "<<GPIO:read:PIN>> - reads digital state of PIN\n"
  "<<GPIO:analogread:PIN>> - reads analog (ADC) value 0-4095 on PIN\n"
  "<<GPIO:seq_start:PIN:R,G,B,MS;R,G,B,MS;...>> - RGB LED ONLY (PIN must be 48). Cycles through a LIST of "
  "colors, each shown for its own MS milliseconds, looping forever until seq_stop. This is the tag for "
  "'sequence'/'in order'/'then' color requests, and for absolute per-color timing. Up to 8 steps. "
  "The MS field is optional PER STEP — if omitted, that step uses a default of 500ms. "
  "Use plain named-color RGB values (red=255,0,0 green=0,255,0 blue=0,0,255 yellow=255,255,0 "
  "purple=143,0,255 orange=255,140,0 white=255,255,255 off=0,0,0). "
  "Examples: \"blue, green, red, repeating\" (no timing given -> default 500ms each) -> "
  "<<GPIO:seq_start:48:0,0,255,500;0,255,0,500;255,0,0,500>> "
  "\"blink red for 2 sec then green for 1 sec, continuously\" -> "
  "<<GPIO:seq_start:48:255,0,0,2000;0,255,0,1000>>\n"
  "<<GPIO:seq_stop:PIN>> - stops a running color sequence on PIN (RGB LED only, PIN=48).\n"
  "You may include MULTIPLE tags in a single reply if the user asked for multiple actions at once — "
  "put each tag in its own block, one after another, then a single combined spoken confirmation. "
  "Example: <<GPIO:write:48:1>> <<GPIO:write:10:1>> Done, both are on now.\n";

// Splits "10:3:200" into a1=10, a2=3, a3=200. a1 is always the pin.
static void parseIntArgs(const String& args, int& a1, int& a2, int& a3) {
  a1 = -1; a2 = -1; a3 = -1;
  int firstColon = args.indexOf(':');
  int secondColon = args.indexOf(':', firstColon + 1);

  if (firstColon == -1) {
    a1 = args.toInt();
  } else {
    a1 = args.substring(0, firstColon).toInt();
    if (secondColon == -1) {
      a2 = args.substring(firstColon + 1).toInt();
    } else {
      a2 = args.substring(firstColon + 1, secondColon).toInt();
      a3 = args.substring(secondColon + 1).toInt();
    }
  }
}

// Setter callbacks handed to the blink task — this is the seam that lets the
// same generic blink engine drive either a plain pin or the color-preserving
// RGB LED without knowing the difference.
static void plainPinSetter(int pin, bool on) {
  digitalWrite(pin, on ? HIGH : LOW);
}
static void rgbPinSetter(int pin, bool on) {
  (void)pin;   // always RGB_LED_PIN when this setter is used
  rgbSetOnState(on);
}

// Only one continuous effect (blink OR color sequence) may drive a pin at a
// time, or they fight each other's toggles — same reasoning as the existing
// "stopBlink before any one-shot action" rule below, just extended to cover
// the new sequence engine too. Called before starting/stopping ANY
// continuous or one-shot action on a pin.
static void stopAnyContinuous(int pin) {
  stopBlink(pin);
  if (pin == RGB_LED_PIN || pin == 0) stopColorSequence();   // sequences only ever run on the RGB pin
}

// Parses "PIN:R,G,B,MS;R,G,B,MS;..." (MS optional per step, defaults to
// 500ms) into a pin and a SeqStep array. Returns the step count, or 0 if the
// args couldn't be parsed into at least one valid step.
static int parseSeqArgs(const String& args, int& pin, SeqStep* steps, int maxSteps) {
  int firstColon = args.indexOf(':');
  if (firstColon == -1) { pin = -1; return 0; }
  pin = args.substring(0, firstColon).toInt();

  String rest = args.substring(firstColon + 1);
  int count = 0;
  int start = 0;
  while (start < (int)rest.length() && count < maxSteps) {
    int semi = rest.indexOf(';', start);
    String stepStr = (semi == -1) ? rest.substring(start) : rest.substring(start, semi);
    stepStr.trim();

    if (stepStr.length() > 0) {
      int c1 = stepStr.indexOf(',');
      int c2 = (c1 == -1) ? -1 : stepStr.indexOf(',', c1 + 1);
      int c3 = (c2 == -1) ? -1 : stepStr.indexOf(',', c2 + 1);   // optional MS field

      if (c1 != -1 && c2 != -1) {
        int r = constrain(stepStr.substring(0, c1).toInt(), 0, 255);
        int g = constrain(stepStr.substring(c1 + 1, c2).toInt(), 0, 255);
        int bEnd = (c3 == -1) ? stepStr.length() : c3;
        int b = constrain(stepStr.substring(c2 + 1, bEnd).toInt(), 0, 255);
        unsigned long ms = (c3 == -1) ? 500 : stepStr.substring(c3 + 1).toInt();
        if (ms == 0) ms = 500;   // guard against a malformed/zero MS field

        steps[count].r = (uint8_t)r;
        steps[count].g = (uint8_t)g;
        steps[count].b = (uint8_t)b;
        steps[count].durationMs = ms;
        count++;
      }
    }

    start = (semi == -1) ? rest.length() : semi + 1;
  }
  return count;
}

void gpioInit() {
  // Plain pins are pinMode()'d on first use; initialize the legacy LEDC table.
  for (int8_t& channel : ledcChannelByPin) channel = -1;
}

void gpioExecute(const String& op, const String& args) {
  int a1, a2, a3;
  parseIntArgs(args, a1, a2, a3);   // a1 = pin, correct even for "color" (a2/a3 unused there)

  if (isPinBlocked(a1)) {
    Serial.printf("BLOCKED: pin %d is reserved or servo-attached, refusing GPIO action '%s'\n", a1, op.c_str());
    return;
  }

  bool isRgb = (a1 == RGB_LED_PIN);

  // One-shot actions (write/pulse/color) must not have a background
  // continuous blinker OR sequence still running on the same pin —
  // otherwise the background task's own updates fight the one-shot
  // action, and once the one-shot action finishes, the still-active
  // blinker/sequence makes it look like it "resumed on its own".
  if (op == "write" || op == "pulse" || op == "color") {
    stopAnyContinuous(a1);
  }

  if (op == "write") {
    if (isRgb) {
      rgbSetOnState(a2 != 0);
    } else {
      pinMode(a1, OUTPUT);
      digitalWrite(a1, a2 ? HIGH : LOW);
    }
    Serial.printf("GPIO %d -> %s\n", a1, a2 ? "HIGH" : "LOW");

  } else if (op == "pulse") {
    int count = (a2 > 0 && a2 <= 20) ? a2 : 1;     // safety cap
    int ms = (a3 > 0 && a3 <= 2000) ? a3 : 200;
    if (!isRgb) pinMode(a1, OUTPUT);

    for (int i = 0; i < count; i++) {
      if (isRgb) rgbSetOnState(true); else digitalWrite(a1, HIGH);
      delay(ms);
      if (isRgb) rgbSetOnState(false); else digitalWrite(a1, LOW);
      delay(ms);
    }
    Serial.printf("GPIO %d pulsed %dx\n", a1, count);

  } else if (op == "blink_start") {
    int intervalMs = (a2 > 0 && a2 <= 5000) ? a2 : 500;
    stopAnyContinuous(a1);   // a fresh blink_start replaces any running sequence too
    if (!isRgb) pinMode(a1, OUTPUT);
    startBlink(a1, intervalMs, isRgb ? rgbPinSetter : plainPinSetter);

  } else if (op == "blink_stop") {
    stopAnyContinuous(a1);

  } else if (op == "seq_start") {
    if (a1 != RGB_LED_PIN) {
      Serial.printf("seq_start only works on the RGB LED pin (%d), got pin %d\n", RGB_LED_PIN, a1);
    } else {
      SeqStep steps[MAX_SEQ_STEPS];
      int pin;
      int stepCount = parseSeqArgs(args, pin, steps, MAX_SEQ_STEPS);
      if (stepCount == 0) {
        Serial.println("seq_start: couldn't parse any valid steps, ignoring");
      } else {
        stopAnyContinuous(pin);   // a fresh sequence replaces any running blink too
        startColorSequence(steps, stepCount);
      }
    }

  } else if (op == "seq_stop") {
    stopAnyContinuous(a1);

  } else if (op == "color") {
    // args format: "PIN:R:G:B" — a1 already holds PIN from the parse above.
    if (a1 != RGB_LED_PIN) {
      Serial.printf("color op only works on the RGB LED pin (%d), got pin %d\n", RGB_LED_PIN, a1);
    } else {
      int firstColon = args.indexOf(':');
      String rgbArgs = (firstColon == -1) ? "" : args.substring(firstColon + 1);   // "R:G:B"
      int c1 = rgbArgs.indexOf(':');
      int c2 = rgbArgs.indexOf(':', c1 + 1);
      int r = (c1 == -1) ? 0 : rgbArgs.substring(0, c1).toInt();
      int g = (c1 == -1 || c2 == -1) ? 0 : rgbArgs.substring(c1 + 1, c2).toInt();
      int b = (c2 == -1) ? 0 : rgbArgs.substring(c2 + 1).toInt();
      r = constrain(r, 0, 255); g = constrain(g, 0, 255); b = constrain(b, 0, 255);
      rgbSetColor((uint8_t)r, (uint8_t)g, (uint8_t)b);
      Serial.printf("RGB LED -> color R=%d G=%d B=%d\n", r, g, b);
    }

  } else if (op == "pwm") {
    int duty = constrain(a2, 0, 255);
    if (isRgb) {
      rgbSetBrightness((uint8_t)duty);
    } else {
      const uint8_t channel = ensureLedcChannel(static_cast<uint8_t>(a1), 5000);
      ledcWrite(channel, duty);
    }
    Serial.printf("GPIO %d PWM duty=%d\n", a1, duty);

  } else if (op == "tone") {
    int freq = (a2 > 0) ? a2 : 1000;
    int ms = (a3 > 0 && a3 <= 5000) ? a3 : 300;
    const uint8_t channel = ensureLedcChannel(static_cast<uint8_t>(a1), static_cast<uint32_t>(freq));
    ledcWrite(channel, 128);   // ~50% duty square wave
    delay(ms);
    ledcWrite(channel, 0);
    Serial.printf("GPIO %d tone %dHz for %dms\n", a1, freq, ms);

  } else if (op == "read") {
    if (isRgb) {
      Serial.println("Cannot digitalRead the RGB LED data pin, skipping.");
    } else {
      pinMode(a1, INPUT);
      int val = digitalRead(a1);
      Serial.printf("GPIO %d read = %d\n", a1, val);
    }

  } else if (op == "analogread") {
    int val = analogRead(a1);
    Serial.printf("GPIO %d analogRead = %d\n", a1, val);

  } else {
    Serial.println("Unknown GPIO op: " + op);
  }
}
