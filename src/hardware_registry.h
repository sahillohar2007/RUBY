// ============================================================================
// hardware_registry.h
//
// PHASE 1 ARCHITECTURE — component registry.
//
// Instead of one big file with hardcoded if/else chains for every peripheral,
// each hardware type lives in its own component (its own .h/.cpp pair) and
// registers itself here with:
//   - a tag namespace  ("GPIO", "SERVO", ...)
//   - a prompt fragment describing its own tags to the LLM
//   - an execute() function that handles its own tags
//   - an init() function called once at boot
//
// parseAndExecuteActions() below no longer knows anything about specific
// peripherals — it just scans for each registered namespace's tags and
// dispatches. Adding a new peripheral later (buzzer, distance sensor, ...)
// means writing ONE new component file and ONE registerHardwareComponent()
// call in setupHardware() — this file and the main sketch never change.
//
// Each component is also responsible for its OWN persisted state (see
// rgb_led.h for why this matters — that's what fixes "blinking the LED
// resets it to white instead of remembering the color you set").
// ============================================================================

#ifndef HARDWARE_REGISTRY_H
#define HARDWARE_REGISTRY_H

#include <Arduino.h>

// ----------------------------------------------------------------------------
// Component interface
// ----------------------------------------------------------------------------
typedef bool (*ExecuteFn)(const String& op, const String& args, String& detail);
typedef void (*InitFn)();
typedef void (*ActionResultFn)(const String& what, bool ok, const String& detail, void* ctx);

struct HardwareComponent {
  const char* tagNamespace;     // e.g. "GPIO" — tags look like <<GPIO:op:args>>
  const char* promptFragment;   // description pasted into the LLM system prompt
  ExecuteFn   execute;          // handles a parsed (op, args) pair. NULL if this
                                 // component has no tags of its own (e.g. RGB,
                                 // whose tags are dispatched via GPIO but which
                                 // still owns its own color/brightness state).
  InitFn      init;             // called once from setupHardware(). May be NULL.
};

// Called from setupHardware() once per built-in component. If you add a new
// peripheral, register it the same way.
void registerHardwareComponent(const HardwareComponent& c);

// Concatenates every registered component's promptFragment. Called by
// askGroq() in the main sketch to build the system prompt — components stay
// self-documenting, so the prompt text can never drift out of sync with what
// the executors actually implement.
String buildActionDescriptions();

// ----------------------------------------------------------------------------
// Reserved pins — hard-blocked across ALL components, no matter what the LLM
// asks for. Enforced here (not just described in the prompt) so a bad model
// output can never step on the audio pipeline or button wiring.
// ----------------------------------------------------------------------------
bool isPinReserved(int pin);

// isPinBlocked() = isPinReserved() OR the pin currently has an active servo
// attached. Components should call this (not isPinReserved directly) before
// touching a pin, so a servo channel can't be silently repurposed mid-motion.
bool isPinBlocked(int pin);

// Returns the first reserved pin number mentioned as "pin N" / "gpio N" (or a bare
// reserved number in a GPIO context), or -1 if none. Used to give an honest refusal
// instead of hallucinating control of a reserved pin.
int findReservedPinMention(const String& text);

String getReservedPinsPromptText();

// ----------------------------------------------------------------------------
// Setup — registers every built-in component, runs each one's init(), and
// starts the Core-0 blink task. Call once from your sketch's setup().
// ----------------------------------------------------------------------------
void setupHardware();

// ----------------------------------------------------------------------------
// Scans the reply for every registered component's tags (e.g. <<GPIO:...>>,
// <<SERVO:...>>), dispatches each to that component's execute(),
// and returns the reply with all tags stripped so TTS doesn't speak them.
// ----------------------------------------------------------------------------
String parseAndExecuteActions(const String& reply);

// Detailed variant used by agent.cpp: mutates `text` to remove executed tags
// and calls `onResult` once per dispatched tag with its real success/detail.
int parseAndExecuteActionsDetailed(String& text, ActionResultFn onResult, void* ctx);

#endif
