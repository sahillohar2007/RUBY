// ============================================================================
// ESP32-S3 Voice Assistant
// Mic (INMP441) --I2S--> Sarvam STT --> Groq LLM --> Sarvam TTS --I2S--> Speaker (MAX98357A)
//
// Flow: hold button (GPIO9) to talk, release to send.
// Push-to-talk (instead of a fixed 5s loop) is the #1 credit-saver here:
// you only pay Sarvam for audio you actually spoke, and nothing runs
// while you're not holding the button.
//
// Latency instrumentation: each stage (STT / Groq / TTS) is timed with millis()
// and printed to Serial so you can see where time is actually going.
//
// REQUIRED LIBRARIES (Library Manager):
//   - "ArduinoJson" by Benoit Blanchon (v7.x)
//   - "Adafruit NeoPixel"      (onboard WS2812 RGB LED on pin 48)
//   - "ESP32Servo"             (servo/ESC control)
//   - "Adafruit SSD1306"       (OLED display)
//   - "Adafruit GFX Library"   (OLED text rendering)
//   - "Adafruit BusIO"         (auto-installed as a dependency of the above two)
//
// Hardware control is a component registry, not one big file:
//   hardware_registry.h/.cpp  - reserved pins, registration table, tag dispatch
//   gpio_plain.h/.cpp         - plain GPIO pins (write/pulse/blink/pwm/tone/read)
//   rgb_led.h/.cpp            - onboard WS2812 (pin 48), remembers its own color
//   blink_task.h/.cpp         - generic Core-0 continuous-blink engine (single color/state)
//   color_sequence.h/.cpp     - Core-0 continuous color-SEQUENCE engine (list of colors,
//                                each with its own duration, looping forever)
//   servo_component.h/.cpp    - servo attach/write/detach, remembers last angle,
//                                defaults to DEFAULT_SERVO_PIN when the user omits a pin
//   oled_component.h/.cpp     - SSD1306 text display
//   motor_math.h/.cpp         - PID + motor-mixing helpers (not tag-driven)
// See hardware_registry.h for how to add a new peripheral.
// ============================================================================

#include <WiFi.h>
#include <HTTPClient.h>
#include <driver/i2s.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Stream.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "secrets.h"
#include "hardware_registry.h"
#include "proactive.h"
#include "remote_devices.h"
#include "scenes.h"
#include "rgb_led.h"   // for rgbGetStatusText() — lets the LLM answer "what color is it" from live state
#include <lordSahil-project-1_inferencing.h>
#include <time.h>
// WavStreamPlayer receives de-chunked Sarvam WAV bytes, validates the WAV
// header, and places converted stereo PCM into a FreeRTOS byte ring buffer.
// A separate task drains that ring buffer into I2S. This keeps network reads
// and I2S DMA pacing independent, preventing the DMA from replaying a block
// while the HTTP callback is waiting for the next network packet.
class WavStreamPlayer : public Stream {
public:
  static constexpr size_t HEADER_BUF_SIZE = 512;
  static constexpr size_t IO_CHUNK = 128;
  static constexpr size_t RING_BYTES = 64 * 1024;      // was 32 * 1024 — ~1s more jitter headroom
  static constexpr size_t PRIME_BYTES = 8 * 1024;      // ~250ms cushion buffered before playback starts

  i2s_port_t i2sPort;
  uint32_t requestedSampleRate;
  uint32_t sampleRate;
  uint32_t configuredSampleRate;
  uint8_t headerBuf[HEADER_BUF_SIZE];
  size_t headerLen = 0;
  bool headerDone = false;
  volatile bool aborted = false;
  bool validFormat = false;
  bool hasOddByte = false;
  uint8_t oddByte = 0;
  size_t pcmBytesQueued = 0;
  int16_t lastSample = 0;   // most recent real PCM sample, for the tail fade-out
  uint32_t dataChunkSize = 0;      // declared size of the WAV "data" chunk, 0 = unknown/streaming
  size_t pcmBytesConsumed = 0;     // raw input bytes fed toward that declared size so far
  int16_t stereoChunk[IO_CHUNK * 2];
  RingbufHandle_t audioRing = nullptr;
  TaskHandle_t audioTask = nullptr;
  volatile bool producerFinished = false;
  volatile bool consumerFinished = false;
  volatile bool primed = false;
  unsigned long starvedSinceMs = 0;   // 0 = not currently starved; set on first empty poll
  volatile uint32_t silenceInjects = 0;

  WavStreamPlayer(i2s_port_t port, uint32_t reqRate)
    : i2sPort(port), requestedSampleRate(reqRate), sampleRate(reqRate), configuredSampleRate(reqRate) {
    audioRing = xRingbufferCreate(RING_BYTES, RINGBUF_TYPE_BYTEBUF);
    // Priority lowered 3 -> 2 so this task can't hold core 1 hostage from
    // the network-reading loop() task for as long during Wi-Fi contention.
    if (!audioRing || xTaskCreatePinnedToCore(audioTaskThunk, "tts_i2s", 4096, this, 2,
                                               &audioTask, 1) != pdPASS) {
      Serial.println("Failed to create TTS audio ring/task.");
      aborted = true;
    }
  }

  ~WavStreamPlayer() { stopAudioTask(); }

  size_t write(uint8_t b) override { return write(&b, 1); }

