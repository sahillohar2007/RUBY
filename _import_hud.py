import zipfile

z = zipfile.ZipFile(r"C:\Users\SAHIL\Desktop\Ruby_DisplayTest.zip")
t = z.read("Ruby_DisplayTest/src/main.cpp").decode("utf-8")
t = t.replace("static constex pr int16_t", "static constexpr int16_t")
cfg = z.read("Ruby_DisplayTest/include/display_config.h")
open(r"C:\Users\SAHIL\Desktop\Ruby\include\display_config.h", "wb").write(cfg)

start = t.find("static void resetDemoState")
touch = t.find("static void handleTouch")
serial = t.find("static void handleSerial")
if start < 0 or touch < 0 or serial < 0:
    raise SystemExit(f"markers {start} {touch} {serial}")
body = t[:start] + t[touch:serial]
idx = body.find("Adafruit_ST7789")
preamble = """#include "display_hud.h"
#include <SPI.h>
#include <math.h>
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

extern int rubyLongTermFactCount();
extern int rubyLongTermFactMax();
extern bool rubyUsesGroqStt();
extern void rubySetGroqStt(bool useGroq);
extern void rubyStopSpeaking();
extern void rubyResetSession();

"""
body = preamble + body[idx:]
path = r"C:\Users\SAHIL\Desktop\Ruby\src\display_hud.cpp"
open(path, "w", encoding="utf-8", newline="\n").write(body)
print("lines", body.count("\n"))
