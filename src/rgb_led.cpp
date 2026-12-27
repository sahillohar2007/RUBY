// ============================================================================
// rgb_led.cpp
// See rgb_led.h for why this fixes the "blink resets to white" bug.
// ============================================================================

#include "rgb_led.h"
#include <Adafruit_NeoPixel.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static Adafruit_NeoPixel rgbLed(RGB_LED_COUNT, RGB_LED_PIN, NEO_GRB + NEO_KHZ800);
static SemaphoreHandle_t rgbMutex = nullptr;

// ----------------------------------------------------------------------------
// Persisted state. lastR/G/B is the "remembered" full-intensity color —
// separate from `brightness`, so dimming with pwm doesn't destructively
// overwrite the base color (dim, then dim again, and you'd otherwise drift
// toward black permanently). `isOn` is separate from both, so write:0 turns
// it off without forgetting the color for next time it's turned back on.
// ----------------------------------------------------------------------------
static uint8_t lastR = 255, lastG = 255, lastB = 255;   // default: white, until `color` is used
static uint8_t brightness = 255;                          // 0-255, applied as a scale factor
static bool isOn = false;

static void rgbLock() {
  if (rgbMutex) xSemaphoreTake(rgbMutex, portMAX_DELAY);
}

static void rgbUnlock() {
  if (rgbMutex) xSemaphoreGive(rgbMutex);
}

const char* RGB_PROMPT_FRAGMENT =
  "This board has an onboard WS2812 RGB LED on pin 48. It remembers its color; gpio_write, "
  "gpio_pulse, gpio_blink_start, gpio_blink_stop, and gpio_pwm preserve that color. "
  "rgb_set_color sets a named color immediately and turns the LED on. If a request names a new color "
  "and asks for blinking or pulsing, call rgb_set_color first, then the requested action. "
  "For multiple colors in order, use rgb_sequence_start with R,G,B,MS steps; use "
  "rgb_sequence_stop to stop the sequence.\n";

void rgbInit() {
  if (!rgbMutex) rgbMutex = xSemaphoreCreateMutex();
  rgbLed.begin();
  rgbLed.show();   // initialize to off
}

static void applyPixelLocked() {
  if (isOn) {
    float scale = brightness / 255.0f;
    rgbLed.setPixelColor(0, rgbLed.Color(
      (uint8_t)(lastR * scale),
      (uint8_t)(lastG * scale),
      (uint8_t)(lastB * scale)
    ));
  } else {
    rgbLed.setPixelColor(0, rgbLed.Color(0, 0, 0));
  }
  rgbLed.show();
}

void rgbSetColor(uint8_t r, uint8_t g, uint8_t b) {
  rgbLock();
  lastR = r; lastG = g; lastB = b;
  isOn = true;   // setting a specific color implies the user wants to see it now
  applyPixelLocked();
  rgbUnlock();
}

void rgbSetOnState(bool on) {
  rgbLock();
  isOn = on;
  applyPixelLocked();   // uses whatever lastR/G/B + brightness already are — this is the actual fix
  rgbUnlock();
}

void rgbSetBrightness(uint8_t b) {
  rgbLock();
  brightness = b;
  isOn = true;
  applyPixelLocked();
  rgbUnlock();
}

void rgbGetLastColor(uint8_t& r, uint8_t& g, uint8_t& b) {
  rgbLock();
  r = lastR; g = lastG; b = lastB;
  rgbUnlock();
}

uint8_t rgbGetBrightness() {
  rgbLock();
  uint8_t value = brightness;
  rgbUnlock();
  return value;
}

bool rgbIsOn() {
  rgbLock();
  bool on = isOn;
  rgbUnlock();
  return on;
}

// Rough nearest-name match so the status text says "red" instead of just
// "R=255 G=0 B=0" — good enough for conversational answers, not meant to be
// exhaustive.
static const char* nearestColorName(uint8_t r, uint8_t g, uint8_t b) {
  if (r < 10 && g < 10 && b < 10) return "black/off";
  if (r > 200 && g > 200 && b > 200) return "white";
  if (r > 180 && g < 80 && b < 80) return "red";
  if (r < 80 && g > 180 && b < 80) return "green";
  if (r < 80 && g < 80 && b > 180) return "blue";
  if (r > 180 && g > 180 && b < 80) return "yellow";
  if (r > 180 && g < 80 && b > 180) return "purple/violet";
  if (r < 80 && g > 180 && b > 180) return "cyan";
  if (r > 180 && g > 100 && b < 80) return "orange";
  return "a mixed color";
}

String rgbGetStatusText() {
  rgbLock();
  uint8_t r = lastR, g = lastG, b = lastB, br = brightness;
  bool on = isOn;
  rgbUnlock();
  String name = nearestColorName(r, g, b);
  String s = "Current RGB LED (pin 48) state: it is currently ";
  s += on ? "ON" : "OFF";
  s += ", remembered color is R=" + String(r) + " G=" + String(g) + " B=" + String(b);
  s += " (roughly " + name + "), brightness " + String(br) + "/255.\n";
  return s;
}
