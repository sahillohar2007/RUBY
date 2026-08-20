// ============================================================================
// color_sequence.h
//
// Continuous, absolute-control color sequencing for the RGB LED — the
// engine behind "blue, then green, then red, repeating" and "blink red for
// 2s then green for 1s, continuously". Each step has its OWN color and its
// OWN duration, and the sequence loops forever until stopped.
//
// This is deliberately a separate engine from blink_task.h rather than
// bolted onto it: blink_task toggles a single (pin, color) between "on" and
// "off" at one fixed interval, whereas a sequence walks a list of distinct
// colors each with its own on-screen time. Trying to cram both behaviors
// into one struct made both harder to reason about, so they stay split —
// gpio_plain.cpp is responsible for making sure only one of the two
// (blink vs sequence) is ever driving the LED at a time (see gpio_plain.cpp,
// stopColorSequence()/stopBlink() calls at the top of each op).
//
// Runs on its own FreeRTOS task pinned to Core 0, same as blink_task, so it
// stays smooth through STT/LLM/TTS blocking calls on Core 1.
// ============================================================================

#ifndef COLOR_SEQUENCE_H
#define COLOR_SEQUENCE_H

#include <Arduino.h>

#define MAX_SEQ_STEPS 8   // plenty for a spoken "red, green, blue, ..." command

struct SeqStep {
  uint8_t r, g, b;
  unsigned long durationMs;
};

// Creates the mutex and starts the Core-0 task. Call once from setupHardware().
void colorSequenceInit();

// Starts (replacing any previous sequence) a continuous, looping color
// sequence: each step shows its color for its own durationMs, then advances
// to the next step, wrapping back to step 0 after the last one — forever,
// until stopColorSequence() is called. stepCount must be >= 1 and
// <= MAX_SEQ_STEPS (the caller should clamp before calling).
void startColorSequence(const SeqStep* steps, int stepCount);

// Stops the running sequence (if any). Leaves the LED showing whatever
// color the last-applied step was — call rgbSetOnState(false) yourself
// first if you want it to go dark instead.
void stopColorSequence();

// True if a sequence is currently running — used by gpio_plain.cpp to decide
// whether a plain write/pulse/blink/color op needs to stop it first.
bool isColorSequenceActive();

#endif
