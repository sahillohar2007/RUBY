// ============================================================================
// color_sequence.cpp
// See color_sequence.h for the design rationale.
// ============================================================================

#include "color_sequence.h"
#include "rgb_led.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

struct SeqRuntimeState {
  bool active = false;
  SeqStep steps[MAX_SEQ_STEPS];
  int stepCount = 0;
  int currentStep = 0;
  unsigned long stepStartedAt = 0;
};

static SeqRuntimeState seq;
static SemaphoreHandle_t seqMutex = NULL;
static TaskHandle_t seqTaskHandle = NULL;

void startColorSequence(const SeqStep* steps, int stepCount) {
  if (stepCount <= 0) return;
  if (stepCount > MAX_SEQ_STEPS) stepCount = MAX_SEQ_STEPS;

  xSemaphoreTake(seqMutex, portMAX_DELAY);
  for (int i = 0; i < stepCount; i++) seq.steps[i] = steps[i];
  seq.stepCount = stepCount;
  seq.currentStep = 0;
  seq.stepStartedAt = millis();
  seq.active = true;
  xSemaphoreGive(seqMutex);

  // Show the first step immediately rather than waiting for the task's next
  // poll — otherwise there's up to a 10ms visible delay before anything happens.
  rgbSetColor(steps[0].r, steps[0].g, steps[0].b);

  Serial.printf("Color sequence started, %d step(s), looping continuously\n", stepCount);
}

void stopColorSequence() {
  xSemaphoreTake(seqMutex, portMAX_DELAY);
  bool wasActive = seq.active;
  seq.active = false;
  xSemaphoreGive(seqMutex);
  if (wasActive) Serial.println("Color sequence stopped");
}

bool isColorSequenceActive() {
  xSemaphoreTake(seqMutex, portMAX_DELAY);
  bool a = seq.active;
  xSemaphoreGive(seqMutex);
  return a;
}

static void seqTaskFunc(void* param) {
  for (;;) {
    unsigned long now = millis();
    xSemaphoreTake(seqMutex, portMAX_DELAY);
    if (seq.active && seq.stepCount > 0) {
      unsigned long stepDuration = seq.steps[seq.currentStep].durationMs;
      if (now - seq.stepStartedAt >= stepDuration) {
        seq.currentStep = (seq.currentStep + 1) % seq.stepCount;   // loop forever
        seq.stepStartedAt = now;
        SeqStep next = seq.steps[seq.currentStep];
        xSemaphoreGive(seqMutex);
        rgbSetColor(next.r, next.g, next.b);   // applies + remembers, same as a manual "color" command
        xSemaphoreTake(seqMutex, portMAX_DELAY);
      }
    }
    xSemaphoreGive(seqMutex);
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void colorSequenceInit() {
  seqMutex = xSemaphoreCreateMutex();
  xTaskCreatePinnedToCore(seqTaskFunc, "seqTask", 4096, NULL, 1, &seqTaskHandle, 0);
}
