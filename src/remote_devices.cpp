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
static bool espNowReady = false;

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
  espNowReady = true;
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
  loadDefaults();
  bool ok = loadFromFile();
  Serial.println(ok ? "[remote] reloaded /remotes.json" : "[remote] reload failed, using defaults");
  if (espNowReady) registerPeers();
  return ok;
}

// ---------- Serial configuration CLI (no recompile needed to add relays) ----------

static bool saveToFile() {
  JsonDocument doc;
  JsonArray arr = doc["devices"].to<JsonArray>();
  for (int i = 0; i < deviceCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["name"] = devices[i].name;
    o["label"] = devices[i].label;
    o["mac"] = macToString(devices[i].mac);
  }
  File f = LittleFS.open("/remotes.json", "w");
  if (!f) {
    Serial.println("[remote] save failed: could not open /remotes.json");
    return false;
  }
  size_t written = serializeJson(doc, f);
  f.close();
  Serial.printf("[remote] saved %d device(s) to /remotes.json (%u bytes)\n",
                deviceCount, (unsigned)written);
  return written > 0;
}

static bool validName(const String& s) {
  if (s.length() < 1 || s.length() >= (int)sizeof(devices[0].name)) return false;
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s.charAt(i);
    if (!isalnum((unsigned char)c) && c != '_' && c != '-') return false;
  }
  return true;
}

static int splitArgs(const String& line, String out[], int maxArgs) {
  int n = 0;
  bool inTok = false, inQuotes = false;
  for (int i = 0; i < (int)line.length() && n < maxArgs; i++) {
    char c = line.charAt(i);
    if (c == '"') {
      if (!inTok) { out[n++] = ""; inTok = true; }
      inQuotes = !inQuotes;
      continue;
    }
    if (!inQuotes && isspace((unsigned char)c)) { inTok = false; continue; }
    if (!inTok) { out[n++] = ""; inTok = true; }
    out[n - 1] += c;
  }
  return n;
}

static void printRemoteHelp() {
  Serial.println("[remote] Serial commands (no recompile needed):");
  Serial.println("  remote list");
  Serial.println("  remote add <name> <aa:bb:cc:dd:ee:ff> [label]");
  Serial.println("  remote remove <name>");
  Serial.println("  remote save                     (write current registry to /remotes.json)");
  Serial.println("  remote reload                   (re-read /remotes.json)");
  Serial.println("  remote reset                    (delete /remotes.json, restore built-ins)");
}

void remoteHandleSerial(const String& line) {
  String a[5];
  int n = splitArgs(line, a, 5);
  if (n < 2) { printRemoteHelp(); return; }
  String cmd = a[1];
  cmd.toLowerCase();

  if (cmd == "help" || cmd == "?") {
    printRemoteHelp();
  } else if (cmd == "list") {
    Serial.printf("[remote] %d device(s):\n", deviceCount);
    for (int i = 0; i < deviceCount; i++) {
      const char* st = devices[i].state < 0 ? "unknown" : (devices[i].state ? "on" : "off");
      Serial.printf("  %d: %s (%s) mac=%s state=%s\n", i + 1, devices[i].name,
                    devices[i].label, macToString(devices[i].mac).c_str(), st);
    }
  } else if (cmd == "add") {
    if (n < 4 || !validName(a[2])) {
      Serial.println("[remote] Usage: remote add <name> <aa:bb:cc:dd:ee:ff> [label]");
      return;
    }
    uint8_t mac[6];
    if (!parseMac(a[3].c_str(), mac)) {
      Serial.println("[remote] Invalid MAC (use aa:bb:cc:dd:ee:ff)");
      return;
    }
    String label = (n >= 5) ? a[4] : a[2];
    if (label.length() >= sizeof(devices[0].label)) label = label.substring(0, sizeof(devices[0].label) - 1);

    int idx = -1;
    for (int i = 0; i < deviceCount; i++) {
      if (strcasecmp(devices[i].name, a[2].c_str()) == 0) { idx = i; break; }
    }
    bool updated = (idx >= 0);
    if (idx < 0) {
      if (deviceCount >= MAX_REMOTE_DEVICES) {
        Serial.printf("[remote] Full (%d max)\n", MAX_REMOTE_DEVICES);
        return;
      }
      idx = deviceCount++;
      devices[idx] = RemoteDevice{};
    }
    strlcpy(devices[idx].name, a[2].c_str(), sizeof(devices[idx].name));
    strlcpy(devices[idx].label, label.c_str(), sizeof(devices[idx].label));
    memcpy(devices[idx].mac, mac, 6);
    devices[idx].state = -1;
    devices[idx].used = true;

    if (espNowReady) registerPeers();
    Serial.printf("[remote] %s '%s' (%s) mac=%s\n", updated ? "updated" : "added",
                  devices[idx].name, devices[idx].label, macToString(mac).c_str());
    saveToFile();
  } else if (cmd == "remove" || cmd == "del" || cmd == "delete") {
    if (n < 3) { Serial.println("[remote] Usage: remote remove <name>"); return; }
    int idx = -1;
    for (int i = 0; i < deviceCount; i++) {
      if (strcasecmp(devices[i].name, a[2].c_str()) == 0) { idx = i; break; }
    }
    if (idx < 0) {
      Serial.printf("[remote] No device called '%s'\n", a[2].c_str());
      return;
    }
    uint8_t oldMac[6];
    memcpy(oldMac, devices[idx].mac, 6);
    String name = devices[idx].name;
    for (int i = idx; i + 1 < deviceCount; i++) devices[i] = devices[i + 1];
    devices[--deviceCount] = RemoteDevice{};

    // Drop the ESP-NOW peer only if no remaining device uses that MAC.
    bool stillUsed = false;
    for (int i = 0; i < deviceCount; i++)
      if (macEqual(devices[i].mac, oldMac)) { stillUsed = true; break; }
    if (espNowReady && !stillUsed) esp_now_del_peer(oldMac);

    Serial.printf("[remote] removed '%s'\n", name.c_str());
    saveToFile();
  } else if (cmd == "save") {
    saveToFile();
  } else if (cmd == "reload") {
    remoteReload();
  } else if (cmd == "reset") {
    if (LittleFS.exists("/remotes.json")) LittleFS.remove("/remotes.json");
    loadDefaults();
    if (espNowReady) registerPeers();
    Serial.println("[remote] reset to built-in defaults (/remotes.json deleted)");
  } else {
    Serial.printf("[remote] Unknown command '%s'\n", a[1].c_str());
    printRemoteHelp();
  }
}
