#include "display_hud.h"
#include <SPI.h>
#include <math.h>
#include <stdint.h>
#include <WiFi.h>
#include <time.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <XPT2046_Touchscreen.h>
#include "rgb_led.h"
#include "servo_component.h"
#include "remote_devices.h"
#include "scenes.h"
#include "agent_tasks.h"
#include "proactive.h"
#include "schedule_logic.h"
#include "ldr_sensor.h"
#include "suggestions.h"
#include "time_tools.h"

extern int rubyLongTermFactCount();
extern int rubyLongTermFactMax();
extern bool rubyUsesGroqStt();
extern void rubySetGroqStt(bool useGroq);
extern void rubyStopSpeaking();
extern void rubyResetSession();
extern float rubyWeatherTempC();

Adafruit_ST7789 tft(PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST);
XPT2046_Touchscreen ts(PIN_TOUCH_CS, PIN_TOUCH_IRQ);

// Offscreen canvases for tear-free / flicker-free animations (only ~36 KB total)
static constexpr int16_t ORB_SIZE = 112;
static constexpr int16_t ORB_X    = (TFT_WIDTH - ORB_SIZE) / 2;
static constexpr int16_t ORB_Y    = 60;

static constexpr int16_t WAVE_W = 220;
static constexpr int16_t WAVE_H = 26;
static constexpr int16_t WAVE_X = (TFT_WIDTH - WAVE_W) / 2;
static constexpr int16_t WAVE_Y = 202;

static GFXcanvas16 orbCanvas(ORB_SIZE, ORB_SIZE);
static GFXcanvas16 waveCanvas(WAVE_W, WAVE_H);

// ----------------------------------------------------------------------------
// Demo UI state (wired directly to real Ruby state later)
// ----------------------------------------------------------------------------
struct ReminderItem {
  char time[8];
  char text[22];
  bool active;
  int sourceIndex;
};

struct HudState {
  HudTab tab = HudTab::HOME;
  RubyState state = RubyState::IDLE;

  uint8_t hour = 0;
  uint8_t minute = 0;
  bool clockOk = false;
  char dateText[16] = "NO CLOCK";

  bool useGroqStt = true;
  bool wifiOnline = false;
  // Remote ESP-NOW devices (name-based registry)
  static constexpr uint8_t MAX_REMOTE = 8;
  uint8_t remoteCount = 0;
  uint8_t devicePage = 0;
  char remoteNames[MAX_REMOTE][16] = {};
  char remoteLabels[MAX_REMOTE][20] = {};
  int8_t remoteStates[MAX_REMOTE] = {}; // -1 unknown, 0 off, 1 on
  bool ledOn = false;
  uint8_t ledColorIdx = 5;
  uint8_t ledBrightness = 100;
  uint8_t servoAngle = 90;
  bool servoKnown = false;
  uint8_t blBrightness = BL_BRIGHTNESS_DEF;
  bool ldrReady = false;
  uint8_t ldrPercent = 0;
  float weatherTempC = NAN;

  bool goalActive = false;
  uint8_t goalDone = 0;
  uint8_t goalTotal = 0;
  char goalLine[28] = "No active goal";
  uint8_t memCount = 0;
  uint8_t memMax = 30;
  ReminderItem reminders[2] = {};
  bool routines[4] = { true, true, true, true };
  char userLine[110] = "Say Hey Ruby, or hold the button.";
  char rubyLine[110] = "I'll show the last exchange here.";

  // Animations / diagnostics
  float wakeScore = 0.04f;
  uint16_t sttMs = 420;
  uint16_t llmMs = 890;
  float phase = 0.0f;
  bool touchDebug = false;
};

static HudState hud;
static unsigned long lastFrameMs = 0;
static unsigned long lastClockLiveMs = 0;
static unsigned long lastTouchMs = 0;
static unsigned long lastDataMs = 0;
static unsigned long lastColonMs = 0;
static bool colonOn = true;
static bool displayInverted = false; // panel requires INVOFF for true black background
static bool talkRequested = false;
static bool stopRequested = false;
static bool resetRequested = false;
static bool displayReady = false;
static bool touchWasDown = false;
static char deviceStatus[34] = "";
static unsigned long deviceStatusUntilMs = 0;
static bool deviceStatusOk = true;
static int8_t pendingRemote = -1;

static uint8_t devicePageCount() {
  return (hud.remoteCount + 1) / 2;
}

static void setDeviceStatus(const char* msg, bool ok) {
  strlcpy(deviceStatus, msg, sizeof(deviceStatus));
  deviceStatusUntilMs = millis() + 2200UL;
  deviceStatusOk = ok;
}

static void toggleRemoteCard(int idx);

static const uint16_t LED_SWATCHES[6] = {
  0xF800, // red
  0x07E0, // green
  0x04DF, // blue
  0xFFE0, // yellow
  0xA81F, // purple
  0xFFFF, // white
};

static const uint8_t LED_RGB[6][3] = {
  {255, 0, 0}, {0, 255, 0}, {0, 0, 255},
  {255, 255, 0}, {143, 0, 255}, {255, 255, 255},
};

static void redrawAll();
static void drawTopBar();
static void drawTopBarStatus();
static void drawNavBar();
static void drawHomeClock();
static void drawHomeClockTime();
static void drawHomeDate();
static void drawHomeMetrics();
static void drawHomeMetric(uint8_t idx);
static void drawClockScreen();
static void drawClockLive();
static void drawChatLive();
static void drawChatBubbles();
static void drawSystemSttButtons();
static void drawHomeReticles(uint16_t accent);
static void drawHomeStatePill();
static void renderOrbFrame();
static void renderWaveFrame();
static void drawWakeMeter();
static void drawSystemDynamic();
static void drawChatScreen();
static void drawDevicesScreen();
static void drawRemindScreen();
static void drawSystemScreen();
static bool readTouch(int16_t& sx, int16_t& sy);
static void handleTouch(int16_t tx, int16_t ty);

static uint16_t rgb565Scale(uint16_t color, uint8_t pct) {
  uint8_t r = ((color >> 11) & 0x1F) * pct / 100;
  uint8_t g = ((color >> 5)  & 0x3F) * pct / 100;
  uint8_t b = ( color        & 0x1F) * pct / 100;
  return (r << 11) | (g << 5) | b;
}

static uint16_t stateAccent(RubyState s) {
  switch (s) {
    case RubyState::IDLE:      return 0x0558; // calm muted cyan
    case RubyState::LISTENING: return COL_CYAN;
    case RubyState::THINKING:  return COL_AMBER;
    case RubyState::SPEAKING:  return COL_RUBY;
    case RubyState::QUIET:     return COL_SLATE;
  }
  return COL_CYAN;
}

static const char* statePillLabel(RubyState s) {
  switch (s) {
    case RubyState::IDLE:      return "READY";
    case RubyState::LISTENING: return "LISTENING...";
    case RubyState::THINKING:  return "THINKING...";
    case RubyState::SPEAKING:  return "TAP TO STOP";
    case RubyState::QUIET:     return "QUIET MODE";
  }
  return "READY";
}

static uint8_t activeReminderCount() {
  return (uint8_t)min(proactiveReminderCount(), 255);
}

// Fine-grained dirty flags: only the regions whose values actually changed are
// repainted, so a fluctuating LDR/temp/heap never wipes the whole display.
enum : uint32_t {
  DF_TOP_STATUS = 1u << 0,
  DF_NAV        = 1u << 1,
  DF_HOME_DATE  = 1u << 2,
  DF_HOME_GOAL  = 1u << 3,
  DF_HOME_MEM   = 1u << 4,
  DF_HOME_TEMP  = 1u << 5,
  DF_HOME_WIFI  = 1u << 6,
  DF_SYSTEM_STT = 1u << 7,
  DF_DEVICES    = 1u << 8,
  DF_REMIND     = 1u << 9,
  DF_CLOCK_FULL = 1u << 10,
};

static bool refreshHudData(uint32_t* dirty = nullptr) {
  HudState previous = hud;
  uint32_t d = 0;
  hud.wifiOnline = WiFi.status() == WL_CONNECTED;
  hud.ldrReady = ldrIsReady();
  hud.ldrPercent = ldrPercent();
  hud.weatherTempC = rubyWeatherTempC();
  hud.useGroqStt = rubyUsesGroqStt();
  hud.memCount = (uint8_t)rubyLongTermFactCount();
  hud.memMax = (uint8_t)rubyLongTermFactMax();
  hud.goalActive = agentTasksHasGoal();
  agentTasksGetProgress(hud.goalDone, hud.goalTotal);

  hud.ledOn = rgbIsOn();
  hud.ledBrightness = (uint8_t)((rgbGetBrightness() * 100UL) / 255UL);
  uint8_t r, g, b;
  rgbGetLastColor(r, g, b);
  uint32_t bestDistance = UINT32_MAX;
  for (uint8_t i = 0; i < 6; i++) {
    int dr = (int)r - LED_RGB[i][0];
    int dg = (int)g - LED_RGB[i][1];
    int db = (int)b - LED_RGB[i][2];
    uint32_t distance = (uint32_t)(dr * dr + dg * dg + db * db);
    if (distance < bestDistance) {
      bestDistance = distance;
      hud.ledColorIdx = i;
    }
  }

  hud.remoteCount = (uint8_t)min(remoteCount(), (int)HudState::MAX_REMOTE);
  for (uint8_t i = 0; i < hud.remoteCount; i++) {
    strlcpy(hud.remoteNames[i], remoteName(i), sizeof(hud.remoteNames[i]));
    strlcpy(hud.remoteLabels[i], remoteLabel(i), sizeof(hud.remoteLabels[i]));
    hud.remoteStates[i] = (int8_t)remoteStateByIndex(i);
  }
  for (uint8_t i = hud.remoteCount; i < HudState::MAX_REMOTE; i++) {
    hud.remoteNames[i][0] = 0; hud.remoteLabels[i][0] = 0; hud.remoteStates[i] = -1;
  }
  uint8_t pages = devicePageCount();
  if (hud.devicePage >= pages) hud.devicePage = pages ? pages - 1 : 0;
  if (pendingRemote >= (int8_t)hud.remoteCount) pendingRemote = -1;

  int servoAngle = getServoAngle(DEFAULT_SERVO_PIN);
  hud.servoKnown = servoAngle >= 0;
  if (hud.servoKnown) hud.servoAngle = (uint8_t)servoAngle;

  for (int i = 0; i < 2; i++) {
    time_t due = 0;
    String text;
    hud.reminders[i].active = proactiveReminderAt(i, due, text);
    if (hud.reminders[i].active) {
      struct tm dueTime;
      localtime_r(&due, &dueTime);
      strftime(hud.reminders[i].time, sizeof(hud.reminders[i].time), "%H:%M", &dueTime);
      strlcpy(hud.reminders[i].text, text.c_str(), sizeof(hud.reminders[i].text));
    }
  }
  for (uint8_t i = 0; i < 4; i++) hud.routines[i] = proactiveRoutineEnabled(i);

  time_t now = time(nullptr);
  struct tm localTime;
  if (now > 1700000000 && localtime_r(&now, &localTime)) {
    hud.clockOk = true;
    hud.hour = (uint8_t)localTime.tm_hour;
    hud.minute = (uint8_t)localTime.tm_min;
    strftime(hud.dateText, sizeof(hud.dateText), "%a, %d %b", &localTime);
  } else {
    hud.clockOk = false;
    strlcpy(hud.dateText, "NO CLOCK", sizeof(hud.dateText));
  }

  bool wifiChg = previous.wifiOnline != hud.wifiOnline;
  bool sttChg  = previous.useGroqStt != hud.useGroqStt;
  bool tempChg = (isnan(previous.weatherTempC) != isnan(hud.weatherTempC)) ||
                 (!isnan(hud.weatherTempC) && fabsf(previous.weatherTempC - hud.weatherTempC) >= 0.5f);
  bool goalChg = previous.goalActive != hud.goalActive ||
                 previous.goalDone != hud.goalDone ||
                 previous.goalTotal != hud.goalTotal;
  bool memChg  = previous.memCount != hud.memCount || previous.memMax != hud.memMax;
  bool clockChg = previous.hour != hud.hour || previous.minute != hud.minute ||
                  previous.clockOk != hud.clockOk ||
                  strcmp(previous.dateText, hud.dateText) != 0;

  if (wifiChg || sttChg) d |= DF_TOP_STATUS;
  if (clockChg) d |= DF_HOME_DATE;
  if (goalChg) d |= DF_HOME_GOAL;
  if (memChg)  d |= DF_HOME_MEM;
  if (tempChg) d |= DF_HOME_TEMP;
  if (wifiChg) d |= DF_HOME_WIFI;

  bool deviceChg = previous.ledOn != hud.ledOn ||
                   previous.ledColorIdx != hud.ledColorIdx ||
                   previous.ledBrightness != hud.ledBrightness ||
                   previous.remoteCount != hud.remoteCount ||
                   previous.servoAngle != hud.servoAngle ||
                   previous.servoKnown != hud.servoKnown;
  bool relayChg = false;
  for (uint8_t i = 0; i < HudState::MAX_REMOTE; i++) {
    if (previous.remoteStates[i] != hud.remoteStates[i] ||
        strcmp(previous.remoteNames[i], hud.remoteNames[i]) != 0) {
      relayChg = true;
      break;
    }
  }
  if (deviceChg || relayChg) d |= DF_DEVICES;
  if (relayChg) d |= DF_TOP_STATUS;
  if (sttChg) d |= DF_SYSTEM_STT;

  bool remindChg = goalChg;
  for (int i = 0; i < 2; i++) {
    if (previous.reminders[i].active != hud.reminders[i].active ||
        strcmp(previous.reminders[i].time, hud.reminders[i].time) != 0 ||
        strcmp(previous.reminders[i].text, hud.reminders[i].text) != 0) remindChg = true;
  }
  for (int i = 0; i < 4; i++) if (previous.routines[i] != hud.routines[i]) remindChg = true;
  if (remindChg) d |= DF_REMIND;

  // Badges on the nav bar only change when counts change, not every second.
  static int lastClockBadge = -1;
  static int lastRemBadge = -1;
  if (lastClockBadge != timeToolsActiveCount() || lastRemBadge != activeReminderCount()) {
    lastClockBadge = timeToolsActiveCount();
    lastRemBadge = activeReminderCount();
    d |= DF_NAV;
  }

  // Detect alarm/timer/ringing changes from voice or serial while CLOCK is open.
  static int lastClockSig = -1;
  static String lastLapSig = "";
  int clockSig = timeToolsAlarmCount() * 100 + timeToolsTimerCount() +
                 (timeToolsIsRinging() ? 10000 : 0) + (timeToolsIsSnoozed() ? 20000 : 0);
  String lapSig = timeToolsLastLap();
  if (lastClockSig != clockSig || lastLapSig != lapSig) {
    lastClockSig = clockSig;
    lastLapSig = lapSig;
    d |= DF_CLOCK_FULL;
  }

  if (dirty) *dirty = d;
  return d != 0;
}

