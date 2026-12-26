// ============================================================================
// ldr_sensor.h
// Read-only ambient light context from an LDR voltage divider on ADC1 GPIO 1.
// No automation here — just smoothed raw/percent/label data for Ruby + HUD.
// ============================================================================
#pragma once
#include <Arduino.h>

static constexpr int PIN_LDR_ADC = 1;        // ADC1_CH0 (WiFi-safe analog pin)

// Divider wiring (default): LDR between 3.3V and ADC node, 22k resistor from
// ADC node to GND => bright light gives a HIGHER ADC reading.
// (22k gives good indoor-room sensitivity; ADC = 3.3V * 22k / (LDR + 22k).)
// If you wire it the other way (LDR to GND), set LDR_INVERT = true.
static constexpr bool LDR_INVERT = false;

// Calibration endpoints (12-bit ADC 0..4095). Tune from [ldr] serial logs:
//   LDR_RAW_DARK  = reading with the sensor covered
//   LDR_RAW_BRIGHT = reading under normal room/bright light
static constexpr uint16_t LDR_RAW_DARK   = 580;   // covered LDR (measured)
static constexpr uint16_t LDR_RAW_BRIGHT = 3665;  // mobile flash (measured)

void   ldrBegin();
void   ldrUpdate();          // call from loop(); non-blocking, samples every LDR_SAMPLE_MS
bool   ldrIsReady();
uint16_t ldrRaw();           // smoothed 0..4095 ADC value
uint8_t ldrPercent();        // 0..100 (0 = dark, 100 = bright)
const char* ldrLabel();      // "dark" / "dim" / "bright"
String ldrContextText();     // read-only context line for the LLM system prompt
void   ldrPrintStatus();     // serial debug helper
