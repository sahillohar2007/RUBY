#include "scenes.h"
#include "remote_devices.h"
#include "rgb_led.h"
#include "blink_task.h"
#include "color_sequence.h"

// Done in code, not by the LLM, so "turn off everything" cannot miss a device.
static String allOff() {
  stopBlink(0);              // stop every blinking pin
  stopColorSequence();
  rgbSetOnState(false);      // onboard LED
  return remoteAllOff();     // relay and any other remote device
}

bool scenesAllOff(String& detail) {
  String failed = allOff();
  detail = failed.length() ? String("the ") + failed + " did not respond, so it may still be on"
                           : String("onboard LED and remote devices are off");
  return failed.length() == 0;
}

String scenesProcessTags(const String& in) {
  if (in.indexOf("<<ALL_OFF>>") < 0) return in;
  String out = in;
  out.replace("<<ALL_OFF>>", "");
  out.trim();
  String failed = allOff();
  if (failed.length()) out = "Sorry, the " + failed + " did not respond, so it may still be on.";
  return out;
}

String scenesPromptText() {
  return "TURN EVERYTHING OFF: when the user asks to turn off everything, all devices or all lights, include only "
         "<<ALL_OFF>> plus one short confirmation. It switches off the onboard LED and every remote device, so do "
         "not add separate GPIO or REMOTE tags for it. If they name specific devices, use the normal tags instead.\n";
}