static void setBacklight(uint8_t value) {
  hud.blBrightness = value;
  ledcWrite(BL_LEDC_CHANNEL, value);
}

// ----------------------------------------------------------------------------
// Chamfered primitive helpers (gives the signature sci-fi HUD look)
// ----------------------------------------------------------------------------
static void drawChamferRect(Adafruit_GFX& g, int16_t x, int16_t y, int16_t w, int16_t h,
                            int16_t ch, uint16_t border, int16_t fill = -1) {
  int16_t x2 = x + w - 1;
  int16_t y2 = y + h - 1;
  if (fill >= 0) {
    g.fillRect(x + ch, y, w - 2 * ch, h, (uint16_t)fill);
    g.fillRect(x, y + ch, w, h - 2 * ch, (uint16_t)fill);
    g.fillTriangle(x, y + ch, x + ch, y, x + ch, y + ch, (uint16_t)fill);
    g.fillTriangle(x2 - ch, y, x2, y + ch, x2 - ch, y + ch, (uint16_t)fill);
    g.fillTriangle(x, y2 - ch, x + ch, y2, x + ch, y2 - ch, (uint16_t)fill);
    g.fillTriangle(x2 - ch, y2, x2, y2 - ch, x2 - ch, y2 - ch, (uint16_t)fill);
  }
  g.drawLine(x + ch, y, x2 - ch, y, border);
  g.drawLine(x2 - ch, y, x2, y + ch, border);
  g.drawLine(x2, y + ch, x2, y2 - ch, border);
  g.drawLine(x2, y2 - ch, x2 - ch, y2, border);
  g.drawLine(x2 - ch, y2, x + ch, y2, border);
  g.drawLine(x + ch, y2, x, y2 - ch, border);
  g.drawLine(x, y2 - ch, x, y + ch, border);
  g.drawLine(x, y + ch, x + ch, y, border);
}

static void drawCenteredText(Adafruit_GFX& g, const char* txt, int16_t cx, int16_t y,
                             uint8_t size, uint16_t color) {
  int16_t x1, y1;
  uint16_t tw, th;
  g.setTextSize(size);
  g.getTextBounds(txt, 0, 0, &x1, &y1, &tw, &th);
  g.setCursor(cx - tw / 2, y);
  g.setTextColor(color);
  g.print(txt);
}

// Crisp tiny vector icons (12x12..16x16)
static void drawWifiIcon(int16_t x, int16_t y, uint16_t col, bool online) {
  for (int i = 0; i < 4; i++) {
    int bh = 3 + i * 2;
    uint16_t c = online ? col : COL_SLATE;
    tft.fillRect(x + i * 3, y + 10 - bh, 2, bh, c);
  }
}

static void drawMicIcon(int16_t cx, int16_t cy, uint16_t col, bool muted) {
  tft.fillRoundRect(cx - 2, cy - 5, 5, 7, 2, col);
  tft.drawPixel(cx - 4, cy - 1, col);
  tft.drawFastVLine(cx - 4, cy, 2, col);
  tft.drawFastVLine(cx + 4, cy, 2, col);
  tft.drawFastHLine(cx - 3, cy + 2, 7, col);
  tft.drawFastVLine(cx, cy + 3, 2, col);
  tft.drawFastHLine(cx - 2, cy + 5, 5, col);
  if (muted) tft.drawLine(cx - 5, cy + 5, cx + 5, cy - 5, COL_RUBY);
}

static void drawTabIcon(HudTab t, int16_t cx, int16_t cy, uint16_t col) {
  switch (t) {
    case HudTab::HOME:
      tft.drawTriangle(cx, cy - 6, cx - 7, cy, cx + 7, cy, col);
      tft.drawRect(cx - 5, cy, 11, 7, col);
      tft.fillRect(cx - 2, cy + 2, 5, 5, col);
      break;
    case HudTab::CHAT:
      tft.drawRoundRect(cx - 7, cy - 5, 14, 10, 2, col);
      tft.drawLine(cx - 3, cy + 5, cx - 5, cy + 8, col);
      tft.drawLine(cx - 5, cy + 8, cx, cy + 5, col);
      tft.fillRect(cx - 4, cy - 1, 2, 2, col);
      tft.fillRect(cx - 1, cy - 1, 2, 2, col);
      tft.fillRect(cx + 2, cy - 1, 2, 2, col);
      break;
    case HudTab::DEVICES:
      tft.drawFastHLine(cx - 7, cy - 4, 14, col);
      tft.drawFastHLine(cx - 7, cy,     14, col);
      tft.drawFastHLine(cx - 7, cy + 4, 14, col);
      tft.fillCircle(cx - 2, cy - 4, 2, col);
      tft.fillCircle(cx + 3, cy,     2, col);
      tft.fillCircle(cx - 1, cy + 4, 2, col);
      break;
    case HudTab::REMIND:
      tft.drawCircle(cx, cy - 1, 4, col);
      tft.fillRect(cx - 5, cy, 11, 4, col);
      tft.drawFastHLine(cx - 6, cy + 4, 13, col);
      tft.fillCircle(cx, cy + 6, 1, col);
      break;
    case HudTab::CLOCK:
      tft.drawCircle(cx, cy, 6, col);
      tft.drawFastVLine(cx, cy - 4, 4, col);
      tft.drawFastHLine(cx, cy, 4, col);
      break;
    case HudTab::SYSTEM:
      tft.drawCircle(cx, cy, 5, col);
      tft.drawCircle(cx, cy, 2, col);
      tft.drawFastVLine(cx, cy - 7, 3, col);
      tft.drawFastVLine(cx, cy + 5, 3, col);
      tft.drawFastHLine(cx - 7, cy, 3, col);
      tft.drawFastHLine(cx + 5, cy, 3, col);
      break;
  }
}

void displayHudBegin() {
  pinMode(PIN_TFT_CS, OUTPUT);
  digitalWrite(PIN_TFT_CS, HIGH);
  pinMode(PIN_TOUCH_CS, OUTPUT);
  digitalWrite(PIN_TOUCH_CS, HIGH);
  pinMode(PIN_SD_CS, OUTPUT);
  digitalWrite(PIN_SD_CS, HIGH);

  ledcSetup(BL_LEDC_CHANNEL, BL_LEDC_FREQ_HZ, BL_LEDC_BITS);
  ledcAttachPin(PIN_TFT_BL, BL_LEDC_CHANNEL);
  setBacklight(BL_BRIGHTNESS_DEF);

  ts.begin();
  pinMode(PIN_TOUCH_IRQ, INPUT_PULLUP);
  SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI);

  tft.init(TFT_WIDTH, TFT_HEIGHT);
  tft.setSPISpeed(TFT_SPI_FREQ_HZ);
  tft.setRotation(TFT_ROTATION);
  const uint8_t madctl = ST77XX_MADCTL_MX | ST77XX_MADCTL_MY;
  tft.sendCommand(ST77XX_MADCTL, &madctl, 1);
  tft.invertDisplay(displayInverted);
  tft.fillScreen(COL_BG);

  refreshHudData();
  displayReady = true;
  redrawAll();
  lastFrameMs = millis();
  lastColonMs = lastFrameMs;
  lastClockLiveMs = lastFrameMs;
}

static void handleSingleCharCommand(char c);

static String remoteSerialLine;
static bool remoteSerialReading = false;
static unsigned long remoteSerialLastMs = 0;

static void dispatchSerialLine() {
  String line = remoteSerialLine;
  line.trim();
  remoteSerialLine = "";
  remoteSerialReading = false;
  if (!line.length()) return;
  if (line.length() == 1) {
    // Bare 'r'/'s' (with no line ending) keep the old tab shortcuts.
    handleSingleCharCommand(line[0]);
  } else {
    if (line.startsWith("remote")) remoteHandleSerial(line);
    else if (line.startsWith("suggest")) suggestionsHandleSerial(line);
    else if (line.startsWith("timers")) timeToolsHandleSerial(line);
  }
}

static void handleSingleCharCommand(char c) {
  if (c == 't' || c == 'T') {
    hud.touchDebug = !hud.touchDebug;
    Serial.printf("[HUD] Touch dot debug: %s\n", hud.touchDebug ? "ON" : "OFF");
  } else if (c == 'i' || c == 'I') {
    displayInverted = !displayInverted;
    tft.invertDisplay(displayInverted);
    Serial.printf("[HUD] Display invert: %s\n", displayInverted ? "ON" : "OFF");
  } else if (c == 'h' || c == 'H') {
    hud.tab = HudTab::HOME; redrawAll();
  } else if (c == 'c' || c == 'C') {
    hud.tab = HudTab::CHAT; redrawAll();
  } else if (c == 'd' || c == 'D') {
    hud.tab = HudTab::DEVICES; redrawAll();
  } else if (c == 'r' || c == 'R') {
    hud.tab = HudTab::REMIND; redrawAll();
  } else if (c == 'k' || c == 'K') {
    hud.tab = HudTab::CLOCK; redrawAll();
  } else if (c == 's' || c == 'S') {
    hud.tab = HudTab::SYSTEM; redrawAll();
  } else if (c == 'l' || c == 'L') {
    ldrPrintStatus();
  }
}