  size_t write(const uint8_t* data, size_t size) override {
    if (aborted || size == 0) return aborted ? 0 : size;
    size_t offset = 0;
    if (!headerDone) {
      size_t room = HEADER_BUF_SIZE - headerLen;
      size_t toCopy = min(room, size);
      memcpy(headerBuf + headerLen, data, toCopy);
      headerLen += toCopy;
      offset = toCopy;
      size_t dataStart = 0;
      uint32_t dataSize = 0;
      bool needsMore = false;
      if (tryParseWavHeader(headerBuf, headerLen, sampleRate, dataStart, dataSize, validFormat, needsMore)) {
        headerDone = true;
        dataChunkSize = dataSize;
        if (!validFormat) {
          Serial.println("Unsupported WAV format; expected PCM, 16-bit mono audio.");
          aborted = true;
          return 0;
        }
        if (sampleRate != configuredSampleRate) {
          Serial.printf("WAV sample rate is %u, reconfiguring I2S (was %u)...\n", sampleRate, configuredSampleRate);
          if (i2s_set_sample_rates(i2sPort, sampleRate) != ESP_OK) {
            Serial.println("Failed to reconfigure I2S sample rate.");
            aborted = true;
            return 0;
          }
          configuredSampleRate = sampleRate;
        }
        Serial.println("WAV header parsed; streaming through audio ring buffer...");
        feedPcm(headerBuf + dataStart, headerLen - dataStart);
      } else if (!needsMore || headerLen >= HEADER_BUF_SIZE) {
        Serial.println("Invalid or oversized WAV header; aborting TTS playback.");
        aborted = true;
        return 0;
      }
    }
    if (headerDone && !aborted && offset < size) feedPcm(data + offset, size - offset);
    return aborted ? 0 : size;
  }

  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}

  static bool tryParseWavHeader(uint8_t* buf, size_t len, uint32_t& rateOut,
                                size_t& dataStartOut, uint32_t& dataSizeOut,
                                bool& formatOk, bool& needsMore) {
    formatOk = false;
    needsMore = true;
    if (len < 12) return false;
    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
      needsMore = false;
      return false;
    }
    size_t offset = 12;
    bool sawFmt = false;
    while (offset + 8 <= len) {
      uint32_t chunkSize = 0;
      memcpy(&chunkSize, buf + offset + 4, 4);
      size_t chunkDataStart = offset + 8;
      if (memcmp(buf + offset, "data", 4) == 0) {
        if (!sawFmt) { needsMore = false; return false; }
        dataStartOut = chunkDataStart;
        dataSizeOut = chunkSize;
        needsMore = false;
        return true;
      }
      if (chunkSize > HEADER_BUF_SIZE || chunkDataStart > HEADER_BUF_SIZE - chunkSize) {
        needsMore = false;
        return false;
      }
      if (chunkDataStart + chunkSize > len) return false;
      if (memcmp(buf + offset, "fmt ", 4) == 0) {
        if (chunkSize < 16) { needsMore = false; return false; }
        uint16_t audioFormat = 0, channels = 0, bitsPerSample = 0;
        memcpy(&audioFormat, buf + chunkDataStart, 2);
        memcpy(&channels, buf + chunkDataStart + 2, 2);
        memcpy(&rateOut, buf + chunkDataStart + 4, 4);
        memcpy(&bitsPerSample, buf + chunkDataStart + 14, 2);
        sawFmt = true;
        formatOk = (audioFormat == 1 && channels == 1 && bitsPerSample == 16 && rateOut > 0);
      }
      offset = chunkDataStart + chunkSize + (chunkSize & 1U);
      if (offset > len) return false;
    }
    return false;
  }

  // Tracks the WAV "data" chunk's declared size purely for diagnostics
  // (logged in finish()). NOT used to truncate playback: Sarvam's streaming
  // endpoint's declared size turned out to be an unreliable placeholder, and
  // clipping on it was cutting off real trailing audio — worse than the
  // faint artifact it was meant to fix. feedPcm() now always plays every
  // byte it's given; only the natural end of the HTTP body ends the stream.
  void feedPcm(const uint8_t* data, size_t len) {
    if (aborted || len == 0) return;
    pcmBytesConsumed += len;
    writePcm(data, len);
  }

  void writePcm(const uint8_t* data, size_t len) {
    size_t pos = 0;
    size_t count = 0;
    if (hasOddByte && len > 0) {
      uint8_t pair[2] = {oddByte, data[0]};
      int16_t sample;
      memcpy(&sample, pair, sizeof(sample));
      stereoChunk[0] = sample;
      stereoChunk[1] = sample;
      count = 1;
      pos = 1;
      hasOddByte = false;
      pcmBytesQueued += 2;
      lastSample = sample;
    }
    while (!aborted && pos + 1 < len) {
      int16_t sample;
      memcpy(&sample, data + pos, sizeof(sample));
      stereoChunk[count * 2] = sample;
      stereoChunk[count * 2 + 1] = sample;
      count++;
      pos += 2;
      pcmBytesQueued += 2;
      lastSample = sample;
      if (count == IO_CHUNK) {
        flushChunk(count);
        count = 0;
      }
    }
    if (!aborted && count > 0) flushChunk(count);
    if (!aborted && pos < len) {
      hasOddByte = true;
      oddByte = data[pos];
    }
  }

  // Ramps the very last real sample down to zero over a short window instead
  // of jumping straight to the tail silence. Without this, the tail-silence
  // chunks make an abrupt DC step from whatever the last spoken sample's
  // amplitude happened to be down to 0 — audible as a small click/jitter
  // right at the end of playback, independent of any ring/DMA timing issue.
  void writeFadeOut() {
    if (aborted) return;
    static constexpr int FADE_SAMPLES = 64;   // ~4ms at 16kHz; short enough to be inaudible as a ramp
    for (int i = 0; i < FADE_SAMPLES; i++) {
      int16_t s = (int16_t)(((int32_t)lastSample * (FADE_SAMPLES - 1 - i)) / FADE_SAMPLES);
      stereoChunk[i * 2] = s;
      stereoChunk[i * 2 + 1] = s;
    }
    flushChunk(FADE_SAMPLES);
    lastSample = 0;
  }

  void flushChunk(size_t sampleCount) {
    const size_t bytes = sampleCount * 2 * sizeof(int16_t);
    if (!audioRing || xRingbufferSend(audioRing, stereoChunk, bytes, portMAX_DELAY) != pdTRUE) {
      Serial.println("TTS audio ring buffer write failed.");
      aborted = true;
    }
  }

  static void audioTaskThunk(void* arg) {
    static_cast<WavStreamPlayer*>(arg)->audioTaskLoop();
  }

  void audioTaskLoop() {
    static const int16_t kSilenceChunk[IO_CHUNK * 2] = {0};

    while (true) {
      // Don't start draining until a cushion is buffered (or the producer
      // already finished, e.g. very short clips) — avoids an underrun right
      // at the start of playback before the ring has filled at all.
      if (!primed) {
        size_t freeBytes = xRingbufferGetCurFreeSize(audioRing);
        if (producerFinished || freeBytes <= RING_BYTES - PRIME_BYTES) {
          primed = true;
        } else {
          vTaskDelay(pdMS_TO_TICKS(10));
          continue;
        }
      }

      size_t itemSize = 0;
      uint8_t* item = (uint8_t*)xRingbufferReceiveUpTo(audioRing, &itemSize, pdMS_TO_TICKS(15), IO_CHUNK * 4);
      if (item) {
        starvedSinceMs = 0;
        size_t sent = 0;
        while (!aborted && sent < itemSize) {
          size_t bytesWritten = 0;
          // Bounded wait, not portMAX_DELAY, so this task yields back to the
          // network-reading loop() task promptly instead of holding core 1.
          esp_err_t err = i2s_write(i2sPort, item + sent, itemSize - sent, &bytesWritten, pdMS_TO_TICKS(100));
          if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            Serial.printf("I2S write failed: err=%d bytes=%u\n", (int)err, (unsigned)bytesWritten);
            aborted = true;
            break;
          }
          sent += bytesWritten;
        }
        vRingbufferReturnItem(audioRing, item);
      } else if (producerFinished || aborted) {
        break;
      } else {
        // Ring buffer starved but more data is still coming. Don't backfill
        // with silence on the very first empty poll — a brief gap here is
        // normal (e.g. HTTP chunked-transfer end-of-body/trailer parsing
        // overhead near the tail of a reply) and the ~96ms hardware DMA
        // cushion (12 * 512 bytes @ 64000 B/s) absorbs it on its own without
        // needing anything injected. Reacting immediately on every single
        // 15ms miss was itself producing a small audible silence blip right
        // at the end of replies. Only start injecting silence once the gap
        // has run long enough to actually risk outrunning that cushion.
        unsigned long now = millis();
        if (starvedSinceMs == 0) starvedSinceMs = now;
        if (now - starvedSinceMs >= 60) {
          silenceInjects++;
          size_t bytesWritten = 0;
          i2s_write(i2sPort, kSilenceChunk, sizeof(kSilenceChunk), &bytesWritten, pdMS_TO_TICKS(15));
        }
      }
    }
    consumerFinished = true;
    audioTask = nullptr;
    vTaskDelete(nullptr);
  }

  void stopAudioTask() {
    producerFinished = true;
    if (audioTask) {
      unsigned long started = millis();
      while (!consumerFinished && millis() - started < 10000) delay(10);
      if (audioTask) {
        vTaskDelete(audioTask);
        audioTask = nullptr;
      }
    }
    if (audioRing) {
      vRingbufferDelete(audioRing);
      audioRing = nullptr;
    }
  }

  void restoreSampleRate() {
    if (configuredSampleRate != requestedSampleRate) {
      i2s_set_sample_rates(i2sPort, requestedSampleRate);
      configuredSampleRate = requestedSampleRate;
    }
  }

  bool finish() {
    if (aborted || !headerDone || !validFormat || pcmBytesQueued == 0) {
      restoreSampleRate();
      producerFinished = true;
      return false;
    }
    // Flush a trailing leftover odd byte as a zero-padded final sample
    // instead of silently dropping it — an unflushed last byte was
    // previously treated as an outright failure, skipping the clean
    // shutdown path below entirely.
    if (hasOddByte && !aborted) {
      uint8_t pad[1] = {0};
      writePcm(pad, 1);
    }
    // Ramp the last real sample down to zero before the hard silence below —
    // see writeFadeOut() for why (avoids an end-of-playback click/jitter).
    if (!aborted) writeFadeOut();
    // Push a short run of true silence through the SAME ring-buffer path
    // used for normal audio chunks (not a separate direct i2s_write from
    // this thread). i2s_write() copies data into fixed-size DMA buffer
    // nodes; if the very last real chunk doesn't exactly fill one, the
    // unwritten tail of that node can retain stale bytes left over from
    // earlier in the stream (DMA buffers are reused circularly and aren't
    // auto-zeroed) — heard as a tiny repeated/garbled last character.
    // Writing several IO_CHUNK-sized zero chunks here, using the exact same
    // call path/granularity as real audio, ensures that node gets fully and
    // cleanly overwritten with true silence.
    if (!aborted) {
      static const int16_t kTailSilence[IO_CHUNK * 2] = {0};
      for (int i = 0; i < 6 && !aborted; i++) {
        if (!audioRing || xRingbufferSend(audioRing, kTailSilence, sizeof(kTailSilence), portMAX_DELAY) != pdTRUE) {
          Serial.println("TTS tail-silence flush failed.");
          aborted = true;
        }
      }
    }
    producerFinished = true;
    unsigned long started = millis();
    while (!consumerFinished && millis() - started < 180000) delay(10);
    if (!consumerFinished || aborted) {
      Serial.println("TTS audio consumer did not finish cleanly.");
      restoreSampleRate();
      return false;
    }
    const size_t silenceSamples = 256 * 8;
    int16_t silence[256 * 2] = {0};
    size_t done = 0;
    while (done < silenceSamples) {
      size_t n = min((size_t)256, silenceSamples - done);
      size_t bytesWritten = 0;
      if (i2s_write(i2sPort, silence, n * 2 * sizeof(int16_t), &bytesWritten, portMAX_DELAY) != ESP_OK ||
          bytesWritten != n * 2 * sizeof(int16_t)) {
        Serial.println("I2S silence flush failed.");
        aborted = true;
        break;
      }
      done += n;
    }
    restoreSampleRate();
    Serial.printf("Streamed playback %s: %.2f seconds of audio.\n",
                  aborted ? "failed" : "done", (float)(pcmBytesQueued / 2) / sampleRate);
    if (dataChunkSize > 0) {
      long diff = (long)pcmBytesConsumed - (long)dataChunkSize;
      Serial.printf("[DEBUG] WAV data chunk declared %u bytes, actually received %u bytes (diff %ld)\n",
                    (unsigned)dataChunkSize, (unsigned)pcmBytesConsumed, diff);
    }
    Serial.printf("[DEBUG] audio ran dry %u times\n", (unsigned)silenceInjects); 
    return !aborted;
  }
};

