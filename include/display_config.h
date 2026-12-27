#pragma once

#include <Arduino.h>

// ---------------------------------------------------------------------------
// Board: ESP32-S3 N16R8, 3.3V logic
// Display: 2.8" ST7789 SPI 240x320 portrait + XPT2046 resistive touch
// SD card slot present on module but SD is NOT wired/used (CS kept HIGH).
// ---------------------------------------------------------------------------

// Shared SPI bus (Ruby-safe; note Ruby's DEFAULT_SERVO_PIN must move off 11)
// GPIO 1 is reserved for the LDR ambient light sensor (ADC1_CH0, read-only).
static constexpr int PIN_SPI_SCK  = 12;  // TFT SCK / T_CLK
static constexpr int PIN_SPI_MOSI = 11;  // TFT MOSI / T_DIN
static constexpr int PIN_SPI_MISO = 13;  // TFT MISO / T_DO

// TFT (ST7789)
static constexpr int PIN_TFT_CS   = 10;
static constexpr int PIN_TFT_DC   = 21;  // D/C (RS)
static constexpr int PIN_TFT_RST  = 47;
static constexpr int PIN_TFT_BL   = 7;   // Backlight PWM (LEDC)

// Touch (XPT2046)
static constexpr int PIN_TOUCH_CS  = 38;
static constexpr int PIN_TOUCH_IRQ = 39; // active-low

// SD slot (reserved only, NOT connected/used)
static constexpr int PIN_SD_CS = 40;

// Hardware-proven ST7789 settings from bring-up test
static constexpr int16_t TFT_WIDTH        = 240;
static constexpr int16_t TFT_HEIGHT       = 320;
static constexpr uint32_t TFT_SPI_FREQ_HZ = 10000000;
static constexpr uint8_t TFT_ROTATION     = 0;
static constexpr uint8_t TFT_MADCTL_BGR   = 0x08;

// Backlight PWM (LEDC channel 7 / timer 3 — stays clear of ESP32Servo timers 0..1)
static constexpr int BL_LEDC_CHANNEL       = 7;
static constexpr int BL_LEDC_FREQ_HZ       = 5000;
static constexpr int BL_LEDC_BITS          = 8;    // 0-255
static constexpr uint8_t BL_BRIGHTNESS_DEF = 220;

// Touch calibration / mapping (adjust after checking [touch] serial logs)
static constexpr uint16_t TOUCH_RAW_X_MIN   = 250;
static constexpr uint16_t TOUCH_RAW_X_MAX   = 3800;
static constexpr uint16_t TOUCH_RAW_Y_MIN   = 250;
static constexpr uint16_t TOUCH_RAW_Y_MAX   = 3800;
static constexpr bool TOUCH_SWAP_XY         = true;
static constexpr bool TOUCH_INVERT_X        = false;
static constexpr bool TOUCH_INVERT_Y        = true;
static constexpr uint16_t TOUCH_MIN_Z       = 350;
static constexpr unsigned long TOUCH_DEBOUNCE_MS = 180;

// Electric-blue-on-pure-black HUD palette (RGB565)
static constexpr uint16_t COL_BG       = 0x0000; // pure black
static constexpr uint16_t COL_PANEL    = 0x0000; // pure black card interior
static constexpr uint16_t COL_PANEL_HI = 0x0042; // ultra-subtle dark highlight for active tab/bubble
static constexpr uint16_t COL_BORDER   = 0x03DF; // blue-cyan #007BFF
static constexpr uint16_t COL_CYAN     = 0x065F; // electric cyan #00C8FF
static constexpr uint16_t COL_CYAN_DIM = 0x02B3; // dimmed cyan
static constexpr uint16_t COL_TEXT     = 0xFFFF; // white
static constexpr uint16_t COL_MUTED    = 0x8C71; // cool grey-blue
static constexpr uint16_t COL_GREEN    = 0x07E9; // neon green #00FC48
static constexpr uint16_t COL_AMBER    = 0xFD80; // amber #FFB000
static constexpr uint16_t COL_YELLOW   = 0xFEA1; // badge yellow #FFD60A
static constexpr uint16_t COL_RUBY     = 0xF94A; // ruby crimson #FF2A54
static constexpr uint16_t COL_RED_BG   = 0x1000; // near-black crimson tint
static constexpr uint16_t COL_SLATE    = 0x3A8D; // quiet-mode slate

enum class HudTab : uint8_t {
  HOME = 0,
  CHAT = 1,
  DEVICES = 2,
  REMIND = 3,
  CLOCK = 4,
  SYSTEM = 5,
};

enum class RubyState : uint8_t {
  IDLE = 0,
  LISTENING = 1,
  THINKING = 2,
  SPEAKING = 3,
  QUIET = 4,
};