static void handleSerialCommands() {
  while (Serial.available() > 0) {
    const char c = (char)Serial.read();
    if (remoteSerialReading) {
      if (c == '\r') continue;
      if (c == '\n') { dispatchSerialLine(); continue; }
      char first = remoteSerialLine[0];
      // "remote", "suggest", "timers" are multi-word CLI prefixes; a different
      // second character falls back to the single-letter tab/debug shortcuts.
      bool matchesWord = (first == 'r' || first == 'R') ? (c == 'e' || c == 'E')
                       : (first == 's' || first == 'S') ? (c == 'u' || c == 'U')
                                                        : (c == 'i' || c == 'I');
      if (remoteSerialLine.length() == 1 && !matchesWord) {
        // Not "remote ..." or "suggest ...": keep the single-letter tab shortcut.
        remoteSerialReading = false;
        remoteSerialLine = "";
        handleSingleCharCommand(first);
        handleSingleCharCommand(c);
        continue;
      }
      if (remoteSerialLine.length() < 160) remoteSerialLine += c;
      remoteSerialLastMs = millis();
      continue;
    }
    if (c == 'r' || c == 'R' || c == 's' || c == 'S' || c == 't' || c == 'T') {
      // Single letter = tab/debug shortcut; "remote", "suggest", "timers" = CLI.
      remoteSerialReading = true;
      remoteSerialLine = String(c);
      remoteSerialLastMs = millis();
    } else {
      handleSingleCharCommand(c);
    }
  }
  // Serial Monitor "No line ending": dispatch once typing pauses.
  if (remoteSerialReading && millis() - remoteSerialLastMs >= 700UL) {
    dispatchSerialLine();
  }
}

void displayHudTick() {
  if (!displayReady) return;
  handleSerialCommands();
  unsigned long now = millis();

  if (digitalRead(PIN_TOUCH_IRQ) != LOW) {
    touchWasDown = false;
  } else if (!touchWasDown && now - lastTouchMs >= TOUCH_DEBOUNCE_MS) {
    int16_t tx = 0, ty = 0;
    if (readTouch(tx, ty)) {
      touchWasDown = true;
      lastTouchMs = now;
      handleTouch(tx, ty);
    }
  }

  if (now - lastDataMs >= 1000UL) {
    lastDataMs = now;
    uint32_t dirty = 0;
    refreshHudData(&dirty);
    if (dirty & DF_TOP_STATUS) drawTopBarStatus();
    if (dirty & DF_NAV) drawNavBar();

    if (hud.tab == HudTab::HOME) {
      if (dirty & DF_HOME_DATE) {
        drawHomeDate();
        drawHomeClockTime();
      }
      if (dirty & DF_HOME_GOAL) drawHomeMetric(0);
      if (dirty & DF_HOME_MEM) drawHomeMetric(1);
      if (dirty & DF_HOME_TEMP) drawHomeMetric(2);
      if (dirty & DF_HOME_WIFI) drawHomeMetric(3);
    } else if (hud.tab == HudTab::SYSTEM) {
      if (dirty & DF_SYSTEM_STT) drawSystemSttButtons();
      drawSystemDynamic();
    } else if (hud.tab == HudTab::DEVICES && (dirty & DF_DEVICES)) {
      drawDevicesScreen();
    } else if (hud.tab == HudTab::REMIND && (dirty & DF_REMIND)) {
      drawRemindScreen();
    } else if (hud.tab == HudTab::CLOCK && (dirty & DF_CLOCK_FULL)) {
      drawClockScreen();
    }
  }

  if (hud.tab == HudTab::CLOCK && now - lastClockLiveMs >= 1000UL) {
    lastClockLiveMs = now;
    drawClockLive();
  }

  if (hud.tab == HudTab::DEVICES && deviceStatus[0] && now >= deviceStatusUntilMs) {
    deviceStatus[0] = 0;
    drawDevicesScreen();
  }

  if (hud.tab == HudTab::HOME) {
    if (now - lastColonMs >= 500UL) {
      lastColonMs = now;
      colonOn = !colonOn;
      drawHomeClockTime();
    }
    if (now - lastFrameMs >= 45UL) {
      float dt = (now - lastFrameMs) / 1000.0f;
      if (dt > 0.2f) dt = 0.05f;
      lastFrameMs = now;
      hud.phase += dt;
      renderOrbFrame();
      renderWaveFrame();
    }
  }
}

void displayHudSetState(RubyState state) {
  if (hud.state == state) return;
  hud.state = state;
  if (!displayReady) return;
  drawTopBarStatus();
  if (hud.tab == HudTab::HOME) {
    drawHomeReticles(stateAccent(hud.state));
    drawHomeStatePill();
  } else if (hud.tab == HudTab::CHAT) {
    drawChatLive();
  }
}

void displayHudSetTranscript(const String& user, const String& ruby) {
  strlcpy(hud.userLine, user.c_str(), sizeof(hud.userLine));
  strlcpy(hud.rubyLine, ruby.c_str(), sizeof(hud.rubyLine));
  if (displayReady && hud.tab == HudTab::CHAT) drawChatBubbles();
}

void displayHudSetWakeScore(float score) {
  if (score < 0.0f) score = 0.0f;
  if (score > 0.25f) score = 0.25f;
  if (fabsf(hud.wakeScore - score) < 0.01f) return;
  hud.wakeScore = score;
  if (displayReady && hud.tab == HudTab::SYSTEM) drawWakeMeter();
}

void displayHudSetTiming(uint16_t sttMs, uint16_t llmMs) {
  hud.sttMs = sttMs;
  hud.llmMs = llmMs;
  if (displayReady && hud.tab == HudTab::CHAT) drawChatLive();
}

bool displayHudTakeTalkRequest() {
  bool requested = talkRequested;
  talkRequested = false;
  return requested;
}

bool displayHudTakeStopRequest() {
  bool requested = stopRequested;
  stopRequested = false;
  return requested;
}

bool displayHudTakeResetRequest() {
  bool requested = resetRequested;
  resetRequested = false;
  return requested;
}

// ----------------------------------------------------------------------------
// Shared Chrome (Outer frame + Top status bar + Bottom 5-tab nav bar)
// ----------------------------------------------------------------------------
static void drawOuterFrame() {
  drawChamferRect(tft, 2, 2, TFT_WIDTH - 4, TFT_HEIGHT - 4, 8, COL_BORDER);
  // Subtle bright corner accents
  tft.drawFastHLine(10, 2, 24, COL_CYAN);
  tft.drawFastHLine(TFT_WIDTH - 34, 2, 24, COL_CYAN);
  tft.drawFastHLine(10, TFT_HEIGHT - 3, 24, COL_CYAN);
  tft.drawFastHLine(TFT_WIDTH - 34, TFT_HEIGHT - 3, 24, COL_CYAN);
}

static void drawTopBar() {
  tft.fillRect(4, 4, TFT_WIDTH - 8, 28, COL_BG);

  // Left: RUBY + AI ASSISTANT
  tft.setTextSize(2);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(10, 5);
  tft.print("RUBY");
  tft.setTextSize(1);
  tft.setTextColor(COL_MUTED);
  tft.setCursor(10, 22);
  tft.print("AI ASSISTANT");

  drawTopBarStatus();
}

// Partial refresh of only the right-side status icons (+ header divider).
static void drawTopBarStatus() {
  tft.fillRect(120, 6, 114, 24, COL_BG);
  tft.setTextSize(1);

  // Right: Wi-Fi, STT pill, RELAY dot, mic icon
  drawWifiIcon(126, 11, COL_CYAN, hud.wifiOnline);

  uint16_t sttCol = hud.useGroqStt ? COL_CYAN : COL_AMBER;
  drawChamferRect(tft, 144, 10, 30, 15, 3, sttCol, COL_PANEL);
  tft.setTextSize(1);
  tft.setTextColor(COL_TEXT);
  tft.setCursor(150, 14);
  tft.print(hud.useGroqStt ? "GRQ" : "SRV");

  int8_t anyRelay = -1;
  for (uint8_t i = 0; i < hud.remoteCount; i++) { if (hud.remoteStates[i] > 0) { anyRelay = 1; break; } if (hud.remoteStates[i] == 0 && anyRelay < 0) anyRelay = 0; }
  uint16_t rlyCol = (anyRelay > 0) ? COL_GREEN : ((anyRelay == 0) ? COL_SLATE : COL_AMBER);
  tft.fillCircle(185, 17, 3, rlyCol);
  tft.setTextColor((anyRelay > 0) ? COL_TEXT : COL_MUTED);
  tft.setCursor(191, 14);
  tft.print("RLY");

  drawMicIcon(222, 17, hud.state == RubyState::QUIET ? COL_SLATE : COL_CYAN,
              hud.state == RubyState::QUIET);

  // Header divider line
  tft.drawFastHLine(8, 32, TFT_WIDTH - 16, COL_CYAN_DIM);
  tft.drawFastHLine(10, 32, 40, COL_CYAN);
}

static void drawNavBar() {
  tft.fillRect(4, 274, TFT_WIDTH - 8, 42, COL_BG);
  tft.drawFastHLine(8, 274, TFT_WIDTH - 16, COL_CYAN_DIM);

  static const char* labels[6] = { "HOME", "CHAT", "DEVICE", "REMIND", "CLOCK", "SYSTEM" };
  uint8_t remCount = activeReminderCount();
  int clockActive = timeToolsActiveCount();

  for (uint8_t i = 0; i < 6; i++) {
    int16_t x = 4 + i * 39;
    int16_t y = 277;
    int16_t w = 37;
    int16_t h = 38;
    bool active = ((uint8_t)hud.tab == i);

    uint16_t border = active ? COL_CYAN : COL_CYAN_DIM;
    uint16_t fill   = active ? COL_PANEL_HI : COL_PANEL;
    uint16_t iconC  = active ? COL_CYAN : COL_MUTED;
    uint16_t textC  = active ? COL_TEXT : COL_MUTED;

    drawChamferRect(tft, x + 1, y, w - 2, h, 4, border, fill);
    if (active) tft.drawFastHLine(x + 6, y + h - 2, w - 12, COL_CYAN);

    drawTabIcon((HudTab)i, x + w / 2, y + 13, iconC);
    drawCenteredText(tft, labels[i], x + w / 2, y + 26, 1, textC);

    if (i == (uint8_t)HudTab::REMIND && remCount > 0) {
      int16_t bx = x + w - 9;
      int16_t by = y + 7;
      tft.fillCircle(bx, by, 6, COL_YELLOW);
      tft.setTextSize(1);
      tft.setTextColor(COL_BG);
      tft.setCursor(bx - 2, by - 3);
      tft.print(remCount);
    } else if (i == (uint8_t)HudTab::CLOCK && clockActive > 0) {
      int16_t bx = x + w - 9;
      int16_t by = y + 7;
      tft.fillCircle(bx, by, 6, COL_CYAN);
      tft.setTextSize(1);
      tft.setTextColor(COL_BG);
      tft.setCursor(bx - 2, by - 3);
      tft.print(clockActive > 9 ? 9 : clockActive);
    }
  }
}

static void clearViewport() {
  tft.fillRect(4, 34, TFT_WIDTH - 8, 239, COL_BG);
}

// ----------------------------------------------------------------------------
// Tab 0: HOME (Clock + 3D Wireframe Orb + State Pill + Waveform + 4 Metrics)
// ----------------------------------------------------------------------------
static void drawHomeClock() {
  drawHomeDate();
  drawHomeClockTime();
}

static void drawHomeDate() {
  tft.fillRect(8, 37, 100, 20, COL_BG);
  tft.setTextSize(1);
  tft.setTextColor(COL_MUTED);
  tft.setCursor(10, 43);
  tft.print(hud.dateText);
}

