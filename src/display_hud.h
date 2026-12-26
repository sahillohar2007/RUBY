#pragma once

#include "display_config.h"

void displayHudBegin();
void displayHudTick();
void displayHudSetState(RubyState state);
void displayHudSetTranscript(const String& user, const String& ruby);
void displayHudSetWakeScore(float score);
void displayHudSetTiming(uint16_t sttMs, uint16_t llmMs);
bool displayHudTakeTalkRequest();
bool displayHudTakeStopRequest();
bool displayHudTakeResetRequest();
