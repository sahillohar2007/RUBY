# Ruby ESP32-S3 Voice Assistant — PlatformIO

This project is a PlatformIO conversion of the uploaded Arduino sketch for an ESP32-S3 voice assistant using an INMP441 microphone, MAX98357A I2S speaker amplifier, push-to-talk button, onboard WS2812 RGB LED, and servo output.

## Hardware profile

The default environment targets an ESP32-S3 board with **OPI PSRAM**, because the firmware allocates the recording buffer and streamed TTS buffer with `ps_malloc()`. The default registry board profile is `freenove_esp32_s3_wroom`, which describes an 8 MB flash / 8 MB PSRAM ESP32-S3 WROOM configuration. If the physical board is a different ESP32-S3 PSRAM module, select or add the matching PlatformIO board definition before flashing.

| Function | GPIO | Notes |
|---|---:|---|
| INMP441 WS / LRCLK | 4 | I2S microphone, I2S0 |
| INMP441 SCK / BCLK | 5 | I2S microphone, I2S0 |
| INMP441 SD | 6 | I2S microphone, I2S0 |
| MAX98357A BCLK | 15 | I2S speaker, I2S1 |
| MAX98357A LRC | 16 | I2S speaker, I2S1 |
| MAX98357A DIN | 17 | I2S speaker, I2S1 |
| Push-to-talk button | 9 | Button connects GPIO9 to GND; internal pull-up enabled |
| Listening indicator LED | 14 | Firmware-only indicator (reserved) |
| Onboard RGB LED | 48 | One WS2812 pixel |
| Default servo pin | 18 | Servo component fallback pin; GPIO 11 is TFT MOSI |
| TFT SPI | 10, 11, 12, 21, 47 | ST7789 CS, MOSI, SCK, D/C, reset |
| Touch controller | 13, 38, 39 | Shared SPI MISO, XPT2046 CS, active-low IRQ |
| TFT backlight | 7 | PWM output |

## Credentials

Copy `include/secrets.h.example` to `include/secrets.h` and set the Wi-Fi, Sarvam, Groq, and Tavily credentials (plus optional `GROQ_API_KEY_2` and `GEMINI_API_KEY` for LLM failover). `include/secrets.h` is ignored by Git. The distributed project contains only empty placeholders and does not include the credentials from the uploaded source.

## Build and upload

Install PlatformIO, configure `include/secrets.h`, connect the board, and run:

```bash
pio run
pio run -t upload
pio device monitor
```

The successful validation build used:

```bash
pio run -e esp32-s3-psram
```

The resulting firmware compiled successfully with approximately 50% of the available application flash and 21% of internal SRAM used. These figures are compile-time image statistics; they do not replace runtime validation on the actual board and peripherals.

## Refactoring changes

The Arduino `.ino` entrypoint is now `src/main.cpp`, and every uploaded component is a normal PlatformIO translation unit under `src/`. `platformio.ini` declares the ESP32-S3 platform, Arduino framework, and all external libraries explicitly, so dependencies are reproducible rather than dependent on the Arduino IDE Library Manager.

The copied credential header was replaced by an empty local placeholder and a safe example template. The build also received the explicit `playWav()` forward declaration required when an Arduino sketch is compiled as standard C++, rather than relying on Arduino IDE auto-generated prototypes.

The GPIO PWM and tone implementation now uses the legacy ESP32 LEDC channel API exposed by the selected Arduino-ESP32 framework. A small per-pin channel table prevents PWM and tone operations from incorrectly passing a GPIO number where the framework expects a channel number.

The original component separation is preserved: hardware registration, GPIO dispatch, RGB state, servo control, blink scheduling, color sequencing, and motor math remain isolated in their respective modules. The two FreeRTOS visual-effect tasks remain pinned to Core 0, while the voice/network loop stays in the main Arduino task.

## Additional features