static void drawHomeClockTime() {
  tft.fillRect(166, 37, 70, 20, COL_BG);
  char buf[8];
  if (hud.clockOk)
    snprintf(buf, sizeof(buf), "%02u%c%02u", hud.hour, colonOn ? ':' : ' ', hud.minute);
  else
    strlcpy(buf, "--:--", sizeof(buf));
  tft.setTextSize(2);
  tft.setTextColor(COL_TEXT);
  tft.setCursor(170, 39);
  tft.print(buf);
}

static void drawHomeReticles(uint16_t accent) {
  int16_t lx = ORB_X - 8, rx = ORB_X + ORB_SIZE + 8;
  int16_t ty = ORB_Y + 4, by = ORB_Y + ORB_SIZE - 4;
  // 4 corner HUD brackets
  tft.drawFastHLine(lx, ty, 10, accent); tft.drawFastVLine(lx, ty, 10, accent);
  tft.drawFastHLine(rx - 9, ty, 10, accent); tft.drawFastVLine(rx, ty, 10, accent);
  tft.drawFastHLine(lx, by, 10, accent); tft.drawFastVLine(lx, by - 9, 10, accent);
  tft.drawFastHLine(rx - 9, by, 10, accent); tft.drawFastVLine(rx, by - 9, 10, accent);
}

static void drawHomeStatePill() {
  uint16_t accent = stateAccent(hud.state);
  int16_t x = 32, y = 176, w = 176, h = 22;
  tft.fillRect(x - 18, y, w + 36, h, COL_BG);
  // Subtle angled side ticks
  for (int i = 0; i < 3; i++) {
    tft.drawLine(x - 14 + i * 4, y + 16, x - 10 + i * 4, y + 6, COL_CYAN_DIM);
    tft.drawLine(x + w + 4 + i * 4, y + 16, x + w + 8 + i * 4, y + 6, COL_CYAN_DIM);
  }
  drawChamferRect(tft, x, y, w, h, 6, accent, COL_PANEL);
  tft.fillCircle(x + 16, y + h / 2, 4, accent);
  drawCenteredText(tft, statePillLabel(hud.state), x + w / 2 + 6, y + 7, 1, COL_TEXT);
}

static void drawHomeMetric(uint8_t idx) {
  const int16_t y = 232, h = 38, w = 54, gap = 4;
  const int16_t xs[4] = { 6, 6 + w + gap, 6 + 2 * (w + gap), 6 + 3 * (w + gap) };

  // Card 1: GOAL
  if (idx == 0) {
  drawChamferRect(tft, xs[0], y, w, h, 4, hud.goalActive ? COL_BORDER : COL_SLATE, COL_PANEL);
  drawCenteredText(tft, "GOAL", xs[0] + w / 2, y + 5, 1, COL_MUTED);
  char gbuf[10];
  snprintf(gbuf, sizeof(gbuf), hud.goalActive ? "%u/%u" : "OFF", hud.goalDone, hud.goalTotal);
  drawCenteredText(tft, gbuf, xs[0] + w / 2, y + 17, 1, COL_TEXT);
  tft.fillRect(xs[0] + 6, y + 29, w - 12, 4, COL_BG);
  int16_t gfill = hud.goalActive && hud.goalTotal
                    ? ((w - 12) * hud.goalDone) / hud.goalTotal : 0;
  tft.fillRect(xs[0] + 6, y + 29, gfill, 4, COL_CYAN);

  // Card 2: MEM
  } else if (idx == 1) {
  drawChamferRect(tft, xs[1], y, w, h, 4, COL_BORDER, COL_PANEL);
  drawCenteredText(tft, "MEM", xs[1] + w / 2, y + 5, 1, COL_MUTED);
  char mbuf[10];
  snprintf(mbuf, sizeof(mbuf), "%u/%u", hud.memCount, hud.memMax);
  drawCenteredText(tft, mbuf, xs[1] + w / 2, y + 17, 1, COL_TEXT);
  tft.fillRect(xs[1] + 6, y + 29, w - 12, 4, COL_BG);
  int16_t mfill = hud.memMax ? ((w - 12) * hud.memCount) / hud.memMax : 0;
  tft.fillRect(xs[1] + 6, y + 29, mfill, 4, 0x07F3);

  // Card 3: TEMP (current outdoor temperature from OpenWeather)
  } else if (idx == 2) {
  bool tempOk = !isnan(hud.weatherTempC);
  char tbuf[10];
  if (!tempOk) strlcpy(tbuf, "--", sizeof(tbuf));
  else snprintf(tbuf, sizeof(tbuf), "%.0fC", hud.weatherTempC);
  drawChamferRect(tft, xs[2], y, w, h, 4, COL_BORDER, COL_PANEL);
  drawCenteredText(tft, "TEMP", xs[2] + w / 2, y + 5, 1, COL_MUTED);
  drawCenteredText(tft, tbuf, xs[2] + w / 2, y + 19, 1, tempOk ? COL_TEXT : COL_MUTED);

  // Card 4: WI-FI
  } else if (idx == 3) {
  drawChamferRect(tft, xs[3], y, w, h, 4, COL_BORDER, COL_PANEL);
  drawCenteredText(tft, "Wi-Fi", xs[3] + w / 2, y + 5, 1, COL_MUTED);
  drawCenteredText(tft, hud.wifiOnline ? "ON" : "OFF", xs[3] + w / 2, y + 19, 1,
                   hud.wifiOnline ? COL_GREEN : COL_RUBY);
  }
}

static void drawHomeMetrics() {
  for (uint8_t i = 0; i < 4; i++) drawHomeMetric(i);
}

static void renderOrbFrame() {
  orbCanvas.fillScreen(COL_BG);
  const int16_t cx = ORB_SIZE / 2;
  const int16_t cy = ORB_SIZE / 2;
  uint16_t accent = stateAccent(hud.state);
  uint16_t dim    = rgb565Scale(accent, 35);
  uint16_t mid    = rgb565Scale(accent, 70);

  // Speed & pulse scale by Ruby state
  float speed = (hud.state == RubyState::THINKING)  ? 4.5f
            : (hud.state == RubyState::SPEAKING)  ? 3.2f
            : (hud.state == RubyState::LISTENING) ? 2.4f
            : (hud.state == RubyState::QUIET)     ? 0.5f : 1.8f; // IDLE
  float spin = hud.phase * speed;

  // Outer radial tick ring (24 ticks)
  for (int i = 0; i < 24; i++) {
    float a = i * (2.0f * PI / 24.0f) + spin * 0.2f;
    int16_t r0 = (i % 3 == 0) ? 45 : 47;
    int16_t r1 = 50;
    orbCanvas.drawLine(cx + cosf(a) * r0, cy + sinf(a) * r0,
                       cx + cosf(a) * r1, cy + sinf(a) * r1, dim);
  }

  // Two counter-rotating segmented glowing arcs
  int arcSpan = (hud.state == RubyState::THINKING) ? 70 : 58;
  for (int seg = 0; seg < 2; seg++) {
    float startDeg = spin * 57.3f + seg * 180.0f;
    for (int d = 0; d < arcSpan; d += 3) {
      float a = (startDeg + d) * DEG_TO_RAD;
      for (int r = 51; r <= 53; r++) {
        orbCanvas.drawPixel(cx + cosf(a) * r, cy + sinf(a) * r, accent);
      }
    }
    float startDeg2 = -spin * 40.0f + seg * 180.0f + 90.0f;
    for (int d = 0; d < 42; d += 4) {
      float a = (startDeg2 + d) * DEG_TO_RAD;
      orbCanvas.drawPixel(cx + cosf(a) * 42, cy + sinf(a) * 42, mid);
      orbCanvas.drawPixel(cx + cosf(a) * 43, cy + sinf(a) * 43, mid);
    }
  }

  // Central breathing 3D wireframe sphere
  float pulse = 1.0f;
  if (hud.state == RubyState::LISTENING) pulse = 1.0f + 0.08f * sinf(hud.phase * 5.0f);
  else if (hud.state == RubyState::SPEAKING) pulse = 1.0f + 0.10f * sinf(hud.phase * 8.0f);
  else if (hud.state == RubyState::IDLE) pulse = 1.0f + 0.04f * sinf(hud.phase * 1.8f);
  const float R = 29.0f * pulse;

  orbCanvas.fillCircle(cx, cy, (int16_t)(R * 0.72f), rgb565Scale(accent, 14));
  orbCanvas.drawCircle(cx, cy, (int16_t)R, accent);
  orbCanvas.drawCircle(cx, cy, (int16_t)(R - 1), mid);

  // Latitude rings
  const float lats[3] = { -0.48f, 0.0f, 0.48f };
  for (float lt : lats) {
    float lr = R * sqrtf(1.0f - lt * lt);
    int16_t ly = cy + (int16_t)(R * lt);
    for (int i = 0; i < 36; i += 2) {
      float a = i * (2.0f * PI / 36.0f);
      float z = sinf(a);
      uint16_t c = (z >= 0) ? accent : dim;
      orbCanvas.drawPixel(cx + (int16_t)(lr * cosf(a)), ly + (int16_t)(lr * 0.22f * z), c);
    }
  }

  // Rotating longitude meridians
  for (int m = 0; m < 4; m++) {
    float lon = spin * 0.8f + m * (PI / 4.0f);
    float rx = R * cosf(lon);
    for (int i = -16; i <= 16; i++) {
      float t = i * (PI / 32.0f);
      int16_t px = cx + (int16_t)(rx * cosf(t));
      int16_t py = cy + (int16_t)(R * sinf(t));
      orbCanvas.drawPixel(px, py, (m % 2 == 0) ? mid : dim);
    }
  }

  // Orbiting glowing nodes on sphere
  for (int k = 0; k < 5; k++) {
    float a = spin * 1.1f + k * 1.25f;
    float z = sinf(a * 0.7f + k);
    int16_t nx = cx + (int16_t)(cosf(a) * R * 0.75f);
    int16_t ny = cy + (int16_t)(sinf(a * 1.3f + k) * R * 0.55f);
    orbCanvas.fillCircle(nx, ny, (z > 0.2f) ? 2 : 1, (z > 0.2f) ? COL_TEXT : accent);
  }

  tft.drawRGBBitmap(ORB_X, ORB_Y, orbCanvas.getBuffer(), ORB_SIZE, ORB_SIZE);
}

static void renderWaveFrame() {
  waveCanvas.fillScreen(COL_BG);
  uint16_t accent = stateAccent(hud.state);
  const int bars = 31;
  const int spacing = WAVE_W / bars;
  const int cy = WAVE_H / 2;

  for (int i = 0; i < bars; i++) {
    float env = sinf((float)i / (bars - 1) * PI); // fade at left/right edges
    float amp = 0.08f;
    if (hud.state == RubyState::LISTENING) {
      amp = 0.20f + 0.80f * fabsf(sinf(hud.phase * 4.5f + i * 0.48f)) *
                          (0.6f + 0.4f * sinf(hud.phase * 2.1f + i * 0.22f));
    } else if (hud.state == RubyState::SPEAKING) {
      amp = 0.28f + 0.72f * fabsf(sinf(hud.phase * 7.2f + i * 0.65f)) *
                          fabsf(cosf(hud.phase * 2.7f - i * 0.18f));
    } else if (hud.state == RubyState::THINKING) {
      float pos = fmodf(hud.phase * 8.0f, (float)bars);
      float dist = fabsf(i - pos);
      amp = (dist < 4.0f) ? (1.0f - dist / 4.0f) * 0.9f : 0.12f;
    } else if (hud.state == RubyState::IDLE) {
      amp = 0.10f + 0.14f * fabsf(sinf(hud.phase * 1.4f + i * 0.35f));
    } else {
      amp = 0.06f;
    }
    int bh = max(2, (int)(amp * env * (WAVE_H - 2)));
    int bx = i * spacing + 2;
    uint16_t col = (bh > 8) ? accent : rgb565Scale(accent, 55);
    waveCanvas.fillRoundRect(bx, cy - bh / 2, 3, bh, 1, col);
  }

  tft.drawRGBBitmap(WAVE_X, WAVE_Y, waveCanvas.getBuffer(), WAVE_W, WAVE_H);
}

