// ============================================================================
// gpio_plain.h
//
// Generic GPIO tag dispatcher. Handles plain digital/PWM/analog pins
// directly; for pin 48 (the onboard RGB LED) it delegates to rgb_led.h's
// state-preserving functions instead of a raw digitalWrite, which is what
// makes the LED remember its color across write/pulse/blink/pwm.
// ============================================================================

#ifndef GPIO_PLAIN_COMPONENT_H
#define GPIO_PLAIN_COMPONENT_H

#include <Arduino.h>

extern const char* GPIO_PROMPT_FRAGMENT;

void gpioInit();   // currently a no-op (pins are configured on first use); kept for registry symmetry
bool gpioExecute(const String& op, const String& args, String& detail);

#endif