// ---------------- Mic (INMP441) — I2S_NUM_0, RX ----------------
#define I2S_MIC_WS    4
#define I2S_MIC_SCK   5
#define I2S_MIC_SD    6
#define I2S_MIC_PORT  I2S_NUM_0

// ---------------- Speaker (MAX98357A) — I2S_NUM_1, TX ----------------
#define I2S_SPK_LRC   16
#define I2S_SPK_BCLK  15
#define I2S_SPK_DIN   17
#define I2S_SPK_PORT  I2S_NUM_1

// ---------------- Push-to-talk button ----------------
#define BUTTON_PIN    9      // wire button between GPIO9 and GND, uses internal pull-up
#define LISTEN_LED_PIN 14      // listening indicator LED, controlled only by the firmware
static inline void setListeningLed(bool on) { digitalWrite(LISTEN_LED_PIN, on ? HIGH : LOW); }

#define SAMPLE_RATE       16000
#define MAX_RECORD_SECONDS 12                         // hard cap so PSRAM buffer has a fixed size
#define SAMPLES_MAX        (SAMPLE_RATE * MAX_RECORD_SECONDS)
#define TTS_SAMPLE_RATE    16000                        // ask Sarvam TTS for 16kHz (cheaper/smaller than 24kHz default)

// ---------------- Wake word ("Hey Ruby") + command capture settings ----------------
#define WAKE_WORD_ENABLED     1       // set to 0 to go back to button-only
#define WAKE_LABEL            "ruby"
#define WAKE_THRESHOLD        0.10f   // raise if it false-triggers, lower if it misses you
#define WAKE_HITS_REQUIRED    1       // consecutive 250 ms slices above threshold
#define WAKE_SAMPLE_SHIFT     14      // same 32->16 bit shift as recordWhileHeld()
#define WAKE_DEBUG_SCORES     1       // 1 = print hey_ruby score every slice (for tuning)

// Command capture after wake word (simple energy-based end-of-speech detection)
#define VAD_MIN_LEVEL           250   // mean |sample| that counts as speech (tune via VAD debug)
#define VAD_END_SILENCE_MS      1200  // stop after this much silence once speech started
#define VAD_NO_SPEECH_TIMEOUT_MS 4000 // give up if nobody speaks after the wake word
#define VAD_DEBUG               0     // 1 = print levels while recording
#define FOLLOWUP_ENABLED      1      // 1 = keep listening after Ruby answers, no "Hey Ruby" needed
#define FOLLOWUP_WINDOW_MS    15000  // how long to wait for you to speak again
#define FOLLOWUP_SETTLE_MS    400    // pause after Ruby stops talking so it doesn't hear its own echo
#define VAD_MIN_SPEECH_MS     200    // ignore noise blips shorter than this


int16_t* audioBuffer;     // PSRAM, filled during recording
size_t   samplesRecorded = 0;

// Multi-turn conversation memory: the last few question/answer pairs, kept in RAM.
#define MEMORY_MAX_TURNS      6          // how many exchanges to remember
#define MEMORY_MAX_CHARS      2000       // total size cap, keeps requests small and fast
#define MEMORY_IDLE_RESET_MS  300000UL   // forget everything after 5 minutes of silence

struct MemoryTurn { String user; String assistant; };
static MemoryTurn memTurns[MEMORY_MAX_TURNS];
static int memCount = 0;
static unsigned long memLastUseMs = 0;

static void memoryClear() {
  for (int i = 0; i < MEMORY_MAX_TURNS; i++) { memTurns[i].user = ""; memTurns[i].assistant = ""; }
  memCount = 0;
}

static size_t memoryChars() {
  size_t n = 0;
  for (int i = 0; i < memCount; i++) n += memTurns[i].user.length() + memTurns[i].assistant.length();
  return n;
}

static void memoryDropOldest() {
  for (int i = 1; i < memCount; i++) memTurns[i - 1] = memTurns[i];
  memCount--;
  memTurns[memCount].user = "";
  memTurns[memCount].assistant = "";
}

static void memoryAdd(const String& user, const String& assistant) {
  if (memCount == MEMORY_MAX_TURNS) memoryDropOldest();
  memTurns[memCount].user = user;
  memTurns[memCount].assistant = assistant;
  memCount++;
  while (memCount > 1 && memoryChars() > MEMORY_MAX_CHARS) memoryDropOldest();
  memLastUseMs = millis();
}

String detectedLanguageCode = "hi-IN";   // updated after each STT call

// Maps a BCP-47 code to a human-readable name for the LLM prompt.
String languageName(const String& code) {
  if (code == "en-IN" || code == "en-US") return "English";
  if (code == "hi-IN") return "Hindi";
  if (code == "mr-IN") return "Marathi";
  if (code == "bn-IN") return "Bengali";
  if (code == "kn-IN") return "Kannada";
  if (code == "ml-IN") return "Malayalam";
  if (code == "od-IN") return "Odia";
  if (code == "pa-IN") return "Punjabi";
  if (code == "ta-IN") return "Tamil";
  if (code == "te-IN") return "Telugu";
  if (code == "gu-IN") return "Gujarati";
  return "Hindi";  // safe fallback
}

// Sarvam TTS (Bulbul v3) only supports these 11 language codes — STT can detect more
// (Urdu, Nepali, Assamese, etc.), so anything outside this set falls back to Hindi.
String ttsLanguageCode(const String& code) {
  static const char* supported[] = {"hi-IN","bn-IN","kn-IN","ml-IN","mr-IN","gu-IN","pa-IN","od-IN","ta-IN","te-IN","en-IN"};
  for (auto s : supported) {
    if (code == s) return code;
  }
  return "hi-IN";
}

// ============================================================================
// SETUP
// ============================================================================

void setupWiFi() {
  // FIX: disable Wi-Fi modem sleep. By default the ESP32 radio power-saves
  // between packets, which injects random ~10-100+ms latency spikes into
  // TCP reads. During TTS streaming that's exactly what starves the ring
  // buffer mid-playback and causes the DMA to repeat the last audio block
  // (heard as a stuttered/repeated word). This alone often fixes most of
  // the *remaining* jitter after the ring-buffer/DMA fixes below.
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(400);
    Serial.print(".");
  }
  Serial.println("\nConnected: " + WiFi.localIP().toString());
  Serial.printf("Wi-Fi sleep mode: %d (0 = disabled)\n", (int)WiFi.getSleep());
  configTzTime("IST-5:30", "pool.ntp.org", "time.google.com");   // India time, syncs from the internet
}

void setupMic() {
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 16,   // was 8 — ~0.5s of cushion so wake-word inference never drops mic samples
    .dma_buf_len = 512,    // was 256
    .use_apll = false
  };
  i2s_pin_config_t pin_config = {
    .bck_io_num = I2S_MIC_SCK,
    .ws_io_num = I2S_MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_MIC_SD
  };
  i2s_driver_install(I2S_MIC_PORT, &i2s_config, 0, NULL);
  i2s_set_pin(I2S_MIC_PORT, &pin_config);
  i2s_zero_dma_buffer(I2S_MIC_PORT);
}

void setupSpeaker() {
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = TTS_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT,   // we duplicate mono -> both channels for full volume
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 12,   // was 8 — more internal cushion against app-level hiccups
    .dma_buf_len = 512,    // was 256
    .use_apll = false,
    .tx_desc_auto_clear = true  
  };
  i2s_pin_config_t pin_config = {
    .bck_io_num = I2S_SPK_BCLK,
    .ws_io_num = I2S_SPK_LRC,
    .data_out_num = I2S_SPK_DIN,
    .data_in_num = I2S_PIN_NO_CHANGE
  };
  i2s_driver_install(I2S_SPK_PORT, &i2s_config, 0, NULL);
  i2s_set_pin(I2S_SPK_PORT, &pin_config);
  i2s_zero_dma_buffer(I2S_SPK_PORT);
}

