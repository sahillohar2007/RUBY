// ============================================================================
// servo_component.cpp
// See servo_component.h for notes on the "servo sometimes doesn't move" symptom.
// ============================================================================

#include "servo_component.h"
#include "hardware_registry.h"
#include <ESP32Servo.h>

// Built as a String (not a string literal) specifically so DEFAULT_SERVO_PIN
// is interpolated in — this is what fixes the "servo is wired to 11 but the
// model keeps targeting 12" bug. The old version used "12" as a throwaway
// example pin number in every tag example, and the small/fast Groq model
// (temp 0.3, meant to be literal) latched onto that example as if it were
// the actual wiring whenever the user's own phrasing didn't name a pin
// ("move the servo to 90 degrees"). Now the example pin IS the real default,
// and the prompt says so explicitly instead of leaving it implicit.
static String buildServoPromptFragment() {
  String p = String(DEFAULT_SERVO_PIN);
  String s;
  s += "The servo is wired to pin " + p + ". If the user doesn't name a pin (\"move the servo\", "
       "\"turn it to 90 degrees\"), use pin " + p + " — do not guess a different pin number.\n";
  s += "<<SERVO:attach:PIN>> - attaches a servo on PIN so it can be controlled. ALWAYS send this BEFORE the first "
       "write/writeus on a new PIN in the same reply if it hasn't been attached yet, e.g. <<SERVO:attach:" + p + ">>\n";
  s += "<<SERVO:write:PIN:ANGLE>> - moves an attached servo on PIN to ANGLE degrees (0-180), e.g. <<SERVO:write:" + p + ":90>>\n";
  s += "<<SERVO:writeus:PIN:US>> - moves an attached servo on PIN to a raw pulse width in microseconds (advanced, usually 1000-2000), e.g. <<SERVO:writeus:" + p + ":1500>>\n";
  s += "<<SERVO:detach:PIN>> - releases the servo on PIN, e.g. <<SERVO:detach:" + p + ">>\n";
  return s;
}
static String servoPromptBuffer = buildServoPromptFragment();   // built once at static-init time
const char* SERVO_PROMPT_FRAGMENT = servoPromptBuffer.c_str();

struct ServoSlot {
  bool used = false;
  int pin = -1;
  int lastAngle = 90;   // persisted state — updated on every writeServoAngle()
  Servo servo;
};
static ServoSlot servoSlots[MAX_SERVOS];

bool isServoAttached(int pin) {
  for (int i = 0; i < MAX_SERVOS; i++) {
    if (servoSlots[i].used && servoSlots[i].pin == pin) return true;
  }
  return false;
}

bool attachServo(int pin) {
  if (isPinReserved(pin)) {
    Serial.printf("BLOCKED: pin %d is reserved, refusing servo attach\n", pin);
    return false;
  }
  if (isServoAttached(pin)) return true;   // already attached, no-op — this is why re-sending attach is safe

  for (int i = 0; i < MAX_SERVOS; i++) {
    if (!servoSlots[i].used) {
      servoSlots[i].used = true;
      servoSlots[i].pin = pin;
      servoSlots[i].lastAngle = 90;   // ESP32Servo defaults to ~90deg center on attach
      servoSlots[i].servo.setPeriodHertz(50);   // standard servo refresh rate
      servoSlots[i].servo.attach(pin, 500, 2400);
      Serial.printf("Servo attached on pin %d\n", pin);
      return true;
    }
  }
  Serial.println("No free servo slots (max " + String(MAX_SERVOS) + ") — detach one first");
  return false;
}

void writeServoAngle(int pin, int angleDeg) {
  for (int i = 0; i < MAX_SERVOS; i++) {
    if (servoSlots[i].used && servoSlots[i].pin == pin) {
      angleDeg = constrain(angleDeg, 0, 180);
      servoSlots[i].servo.write(angleDeg);
      servoSlots[i].lastAngle = angleDeg;   // persist for getServoAngle()
      Serial.printf("Servo pin %d -> %d degrees\n", pin, angleDeg);
      return;
    }
  }
  // This is the "sometimes doesn't move" case when it's a dropped attach tag,
  // not a power issue — it's silent-but-logged, never a crash.
  Serial.printf("Servo on pin %d not attached, ignoring write\n", pin);
}

void writeServoMicroseconds(int pin, int us) {
  for (int i = 0; i < MAX_SERVOS; i++) {
    if (servoSlots[i].used && servoSlots[i].pin == pin) {
      us = constrain(us, 400, 2600);
      servoSlots[i].servo.writeMicroseconds(us);
      Serial.printf("Servo pin %d -> %dus\n", pin, us);
      return;
    }
  }
  Serial.printf("Servo on pin %d not attached, ignoring writeus\n", pin);
}

void detachServo(int pin) {
  for (int i = 0; i < MAX_SERVOS; i++) {
    if (servoSlots[i].used && servoSlots[i].pin == pin) {
      servoSlots[i].servo.detach();
      servoSlots[i].used = false;
      servoSlots[i].pin = -1;
      Serial.printf("Servo detached on pin %d\n", pin);
      return;
    }
  }
}

int getServoAngle(int pin) {
  for (int i = 0; i < MAX_SERVOS; i++) {
    if (servoSlots[i].used && servoSlots[i].pin == pin) return servoSlots[i].lastAngle;
  }
  return -1;
}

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

void servoInit() {
  // Reserve LEDC timers 0..1 (channels 0..3) for ESP32Servo; timers 2..3
  // (channels 4..7) stay free for gpio_plain PWM/tone so frequencies never clash.
  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
}

bool servoExecute(const String& op, const String& args, String& detail) {
  int a1, a2, a3;
  parseIntArgs(args, a1, a2, a3);

  // Belt-and-suspenders: if the tag came through with no usable pin (e.g. the
  // model dropped it, or it parsed to 0/-1), fall back to the wired default
  // instead of silently doing nothing on pin -1/0.
  if (a1 <= 0) a1 = DEFAULT_SERVO_PIN;

  if (op == "attach") {
    bool ok = attachServo(a1);
    detail = ok ? ("servo attached on pin " + String(a1))
                : ("could not attach servo on pin " + String(a1));
    return ok;

  } else if (op == "write") {
    if (!isServoAttached(a1)) {
      detail = "servo on pin " + String(a1) + " is not attached";
      Serial.printf("Servo on pin %d not attached, ignoring write\n", a1);
      return false;
    }
    writeServoAngle(a1, a2);
    detail = "servo pin " + String(a1) + " moved to " + String(constrain(a2, 0, 180));
    return true;

  } else if (op == "writeus") {
    if (!isServoAttached(a1)) {
      detail = "servo on pin " + String(a1) + " is not attached";
      Serial.printf("Servo on pin %d not attached, ignoring writeus\n", a1);
      return false;
    }
    writeServoMicroseconds(a1, a2);
    detail = "servo pin " + String(a1) + " set to " + String(constrain(a2, 400, 2600)) + "us";
    return true;

  } else if (op == "detach") {
    detachServo(a1);
    detail = "servo detached on pin " + String(a1);
    return true;

  } else {
    detail = "unknown SERVO op: " + op;
    Serial.println("Unknown SERVO op: " + op);
    return false;
  }
}
