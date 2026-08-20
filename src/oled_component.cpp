// ============================================================================
// oled_component.cpp
// See oled_component.h for the lazy-init rationale.
// ============================================================================

#include "oled_component.h"
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

static Adafruit_SSD1306 oled(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);
static bool oledReady = false;
static bool oledInitAttempted = false;

const char* OLED_PROMPT_FRAGMENT =
  "<<OLED:text:MESSAGE>> - clears the OLED display and shows MESSAGE (rest of the tag content is the literal text), e.g. <<OLED:text:Hello there>>\n"
  "<<OLED:clear>> - clears the OLED display\n";

bool ensureOledReady() {
  if (oledReady) return true;
  if (oledInitAttempted) return false;   // already tried once and failed, don't retry every call

  oledInitAttempted = true;
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);

  if (!oled.begin(SSD1306_SWITCHCAPVCC, OLED_I2C_ADDR)) {
    Serial.println("OLED not found at 0x3C — check wiring, or you haven't connected one.");
    return false;
  }

  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.display();
  oledReady = true;
  Serial.println("OLED ready.");
  return true;
}

void oledShowText(const String& text) {
  if (!ensureOledReady()) return;
  oled.clearDisplay();
  oled.setCursor(0, 0);
  oled.println(text);   // Adafruit_GFX auto-wraps at screen edge
  oled.display();
}

void oledClear() {
  if (!ensureOledReady()) return;
  oled.clearDisplay();
  oled.display();
}

void oledInit() {
  // Deliberately empty: the bus is only probed on first actual use via
  // ensureOledReady(), so booting without a display wired never errors out.
}

void oledExecute(const String& op, const String& rawArgs) {
  if (op == "text") {
    oledShowText(rawArgs);   // rawArgs is everything after "text:" verbatim
    Serial.println("OLED text: " + rawArgs);

  } else if (op == "clear") {
    oledClear();
    Serial.println("OLED cleared");

  } else {
    Serial.println("Unknown OLED op: " + op);
  }
}