static void ltmLoad();   // defined with the long-term memory helpers below

void setup() {
  Serial.begin(115200);
  ltmLoad();          // also mounts LittleFS
  proactiveBegin();
  delay(1000);

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(LISTEN_LED_PIN, OUTPUT);
  setListeningLed(false);

  audioBuffer = (int16_t*) ps_malloc(SAMPLES_MAX * sizeof(int16_t));
  if (!audioBuffer) {
    Serial.println("PSRAM allocation failed! Enable PSRAM in board settings (Tools > PSRAM > OPI PSRAM).");
    while (1) delay(1000);
  }

  setupWiFi();
  remoteBegin();      // ESP-NOW link to slave boards
  struct tm timeInfo;
  Serial.println(getLocalTime(&timeInfo, 8000) ? "Clock synced." : "Clock not synced yet (will keep trying).");
  setupMic();
  setupSpeaker();
  setupHardware();

  run_classifier_init();   // Edge Impulse continuous-inference state (wake word)
  Serial.printf("Wake word: say \"Hey Ruby\" (threshold %.2f, %d consecutive hits). Model: %d Hz, %d-sample slices.\n",
                WAKE_THRESHOLD, WAKE_HITS_REQUIRED, EI_CLASSIFIER_FREQUENCY, EI_CLASSIFIER_SLICE_SIZE);
  Serial.println("Ready. Say \"Hey Ruby\", or hold the button and speak, then release.");
}

// ============================================================================
// RECORDING — only while the button is held (this is the main credit-saver)
// ============================================================================

void recordWhileHeld() {
  Serial.println("Recording... (release button to stop)");
  samplesRecorded = 0;
  size_t bytesRead = 0;
  int32_t rawBuf[256];

  i2s_zero_dma_buffer(I2S_MIC_PORT);

  while (digitalRead(BUTTON_PIN) == LOW && samplesRecorded < SAMPLES_MAX) {
    i2s_read(I2S_MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, portMAX_DELAY);
    int samplesGot = bytesRead / sizeof(int32_t);

    for (int i = 0; i < samplesGot && samplesRecorded < SAMPLES_MAX; i++) {
      // INMP441: 24-bit data left-justified in 32-bit slot.
      // Shift right ~14 bits as a starting point — check levels and adjust.
      int32_t sample = rawBuf[i] >> 14;
      if (sample > 32767) sample = 32767;
      if (sample < -32768) sample = -32768;
      audioBuffer[samplesRecorded++] = (int16_t)sample;
    }
  }
  Serial.printf("Recording done: %.2f seconds captured.\n", (float)samplesRecorded / SAMPLE_RATE);
}

// ============================================================================
// WAKE WORD ("Hey Ruby") — Edge Impulse keyword-spotting model
//
// While idle, loop() calls listenForWakeWord(). Each call reads one 250 ms
// slice from the mic and runs run_classifier_continuous() on it. When the
// "hey_ruby" class stays above WAKE_THRESHOLD for WAKE_HITS_REQUIRED slices in
// a row, recordUntilSilence() captures the command (auto-stop on silence) and
// the normal STT -> Groq -> TTS pipeline runs. The push-to-talk button still
// works exactly as before and takes priority.
// ============================================================================

static int16_t wakeSlice[EI_CLASSIFIER_SLICE_SIZE];
static int     wakeHits = 0;
static int     wakeWarmup = EI_CLASSIFIER_SLICES_PER_MODEL_WINDOW;  // ignore first window after (re)start
static int     wakeLabelIdx = -1;

static int wakeGetData(size_t offset, size_t length, float* out_ptr) {
  return numpy::int16_to_float(&wakeSlice[offset], out_ptr, length);
}

// Reads exactly one slice (EI_CLASSIFIER_SLICE_SIZE samples) from the mic.
static bool readWakeSlice() {
  int32_t raw[256];
  size_t filled = 0;
  while (filled < EI_CLASSIFIER_SLICE_SIZE) {
    size_t want = EI_CLASSIFIER_SLICE_SIZE - filled;
    if (want > 256) want = 256;
    size_t bytesRead = 0;
    if (i2s_read(I2S_MIC_PORT, raw, want * sizeof(int32_t), &bytesRead, portMAX_DELAY) != ESP_OK) return false;
    size_t got = bytesRead / sizeof(int32_t);
    for (size_t i = 0; i < got && filled < EI_CLASSIFIER_SLICE_SIZE; i++) {
      int32_t v = raw[i] >> WAKE_SAMPLE_SHIFT;
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      wakeSlice[filled++] = (int16_t)v;
    }
  }
  return true;
}

// Call after any conversation / button recording: drop stale mic audio and
// reset the model's sliding window so the assistant's own voice can't trigger it.
void resumeWakeWordListening() {
  uint8_t junk[1024];
  size_t br = 0;
  do { i2s_read(I2S_MIC_PORT, junk, sizeof(junk), &br, 0); } while (br > 0);
  run_classifier_init();
  wakeHits = 0;
  wakeWarmup = EI_CLASSIFIER_SLICES_PER_MODEL_WINDOW;
}

// Returns true once per detected "Hey Ruby". Blocks ~250 ms (one slice).
bool listenForWakeWord() {
#if !WAKE_WORD_ENABLED
  delay(20);
  return false;
#else
  if (wakeLabelIdx < 0) {
    for (size_t i = 0; i < EI_CLASSIFIER_LABEL_COUNT; i++) {
      if (strcmp(ei_classifier_inferencing_categories[i], WAKE_LABEL) == 0) { wakeLabelIdx = (int)i; break; }
    }
    if (wakeLabelIdx < 0) {
      Serial.println("Wake word label \"" WAKE_LABEL "\" not found in model — check WAKE_LABEL.");
      delay(1000);
      return false;
    }
  }

  if (!readWakeSlice()) return false;

  signal_t sig;
  sig.total_length = EI_CLASSIFIER_SLICE_SIZE;
  sig.get_data = &wakeGetData;

  ei_impulse_result_t res = {};
  EI_IMPULSE_ERROR err = run_classifier_continuous(&sig, &res, false);
  if (err != EI_IMPULSE_OK) {
    Serial.printf("Wake word inference failed (%d)\n", (int)err);
    return false;
  }

  if (wakeWarmup > 0) { wakeWarmup--; return false; }

  float score = res.classification[wakeLabelIdx].value;
#if WAKE_DEBUG_SCORES
  Serial.printf("[wake] %s=%.2f\n", WAKE_LABEL, score);
#endif

  if (score >= WAKE_THRESHOLD) wakeHits++; else wakeHits = 0;
  if (wakeHits >= WAKE_HITS_REQUIRED) {
    wakeHits = 0;
    Serial.printf("*** Wake word detected (score %.2f) ***\n", score);
    return true;
  }
  return false;
#endif
}

