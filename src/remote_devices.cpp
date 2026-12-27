#include "remote_devices.h"
#include "remote_protocol.h"
#include <WiFi.h>
#include <esp_now.h>
#include <LittleFS.h>
#include <ArduinoJson.h>

struct RemoteDevice {
  char name[16];
  char label[20];
  uint8_t mac[6];     // printed by the slave on its serial monitor at boot
  int8_t state;       // -1 unknown, 0 off, 1 on
  bool used;
};

static constexpr int MAX_REMOTE_DEVICES = 8;
static RemoteDevice devices[MAX_REMOTE_DEVICES];
static int deviceCount = 0;

static volatile bool gotReply = false;
static volatile uint16_t waitingSeq = 0;
static volatile uint8_t replyOn = 0;

static bool macEqual(const uint8_t* a, const uint8_t* b) {
  return memcmp(a, b, 6) == 0;
}

static bool parseMac(const char* s, uint8_t out[6]) {
  if (!s) return false;
  unsigned int b[6] = {};
  if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6 &&
      sscanf(s, "%x-%x-%x-%x-%x-%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
    return false;
  }
  for (int i = 0; i < 6; i++) out[i] = (uint8_t)b[i];
  return true;
}

static String macToString(const uint8_t mac[6]) {
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}

static void clearDevices() {
  for (auto& d : devices) d = RemoteDevice{};
  deviceCount = 0;
}

static void addDevice(const char* name, const char* label, const uint8_t mac[6]) {
  if (deviceCount >= MAX_REMOTE_DEVICES || !name || !name[0]) return;
  // avoid duplicate names
  for (int i = 0; i < deviceCount; i++) {
    if (strcasecmp(devices[i].name, name) == 0) return;
  }
  RemoteDevice& d = devices[deviceCount++];
  d = RemoteDevice{};
  strlcpy(d.name, name, sizeof(d.name));
  strlcpy(d.label, (label && label[0]) ? label : name, sizeof(d.label));
  memcpy(d.mac, mac, 6);
  d.state = -1;
  d.used = true;
}

static void loadDefaults() {
  clearDevices();
  // Default matches your current setup: 1 ESP32 slave board, 2 relay channels.
  const uint8_t slaveMac[6] = { 0xB0, 0xCB, 0xD8, 0xE2, 0x22, 0xA4 };
  addDevice("lamp", "Desk Lamp", slaveMac);
  addDevice("charger", "Charger", slaveMac);
}

static bool loadFromFile() {
  if (!LittleFS.exists("/remotes.json")) return false;
  File f = LittleFS.open("/remotes.json", "r");
  if (!f) return false;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    Serial.printf("[remote] remotes.json parse failed: %s\n", err.c_str());
    return false;
  }

  JsonArray arr = doc["devices"].is<JsonArray>() ? doc["devices"].as<JsonArray>()
                    : (doc.is<JsonArray>() ? doc.as<JsonArray>() : JsonArray());
  if (arr.isNull() || arr.size() == 0) return false;

  clearDevices();
  for (JsonVariant v : arr) {
    const char* name = v["name"] | "";
    const char* label = v["label"] | name;
    const char* macStr = v["mac"] | "";
    uint8_t mac[6];
    if (!name[0] || !parseMac(macStr, mac)) {
      Serial.printf("[remote] skipping invalid device entry (name/mac)\n");
      continue;
    }
    addDevice(name, label, mac);
    if (deviceCount >= MAX_REMOTE_DEVICES) break;
  }
  return deviceCount > 0;
}

static void registerPeers() {
  int peers = 0;
  for (int i = 0; i < deviceCount; i++) {
    // dedupe by MAC (one board can expose multiple named channels)
    bool already = false;
    for (int j = 0; j < i; j++) {
      if (macEqual(devices[i].mac, devices[j].mac)) { already = true; break; }
    }
    if (already) continue;

    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, devices[i].mac, 6);
    peer.channel = 0;              // 0 = same channel as the router
    peer.ifidx = WIFI_IF_STA;
    esp_err_t res = esp_now_add_peer(&peer);
    if (res == ESP_OK || res == ESP_ERR_ESPNOW_EXIST) {
      peers++;
    } else {
      Serial.printf("[remote] Could not add peer %s (%s)\n",
                    devices[i].name, macToString(devices[i].mac).c_str());
    }
  }
  Serial.printf("[remote] %d device(s), %d peer(s), Wi-Fi channel %d\n",
                deviceCount, peers, WiFi.channel());
  for (int i = 0; i < deviceCount; i++) {
    Serial.printf("  - %s (%s) mac=%s\n", devices[i].name, devices[i].label,
                  macToString(devices[i].mac).c_str());
  }
}

