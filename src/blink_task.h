// ============================================================================
// blink_task.h
//
// Generic continuous ("blink until stop") engine, running on its own
// FreeRTOS task pinned to Core 0 — independent of the voice pipeline on
// Core 1, so blinking stays smooth through STT/LLM/TTS blocking calls.
//
// This is deliberately generic: it doesn't know what a "pin" actually is.
// Whoever calls startBlink() supplies a PinStateSetter callback, which is
// how the RGB LED preserves its color while blinking (its setter calls
// rgbSetOnState(), which reuses the last color) while a plain GPIO pin's
// setter just does a normal digitalWrite(). The blink task itself never
// needs to special-case the RGB pin — that's exactly what let bug #1
// (blink always going white) get fixed in the RGB component instead of
// here.
// ============================================================================

#ifndef BLINK_TASK_H
#define BLINK_TASK_H

#include <Arduino.h>

// Turns a "pin" logically on/off. What that means is entirely up to the
// caller — digitalWrite() for a plain pin, or a color-preserving NeoPixel
// update for the RGB LED.
typedef void (*PinStateSetter)(int pin, bool on);

// Creates the mutex and starts the Core-0 task. Call once from setupHardware().
void blinkTaskInit();

// Starts (or restarts, reusing the same slot) continuous blinking on `pin`
// at `intervalMs`, using `setter` to actually toggle it. Max 4 concurrent
// blinkers.
void startBlink(int pin, unsigned long intervalMs, PinStateSetter setter);

// Stops blinking on `pin`. pin == 0 is a sentinel meaning "stop all".
void stopBlink(int pin);

#endif