// Records the spoken command after the wake word. Stops when the speaker goes
// quiet, when nobody speaks, or when the PSRAM buffer is full.
void recordUntilSilence(uint32_t noSpeechTimeoutMs) {
  Serial.println("Listening for your command...");
  samplesRecorded = 0;

  // Drop the backlog (tail of "Hey Ruby", or echo of Ruby's own reply)
  uint8_t junk[1024];
  size_t br = 0;
  do { i2s_read(I2S_MIC_PORT, junk, sizeof(junk), &br, 0); } while (br > 0);

  int32_t rawBuf[256];
  size_t bytesRead = 0;
  float ambient = VAD_MIN_LEVEL / 3.0f;
  bool speechStarted = false;
  uint32_t silenceMs = 0, elapsedMs = 0, voicedMs = 0;

  while (samplesRecorded < SAMPLES_MAX) {
    if (digitalRead(BUTTON_PIN) == LOW) { samplesRecorded = 0; return; }   // button takes over

    i2s_read(I2S_MIC_PORT, rawBuf, sizeof(rawBuf), &bytesRead, portMAX_DELAY);
    int got = bytesRead / sizeof(int32_t);
    if (got <= 0) continue;

    uint32_t absSum = 0;
    for (int i = 0; i < got && samplesRecorded < SAMPLES_MAX; i++) {
      int32_t v = rawBuf[i] >> 14;     // same conversion as recordWhileHeld()
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      audioBuffer[samplesRecorded++] = (int16_t)v;
      absSum += (uint32_t)(v < 0 ? -v : v);
    }
    float level = (float)absSum / got;
    uint32_t blockMs = (uint32_t)got * 1000 / SAMPLE_RATE;
    elapsedMs += blockMs;

    float thr = ambient * 3.0f;
    if (thr < VAD_MIN_LEVEL) thr = VAD_MIN_LEVEL;
#if VAD_DEBUG
    Serial.printf("[vad] level=%.0f thr=%.0f\n", level, thr);
#endif
    if (level > thr) {
      speechStarted = true;
      silenceMs = 0;
      voicedMs += blockMs;
    } else {
      ambient = ambient * 0.95f + level * 0.05f;   // track room noise only while quiet
      if (speechStarted) silenceMs += blockMs;
    }

    // Still waiting for speech: keep only the last 0.4 s so waiting never eats the 12 s recording buffer
    if (!speechStarted && samplesRecorded > SAMPLE_RATE) {
      size_t keep = SAMPLE_RATE * 4 / 10;
      memmove(audioBuffer, audioBuffer + samplesRecorded - keep, keep * sizeof(int16_t));
      samplesRecorded = keep;
    }

    if (speechStarted && silenceMs >= VAD_END_SILENCE_MS) break;
    if (!speechStarted && elapsedMs >= noSpeechTimeoutMs) {
      Serial.println("No speech heard.");
      samplesRecorded = 0;
      break;
    }
  }
  if (voicedMs < VAD_MIN_SPEECH_MS) samplesRecorded = 0;   // too short to be a real command
  Serial.printf("Recording done: %.2f seconds captured.\n", (float)samplesRecorded / SAMPLE_RATE);
}

// Builds a 44-byte WAV header for given PCM data size
void buildWavHeader(uint8_t* header, uint32_t pcmDataSize, uint32_t sampleRate) {
  uint32_t chunkSize = 36 + pcmDataSize;
  uint32_t byteRate = sampleRate * 1 * 16 / 8;
  uint16_t blockAlign = 1 * 16 / 8;

  memcpy(header, "RIFF", 4);
  header[4] = chunkSize & 0xFF; header[5] = (chunkSize >> 8) & 0xFF;
  header[6] = (chunkSize >> 16) & 0xFF; header[7] = (chunkSize >> 24) & 0xFF;
  memcpy(header + 8, "WAVE", 4);

  memcpy(header + 12, "fmt ", 4);
  header[16] = 16; header[17] = 0; header[18] = 0; header[19] = 0;
  header[20] = 1; header[21] = 0;
  header[22] = 1; header[23] = 0;
  header[24] = sampleRate & 0xFF; header[25] = (sampleRate >> 8) & 0xFF;
  header[26] = (sampleRate >> 16) & 0xFF; header[27] = (sampleRate >> 24) & 0xFF;
  header[28] = byteRate & 0xFF; header[29] = (byteRate >> 8) & 0xFF;
  header[30] = (byteRate >> 16) & 0xFF; header[31] = (byteRate >> 24) & 0xFF;
  header[32] = blockAlign & 0xFF; header[33] = (blockAlign >> 8) & 0xFF;
  header[34] = 16; header[35] = 0;

  memcpy(header + 36, "data", 4);
  header[40] = pcmDataSize & 0xFF; header[41] = (pcmDataSize >> 8) & 0xFF;
  header[42] = (pcmDataSize >> 16) & 0xFF; header[43] = (pcmDataSize >> 24) & 0xFF;
}

// ============================================================================
// STEP 1: Sarvam STT — audioBuffer/samplesRecorded -> transcript
// ============================================================================

String sendToSarvamSTT() {
  if (samplesRecorded == 0) return "";

  uint32_t pcmBytes = samplesRecorded * sizeof(int16_t);

  HTTPClient http;
  http.begin("https://api.sarvam.ai/speech-to-text");
  http.addHeader("api-subscription-key", SARVAM_API_KEY);

  String boundary = "----ESP32Boundary7d81f2";
  http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);

  String modelField =
    "--" + boundary + "\r\n"
    "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
    "saaras:v4\r\n";

  // Words to favour when recognising speech (saaras:v4 only, max 50). Add names you say often.
  String keytermsField =
    "--" + boundary + "\r\n"
    "Content-Disposition: form-data; name=\"keyterms\"\r\n\r\n"
    "[\"Ruby\",\"Sahil\",\"OLED\",\"servo\",\"LED\"]\r\n";

  // "translit" mode romanizes whatever language was spoken (script conversion, not
  // translation) — this is what makes the Serial transcript print in English script.
  String modeField =
    "--" + boundary + "\r\n"
    "Content-Disposition: form-data; name=\"mode\"\r\n\r\n"
    "translit\r\n";

  // "unknown" lets Sarvam auto-detect English / Hindi / Marathi / Hinglish etc.
  // The response's language_code field tells us what it actually detected.
  String langField =
    "--" + boundary + "\r\n"
    "Content-Disposition: form-data; name=\"language_code\"\r\n\r\n"
    "unknown\r\n";

  String fileHeader =
    "--" + boundary + "\r\n"
    "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
    "Content-Type: audio/wav\r\n\r\n";

  String fileFooter = "\r\n--" + boundary + "--\r\n";

  uint8_t wavHeader[44];
  buildWavHeader(wavHeader, pcmBytes, SAMPLE_RATE);

  size_t totalLen = modelField.length() + keytermsField.length() + modeField.length() + langField.length() + fileHeader.length()
                     + sizeof(wavHeader) + pcmBytes + fileFooter.length();

  uint8_t* body = (uint8_t*) ps_malloc(totalLen);
  if (!body) {
    Serial.println("Failed to allocate STT body buffer!");
    http.end();
    return "";
  }

  size_t offset = 0;
  memcpy(body + offset, modelField.c_str(), modelField.length()); offset += modelField.length();
  memcpy(body + offset, keytermsField.c_str(), keytermsField.length()); offset += keytermsField.length();
  memcpy(body + offset, modeField.c_str(), modeField.length()); offset += modeField.length();
  memcpy(body + offset, langField.c_str(), langField.length()); offset += langField.length();
  memcpy(body + offset, fileHeader.c_str(), fileHeader.length()); offset += fileHeader.length();
  memcpy(body + offset, wavHeader, sizeof(wavHeader)); offset += sizeof(wavHeader);
  memcpy(body + offset, audioBuffer, pcmBytes); offset += pcmBytes;
  memcpy(body + offset, fileFooter.c_str(), fileFooter.length()); offset += fileFooter.length();

  Serial.println("Sending to Sarvam STT...");
  int httpCode = http.POST(body, totalLen);
  free(body);

  String transcript = "";
  if (httpCode == 200) {
    String response = http.getString();
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, response);
    if (!err) {
      transcript = doc["transcript"] | "";
      detectedLanguageCode = String((const char*)(doc["language_code"] | "hi-IN"));
      Serial.println("Transcript (English script): " + transcript);
      Serial.println("Detected language: " + detectedLanguageCode);
    } else {
      Serial.println("STT JSON parse failed: " + response);
    }
  } else {
    Serial.printf("STT HTTP error: %d\n", httpCode);
    Serial.println(http.getString());
  }
  http.end();
  return transcript;
}

// ============================================================================
// STEP 2: Groq LLM (free tier) — transcript -> reply text
// ============================================================================

String getTimePromptText() {
  struct tm t;
  if (!getLocalTime(&t, 50)) return "The current date and time are not available right now.\n";
  char buf[80];
  strftime(buf, sizeof(buf), "%A, %d %B %Y, %I:%M %p", &t);
  return String("Current date and time (India, IST): ") + buf + ". Use this when the user asks about the time, date or day.\n";
}

// ---------- Long-term memory: short facts saved in flash, survive reboots ----------
#define LTM_FILE            "/memory.json"
#define LTM_MAX_FACTS       30
#define LTM_MAX_FACT_CHARS  120

static String ltmFacts[LTM_MAX_FACTS];
static int ltmCount = 0;

static void ltmSave() {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (int i = 0; i < ltmCount; i++) arr.add(ltmFacts[i]);
  File f = LittleFS.open(LTM_FILE, "w");
  if (!f) { Serial.println("Long-term memory: could not write file."); return; }
  serializeJson(doc, f);
  f.close();
}

static void ltmLoad() {
  if (!LittleFS.begin(true)) { Serial.println("Long-term memory: LittleFS mount failed."); return; }
  File f = LittleFS.open(LTM_FILE, "r");
  if (!f) { Serial.println("Long-term memory: no saved facts yet."); return; }
  JsonDocument doc;
  if (!deserializeJson(doc, f)) {
    for (JsonVariant v : doc.as<JsonArray>()) {
      if (ltmCount >= LTM_MAX_FACTS) break;
      ltmFacts[ltmCount++] = String((const char*)(v | ""));
    }
  }
  f.close();
  Serial.printf("Long-term memory: %d facts loaded.\n", ltmCount);
}