static void onReceive(const uint8_t* mac, const uint8_t* data, int len) {
  if (len != sizeof(RemoteMsg)) return;
  RemoteMsg m;
  memcpy(&m, data, sizeof(m));
  if (m.magic != REMOTE_MAGIC || m.type != REMOTE_STATE || m.seq != waitingSeq) return;
  replyOn = m.on;
  gotReply = true;
}

void remoteBegin() {
  loadDefaults();
  if (loadFromFile()) {
    Serial.println("[remote] loaded /remotes.json");
  } else {
    Serial.println("[remote] using built-in defaults (no /remotes.json)");
  }

  WiFi.setSleep(false);   // modem sleep can make Ruby miss replies
  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed."); return; }
  esp_now_register_recv_cb(onReceive);
  registerPeers();
}

static bool sendCommand(RemoteDevice& d, bool on) {
  static uint16_t seq = 0;
  RemoteMsg m = {};
  m.magic = REMOTE_MAGIC;
  m.type = REMOTE_CMD;
  m.on = on ? 1 : 0;
  m.seq = ++seq;
  strlcpy(m.device, d.name, sizeof(m.device));
  waitingSeq = m.seq;
  gotReply = false;

  for (int attempt = 1; attempt <= 3; attempt++) {
    esp_now_send(d.mac, (const uint8_t*)&m, sizeof(m));
    unsigned long start = millis();
    while (millis() - start < 300) {
      if (gotReply) { d.state = replyOn ? 1 : 0; return d.state == (on ? 1 : 0); }
      delay(5);
    }
    Serial.printf("[remote] No reply from %s (try %d)\n", d.name, attempt);
  }
  d.state = -1;
  return false;
}

bool remoteSet(const String& name, bool on, String& detail) {
  String known = "";
  for (int i = 0; i < deviceCount; i++) {
    known += (i ? ", " : "") + String(devices[i].name);
    if (!name.equalsIgnoreCase(devices[i].name)) continue;
    bool ok = sendCommand(devices[i], on);
    if (ok) detail = "confirmed by the device";
    else if (devices[i].state >= 0) detail = "the device replied but is still in the opposite state";
    else detail = "no reply from the device after 3 tries";
    return ok;
  }
  detail = "there is no device called '" + name + "'; known devices: " + known;
  return false;
}

int remoteState(const String& name) {
  for (int i = 0; i < deviceCount; i++)
    if (name.equalsIgnoreCase(devices[i].name)) return devices[i].state;
  return -1;
}

String remoteAllOff() {
  String failed = "";
  for (int i = 0; i < deviceCount; i++)
    if (devices[i].state != 0 && !sendCommand(devices[i], false)) failed = devices[i].name;
  return failed;
}

String remoteProcessTags(const String& in) {
  String out = "", failed = "";
  int i = 0;
  while (i < (int)in.length()) {
    int s = in.indexOf("<<REMOTE:", i);
    int e = s < 0 ? -1 : in.indexOf(">>", s);
    if (e < 0) { out += in.substring(i); break; }
    out += in.substring(i, s);
    String body = in.substring(s + 9, e);
    i = e + 2;
    int bar = body.indexOf('|');
    String name = body.substring(0, bar);
    String value = body.substring(bar + 1);
    name.trim(); value.trim();
    bool done = false;
    for (int k = 0; k < deviceCount; k++)
      if (bar > 0 && name.equalsIgnoreCase(devices[k].name) && (value == "on" || value == "off"))
        done = sendCommand(devices[k], value == "on");
    if (!done) failed = name;
  }
  out.trim();
  // Never let Ruby claim success when the slave did not confirm
  if (failed.length()) out = "Sorry, the " + failed + " did not respond.";
  return out;
}

String remotePromptText() {
  String p = "REMOTE DEVICES (ESP-NOW). Switch them only with <<REMOTE:name|on>> or "
             "<<REMOTE:name|off>>, never with GPIO tags. Use the exact device name. Available:\n";
  for (int i = 0; i < deviceCount; i++) {
    const char* st = devices[i].state < 0 ? "unknown" : (devices[i].state ? "on" : "off");
    p += String("- ") + devices[i].name + " (" + devices[i].label + ", last known state: " + st + ")\n";
  }
  p += "If the user asks to turn on/off a remote device by name, use the matching REMOTE tag.\n";
  return p;
}

int remoteCount() { return deviceCount; }
const char* remoteName(int index) { return (index >= 0 && index < deviceCount) ? devices[index].name : ""; }
const char* remoteLabel(int index) { return (index >= 0 && index < deviceCount) ? devices[index].label : ""; }
int remoteStateByIndex(int index) { return (index >= 0 && index < deviceCount) ? devices[index].state : -1; }

bool remoteReload() {
  // Reload config only (peers already added; existing peers remain). Safe to call before remoteBegin? no.
  loadDefaults();
  bool ok = loadFromFile();
  Serial.println(ok ? "[remote] reloaded /remotes.json" : "[remote] reload failed, using defaults");
  return ok;
}
