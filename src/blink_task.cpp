// ============================================================================
// blink_task.cpp
// See blink_task.h for the design rationale.
// ============================================================================

#include "blink_task.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define MAX_BLINKERS 4

struct BlinkState {
  bool active = false;
  int pin = -1;
  unsigned long intervalMs = 500;
  bool ledOn = false;
  unsigned long lastToggle = 0;
  PinStateSetter setter = nullptr;   // how to actually toggle this pin — supplied by the caller
};
static BlinkState blinkers[MAX_BLINKERS];
static SemaphoreHandle_t blinkMutex = NULL;
static TaskHandle_t blinkTaskHandle = NULL;

void startBlink(int pin, unsigned long intervalMs, PinStateSetter setter) {
  if (setter == nullptr) {
    Serial.printf("startBlink(%d): no setter provided, refusing\n", pin);
    return;
  }

  xSemaphoreTake(blinkMutex, portMAX_DELAY);
  int slot = -1;
  for (int i = 0; i < MAX_BLINKERS; i++) {
    if (blinkers[i].active && blinkers[i].pin == pin) { slot = i; break; }   // reuse existing slot for this pin
  }
  if (slot == -1) {
    for (int i = 0; i < MAX_BLINKERS; i++) {
      if (!blinkers[i].active) { slot = i; break; }
    }
  }
  if (slot == -1) {
    Serial.println("No free blink slots (max 4 concurrent) — stop one first");
    xSemaphoreGive(blinkMutex);
    return;
  }

  blinkers[slot].active = true;
  blinkers[slot].pin = pin;
  blinkers[slot].intervalMs = (intervalMs > 0) ? intervalMs : 500;
  blinkers[slot].ledOn = false;
  blinkers[slot].lastToggle = millis();
  blinkers[slot].setter = setter;
  Serial.printf("Blink started on pin %d, interval %lums (core0 task)\n", pin, blinkers[slot].intervalMs);
  xSemaphoreGive(blinkMutex);

  setter(pin, false);   // start from a known OFF state
}

void stopBlink(int pin) {
  bool stopAll = (pin == 0);   // pin 0 is the documented "stop all" sentinel

  xSemaphoreTake(blinkMutex, portMAX_DELAY);
  for (int i = 0; i < MAX_BLINKERS; i++) {
    if (blinkers[i].active && (stopAll || blinkers[i].pin == pin)) {
      int p = blinkers[i].pin;
      PinStateSetter s = blinkers[i].setter;
      blinkers[i].active = false;
      xSemaphoreGive(blinkMutex);
      if (s) s(p, false);   // leave it off, not mid-blink
      Serial.printf("Blink stopped on pin %d\n", p);
      xSemaphoreTake(blinkMutex, portMAX_DELAY);
    }
  }
  xSemaphoreGive(blinkMutex);
}

static void blinkTaskFunc(void* param) {
  for (;;) {
    unsigned long now = millis();
    xSemaphoreTake(blinkMutex, portMAX_DELAY);
    for (int i = 0; i < MAX_BLINKERS; i++) {
      if (!blinkers[i].active) continue;
      if (now - blinkers[i].lastToggle >= blinkers[i].intervalMs) {
        blinkers[i].lastToggle = now;
        blinkers[i].ledOn = !blinkers[i].ledOn;
        int pin = blinkers[i].pin;
        bool on = blinkers[i].ledOn;
        PinStateSetter s = blinkers[i].setter;
        xSemaphoreGive(blinkMutex);
        if (s) s(pin, on);
        xSemaphoreTake(blinkMutex, portMAX_DELAY);
      }
    }
    xSemaphoreGive(blinkMutex);
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void blinkTaskInit() {
  blinkMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(blinkTaskFunc, "blinkTask", 4096, NULL, 1, &blinkTaskHandle, 0);
}
