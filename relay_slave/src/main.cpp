// ESP-NOW relay slave (ESP32 DevKit). Ruby sends on/off by device name.
// Supports N relay channels on one board. Config is stored in NVS (flash) so
// adding/changing relays does NOT require recompiling code.
//
// Serial setup (once per board):
//   mac
//   set wifi Sahil
//   set 1 name lamp    pin 15 low 1
//   set 2 name charger pin 4  low 1
//   save
//   list
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Preferences.h>
#include "remote_protocol.h"

static constexpr uint8_t MAX_CHANNELS = 8;

struct Channel {
  char name[16];
  int8_t pin;
  bool activeLow;
  bool on;
  bool used;
};

static Channel channels[MAX_CHANNELS];
static uint8_t channelCount = 0;
static String wifiName = "Sahil";   // default; can be changed via serial/NVS
static Preferences prefs;

static volatile bool pending = false;
static RemoteMsg cmd;
static uint8_t sender[6];
static unsigned long lastHeardMs = 0;

static void applyRelay(const Channel& ch) {
  if (ch.pin < 0) return;
  digitalWrite(ch.pin, (ch.on != ch.activeLow) ? HIGH : LOW);
}

static void setRelay(Channel& ch, bool on) {
  ch.on = on;
  applyRelay(ch);
}

static void applyAll() {
  for (uint8_t i = 0; i < channelCount; i++) applyRelay(channels[i]);
}

static Channel* findChannel(const char* name) {
  for (uint8_t i = 0; i < channelCount; i++) {
    if (channels[i].used && strcasecmp(channels[i].name, name) == 0) return &channels[i];
  }
  return nullptr;
}

static void ensureChannel(uint8_t index1) {
  if (index1 < 1 || index1 > MAX_CHANNELS) return;
  uint8_t idx = index1 - 1;
  if (!channels[idx].used) {
    channels[idx] = Channel{};
    channels[idx].pin = -1;
    channels[idx].activeLow = true;
    channels[idx].on = false;
    channels[idx].used = true;
    snprintf(channels[idx].name, sizeof(channels[idx].name), "relay%u", (unsigned)index1);
  }
  if (index1 > channelCount) channelCount = index1;
}

static void loadDefaults() {
  for (auto& ch : channels) ch = Channel{};
  channelCount = 2;
  channels[0] = Channel{};
  strlcpy(channels[0].name, "lamp", sizeof(channels[0].name));
  channels[0].pin = 15;
  channels[0].activeLow = true;
  channels[0].on = false;
  channels[0].used = true;

  channels[1] = Channel{};
  strlcpy(channels[1].name, "charger", sizeof(channels[1].name));
  channels[1].pin = 4;
  channels[1].activeLow = true;
  channels[1].on = false;
  channels[1].used = true;
}

static void saveConfig() {
  prefs.putString("wifi", wifiName);
  prefs.putUChar("count", channelCount);
  for (uint8_t i = 0; i < MAX_CHANNELS; i++) {
    String p = "c" + String(i);
    prefs.putBool((p + "u").c_str(), channels[i].used);
    prefs.putString((p + "n").c_str(), channels[i].name);
    prefs.putChar((p + "p").c_str(), channels[i].pin);
    prefs.putBool((p + "l").c_str(), channels[i].activeLow);
  }
  Serial.println("[cfg] saved to NVS");
}

static void loadConfig() {
  loadDefaults();  // start from known defaults (matches your current wiring)
  if (!prefs.getBool("init", false)) {
    Serial.println("[cfg] no saved config, using defaults (lamp=GPIO15, charger=GPIO4, active-low)");
    return;
  }
  wifiName = prefs.getString("wifi", wifiName);
  channelCount = prefs.getUChar("count", channelCount);
  if (channelCount > MAX_CHANNELS) channelCount = MAX_CHANNELS;
  for (uint8_t i = 0; i < MAX_CHANNELS; i++) {
    String p = "c" + String(i);
    channels[i].used = prefs.getBool((p + "u").c_str(), channels[i].used);
    String name = prefs.getString((p + "n").c_str(), channels[i].name);
    strlcpy(channels[i].name, name.c_str(), sizeof(channels[i].name));
    channels[i].pin = (int8_t)prefs.getChar((p + "p").c_str(), channels[i].pin);
    channels[i].activeLow = prefs.getBool((p + "l").c_str(), channels[i].activeLow);
    channels[i].on = false;
  }
  // Recompute count from used entries
  uint8_t last = 0;
  for (uint8_t i = 0; i < MAX_CHANNELS; i++) if (channels[i].used) last = i + 1;
  if (last > channelCount) channelCount = last;
  Serial.println("[cfg] loaded from NVS");
}

static void printConfig() {
  Serial.printf("[cfg] wifi SSID: %s\n", wifiName.c_str());
  Serial.printf("[cfg] channels (%u):\n", (unsigned)channelCount);
  for (uint8_t i = 0; i < channelCount; i++) {
    if (!channels[i].used) continue;
    Serial.printf("  %u) name=%s pin=%d active_low=%d state=%s\n",
                  (unsigned)(i + 1), channels[i].name, (int)channels[i].pin,
                  channels[i].activeLow ? 1 : 0, channels[i].on ? "ON" : "OFF");
  }
}

// ESP-NOW has no channel search, so look up the channel the router is using
static void followRouterChannel() {
  int n = WiFi.scanNetworks();
  int channel = 0;
  for (int i = 0; i < n; i++)
    if (WiFi.SSID(i) == wifiName) { channel = WiFi.channel(i); break; }
  WiFi.scanDelete();
  if (channel) {
    esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    Serial.printf("Using Wi-Fi channel %d (SSID %s)\n", channel, wifiName.c_str());
  } else {
    Serial.printf("Network not found, check WIFI_NAME/SSID (%s, 2.4 GHz only).\n", wifiName.c_str());
  }
  lastHeardMs = millis();
}

