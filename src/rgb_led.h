// ============================================================================
// rgb_led.h
//
// Onboard WS2812 RGB LED (pin 48). Owns PERSISTED state: current color and
// current brightness. This is the actual fix for "turn it violet works, but
// blinking it goes white" — write/pulse/blink_start no longer hardcode
// white, they call rgbSetOnState(), which reuses whatever color was last
// set via rgbSetColor(). The color only changes when the user explicitly
// asks for one.
//
// Tags for this LED are still issued under the GPIO namespace (e.g.
// <<GPIO:write:48:1>>, <<GPIO:color:48:255:0:0>>) — gpio_plain.cpp detects
// pin 48 and delegates to the functions below instead of doing a plain
// digitalWrite. RGB is registered in hardware_registry.cpp as a state-only
// component (no execute() of its own) purely so its prompt fragment and
// init() get picked up automatically.
// ============================================================================

#ifndef RGB_LED_COMPONENT_H
#define RGB_LED_COMPONENT_H

#include <Arduino.h>

#define RGB_LED_PIN     48
#define RGB_LED_COUNT   1

extern const char* RGB_PROMPT_FRAGMENT;

void rgbInit();   // called once from setupHardware()

// ----------------------------------------------------------------------------
// State mutators — each one re-renders the physical LED immediately.
// ----------------------------------------------------------------------------
void rgbSetColor(uint8_t r, uint8_t g, uint8_t b);   // sets AND remembers the color; implies ON
void rgbSetOnState(bool on);                          // ON = last remembered color, OFF = black
void rgbSetBrightness(uint8_t brightness0to255);      // scales the remembered color; implies ON

// ----------------------------------------------------------------------------
// State reader — lets other code (or a future "what color is it?" voice
// query) see the currently remembered color without duplicating state.
// ----------------------------------------------------------------------------
void rgbGetLastColor(uint8_t& r, uint8_t& g, uint8_t& b);
uint8_t rgbGetBrightness();

// Whether the LED is currently lit (false = off, regardless of remembered color).
bool rgbIsOn();

// One-line human-readable status ("RGB LED is currently ON, color R=255 G=0 B=0
// (red), brightness 255/255." or "...currently OFF, remembered color is red.").
// Meant to be appended to the system prompt each turn so the LLM can answer
// "what color is it" / "is the LED on" from context instead of guessing —
// there's no tag that lets it read hardware state back mid-reply.
String rgbGetStatusText();

#endif