static void drawHomeScreen() {
  clearViewport();
  drawHomeClock();
  drawHomeReticles(stateAccent(hud.state));
  drawHomeStatePill();
  drawHomeMetrics();
  renderOrbFrame();
  renderWaveFrame();
}

// ----------------------------------------------------------------------------
// Tab 1: CHAT (Transcript bubbles + latency pills + TALK / STOP buttons)
// ----------------------------------------------------------------------------
static void drawWrappedText(int16_t x, int16_t y, int16_t maxW, const char* txt, uint16_t col) {
  tft.setTextSize(1);
  tft.setTextColor(col);
  int16_t cx = x, cy = y;
  int maxChars = maxW / 6;
  const char* p = txt;
  while (*p && cy < y + 33) {
    int lineLen = 0, lastSpace = -1;
    while (p[lineLen] && lineLen < maxChars) {
      if (p[lineLen] == ' ') lastSpace = lineLen;
      lineLen++;
    }
    if (p[lineLen] && lastSpace > 0) lineLen = lastSpace;
    tft.setCursor(cx, cy);
    for (int i = 0; i < lineLen; i++) tft.print(p[i]);
    p += lineLen;
    while (*p == ' ') p++;
    cy += 11;
  }
}

static void drawChatScreen() {
  clearViewport();
  tft.fillCircle(14, 46, 4, stateAccent(hud.state));
  tft.setTextSize(1);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(24, 43);
  tft.print("CONVERSATION");

  char lbuf[16];
  snprintf(lbuf, sizeof(lbuf), "STT %ums", hud.sttMs);
  drawChamferRect(tft, 114, 39, 56, 16, 3, COL_CYAN_DIM, COL_PANEL);
  drawCenteredText(tft, lbuf, 142, 43, 1, COL_TEXT);

  snprintf(lbuf, sizeof(lbuf), "LLM %ums", hud.llmMs);
  drawChamferRect(tft, 174, 39, 58, 16, 3, COL_CYAN_DIM, COL_PANEL);
  drawCenteredText(tft, lbuf, 203, 43, 1, COL_TEXT);

  // User bubble (right-aligned)
  drawChamferRect(tft, 28, 66, 204, 52, 6, COL_CYAN_DIM, COL_PANEL);
  tft.setTextColor(COL_MUTED);
  tft.setCursor(38, 73);
  tft.print("YOU");
  drawWrappedText(38, 86, 184, hud.userLine, COL_TEXT);

  // Ruby bubble (left-aligned)
  drawChamferRect(tft, 8, 128, 204, 56, 6, COL_CYAN, COL_PANEL_HI);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(18, 135);
  tft.print("RUBY");
  drawWrappedText(18, 148, 184, hud.rubyLine, COL_TEXT);

  drawCenteredText(tft, "Tap TALK to speak", 120, 198, 1, COL_MUTED);

  // Action bar
  uint16_t accent = stateAccent(hud.state);
  drawChamferRect(tft, 8, 218, 164, 46, 6, accent, COL_PANEL_HI);
  drawMicIcon(28, 241, accent, false);
  drawCenteredText(tft, "TALK", 102, 237, 1, COL_TEXT);

  drawChamferRect(tft, 180, 218, 52, 46, 6, COL_RUBY, COL_RED_BG);
  drawCenteredText(tft, "STOP", 206, 237, 1, COL_TEXT);
}

static void drawChatLive() {
  // Only the state dot, timing pills and TALK button border change mid-chat.
  tft.fillCircle(14, 46, 5, COL_BG);
  tft.fillCircle(14, 46, 4, stateAccent(hud.state));
  char lbuf[16];
  tft.fillRect(116, 41, 52, 12, COL_PANEL);
  snprintf(lbuf, sizeof(lbuf), "STT %ums", hud.sttMs);
  drawCenteredText(tft, lbuf, 142, 43, 1, COL_TEXT);
  tft.fillRect(176, 41, 54, 12, COL_PANEL);
  snprintf(lbuf, sizeof(lbuf), "LLM %ums", hud.llmMs);
  drawCenteredText(tft, lbuf, 203, 43, 1, COL_TEXT);
  drawChamferRect(tft, 8, 218, 164, 46, 6, stateAccent(hud.state), COL_PANEL_HI);
  drawMicIcon(28, 241, stateAccent(hud.state), false);
  drawCenteredText(tft, "TALK", 102, 237, 1, COL_TEXT);
}

static void drawChatBubbles() {
  // Repaint bubble interiors only — borders and buttons stay untouched.
  tft.fillRect(30, 68, 200, 48, COL_PANEL);
  tft.setTextSize(1);
  tft.setTextColor(COL_MUTED);
  tft.setCursor(38, 73);
  tft.print("YOU");
  drawWrappedText(38, 86, 184, hud.userLine, COL_TEXT);

  tft.fillRect(10, 130, 200, 52, COL_PANEL_HI);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(18, 135);
  tft.print("RUBY");
  drawWrappedText(18, 148, 184, hud.rubyLine, COL_TEXT);
}

// ----------------------------------------------------------------------------
// Tab 2: DEVICES (RGB LED + swatches + brightness + RELAY + SERVO + ALL OFF)
// ----------------------------------------------------------------------------
static void drawSlider(int16_t x, int16_t y, int16_t w, int16_t h, uint8_t pct, uint16_t col) {
  tft.fillRoundRect(x, y, w, h, h / 2, COL_BG);
  tft.drawRoundRect(x, y, w, h, h / 2, COL_CYAN_DIM);
  int16_t fw = max((int)h, (int)((w - 2) * pct / 100));
  tft.fillRoundRect(x + 1, y + 1, fw, h - 2, (h - 2) / 2, col);
  int16_t kx = constrain(x + fw, x + 5, x + w - 5);
  tft.fillCircle(kx, y + h / 2, h / 2 + 2, COL_TEXT);
}

static void drawDevicesScreen() {
  clearViewport();
  tft.setTextSize(1);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(10, 40);
  tft.print("DEVICES");

  int onCount = 0;
  for (uint8_t i = 0; i < hud.remoteCount; i++) if (hud.remoteStates[i] > 0) onCount++;
  char summary[24];
  if (deviceStatus[0] && millis() < deviceStatusUntilMs) {
    strlcpy(summary, deviceStatus, sizeof(summary));
    drawCenteredText(tft, summary, 168, 40, 1, deviceStatusOk ? COL_GREEN : COL_AMBER);
  } else {
    snprintf(summary, sizeof(summary), "%u/%u ON", (unsigned)onCount, (unsigned)hud.remoteCount);
    drawCenteredText(tft, summary, 190, 40, 1, onCount ? COL_GREEN : COL_MUTED);
  }

  // Card 1: RGB LED
  drawChamferRect(tft, 8, 56, 224, 92, 6, hud.ledOn ? COL_CYAN : COL_SLATE, COL_PANEL);
  tft.fillCircle(24, 71, 6, hud.ledOn ? LED_SWATCHES[hud.ledColorIdx] : COL_SLATE);
  tft.setTextSize(1);
  tft.setTextColor(COL_TEXT);
  tft.setCursor(36, 68);
  tft.print("RGB LED");

  // ON/OFF toggle
  drawChamferRect(tft, 170, 62, 54, 20, 4, hud.ledOn ? COL_CYAN : COL_SLATE,
                  hud.ledOn ? COL_PANEL_HI : COL_BG);
  drawCenteredText(tft, hud.ledOn ? "ON" : "OFF", 197, 68, 1,
                   hud.ledOn ? COL_CYAN : COL_MUTED);

  // 6 Color swatches
  for (int i = 0; i < 6; i++) {
    int16_t sx = 28 + i * 36;
    int16_t sy = 104;
    tft.fillCircle(sx, sy, 11, LED_SWATCHES[i]);
    if (i == hud.ledColorIdx && hud.ledOn) {
      tft.drawCircle(sx, sy, 14, COL_TEXT);
      tft.drawCircle(sx, sy, 13, COL_BG);
    }
  }

  // LED Brightness slider
  drawSlider(18, 128, 168, 10, hud.ledBrightness,
             hud.ledOn ? LED_SWATCHES[hud.ledColorIdx] : COL_SLATE);
  char bbuf[8];
  snprintf(bbuf, sizeof(bbuf), "%u%%", hud.ledBrightness);
  tft.setTextColor(COL_TEXT);
  tft.setCursor(196, 129);
  tft.print(bbuf);

  // Card 2: Paged remote relays (2 per page, up to MAX_REMOTE devices)
  uint8_t pages = devicePageCount();
  if (hud.devicePage >= pages) hud.devicePage = pages ? pages - 1 : 0;
  for (uint8_t i = 0; i < 2; i++) {
    int16_t rx = 8 + i * 116;
    int idx = hud.devicePage * 2 + i;
    if (idx >= hud.remoteCount) {
      drawChamferRect(tft, rx, 154, 108, 56, 6, COL_SLATE, COL_PANEL);
      drawCenteredText(tft, "NO REMOTE", rx + 54, 178, 1, COL_MUTED);
      continue;
    }
    bool pending = (pendingRemote == idx);
    bool known = hud.remoteStates[idx] >= 0;
    bool on = hud.remoteStates[idx] > 0;
    uint16_t border = pending ? COL_AMBER : (on ? COL_GREEN : COL_SLATE);
    drawChamferRect(tft, rx, 154, 108, 56, 6, border, COL_PANEL);
    tft.fillCircle(rx + 10, 162, 3, pending ? COL_AMBER : (on ? COL_GREEN : (known ? COL_SLATE : COL_MUTED)));
    tft.setTextSize(1);
    tft.setTextColor(COL_TEXT);
    tft.setCursor(rx + 18, 158);
    String label = String(hud.remoteLabels[idx]);
    label.toUpperCase();
    tft.print(label.substring(0, 12));
    drawChamferRect(tft, rx + 8, 172, 92, 20, 4, border, on ? 0x0100 : COL_BG);
    drawCenteredText(tft, pending ? "..." : (on ? "ON" : "OFF"), rx + 54, 177, 1,
                     pending ? COL_AMBER : (on ? COL_GREEN : COL_MUTED));
    const char* status = pending ? "SENDING" : (!known ? "UNKNOWN" : (on ? "ACK ON" : "ACK OFF"));
    drawCenteredText(tft, status, rx + 54, 198, 1, (pending || !known) ? COL_AMBER : COL_MUTED);
  }

  // Pager (>2 relays) or usage hint
  if (pages > 1) {
    drawChamferRect(tft, 8, 212, 40, 14, 3, COL_CYAN_DIM, COL_PANEL);
    drawCenteredText(tft, "<", 28, 215, 1, COL_CYAN);
    char pg[16];
    snprintf(pg, sizeof(pg), "PAGE %u/%u", (unsigned)(hud.devicePage + 1), (unsigned)pages);
    drawCenteredText(tft, pg, 120, 215, 1, COL_MUTED);
    drawChamferRect(tft, 192, 212, 40, 14, 3, COL_CYAN_DIM, COL_PANEL);
    drawCenteredText(tft, ">", 212, 215, 1, COL_CYAN);
  } else {
    drawCenteredText(tft, "TAP A CARD TO TOGGLE", 120, 215, 1, COL_MUTED);
  }

  // ALL DEVICES OFF button
  drawChamferRect(tft, 8, 230, 224, 36, 6, COL_RUBY, COL_RED_BG);
  drawCenteredText(tft, "ALL DEVICES OFF", 120, 243, 1, COL_TEXT);
}

