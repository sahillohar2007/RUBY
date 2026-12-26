// ============================================================================
// ldr_sensor.cpp
// Read-only ambient light sensing (no relay/LED automation).
// ============================================================================

#include "ldr_sensor.h"

static constexpr unsigned long LDR_SAMPLE_MS = 250;
static constexpr uint8_t LDR_AVG_SAMPLES    = 8;
static constexpr unsigned long LDR_LOG_MS    = 2000;

static uint16_t ldrSamples[LDR_AVG_SAMPLES] = {};
static uint8_t  ldrSampleIdx = 0;
static uint8_t  ldrSampleCount = 0;
static uint32_t ldrSum = 0;
static uint16_t ldrSmoothed = 0;
static uint8_t  ldrPct = 0;
static bool     ldrReady = false;
static unsigned long lastSampleMs = 0;
static unsigned long lastLogMs = 0;

void ldrBegin() {
  pinMode(PIN_LDR_ADC, INPUT);
  analogSetPinAttenuation(PIN_LDR_ADC, ADC_11db);   // ~0..3.3V full scale
  // Note: analogReadResolution() is left at the Arduino ESP32 default (12-bit)
  // so other analogRead() callers (GPIO tags) keep their expected 0..4095 range.
  ldrSampleIdx = 0;
  ldrSampleCount = 0;
  ldrSum = 0;
  ldrSmoothed = 0;
  ldrPct = 0;
  ldrReady = false;
  lastSampleMs = 0;
  lastLogMs = 0;
  Serial.printf("LDR ready on ADC1 GPIO %d (read-only, invert=%d, dark=%u, bright=%u)\n",
                PIN_LDR_ADC, (int)LDR_INVERT, LDR_RAW_DARK, LDR_RAW_BRIGHT);
}

void ldrUpdate() {
  unsigned long now = millis();
  if (now - lastSampleMs < LDR_SAMPLE_MS) return;
  lastSampleMs = now;

  uint16_t raw = analogRead(PIN_LDR_ADC);
  if (LDR_INVERT) raw = 4095 - raw;

  if (ldrSampleCount == LDR_AVG_SAMPLES) {
    ldrSum -= ldrSamples[ldrSampleIdx];
  } else {
    ldrSampleCount++;
  }
  ldrSamples[ldrSampleIdx] = raw;
  ldrSum += raw;
  ldrSampleIdx = (ldrSampleIdx + 1) % LDR_AVG_SAMPLES;
  ldrSmoothed = (uint16_t)(ldrSum / ldrSampleCount);
  ldrReady = true;

  int16_t range = (int16_t)LDR_RAW_BRIGHT - (int16_t)LDR_RAW_DARK;
  if (range > 0) {
    long pct = ((long)ldrSmoothed - LDR_RAW_DARK) * 100L / range;
    ldrPct = (uint8_t)constrain(pct, 0, 100);
  } else {
    ldrPct = (uint8_t)((long)ldrSmoothed * 100L / 4095L);
  }

  if (now - lastLogMs >= LDR_LOG_MS) {
    lastLogMs = now;
    ldrPrintStatus();
  }
}

bool ldrIsReady()   { return ldrReady; }
uint16_t ldrRaw()   { return ldrSmoothed; }
uint8_t ldrPercent(){ return ldrPct; }

const char* ldrLabel() {
  if (!ldrReady) return "unknown";
  if (ldrPct < 25) return "dark";
  if (ldrPct < 65) return "dim";
  return "bright";
}

String ldrContextText() {
  if (!ldrReady) return "";
  char buf[140];
  snprintf(buf, sizeof(buf),
           "Ambient light sensor (read-only LDR on GPIO %d): %u%% (%s, raw ADC %u of 4095). "
           "Use this if the user asks about room light/brightness; you cannot control it.\n",
           PIN_LDR_ADC, (unsigned)ldrPct, ldrLabel(), (unsigned)ldrSmoothed);
  return String(buf);
}

void ldrPrintStatus() {
  Serial.printf("[ldr] raw=%u pct=%u%% label=%s\n",
                (unsigned)ldrSmoothed, (unsigned)ldrPct, ldrLabel());
}
