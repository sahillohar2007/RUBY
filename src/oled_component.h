// ============================================================================
// oled_component.h
//
// I2C SSD1306 OLED text display. Lazy-inits on first use so nothing errors
// out if you haven't wired a display yet — ensureOledReady() is safe to call
// repeatedly and only actually probes the bus once.
// ============================================================================

#ifndef OLED_COMPONENT_H
#define OLED_COMPONENT_H

#include <Arduino.h>

#define I2C_SDA_PIN     8
#define I2C_SCL_PIN     18
#define OLED_WIDTH      128
#define OLED_HEIGHT     64
#define OLED_I2C_ADDR   0x3C

extern const char* OLED_PROMPT_FRAGMENT;

void oledInit();   // called once from setupHardware(); does NOT probe the bus (that happens lazily)
void oledExecute(const String& op, const String& rawArgs);   // rawArgs may be free text, not just ints

// Usable directly from your own code too.
bool ensureOledReady();
void oledShowText(const String& text);
void oledClear();

#endif