// ----------------------------------------------------------------------------
// Tab 3: REMIND (Active Goal + Upcoming Reminders + Routine Toggles)
// ----------------------------------------------------------------------------
static void drawRemindScreen() {
  clearViewport();

  // Active goal card
  drawChamferRect(tft, 8, 38, 224, 70, 6, hud.goalActive ? COL_BORDER : COL_SLATE, COL_PANEL);
  tft.setTextSize(1);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(18, 46);
  tft.print("ACTIVE GOAL");

  drawChamferRect(tft, 154, 42, 68, 16, 3,
                  hud.goalActive ? COL_AMBER : COL_SLATE, COL_BG);
  drawCenteredText(tft, hud.goalActive ? "RUNNING" : "CLEARED", 188, 46, 1,
                   hud.goalActive ? COL_AMBER : COL_MUTED);

  tft.setTextColor(hud.goalActive ? COL_TEXT : COL_MUTED);
  tft.setCursor(18, 62);
  tft.print(hud.goalActive ? "Goal in progress" : "No active goal");

  char gbuf[18];
  snprintf(gbuf, sizeof(gbuf), hud.goalActive ? "%u OF %u DONE" : "0 OF 0", hud.goalDone, hud.goalTotal);
  tft.fillRect(18, 82, 134, 8, COL_BG);
  int16_t gw = hud.goalActive && hud.goalTotal
                 ? (134 * hud.goalDone) / hud.goalTotal : 0;
  tft.fillRect(18, 82, gw, 8, COL_CYAN);
  tft.setTextColor(COL_MUTED);
  tft.setCursor(18, 94);
  tft.print(gbuf);

  if (hud.goalActive) {
    drawChamferRect(tft, 160, 78, 62, 22, 4, COL_RUBY, COL_RED_BG);
    drawCenteredText(tft, "CANCEL", 191, 85, 1, COL_TEXT);
  }

  // Reminders list
  drawChamferRect(tft, 8, 116, 224, 90, 6, COL_BORDER, COL_PANEL);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(18, 124);
  tft.print("REMINDERS");

  uint8_t shown = 0;
  for (int i = 0; i < 2; i++) {
    int16_t ry = 140 + i * 30;
    if (!hud.reminders[i].active) continue;
    shown++;
    drawChamferRect(tft, 16, ry, 208, 24, 3, COL_CYAN_DIM, COL_BG);
    tft.setTextColor(COL_CYAN);
    tft.setCursor(24, ry + 8);
    tft.print(hud.reminders[i].time);
    tft.setTextColor(COL_TEXT);
    tft.setCursor(64, ry + 8);
    tft.print(hud.reminders[i].text);
    drawChamferRect(tft, 198, ry + 3, 20, 18, 2, COL_RUBY, COL_RED_BG);
    drawCenteredText(tft, "X", 208, ry + 8, 1, COL_TEXT);
  }
  if (shown == 0) {
    drawCenteredText(tft, "No pending reminders", 120, 152, 1, COL_MUTED);
  }

  // Daily routines
  tft.setTextColor(COL_CYAN);
  tft.setCursor(10, 214);
  tft.print("ROUTINES");
  static const char* rNames[4] = { "MORN", "WATER", "NIGHT", "NUDGE" };
  for (int i = 0; i < 4; i++) {
    int16_t rx = 8 + i * 57;
    bool on = hud.routines[i];
    drawChamferRect(tft, rx, 228, 53, 34, 4, on ? COL_CYAN : COL_SLATE,
                    on ? COL_PANEL_HI : COL_PANEL);
    drawCenteredText(tft, rNames[i], rx + 26, 236, 1, on ? COL_TEXT : COL_MUTED);
    drawCenteredText(tft, on ? "ON" : "OFF", rx + 26, 248, 1, on ? COL_CYAN : COL_SLATE);
  }
}

// ----------------------------------------------------------------------------
// Tab 4: CLOCK (interactive Alarms + Timers + Stopwatch)
// ----------------------------------------------------------------------------
enum class ClockSub : uint8_t { ALARM = 0, TIMER = 1, STOPWATCH = 2 };
static ClockSub clockSub = ClockSub::ALARM;
static int clockAlarmH = 7, clockAlarmM = 0;
static bool clockAlarmDaily = false;
static long clockTimerSec = 300;  // 5 minutes default
static char clockMsg[36] = "";
static unsigned long clockMsgUntilMs = 0;
static bool clockMsgWasActive = false;

static void clockFlash(const String& msg) {
  strlcpy(clockMsg, msg.c_str(), sizeof(clockMsg));
  clockMsgUntilMs = millis() + 3500UL;
  clockMsgWasActive = true;
}

static void drawClockButton(int16_t x, int16_t y, int16_t w, int16_t h, const char* label,
                            uint16_t border, uint16_t textCol = COL_TEXT, bool hi = false) {
  drawChamferRect(tft, x, y, w, h, 4, border, hi ? COL_PANEL_HI : COL_PANEL);
  drawCenteredText(tft, label, x + w / 2, y + (h > 7 ? (h - 7) / 2 : 0), 1, textCol);
}

static void drawClockSection(int16_t y0) {
  // Ringing / snoozed alarm banner with touch actions
  bool ringing = timeToolsIsRinging();
  bool snoozed = timeToolsIsSnoozed();
  if (ringing || snoozed) {
    drawChamferRect(tft, 8, 38, 224, 28, 5, COL_RUBY, COL_RED_BG);
    tft.setTextSize(1);
    tft.setTextColor(COL_TEXT);
    tft.setCursor(16, 48);
    if (ringing) tft.print("ALARM RINGING!");
    else tft.print("ALARM SNOOZED");
    drawClockButton(146, 42, 40, 20, "STOP", COL_CYAN, COL_TEXT, true);
    drawClockButton(190, 42, 40, 20, "SNZ 5", COL_AMBER, COL_TEXT, false);
    y0 = 70;
  }

  // Sub-tab selector
  const uint8_t subCount = 3;
  for (uint8_t i = 0; i < subCount; i++) {
    static const char* names[3] = { "ALARM", "TIMER", "STOPWATCH" };
    bool active = (uint8_t)clockSub == i;
    drawClockButton((int16_t)(8 + i * 76), y0, 72, 22, names[i],
                    active ? COL_CYAN : COL_CYAN_DIM, active ? COL_TEXT : COL_MUTED, active);
  }

  int16_t eY = y0 + 26;
  int16_t listY = y0 + 114;
  int16_t listH = 270 - listY;
  bool msgActive = clockMsg[0] && millis() < clockMsgUntilMs;
  int16_t rowBottom = msgActive ? 248 : 266;
  int maxRows = max(0, (int)(rowBottom - (listY + 20)) / 22);

  tft.setTextSize(1);
  if (clockSub == ClockSub::ALARM) {
    // Editor
    drawChamferRect(tft, 8, eY, 224, 84, 6, COL_BORDER, COL_PANEL);
    char big[12];
    snprintf(big, sizeof(big), "%02d:%02d", clockAlarmH, clockAlarmM);
    drawCenteredText(tft, big, 120, eY + 6, 3, COL_CYAN);
    drawClockButton(12, eY + 40, 52, 20, "-H", COL_CYAN_DIM);
    drawClockButton(68, eY + 40, 52, 20, "+H", COL_CYAN_DIM);
    drawClockButton(124, eY + 40, 52, 20, "-M", COL_CYAN_DIM);
    drawClockButton(180, eY + 40, 52, 20, "+M", COL_CYAN_DIM);
    drawClockButton(12, eY + 64, 100, 18,
                    clockAlarmDaily ? "DAILY: ON" : "DAILY: OFF",
                    clockAlarmDaily ? COL_AMBER : COL_CYAN_DIM,
                    clockAlarmDaily ? COL_AMBER : COL_MUTED, clockAlarmDaily);
    drawClockButton(118, eY + 64, 114, 18, "SET ALARM", COL_GREEN, COL_TEXT, true);

    // Saved alarms
    drawChamferRect(tft, 8, listY, 224, listH, 6, COL_BORDER, COL_PANEL);
    tft.setTextColor(COL_CYAN);
    tft.setCursor(16, listY + 6);
    tft.print("SAVED ALARMS");
    int aCount = timeToolsAlarmCount();
    if (aCount > maxRows) {
      tft.setTextColor(COL_MUTED);
      tft.setCursor(194, listY + 6);
      tft.printf("+%d", aCount - maxRows);
    }
    if (!aCount) {
      drawCenteredText(tft, "None - set time above", 120, listY + 40, 1, COL_MUTED);
    } else {
      for (int i = 0; i < min(aCount, maxRows); i++) {
        int16_t ry = listY + 20 + i * 22;
        char tbuf[8], lbuf[18];
        bool daily = false;
        if (!timeToolsAlarmAt(i, tbuf, sizeof(tbuf), lbuf, sizeof(lbuf), daily)) continue;
        drawChamferRect(tft, 14, ry, 212, 20, 3, COL_CYAN_DIM, COL_BG);
        tft.setTextColor(COL_CYAN);
        tft.setCursor(20, ry + 6);
        tft.print(tbuf);
        tft.setTextColor(COL_TEXT);
        tft.setCursor(58, ry + 6);
        tft.print(lbuf);
        if (daily) {
          tft.setTextColor(COL_AMBER);
          tft.setCursor(166, ry + 6);
          tft.print("DAILY");
        }
        drawClockButton(206, ry + 1, 18, 18, "X", COL_RUBY, COL_TEXT);
      }
    }
  } else if (clockSub == ClockSub::TIMER) {
    // Editor
    drawChamferRect(tft, 8, eY, 224, 84, 6, COL_BORDER, COL_PANEL);
    char big[12];
    long mm = clockTimerSec / 60, ss = clockTimerSec % 60;
    snprintf(big, sizeof(big), "%02ld:%02ld", mm, ss);
    drawCenteredText(tft, big, 120, eY + 6, 3, COL_GREEN);
    drawClockButton(12, eY + 40, 52, 20, "-1m", COL_CYAN_DIM);
    drawClockButton(68, eY + 40, 52, 20, "+1m", COL_CYAN_DIM);
    drawClockButton(124, eY + 40, 52, 20, "-10s", COL_CYAN_DIM);
    drawClockButton(180, eY + 40, 52, 20, "+10s", COL_CYAN_DIM);
    drawClockButton(12, eY + 64, 220, 18, "START TIMER", COL_GREEN, COL_TEXT, true);

    // Active timers
    drawChamferRect(tft, 8, listY, 224, listH, 6, COL_BORDER, COL_PANEL);
    tft.setTextColor(COL_CYAN);
    tft.setCursor(16, listY + 6);
    tft.print("ACTIVE TIMERS");
    int tCount = timeToolsTimerCount();
    if (tCount > maxRows) {
      tft.setTextColor(COL_MUTED);
      tft.setCursor(194, listY + 6);
      tft.printf("+%d", tCount - maxRows);
    }
    if (!tCount) {
      drawCenteredText(tft, "None - set time above", 120, listY + 40, 1, COL_MUTED);
    } else {
      for (int i = 0; i < min(tCount, maxRows); i++) {
        int16_t ry = listY + 20 + i * 22;
        char rbuf[16], lbuf[18];
        if (!timeToolsTimerAt(i, rbuf, sizeof(rbuf), lbuf, sizeof(lbuf))) continue;
        drawChamferRect(tft, 14, ry, 212, 20, 3, COL_CYAN_DIM, COL_BG);
        tft.setTextColor(COL_GREEN);
        tft.setCursor(20, ry + 6);
        tft.print(rbuf);
        tft.setTextColor(COL_TEXT);
        tft.setCursor(82, ry + 6);
        tft.print(lbuf);
        drawClockButton(206, ry + 1, 18, 18, "X", COL_RUBY, COL_TEXT);
      }
    }
  } else {
    // Stopwatch
    bool swRunning = false;
    String swText = timeToolsStopwatchText(swRunning);
    drawChamferRect(tft, 8, eY, 224, 84, 6, swRunning ? COL_CYAN : COL_BORDER, COL_PANEL);
    drawCenteredText(tft, swText.c_str(), 120, eY + 4, 3, COL_TEXT);
    drawCenteredText(tft, swRunning ? "RUNNING" : "STOPPED", 120, eY + 34, 1,
                     swRunning ? COL_GREEN : COL_MUTED);
    drawClockButton(12, eY + 52, 96, 24, swRunning ? "PAUSE" : "START",
                    swRunning ? COL_AMBER : COL_GREEN, COL_TEXT, true);
    drawClockButton(114, eY + 52, 54, 24, "LAP", COL_CYAN_DIM);
    drawClockButton(174, eY + 52, 58, 24, "RESET", COL_RUBY);

    // Last lap + voice hint
    drawChamferRect(tft, 8, listY, 224, listH, 6, COL_BORDER, COL_PANEL);
    tft.setTextColor(COL_CYAN);
    tft.setCursor(16, listY + 6);
    tft.print("LAST LAP");
    String lap = timeToolsLastLap();
    drawCenteredText(tft, lap.length() ? lap.c_str() : "--:--", 120, listY + 30, 2,
                     lap.length() ? COL_GREEN : COL_MUTED);
    if (listH > 70) {
      drawCenteredText(tft, "Voice: start / lap / stop stopwatch", 120, listY + 72, 1, COL_MUTED);
    }
  }

  if (msgActive) {
    drawCenteredText(tft, clockMsg, 120, 252, 1, COL_AMBER);
  }
}