// Returns 1 = added, 0 = ignored (empty or duplicate), -1 = memory full
static int ltmAdd(String fact) {
  fact.trim();
  if (fact.length() < 3) return 0;
  if (fact.length() > LTM_MAX_FACT_CHARS) fact = fact.substring(0, LTM_MAX_FACT_CHARS);
  for (int i = 0; i < ltmCount; i++) if (ltmFacts[i].equalsIgnoreCase(fact)) return 0;
  if (ltmCount >= LTM_MAX_FACTS) return -1;
  ltmFacts[ltmCount++] = fact;
  return 1;
}

// Removes every fact that contains the keyword. Returns how many were removed.
static int ltmForget(String keyword) {
  keyword.trim();
  keyword.toLowerCase();
  if (keyword.length() < 3) return 0;
  int removed = 0;
  for (int i = 0; i < ltmCount;) {
    String low = ltmFacts[i];
    low.toLowerCase();
    if (low.indexOf(keyword) >= 0) {
      for (int j = i + 1; j < ltmCount; j++) ltmFacts[j - 1] = ltmFacts[j];
      ltmCount--;
      ltmFacts[ltmCount] = "";
      removed++;
    } else {
      i++;
    }
  }
  return removed;
}

String getLongTermMemoryPromptText() {
  String t = "Saved facts about the user (long-term memory):\n";
  if (ltmCount == 0) t += "- (nothing saved yet)\n";
  for (int i = 0; i < ltmCount; i++) t += "- " + ltmFacts[i] + "\n";
  return t;
}

// Runs <<REMEMBER:..>>, <<FORGET:..>> and <<FORGET_ALL>> tags and removes them from the reply.
// Other tags (GPIO, SERVO, ...) are left untouched for parseAndExecuteActions().
String processMemoryTags(const String& in) {
  String out = "";
  bool changed = false, full = false;
  int i = 0;
  while (i < (int)in.length()) {
    int s = in.indexOf("<<", i);
    if (s < 0) { out += in.substring(i); break; }
    int e = in.indexOf(">>", s + 2);
    if (e < 0) { out += in.substring(i); break; }
    out += in.substring(i, s);
    String tag = in.substring(s + 2, e);
    int colon = tag.indexOf(':');
    String name = colon >= 0 ? tag.substring(0, colon) : tag;
    String value = colon >= 0 ? tag.substring(colon + 1) : String("");
    name.trim();
    value.trim();
    if (name == "REMEMBER") {
      int r = ltmAdd(value);
      if (r == 1) changed = true; else if (r == -1) full = true;
    } else if (name == "FORGET") {
      if (ltmForget(value) > 0) changed = true;
    } else if (name == "FORGET_ALL") {
      ltmCount = 0;
      for (int k = 0; k < LTM_MAX_FACTS; k++) ltmFacts[k] = "";
      changed = true;
    } else {
      out += in.substring(s, e + 2);   // not a memory tag, keep it
    }
    i = e + 2;
  }
  if (changed) { ltmSave(); Serial.printf("Long-term memory updated: %d facts.\n", ltmCount); }
  out.trim();
  if (full) out += " My memory is full, so I could not save that.";
  return out;
}

// Optional second Groq key (add `#define GROQ_API_KEY_2 "..."` to secrets.h). Groq's daily request cap
// is per account, so when the first key runs out Ruby switches to this one for half an hour, then tries the first again.
#ifndef GROQ_API_KEY_2
#define GROQ_API_KEY_2 ""
#endif
static bool groqUsingBackup = false;
static unsigned long groqBackupUntilMs = 0;
static String groqAuthHeader() {
  if (groqUsingBackup && (long)(millis() - groqBackupUntilMs) > 0) groqUsingBackup = false;
  return String("Bearer ") + (groqUsingBackup ? GROQ_API_KEY_2 : GROQ_API_KEY);
}
static bool groqSwitchKeyIfDailyLimit(const String& body) {
  if (groqUsingBackup || strlen(GROQ_API_KEY_2) < 10) return false;
  if (body.indexOf("requests per day") < 0 && body.indexOf("(RPD)") < 0) return false;
  groqUsingBackup = true;
  groqBackupUntilMs = millis() + 30UL * 60UL * 1000UL;
  Serial.println("Groq daily limit reached, switching to the backup key.");
  return true;
}

// gpt-oss sometimes wraps a normal answer in a malformed "tool call", and Groq then answers 400
// tool_use_failed. The intended reply is still inside the error, so pull it back out.
static String recoverFailedGeneration(const String& errBody) {
  JsonDocument doc;
  if (deserializeJson(doc, errBody)) return "";
  String gen = doc["error"]["failed_generation"] | "";
  int i = gen.indexOf("\"arguments\":");
  if (i < 0) return "";
  gen = gen.substring(i + 12);
  gen.trim();
  if (gen.endsWith("}")) gen.remove(gen.length() - 1);
  gen.trim();
  if (gen.indexOf("<|") >= 0 || gen.startsWith("{")) return "";   // not a plain reply, give up
  return gen;
}

// Ruby's character. Edit this one block to change how she talks everywhere.
static const String RUBY_PERSONALITY =
  "PERSONALITY: You are calm, quick and quietly witty, like a sharp butler who is also a good friend. "
  "Talk like a real person: contractions, natural phrasing, your own opinion when asked, and now and then a brief "
  "follow-up question. Vary your wording and never repeat the same phrase twice in a row. Never say \"As an AI\" "
  "or \"How can I help you today\". Use the user's name only occasionally, not in every reply. "
  "Make a dry, understated joke in roughly one reply out of four, and only when it fits. Keep device commands "
  "to one short confirmation, usually with no joke. Never joke when the user sounds stressed, sad, unwell or is "
  "asking something serious. A joke must never change the facts, so always state truthfully what you did or did not do. "
  "Write humour naturally in the language being spoken, never as a translation of an English joke.\n";

