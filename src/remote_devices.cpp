#include "remote_devices.h"
#include "remote_protocol.h"
#include <WiFi.h>
#include <esp_now.h>

struct RemoteDevice {
  const char* name;
  uint8_t mac[6];     // printed by the slave on its serial monitor at boot
  int8_t state;       // -1 unknown, 0 off, 1 on
};

static RemoteDevice devices[] = {
  { "relay", { 0xb0, 0xcb, 0xd8, 0xe2, 0x22, 0xa4 }, -1 },   // <-- put the slave's MAC here
};
static const int DEVICE_COUNT = sizeof(devices) / sizeof(devices[0]);

static volatile bool gotReply = false;
static volatile uint16_t waitingSeq = 0;
static volatile uint8_t replyOn = 0;

static void onReceive(const uint8_t* mac, const uint8_t* data, int len) {
  if (len != sizeof(RemoteMsg)) return;
  RemoteMsg m;
  memcpy(&m, data, sizeof(m));
  if (m.magic != REMOTE_MAGIC || m.type != REMOTE_STATE || m.seq != waitingSeq) return;
  replyOn = m.on;
  gotReply = true;
}

void remoteBegin() {
  WiFi.setSleep(false);   // modem sleep can make Ruby miss replies
  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW init failed."); return; }
  esp_now_register_recv_cb(onReceive);
  for (int i = 0; i < DEVICE_COUNT; i++) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, devices[i].mac, 6);
    peer.channel = 0;              // 0 = same channel as the router
    peer.ifidx = WIFI_IF_STA;
    if (esp_now_add_peer(&peer) != ESP_OK) Serial.printf("Could not add %s\n", devices[i].name);
  }
  Serial.printf("ESP-NOW ready on Wi-Fi channel %d\n", WiFi.channel());
}

static bool sendCommand(RemoteDevice& d, bool on) {
  static uint16_t seq = 0;
  RemoteMsg m = {};
  m.magic = REMOTE_MAGIC;
  m.type = REMOTE_CMD;
  m.on = on;
  m.seq = ++seq;
  strlcpy(m.device, d.name, sizeof(m.device));
  waitingSeq = m.seq;
  gotReply = false;

  for (int attempt = 1; attempt <= 3; attempt++) {
    esp_now_send(d.mac, (const uint8_t*)&m, sizeof(m));
    unsigned long start = millis();
    while (millis() - start < 300) {
      if (gotReply) { d.state = replyOn; return replyOn == (on ? 1 : 0); }
      delay(5);
    }
    Serial.printf("No reply from %s (try %d)\n", d.name, attempt);
  }
  d.state = -1;
  return false;
}

bool remoteSet(const String& name, bool on, String& detail) {
  String known = "";
  for (int i = 0; i < DEVICE_COUNT; i++) {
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
  for (int i = 0; i < DEVICE_COUNT; i++)
    if (name.equalsIgnoreCase(devices[i].name)) return devices[i].state;
  return -1;
}

String remoteAllOff() {
  String failed = "";
  for (int i = 0; i < DEVICE_COUNT; i++)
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
    for (int k = 0; k < DEVICE_COUNT; k++)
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
  String p = "REMOTE DEVICES are on separate boards. Switch them only with <<REMOTE:name|on>> or "
             "<<REMOTE:name|off>>, never with GPIO tags. Available:\n";
  for (int i = 0; i < DEVICE_COUNT; i++) {
    const char* st = devices[i].state < 0 ? "unknown" : (devices[i].state ? "on" : "off");
    p += String("- ") + devices[i].name + " (last known state: " + st + ")\n";
  }
  return p;
}