static void drawClockScreen() {
  clearViewport();
  drawClockSection(38);
}

static void drawClockLive() {
  const unsigned long now = millis();
  if (clockMsgWasActive && now >= clockMsgUntilMs) {
    clockMsgWasActive = false;
    clockMsg[0] = 0;
    tft.fillRect(8, 244, 224, 18, COL_BG);
  }

  if (clockSub == ClockSub::STOPWATCH) {
    const bool ringing = timeToolsIsRinging() || timeToolsIsSnoozed();
    const int16_t eY = (ringing ? 70 : 38) + 26;
    bool running = false;
    String swText = timeToolsStopwatchText(running);
    tft.fillRect(14, eY + 2, 212, 31, COL_PANEL);
    drawCenteredText(tft, swText.c_str(), 120, eY + 4, 3, COL_TEXT);
  } else if (clockSub == ClockSub::TIMER) {
    const bool ringing = timeToolsIsRinging() || timeToolsIsSnoozed();
    const int16_t y0 = ringing ? 70 : 38;
    const int16_t listY = y0 + 114;
    const bool msgActive = clockMsg[0] && now < clockMsgUntilMs;
    const int16_t rowBottom = msgActive ? 248 : 266;
    const int maxRows = max(0, (int)(rowBottom - (listY + 20)) / 22);
    const int count = min(timeToolsTimerCount(), maxRows);
    for (int i = 0; i < count; i++) {
      const int16_t rowY = listY + 20 + i * 22;
      char remain[16], label[18];
      if (!timeToolsTimerAt(i, remain, sizeof(remain), label, sizeof(label))) continue;
      tft.fillRect(18, rowY + 3, 62, 14, COL_BG);
      tft.setTextSize(1);
      tft.setTextColor(COL_GREEN);
      tft.setCursor(20, rowY + 6);
      tft.print(remain);
    }
  }
}

// ----------------------------------------------------------------------------
// Tab 5: SYSTEM (STT switch + BL PWM slider + Wake Meter + Diagnostics)
// ----------------------------------------------------------------------------
static void drawWakeMeter() {
  tft.fillRect(10, 150, 220, 16, COL_BG);
  tft.drawRoundRect(10, 152, 220, 12, 3, COL_CYAN_DIM);
  int16_t fw = constrain((int)(hud.wakeScore / 0.25f * 218), 2, 218);
  uint16_t col = (hud.wakeScore >= 0.10f) ? COL_GREEN : COL_CYAN;
  tft.fillRect(11, 153, fw, 10, col);
  // Threshold tick at 0.10
  int16_t tx = 11 + (int)(0.10f / 0.25f * 218);
  tft.drawFastVLine(tx, 149, 18, COL_AMBER);
  char wbuf[20];
  snprintf(wbuf, sizeof(wbuf), "ruby: %.2f (thr 0.10)", hud.wakeScore);
  tft.setTextColor(COL_MUTED);
  tft.fillRect(88, 138, 144, 10, COL_BG);
  tft.setCursor(92, 139);
  tft.print(wbuf);
}

static void drawSystemDiagnostics(bool dynamicOnly) {
  uint32_t heapPct = (ESP.getHeapSize() > 0) ? (ESP.getFreeHeap() * 100 / ESP.getHeapSize()) : 0;
  float psramMb = ESP.getFreePsram() / (1024.0f * 1024.0f);
  char b1[16], b2[16], b3[16], b4[16], b5[16];
  snprintf(b1, sizeof(b1), "%lu%% FREE", (unsigned long)heapPct);
  snprintf(b2, sizeof(b2), "%.1f MB", psramMb);
  snprintf(b3, sizeof(b3), "%u / %u", hud.memCount, hud.memMax);
  char quietHours[16];
  snprintf(quietHours, sizeof(quietHours), "%02d:%02d-%02d:%02d",
           NIGHT_MIN / 60, NIGHT_MIN % 60,
           proactiveWakeMinute() / 60, proactiveWakeMinute() % 60);
  if (hud.ldrReady) {
    snprintf(b4, sizeof(b4), "%u%% %s", (unsigned)hud.ldrPercent, ldrLabel());
    snprintf(b5, sizeof(b5), "%u/4095", (unsigned)ldrRaw());
  } else {
    strlcpy(b4, "--", sizeof(b4));
    strlcpy(b5, "--", sizeof(b5));
  }

  const char* titles[6] = { "RAM", "PSRAM", "QUIET", "MEM", "LIGHT", "LDR ADC" };
  const char* vals[6]   = { b1, b2, quietHours, b3, b4, b5 };
  for (int i = 0; i < 6; i++) {
    int16_t tx = 8 + (i % 2) * 114;
    int16_t ty = 166 + (i / 2) * 22;
    if (!dynamicOnly) {
      drawChamferRect(tft, tx, ty, 110, 20, 3, COL_CYAN_DIM, COL_PANEL);
      tft.setTextSize(1);
      tft.setTextColor(COL_MUTED);
      tft.setCursor(tx + 4, ty + 6);
      tft.print(titles[i]);
    } else {
      // Clear value area only, then redraw value text (no flicker).
      tft.fillRect(tx + 38, ty + 3, 70, 14, COL_PANEL);
    }
    tft.setTextSize(1);
    tft.setTextColor(i == 4 ? COL_CYAN : COL_TEXT);
    tft.setCursor(tx + 40, ty + 6);
    tft.print(vals[i]);
  }
}

static void drawSystemDynamic() {
  // Update only live diagnostics/wake meter (avoids full-screen redraw flicker).
  tft.fillRect(196, 100, 36, 10, COL_BG);
  char blBuf[8];
  snprintf(blBuf, sizeof(blBuf), "%u%%", (unsigned)(hud.blBrightness * 100 / 255));
  tft.setTextSize(1);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(198, 102);
  tft.print(blBuf);

  drawWakeMeter();
  drawSystemDiagnostics(true);
}

static void drawSystemSttButtons() {
  drawChamferRect(tft, 8, 68, 110, 26, 4, hud.useGroqStt ? COL_CYAN : COL_SLATE,
                  hud.useGroqStt ? COL_PANEL_HI : COL_PANEL);
  drawCenteredText(tft, "GROQ WHISPER", 63, 77, 1, hud.useGroqStt ? COL_TEXT : COL_MUTED);
  drawChamferRect(tft, 122, 68, 110, 26, 4, !hud.useGroqStt ? COL_AMBER : COL_SLATE,
                  !hud.useGroqStt ? COL_PANEL_HI : COL_PANEL);
  drawCenteredText(tft, "SARVAM", 177, 77, 1, !hud.useGroqStt ? COL_TEXT : COL_MUTED);
}

static void drawSystemScreen() {
  clearViewport();
  tft.setTextSize(1);
  tft.setTextColor(COL_CYAN);
  tft.setCursor(10, 40);
  tft.print("SYSTEM");
  tft.setTextColor(COL_MUTED);
  tft.setCursor(196, 40);
  tft.print("v1.0");

  // STT toggle
  tft.setTextColor(COL_MUTED);
  tft.setCursor(10, 56);
  tft.print("SPEECH INPUT");
  drawChamferRect(tft, 8, 68, 110, 26, 4, hud.useGroqStt ? COL_CYAN : COL_SLATE,
                  hud.useGroqStt ? COL_PANEL_HI : COL_PANEL);
  drawCenteredText(tft, "GROQ WHISPER", 63, 77, 1, hud.useGroqStt ? COL_TEXT : COL_MUTED);
  drawChamferRect(tft, 122, 68, 110, 26, 4, !hud.useGroqStt ? COL_AMBER : COL_SLATE,
                  !hud.useGroqStt ? COL_PANEL_HI : COL_PANEL);
  drawCenteredText(tft, "SARVAM", 177, 77, 1, !hud.useGroqStt ? COL_TEXT : COL_MUTED);

  // Backlight slider (REAL GPIO 7 PWM!)
  tft.setTextColor(COL_MUTED);
  tft.setCursor(10, 102);
  tft.print("BRIGHTNESS (GPIO7)");
  char blBuf[8];
  snprintf(blBuf, sizeof(blBuf), "%u%%", (unsigned)(hud.blBrightness * 100 / 255));
  tft.setTextColor(COL_CYAN);
  tft.setCursor(198, 102);
  tft.print(blBuf);
  drawSlider(10, 116, 220, 12, (uint8_t)(hud.blBrightness * 100 / 255), COL_CYAN);

  // Wake word meter
  tft.setTextColor(COL_MUTED);
  tft.setCursor(10, 139);
  tft.print("WAKE WORD");
  drawWakeMeter();

  // Diagnostics (real heap, PSRAM, LDR ambient light)
  drawSystemDiagnostics(false);

  // Stop & Reset button
  drawChamferRect(tft, 8, 238, 224, 30, 6, COL_RUBY, COL_RED_BG);
  drawCenteredText(tft, "STOP & RESET", 120, 248, 1, COL_TEXT);
}

static void redrawAll() {
  drawOuterFrame();
  drawTopBar();
  switch (hud.tab) {
    case HudTab::HOME:    drawHomeScreen(); break;
    case HudTab::CHAT:    drawChatScreen(); break;
    case HudTab::DEVICES: drawDevicesScreen(); break;
    case HudTab::REMIND:  drawRemindScreen(); break;
    case HudTab::CLOCK:   drawClockScreen(); break;
    case HudTab::SYSTEM:  drawSystemScreen(); break;
  }
  drawNavBar();
}

// ----------------------------------------------------------------------------
// Touch mapping + hit testing (shared SPI, guarded by Touch IRQ pin 39)
// ----------------------------------------------------------------------------
static bool readTouch(int16_t& sx, int16_t& sy) {
  if (digitalRead(PIN_TOUCH_IRQ) != LOW) return false;
  if (!ts.touched()) return false;
  TS_Point p = ts.getPoint();
  if (p.z < TOUCH_MIN_Z) return false;

  uint16_t rx = TOUCH_SWAP_XY ? p.y : p.x;
  uint16_t ry = TOUCH_SWAP_XY ? p.x : p.y;
  int32_t x = map(constrain(rx, TOUCH_RAW_X_MIN, TOUCH_RAW_X_MAX),
                  TOUCH_RAW_X_MIN, TOUCH_RAW_X_MAX, 0, TFT_WIDTH - 1);
  int32_t y = map(constrain(ry, TOUCH_RAW_Y_MIN, TOUCH_RAW_Y_MAX),
                  TOUCH_RAW_Y_MIN, TOUCH_RAW_Y_MAX, 0, TFT_HEIGHT - 1);
  if (TOUCH_INVERT_X) x = (TFT_WIDTH - 1) - x;
  if (TOUCH_INVERT_Y) y = (TFT_HEIGHT - 1) - y;
  sx = (int16_t)constrain(x, 0, TFT_WIDTH - 1);
  sy = (int16_t)constrain(y, 0, TFT_HEIGHT - 1);
  if (hud.touchDebug) {
    Serial.printf("[touch] raw(%d,%d,z=%d) -> screen(%d,%d)\n", p.x, p.y, p.z, sx, sy);
  }
  return true;
}