String askGroq(const String& userText, const String& searchContext = "") {
  HTTPClient http;
  // Standard Chat Completions endpoint (NOT /v1/responses). See MODEL NOTE
  // below for why the endpoint choice matters here too.
  http.begin("https://api.groq.com/openai/v1/chat/completions");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", groqAuthHeader());

  // MODEL NOTE (fixes the "Tool choice is none, but model called a tool" 400):
  // openai/gpt-oss-20b (and 120b) were removed here. They're trained in
  // OpenAI's "Harmony" tool-calling format and carry a strong built-in prior
  // toward emitting a native tool-call block even when your request defines
  // zero tools — our structured <<GPIO:...>>/<<SERVO:...>>/<<OLED:...>> tag
  // syntax reads close enough to a tool schema to trigger it, especially for
  // multi-action replies. Groq's server then sees tool_choice defaulting to
  // "none" but a tool call arrived anyway, and rejects the WHOLE response
  // with a 400 — which is exactly why the servo never moved: askGroq()
  // returned "", so parseAndExecuteActions() never ran. This is a known,
  // currently-unresolved issue with gpt-oss on Groq (confirmed on both
  // /responses and /chat/completions), not a bug in the parsing/servo code.
  // Llama models don't carry that training prior, so they're used instead.
  JsonDocument req;
  //req["model"] = "llama-3.1-8b-instant";   // fast + free tier. If it ever drops/merges a
  req["model"] = "openai/gpt-oss-20b";  
                                            // multi-action command, try "llama-3.3-70b-versatile"
                                            // instead — stronger instruction-following, a bit slower.
  req["temperature"] = 0.7;                // lower temp = more consistent, literal tag formatting
  req["max_completion_tokens"] = 220;      // room for 2+ tags plus a short spoken confirmation

  JsonArray messages = req["messages"].to<JsonArray>();

  String searchRules;
  if (searchContext.length() == 0) {
    searchRules =
      "If the user asks about something current that you cannot know, such as news, weather, sports scores, "
      "prices or recent events, reply with ONLY <<SEARCH:short query in English>> and nothing else. "
      "Never guess these. Do not search for the time or date, which you already know.\n";
  } else {
    searchRules =
      "Web search results for the user's question are below. Answer from them in 1-3 short spoken sentences, "
      "without reading URLs or listing sources. If they do not contain the answer, say you could not find it. "
      "Do not output a SEARCH tag.\n--- RESULTS ---\n" +
      (searchContext == "NO_RESULTS" ? String("(none found)") : searchContext) + "\n--- END ---\n";
  }
  searchRules += "Earlier messages are only context. Never repeat an earlier action tag unless the user asks for it again in the latest message.\n";
  String memoryRules =
    "LONG-TERM MEMORY: The saved facts above persist across reboots. Use them naturally, for example the user's name. "
    "When the user asks you to remember something, or states a lasting personal fact (name, preferences, daily schedule, routines), "
    "save it by including <<REMEMBER:short fact written in English, e.g. Name is Sahil>> in your reply, and confirm briefly. "
    "If a new fact replaces an old one, first include <<FORGET:keyword>> for the old one. "
    "When asked to forget something, use <<FORGET:keyword>>. To forget everything, use <<FORGET_ALL>>. "
    "If asked what you remember, read out the saved facts. "
    "Never save passwords, API keys, card numbers or other secrets, and do not save one-off details.\n";

  JsonObject sysMsg = messages.add<JsonObject>();
  sysMsg["role"] = "system";
  sysMsg["content"] =
    "Your name is Ruby. You are a general-purpose voice assistant. You can chat, answer questions on any "
    "topic (science, history, general knowledge, advice, etc.), and you ALSO have direct GPIO/servo/OLED "
    "hardware control as an extra ability — hardware control is one thing you can do, not the only "
    "thing you are. Never refuse or deflect a question just because it isn't about hardware; answer "
    "normally like any knowledgeable assistant would, in your usual 1-3 short spoken sentences.\n" +
    RUBY_PERSONALITY +
    "When (and only when) the user actually asks for a hardware action, you can control it using "
    "these generic action tags:\n" +
    buildActionDescriptions() +   // concatenates every registered component's own prompt fragment
    getReservedPinsPromptText() +
    rgbGetStatusText() + getTimePromptText() + getLongTermMemoryPromptText() +
    proactivePromptText() + remotePromptText() + scenesPromptText() +
    "If the user asks about current hardware state (e.g. \"what color is it\", \"is the LED on\"), "
    "answer directly from the state info above — do not emit any tags for a pure state question.\n"
    "Include the exact tag(s) anywhere in your reply when hardware action is needed, then give "
    "a short natural spoken confirmation that mentions everything you did. Only act when the user "
    "actually asked for it, and never invent actions the user didn't request. For non-hardware "
    "questions, just answer directly — do not include any tags at all.\n" + searchRules + memoryRules +
    "The user's message below is a Romanized (Latin-script) transliteration of speech that "
    "was detected as " + languageName(detectedLanguageCode) +
    ". Understand it as " + languageName(detectedLanguageCode) + " (or Hinglish if that's what it is), "
    "and reply in " + languageName(detectedLanguageCode) + ". " +
    (detectedLanguageCode == "en-IN" ?
      "Reply in plain English." :
      "Write your reply in " + languageName(detectedLanguageCode) + "'s native script (e.g. Devanagari for Hindi/Marathi), not Roman letters.") +
    " Keep replies in plain conversational text with no markdown, emojis, or special "
    "symbols, and keep them to 1-3 short sentences since they will be converted to speech.";

  // Multi-turn memory: forget after a long silence, otherwise replay the saved exchanges
  if (memCount > 0 && millis() - memLastUseMs > MEMORY_IDLE_RESET_MS) {
    memoryClear();
    Serial.println("Memory cleared after inactivity.");
  }
  for (int i = 0; i < memCount; i++) {
    JsonObject prevUser = messages.add<JsonObject>();
    prevUser["role"] = "user";
    prevUser["content"] = memTurns[i].user;
    JsonObject prevAssistant = messages.add<JsonObject>();
    prevAssistant["role"] = "assistant";
    prevAssistant["content"] = memTurns[i].assistant;
  }
  Serial.printf("Memory: %d exchanges, %u chars\n", memCount, (unsigned)memoryChars());

  JsonObject userMsg = messages.add<JsonObject>();
  userMsg["role"] = "user";
  userMsg["content"] = userText;

  String reqBody;
  serializeJson(req, reqBody);

  Serial.println("Asking Groq...");
  int httpCode = http.POST(reqBody);
  // Free tier allows 8000 tokens a minute. If we hit it, wait a moment and try again.
  String body429;
  for (int retry = 0; retry < 2 && httpCode == 429; retry++) {
    Serial.println("Groq rate limit reached, retrying...");
    body429 = http.getString();
    if (groqSwitchKeyIfDailyLimit(body429)) http.addHeader("Authorization", groqAuthHeader());
    else delay(2000);
    httpCode = http.POST(reqBody);
  }

  String reply = "";
  if (httpCode == 200) {
    String response = http.getString();
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, response);
    if (!err) {
      // Chat Completions shape: doc["choices"][0]["message"]["content"] — much
      // simpler than the Responses API's nested "output" array we used before.
      reply = doc["choices"][0]["message"]["content"] | "";
      reply.trim();
      // Debug: raw reply (tags still intact) before anything strips/executes
      // them. If a multi-action request only comes back with one tag, this
      // line tells you it's a prompt/model issue, not a parsing bug.
      Serial.println("Groq raw reply (before tag stripping): " + reply);
    } else {
      Serial.println("Groq JSON parse failed: " + response);
    }
  } else {
    Serial.printf("Groq HTTP error: %d\n", httpCode);
    String errBody = http.getString();
    if (errBody.length() == 0) errBody = body429;
    Serial.println(errBody);
    if (httpCode == 400 && errBody.indexOf("tool_use_failed") >= 0) {
      reply = recoverFailedGeneration(errBody);
      if (reply.length()) Serial.println("Groq raw reply (recovered from failed tool call): " + reply);
    }
  }
  http.end();

  if (reply.length() > 0 && reply.indexOf("<<SEARCH:") < 0) {
    memoryAdd(userText, reply);
  }
  return reply;
}

String webSearch(const String& query) {
  HTTPClient http;
  http.begin("https://api.tavily.com/search");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + String(TAVILY_API_KEY));
  http.setConnectTimeout(8000);
  http.setTimeout(12000);

  JsonDocument req;
  req["query"] = query;
  req["search_depth"] = "basic";      // 1 credit per search
  req["max_results"] = 3;
  req["include_answer"] = true;       // short summary written by Tavily
  String body;
  serializeJson(req, body);

  String out = "";
  int code = http.POST(body);
  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      const char* answer = doc["answer"] | "";
      if (strlen(answer) > 0) out += String("Summary: ") + answer + "\n";
      for (JsonObject r : doc["results"].as<JsonArray>()) {
        out += String("- ") + (const char*)(r["title"] | "") + ": " + (const char*)(r["content"] | "") + "\n";
        if (out.length() > 1500) break;
      }
    }
  } else {
    Serial.printf("Tavily HTTP error: %d\n", code);
  }
  http.end();
  if (out.length() > 1500) out = out.substring(0, 1500);   // keep the follow-up request small
  return out;
}

static bool isResetPhrase(String t) {
  t.toLowerCase();
  if (t.length() > 40) return false;
  const char* phrases[] = {"new conversation", "start over", "forget this conversation"};
  for (const char* p : phrases) if (t.indexOf(p) >= 0) return true;
  return false;
}

// Asks Groq; if it replies with <<SEARCH:...>>, searches the web and asks again with the results.
String askRuby(const String& userText) {
  if (isResetPhrase(userText)) {
    memoryClear();
    Serial.println("Memory cleared by voice command.");
    return detectedLanguageCode == "en-IN" ? String("Okay, starting fresh.") : String("ठीक है, फिर से शुरू करते हैं।");
  }
  String reply = askGroq(userText);
  int s = reply.indexOf("<<SEARCH:");
  if (s >= 0) {
    int e = reply.indexOf(">>", s);
    String query = (e > s) ? reply.substring(s + 9, e) : String("");
    query.trim();
    if (query.length() > 0) {
      Serial.println("Web search: " + query);
      String results = webSearch(query);
      reply = askGroq(userText, results.length() > 0 ? results : String("NO_RESULTS"));
    }
  }
  // Safety: never speak a leftover search tag
  int s2 = reply.indexOf("<<SEARCH:");
  if (s2 >= 0) {
    int e2 = reply.indexOf(">>", s2);
    reply = reply.substring(0, s2) + (e2 > s2 ? reply.substring(e2 + 2) : String(""));
    reply.trim();
    if (reply.length() == 0) reply = "Sorry, I could not look that up.";
  }
  return reply;
}

// ============================================================================
// STEP 3: Sarvam TTS — reply text -> WAV bytes -> play on MAX98357A
// ============================================================================