- **Wake word & barge-in:** On-device Edge Impulse keyword spotting (`"ruby"`) with energy-based VAD command capture, 15 s follow-up window, and streaming TTS playback (`WavStreamPlayer`) with barge-in.
- **STT/LLM routing:** Groq `whisper-large-v3-turbo` STT primary with Sarvam `saaras:v4` transliteration fallback, deterministic routing (device / Tavily web search / goal / status / stop), and role-based LLM failover (`Converser`, `Planner`, `Reviewer`, `Proactive`) in `src/groq_client.cpp`. Note that Groq Whisper returns text without a language code, so `detectedLanguageCode` defaults to `en-IN` unless Sarvam STT is active.
- **Autonomous goals & proactive mode:** Persistent goals in `/tasks.json` (`src/agent_tasks.cpp`), reminders/routines/quiet hours in `/reminders.json` (`src/proactive.cpp`), and closed-loop action verification/retry in `src/agent.cpp`.
- **ESP-NOW remote devices & scenes:** Remote device control (`relay` configured in `src/remote_devices.cpp`) with retries/ACK and the `<<ALL_OFF>>` scene (`src/scenes.cpp`).
- **Touchscreen HUD:** The 240x320 ST7789/XPT2046 display provides Home, Chat, Devices, Reminders, and System views. It reads live assistant, network, memory, reminder, goal, LED, relay, and servo state; supported touch controls operate the corresponding Ruby features.

## Conversation memory

Ruby has two separate kinds of memory:

| Memory | Storage | Lifetime | Limit |
|---|---|---|---|
| Short-term context | RAM (`memTurns`) | Until reset or 5 minutes of silence | Last 6 question/answer pairs, 2000 characters total |
| Long-term facts | LittleFS file `/memory.json` | Survives reboots | 30 facts, 120 characters each |

Short-term memory replays the most recent exchanges with each Groq request so follow-up questions stay on topic. It is cleared automatically after five minutes of inactivity, and the system prompt tells the model that older messages are context only, so it must not repeat old hardware action tags unless the latest user message asks again.

Long-term memory stores short personal facts such as a name, preferences, or daily routine. The model saves them by emitting `<<REMEMBER:short fact>>` in its reply; Ruby writes the file, strips the tag before speech and hardware dispatch, and confirms the change briefly. Other tags such as `<<GPIO:...>>` are left untouched. You can also say things like "remember that I like tea", "forget that", or "forget everything" — these produce `<<FORGET:keyword>>` and `<<FORGET_ALL>>` tags internally. Asked "what do you remember?", Ruby reads the saved facts aloud. The prompt forbids saving passwords, API keys, card numbers, or other secrets.

Short-term resets are only triggered by "new conversation", "start over", or "forget this conversation". The other forget wordings are deliberately handled by long-term memory instead.

On first boot, `LittleFS.begin(true)` formats the filesystem if it cannot be mounted; saved facts will be empty until Ruby stores one. Serial output reports how many facts were loaded at startup and whenever memory is updated.

## Important runtime checks

Before flashing, verify that the physical board really has PSRAM and that the selected board definition matches its flash/PSRAM wiring. Verify the listed GPIO assignments against the assembled hardware, especially GPIO 9, GPIO 48, and the I2S pins. Check that the partition table includes a LittleFS partition so long-term facts can be saved; if the mount fails, `ltmLoad()` logs the problem and the device continues without saved facts. The firmware still uses the legacy `driver/i2s.h` API and should therefore be tested on the selected Arduino-ESP32 version with the actual microphone and amplifier connected.

The display pin mapping in `include/display_config.h` is reserved from voice-driven GPIO actions. The default servo pin is GPIO 18 to avoid the display's MOSI connection on GPIO 11.

The TFT backlight uses LEDC timer 3. GPIO PWM/tone uses the two channels on timer 2, so up to two GPIO pins may use PWM/tone at a time and must share one frequency; excess or conflicting requests are reported instead of being allowed to alter the display backlight.
