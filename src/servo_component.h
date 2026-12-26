// ============================================================================
// servo_component.h
//
// Servo/ESC control. Now tracks each attached servo's last-commanded angle
// as persisted state (getServoAngle()) — groundwork for later phases where
// the LLM might need to know "where is it now" (e.g. "move it 20 degrees
// further" instead of only absolute angles).
//
// Note on the "sometimes doesn't move" symptom: that's very unlikely to be
// a bug in this file. See the chat discussion — most likely causes are (a)
// the LLM occasionally dropping the attach tag before write, which this
// component correctly logs and no-ops on rather than crashing, or (b) a
// power brownout from servo stall current if it's sharing the ESP32's
// regulator instead of its own supply.
// ============================================================================

#ifndef SERVO_COMPONENT_H
#define SERVO_COMPONENT_H

#include <Arduino.h>

#define MAX_SERVOS 4   // how many simultaneous servo channels you can attach

// Single point of truth for "the" servo pin when the user doesn't name one
// ("move the servo to 90 degrees" with no pin mentioned). Change this to
// match whatever pin your servo is actually wired to — SERVO_PROMPT_FRAGMENT
// is built from this value at startup (see servo_component.cpp), so the
// example in the LLM's prompt always matches reality instead of silently
// drifting from a hardcoded example pin.
#define DEFAULT_SERVO_PIN 18

extern const char* SERVO_PROMPT_FRAGMENT;

void servoInit();   // called once from setupHardware() — reserves LEDC timers for ESP32Servo
bool servoExecute(const String& op, const String& args, String& detail);

// ----------------------------------------------------------------------------
// State/helpers — usable directly from your own code too, not just via tags.
// ----------------------------------------------------------------------------
bool isServoAttached(int pin);          // used by hardware_registry's isPinBlocked()
bool attachServo(int pin);
void writeServoAngle(int pin, int angleDeg);        // 0-180
void writeServoMicroseconds(int pin, int us);       // raw pulse width, e.g. 1000-2000
void detachServo(int pin);
int  getServoAngle(int pin);            // returns last-commanded angle, or -1 if not attached

#endif
