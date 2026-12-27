// Message format shared by Ruby and every ESP-NOW slave. Keep both copies identical.
#pragma once
#include <stdint.h>

#define REMOTE_MAGIC 0x52554259UL   // "RUBY"
enum RemoteType : uint8_t { REMOTE_CMD = 1, REMOTE_STATE = 2 };

struct __attribute__((packed)) RemoteMsg {
  uint32_t magic;
  uint8_t  type;        // RemoteType
  uint8_t  on;          // 1 = on, 0 = off
  uint16_t seq;         // reply carries the same number as the command
  char     device[16];  // e.g. "relay"
};