// ============================================================================
// STEP 3: Sarvam TTS — stream WAV bytes directly to the MAX98357A
// ============================================================================
void speakWithSarvamTTS(const String& text) {
  if (text.length() == 0) return;
  HTTPClient http;
  http.begin("https://api.sarvam.ai/text-to-speech/stream");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("api-subscription-key", SARVAM_API_KEY);
  // Sarvam's streaming TTS can pause for several seconds mid-generation on a
  // longer paragraph. HTTPClient's default read timeout (~5s,
  // HTTPCLIENT_DEFAULT_TCP_TIMEOUT) is shorter than that pause can be, so a
  // normal mid-generation gap trips HTTPC_ERROR_READ_TIMEOUT (-11) and
  // writeToStream() gives up early, truncating the response — this is a
  // socket-read timeout, NOT a WavStreamPlayer/aborted issue (aborted stays
  // false; whatever audio did arrive still plays out and finish() reports
  // "done", which is why this was easy to miss). Give it real headroom.
  http.setConnectTimeout(10000);
  http.setTimeout(20000);

  JsonDocument req;
  req["text"] = text;
  // v4 Flash for Hindi and English; other languages stay on v3. Each model has its own voice names.
  String ttsLang = ttsLanguageCode(detectedLanguageCode);
  bool useV4 = (ttsLang == "hi-IN" || ttsLang == "en-IN");
  req["model"] = useV4 ? "bulbul:v4-flash" : "bulbul:v3";
  req["target_language_code"] = ttsLang;
  req["speaker"] = ttsLang == "hi-IN" ? "simran_hi_conversation"
                 : ttsLang == "en-IN" ? "simran_en_conversation" : "simran";
  req["pace"] = 1;
  req["speech_sample_rate"] = TTS_SAMPLE_RATE;
  req["output_audio_codec"] = "wav";

  String reqBody;
  serializeJson(req, reqBody);
  Serial.println("Sending to Sarvam TTS (streaming playback)...");
  int httpCode = http.POST(reqBody);
  if (httpCode == 200) {
    WavStreamPlayer player(I2S_SPK_PORT, TTS_SAMPLE_RATE);
    int written = http.writeToStream(&player);
    if (written < 0) {
      // HTTPClient-level error (e.g. -11 = HTTPC_ERROR_READ_TIMEOUT, a socket
      // read stall) — distinct from a short/zero return out of
      // WavStreamPlayer::write(). Whatever audio had already streamed in
      // will still play out cleanly below; this just flags it as truncated.
      Serial.printf("TTS stream error: %d (%s) - response likely truncated early\n",
                    written, http.errorToString(written).c_str());
    }
    Serial.printf("TTS stream bytes consumed: %d\n", written);
    if (player.aborted) {
      Serial.println("TTS streaming aborted; incomplete or unsupported audio was not completed.");
    } else if (!player.headerDone) {
      Serial.println("TTS response ended before a valid WAV data chunk was found.");
    } else if (!player.finish()) {
      Serial.println("TTS playback did not finish cleanly.");
    }
  } else {
    Serial.printf("TTS HTTP error: %d\n", httpCode);
    Serial.println(http.getString());
  }
  http.end();
}
// ============================================================================
// MAIN LOOP — with per-stage latency timing (STT / Groq / TTS)
// ============================================================================

static bool followUpActive = false;   // true = Ruby is in a conversation, listening without "Hey Ruby"

// Short sign-offs end the conversation (Ruby still answers them first)
static bool isEndPhrase(String t) {
  t.toLowerCase();
  if (t.length() > 40) return false;
  const char* phrases[] = {"that's all", "thats all", "that is all", "thank you", "thanks",
                           "stop listening", "goodbye", "bye", "bas itna", "shukriya", "dhanyavad"};
  for (const char* p : phrases) if (t.indexOf(p) >= 0) return true;
  return false;
}

// Words one proactive message with the LLM. Returns "" if there is nothing to say.
static String composeProactive(const ProactiveEvent& ev) {
  HTTPClient http;
  http.begin("https://api.groq.com/openai/v1/chat/completions");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", groqAuthHeader());

  JsonDocument req;
  req["model"] = "openai/gpt-oss-20b";
  req["reasoning_effort"] = "low";
  req["max_completion_tokens"] = 300;
  JsonArray messages = req["messages"].to<JsonArray>();
  JsonObject sys = messages.add<JsonObject>();
  sys["role"] = "system";
  sys["content"] = "You are Ruby, a voice assistant speaking first, unprompted. " + getTimePromptText() +
                   getLongTermMemoryPromptText() + RUBY_PERSONALITY + "Reply with one short spoken sentence in " +
                   languageName(detectedLanguageCode) +
                   ", in its native script, with no tags, markdown or emojis. Vary your wording.";
  JsonObject user = messages.add<JsonObject>();
  user["role"] = "user";
  user["content"] = ev.instruction;

  String body, reply;
  serializeJson(req, body);
  int code = http.POST(body);
  for (int retry = 0; retry < 2 && code == 429; retry++) {
    String b429 = http.getString();
    if (groqSwitchKeyIfDailyLimit(b429)) http.addHeader("Authorization", groqAuthHeader());
    else delay(2000);
    code = http.POST(body);
  }
  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) reply = doc["choices"][0]["message"]["content"] | "";
  } else {
    Serial.printf("Proactive Groq error: %d\n", code);
  }
  http.end();
  reply.trim();
  if (reply == "NONE") return "";
  return reply.length() ? reply : ev.fallback;
}

void loop() {
  bool buttonPressed = (digitalRead(BUTTON_PIN) == LOW);

  // Proactive mode: only while idle, then listen for a reply without "Hey Ruby"
  ProactiveEvent ev;
  if (!buttonPressed && !followUpActive && proactiveNext(ev)) {
    String msg = composeProactive(ev);
    if (msg.length() > 0) {
      if (memCount > 0 && millis() - memLastUseMs > MEMORY_IDLE_RESET_MS) memoryClear();
      memoryAdd("(Ruby spoke first. Reason: " + ev.instruction + ")", msg);   // so "snooze that" makes sense
      speakWithSarvamTTS(msg);
      followUpActive = true;
    }
    return;
  }
  bool wakeTriggered = !buttonPressed && !followUpActive && listenForWakeWord();   // blocks ~250 ms while listening
  bool inFollowUp    = !buttonPressed && followUpActive;

  if (buttonPressed || wakeTriggered || inFollowUp) {
    bool answered = false;
    bool endConversation = false;

    if (buttonPressed) {
      followUpActive = false;
      setListeningLed(true);
      recordWhileHeld();
      setListeningLed(false);
    } else if (inFollowUp) {
      delay(FOLLOWUP_SETTLE_MS);                   // let the echo of Ruby's own voice die down
      setListeningLed(true);
      recordUntilSilence(FOLLOWUP_WINDOW_MS);
      setListeningLed(false);
    } else {
      setListeningLed(true);
      recordUntilSilence(VAD_NO_SPEECH_TIMEOUT_MS);
      setListeningLed(false);
    }

    if (samplesRecorded > SAMPLE_RATE / 4) {   // ignore accidental taps < 0.25s
      unsigned long sttStart = millis();
      String transcript = sendToSarvamSTT();
      unsigned long sttMs = millis() - sttStart;
      Serial.printf("[TIMING] STT: %lu ms\n", sttMs);

      if (transcript.length() > 0) {
        unsigned long groqStart = millis();
        String reply = askRuby(transcript);
        unsigned long groqMs = millis() - groqStart;
        Serial.printf("[TIMING] Groq: %lu ms\n", groqMs);

        reply = processMemoryTags(reply);
        reply = proactiveProcessTags(reply);
        reply = remoteProcessTags(reply);
        reply = scenesProcessTags(reply);
        reply = parseAndExecuteActions(reply);

        unsigned long ttsStart = millis();
        speakWithSarvamTTS(reply);
        unsigned long ttsMs = millis() - ttsStart;
        Serial.printf("[TIMING] TTS (download + playback): %lu ms\n", ttsMs);
        Serial.printf("[TIMING] Total (STT + Groq + TTS): %lu ms\n", sttMs + groqMs + ttsMs);

        answered = true;
        endConversation = isEndPhrase(transcript);
      } else {
        Serial.println("Empty transcript, skipping LLM/TTS calls to save credits.");
      }
    } else {
      Serial.println(inFollowUp ? "No follow-up heard." : "Too short, ignored.");
    }

#if FOLLOWUP_ENABLED
    followUpActive = answered && !endConversation;
#else
    followUpActive = false;
#endif
    if (!followUpActive) {
      Serial.println("Back to waiting for 'Hey Ruby'.");
      resumeWakeWordListening();   // flush mic + reset wake-word state
    }
  }
}