static void onReceive(const uint8_t* mac, const uint8_t* data, int len) {
  if (pending || len != sizeof(RemoteMsg)) return;
  memcpy(&cmd, data, sizeof(cmd));
  memcpy(sender, mac, 6);
  pending = true;
}

static void printHelp() {
  Serial.println("Commands:");
  Serial.println("  help");
  Serial.println("  mac");
  Serial.println("  show | list");
  Serial.println("  set wifi <ssid>");
  Serial.println("  set <n> name <id> pin <gpio> low <0|1>   (n=1..8)");
  Serial.println("  save");
  Serial.println("  reset   (clear saved config, use defaults)");
  Serial.println("Example: set 1 name lamp pin 15 low 1");
}

static void handleSerial() {
  static String line;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c != '\n') { if (line.length() < 160) line += c; continue; }

    line.trim();
    if (line.length() == 0) { line = ""; continue; }
    String cmdLine = line;
    line = "";

    if (cmdLine.equalsIgnoreCase("help")) { printHelp(); continue; }
    if (cmdLine.equalsIgnoreCase("mac")) { Serial.println("Slave MAC: " + WiFi.macAddress()); continue; }
    if (cmdLine.equalsIgnoreCase("show") || cmdLine.equalsIgnoreCase("list")) { printConfig(); continue; }
    if (cmdLine.equalsIgnoreCase("save")) { prefs.putBool("init", true); saveConfig(); continue; }
    if (cmdLine.equalsIgnoreCase("reset")) {
      prefs.clear();
      loadDefaults();
      Serial.println("[cfg] reset to defaults (not saved until you run 'save')");
      printConfig();
      continue;
    }

    if (cmdLine.startsWith("set wifi ")) {
      wifiName = cmdLine.substring(9);
      wifiName.trim();
      Serial.printf("[cfg] wifi SSID set to: %s (run 'save')\n", wifiName.c_str());
      continue;
    }

    if (cmdLine.startsWith("set ")) {
      // Minimal parser: set <n> name <id> pin <gpio> low <0|1>
      int idx = cmdLine.substring(4).toInt();
      if (idx < 1 || idx > MAX_CHANNELS) { Serial.println("[cfg] bad index (1..8)"); continue; }
      ensureChannel((uint8_t)idx);
      Channel& ch = channels[idx - 1];

      int nPos = cmdLine.indexOf(" name ");
      int pPos = cmdLine.indexOf(" pin ");
      int lPos = cmdLine.indexOf(" low ");
      if (nPos >= 0) {
        int end = (pPos > nPos) ? pPos : cmdLine.length();
        String name = cmdLine.substring(nPos + 6, end); name.trim();
        name.toLowerCase();
        strlcpy(ch.name, name.c_str(), sizeof(ch.name));
      }
      if (pPos >= 0) {
        int end = (lPos > pPos) ? lPos : cmdLine.length();
        ch.pin = (int8_t)cmdLine.substring(pPos + 5, end).toInt();
      }
      if (lPos >= 0) {
        ch.activeLow = cmdLine.substring(lPos + 5).toInt() != 0;
      }
      ch.used = true;
      Serial.printf("[cfg] channel %d -> name=%s pin=%d active_low=%d (run 'save')\n",
                    idx, ch.name, (int)ch.pin, ch.activeLow ? 1 : 0);
      continue;
    }

    Serial.println("[cfg] unknown command. type 'help'");
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);

  prefs.begin("relaycfg", false);
  loadConfig();

  // Force relays OFF before pins become outputs (important for active-low boards)
  for (uint8_t i = 0; i < channelCount; i++) {
    if (!channels[i].used || channels[i].pin < 0) continue;
    digitalWrite(channels[i].pin, channels[i].activeLow ? HIGH : LOW);
    pinMode(channels[i].pin, OUTPUT);
    setRelay(channels[i], false);
  }
  applyAll();

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  Serial.println("Slave MAC: " + WiFi.macAddress());
  printConfig();
  printHelp();

  followRouterChannel();
  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed."); return; }
  esp_now_register_recv_cb(onReceive);
}

void loop() {
  handleSerial();

  if (pending) {
    cmd.device[sizeof(cmd.device) - 1] = '\0';
    if (cmd.magic == REMOTE_MAGIC && cmd.type == REMOTE_CMD) {
      Channel* ch = findChannel(cmd.device);
      if (ch) {
        lastHeardMs = millis();
        setRelay(*ch, cmd.on != 0);
        Serial.printf("%s (pin %d) -> %s\n", ch->name, (int)ch->pin, ch->on ? "ON" : "OFF");
        if (!esp_now_is_peer_exist(sender)) {
          esp_now_peer_info_t peer = {};
          memcpy(peer.peer_addr, sender, 6);
          peer.ifidx = WIFI_IF_STA;
          esp_now_add_peer(&peer);
        }
        RemoteMsg reply = cmd;
        reply.type = REMOTE_STATE;
        reply.on = ch->on ? 1 : 0;
        esp_now_send(sender, (const uint8_t*)&reply, sizeof(reply));
      } else {
        Serial.printf("Unknown device name: '%s'\n", cmd.device);
      }
    }
    pending = false;
  }

  // Quiet for 5 minutes: the router may have changed channel, so look again
  if (millis() - lastHeardMs > 300000UL) followRouterChannel();
  delay(5);
}