static bool hit(int16_t tx, int16_t ty, int16_t x, int16_t y, int16_t w, int16_t h) {
  return tx >= x && tx < x + w && ty >= y && ty < y + h;
}

static void toggleRemoteCard(int idx) {
  if (idx < 0 || idx >= hud.remoteCount) return;
  String name = hud.remoteNames[idx];
  String label = hud.remoteLabels[idx];
  bool wasOn = hud.remoteStates[idx] > 0;

  pendingRemote = idx;
  drawDevicesScreen();   // immediate "SENDING" feedback during ACK wait

  String detail;
  bool ok = remoteSet(name, !wasOn, detail);
  pendingRemote = -1;
  refreshHudData();

  char msg[34];
  snprintf(msg, sizeof(msg), "%s: %s", label.c_str(), ok ? "ACK" : "NO REPLY");
  setDeviceStatus(msg, ok);
  if (!ok) Serial.println(String("[HUD] ") + name + " failed: " + detail);
  drawTopBar();
  drawDevicesScreen();
}

static void handleTouch(int16_t tx, int16_t ty) {
  if (hud.touchDebug) {
    tft.fillCircle(tx, ty, 3, COL_YELLOW);
  }

  // Bottom 6-tab bar (x = 4 + i*39, w = 37)
  if (ty >= 274) {
    int idx = constrain((tx - 4) / 39, 0, 5);
    if ((uint8_t)hud.tab != idx) {
      hud.tab = (HudTab)idx;
      redrawAll();
    }
    return;
  }

  switch (hud.tab) {
    case HudTab::HOME:
      if (hit(tx, ty, 40, 60, 160, 144)) {
        if (hud.state == RubyState::SPEAKING) stopRequested = true;
        else talkRequested = true;
      }
      break;

    case HudTab::CHAT:
      if (hit(tx, ty, 8, 218, 164, 46)) {
        if (hud.state == RubyState::SPEAKING) stopRequested = true;
        else talkRequested = true;
      }
      else if (hit(tx, ty, 180, 218, 52, 46)) {
        stopRequested = true;
      }
      break;

    case HudTab::DEVICES: {
      uint8_t pages = devicePageCount();
      if (hud.devicePage >= pages) hud.devicePage = pages ? pages - 1 : 0;
      if (pages > 1 && hit(tx, ty, 8, 212, 40, 14)) {
        hud.devicePage = (hud.devicePage + pages - 1) % pages;
        drawDevicesScreen();
        break;
      }
      if (pages > 1 && hit(tx, ty, 192, 212, 40, 14)) {
        hud.devicePage = (hud.devicePage + 1) % pages;
        drawDevicesScreen();
        break;
      }
      if (hit(tx, ty, 170, 58, 58, 28)) {
        rgbSetOnState(!rgbIsOn());
        refreshHudData();
        drawDevicesScreen();
      } else if (hit(tx, ty, 12, 88, 216, 32)) {
        for (int i = 0; i < 6; i++) {
          int16_t sx = 28 + i * 36;
          if (abs(tx - sx) <= 17) {
            rgbSetColor(LED_RGB[i][0], LED_RGB[i][1], LED_RGB[i][2]);
            break;
          }
        }

        refreshHudData();
        drawDevicesScreen();
      } else if (hit(tx, ty, 16, 120, 174, 24)) {
        hud.ledBrightness = (uint8_t)constrain((tx - 18) * 100 / 168, 5, 100);
        rgbSetBrightness((uint8_t)(hud.ledBrightness * 255 / 100));
        refreshHudData();
        drawDevicesScreen();
      } else if (hit(tx, ty, 8, 154, 108, 56)) {
        toggleRemoteCard(hud.devicePage * 2);
      } else if (hit(tx, ty, 124, 154, 108, 56)) {
        int idx = hud.devicePage * 2 + 1;
        if (idx < hud.remoteCount) {
          toggleRemoteCard(idx);
        } else if (hud.remoteCount <= 1) {
          // No second relay: use this card area as a servo control.
          hud.servoAngle = (uint8_t)constrain((tx - 134) * 180 / 88, 0, 180);
          if (!isServoAttached(DEFAULT_SERVO_PIN) && !attachServo(DEFAULT_SERVO_PIN)) {
            Serial.println("[HUD] Could not attach the default servo.");
          } else {
            writeServoAngle(DEFAULT_SERVO_PIN, hud.servoAngle);
          }
          refreshHudData();
          drawDevicesScreen();
        }
      } else if (hit(tx, ty, 8, 230, 224, 36)) {
        String detail;
        bool ok = scenesAllOff(detail);
        if (!ok) Serial.println("[HUD] All-off incomplete: " + detail);
        refreshHudData();
        setDeviceStatus(ok ? "ALL OFF: ACK" : "ALL OFF: PARTIAL", ok);
        drawTopBar();
        drawDevicesScreen();
      }
      break;
    }

    case HudTab::REMIND:
      if (hud.goalActive && hit(tx, ty, 160, 76, 62, 26)) {
        agentTasksClear();
        refreshHudData();
        drawRemindScreen();
      } else {
        for (int i = 0; i < 2; i++) {
          int16_t ry = 140 + i * 30;
          if (hud.reminders[i].active && hit(tx, ty, 192, ry, 34, 26)) {
            proactiveProcessTags(String("<<CANCEL:") + hud.reminders[i].text + ">>");
            refreshHudData();
            drawRemindScreen();
            drawNavBar();
            break;
          }
        }
        for (int i = 0; i < 4; i++) {
          int16_t rx = 8 + i * 57;
          if (hit(tx, ty, rx, 228, 53, 34)) {
            static const char* routineNames[4] = { "morning", "water", "night", "nudge" };
            proactiveProcessTags(String("<<ROUTINE:") + routineNames[i] + "|" +
                                (hud.routines[i] ? "off" : "on") + ">>");
            refreshHudData();
            drawRemindScreen();
            break;
          }
        }
      }
      break;

    case HudTab::CLOCK: {
      bool ringing = timeToolsIsRinging();
      bool snoozed = timeToolsIsSnoozed();
      int16_t y0 = (ringing || snoozed) ? 70 : 38;
      String msg = "";
      bool changed = false;

      if ((ringing || snoozed) && hit(tx, ty, 8, 38, 224, 28)) {
        if (hit(tx, ty, 146, 42, 40, 20)) {
          timeToolsDismissAlarm();
          msg = "Alarm stopped";
          changed = true;
        } else if (hit(tx, ty, 190, 42, 40, 20)) {
          timeToolsSnoozeAlarm(5);
          msg = "Snoozed 5 min";
          changed = true;
        }
      } else if (hit(tx, ty, 8, y0, 224, 22)) {
        clockSub = (ClockSub)constrain((tx - 8) / 76, 0, 2);
        changed = true;
      } else {
        int16_t eY = y0 + 26;
        int16_t listY = y0 + 114;
        bool msgActive = clockMsg[0] && millis() < clockMsgUntilMs;
        int16_t rowBottom = msgActive ? 248 : 266;
        int maxRows = max(0, (int)(rowBottom - (listY + 20)) / 22);

        if (clockSub == ClockSub::ALARM) {
          if (hit(tx, ty, 12, eY + 40, 52, 20)) {
            clockAlarmH = (clockAlarmH + 23) % 24; changed = true;
          } else if (hit(tx, ty, 68, eY + 40, 52, 20)) {
            clockAlarmH = (clockAlarmH + 1) % 24; changed = true;
          } else if (hit(tx, ty, 124, eY + 40, 52, 20)) {
            clockAlarmM = (clockAlarmM + 59) % 60; changed = true;
          } else if (hit(tx, ty, 180, eY + 40, 52, 20)) {
            clockAlarmM = (clockAlarmM + 1) % 60; changed = true;
          } else if (hit(tx, ty, 12, eY + 64, 100, 18)) {
            clockAlarmDaily = !clockAlarmDaily; changed = true;
          } else if (hit(tx, ty, 118, eY + 64, 114, 18)) {
            msg = timeToolsSetAlarmUi(clockAlarmH, clockAlarmM, clockAlarmDaily);
            if (msg.indexOf("Sorry") < 0) msg = "Alarm saved";
            changed = true;
          } else if (hit(tx, ty, 14, listY + 20, 212, maxRows * 22)) {
            int row = (ty - (listY + 20)) / 22;
            if (row >= 0 && row < maxRows && row < timeToolsAlarmCount() &&
                hit(tx, ty, 206, listY + 20 + row * 22 + 1, 18, 18)) {
              timeToolsRemoveAlarm(row);
              msg = "Alarm removed";
              changed = true;
            }
          }
        } else if (clockSub == ClockSub::TIMER) {
          if (hit(tx, ty, 12, eY + 40, 52, 20)) {
            clockTimerSec = constrain(clockTimerSec - 60, 10, 86400); changed = true;
          } else if (hit(tx, ty, 68, eY + 40, 52, 20)) {
            clockTimerSec = constrain(clockTimerSec + 60, 10, 86400); changed = true;
          } else if (hit(tx, ty, 124, eY + 40, 52, 20)) {
            clockTimerSec = constrain(clockTimerSec - 10, 10, 86400); changed = true;
          } else if (hit(tx, ty, 180, eY + 40, 52, 20)) {
            clockTimerSec = constrain(clockTimerSec + 10, 10, 86400); changed = true;
          } else if (hit(tx, ty, 12, eY + 64, 220, 18)) {
            msg = timeToolsStartTimerUi(clockTimerSec, "Timer");
            if (msg.indexOf("Sorry") < 0) msg = "Timer started";
            changed = true;
          } else if (hit(tx, ty, 14, listY + 20, 212, maxRows * 22)) {
            int row = (ty - (listY + 20)) / 22;
            if (row >= 0 && row < maxRows && row < timeToolsTimerCount() &&
                hit(tx, ty, 206, listY + 20 + row * 22 + 1, 18, 18)) {
              timeToolsRemoveTimer(row);
              msg = "Timer cancelled";
              changed = true;
            }
          }
        } else {
          bool swRunning = false;
          timeToolsStopwatchText(swRunning);
          if (hit(tx, ty, 12, eY + 52, 96, 24)) {
            timeToolsStopwatchUi(swRunning ? "stop" : "start");
            msg = swRunning ? "Stopwatch paused" : "Stopwatch started";
            changed = true;
          } else if (hit(tx, ty, 114, eY + 52, 54, 24)) {
            msg = timeToolsStopwatchUi("lap");
            changed = true;
          } else if (hit(tx, ty, 174, eY + 52, 58, 24)) {
            timeToolsStopwatchUi("reset");
            msg = "Stopwatch reset";
            changed = true;
          }
        }
      }
      if (changed) {
        if (msg.length()) clockFlash(msg);
        refreshHudData();
        drawClockScreen();
        drawNavBar();
      }
      break;
    }

    case HudTab::SYSTEM:
      if (hit(tx, ty, 8, 68, 110, 26)) {
        rubySetGroqStt(true);
        refreshHudData();
        drawTopBar();
        drawSystemScreen();
      } else if (hit(tx, ty, 122, 68, 110, 26)) {
        rubySetGroqStt(false);
        refreshHudData();
        drawTopBar();
        drawSystemScreen();
      } else if (hit(tx, ty, 10, 110, 220, 26)) {
        uint8_t v = (uint8_t)constrain((tx - 10) * 255 / 220, 15, 255);
        setBacklight(v);
        drawSystemScreen();
      } else if (hit(tx, ty, 8, 238, 224, 30)) {
        stopRequested = true;
        resetRequested = true;
      }
      break;
  }
}

