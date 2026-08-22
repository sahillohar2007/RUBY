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
#include <Stream.h>
#include "secrets.h"
#include "hardware_registry.h"
#include "rgb_led.h"   // for rgbGetStatusText() — lets the LLM answer "what color is it" from live state

// Minimal in-memory Stream so we can use HTTPClient::writeToStream(), which correctly
// de-chunks HTTP chunked transfer-encoding (Sarvam's /stream endpoint uses it). Reading
// the raw socket directly captures the chunk-size/CRLF framing bytes mixed into the
// audio data, which corrupts the WAV — writeToStream() handles that for us.
class BufferStream : public Stream {
public:
  uint8_t* buf;
  size_t cap;
  size_t len = 0;
  bool overflowed = false;   // set true the moment we have to refuse/clamp a write
  BufferStream(uint8_t* b, size_t c) : buf(b), cap(c) {}
  size_t write(uint8_t b) override {
    if (len < cap) { buf[len++] = b; return 1; }
    overflowed = true;
    return 0;
  }
  size_t write(const uint8_t* data, size_t size) override {
    size_t n = min(size, cap - len);
    if (n < size) overflowed = true;   // caller tried to write more than we had room for
    memcpy(buf + len, data, n);
    len += n;
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  void flush() override {}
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

#define SAMPLE_RATE       16000
#define MAX_RECORD_SECONDS 12                         // hard cap so PSRAM buffer has a fixed size
#define SAMPLES_MAX        (SAMPLE_RATE * MAX_RECORD_SECONDS)
#define TTS_SAMPLE_RATE    16000                        // ask Sarvam TTS for 16kHz (cheaper/smaller than 24kHz default)

int16_t* audioBuffer;     // PSRAM, filled during recording
size_t   samplesRecorded = 0;

// Very small conversation memory so the LLM has context (keeps cost/latency down)
String lastUserMsg = "";
String lastAssistantMsg = "";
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
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(400);
    Serial.print(".");
  }
  Serial.println("\nConnected: " + WiFi.localIP().toString());
}

void setupMic() {
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 256,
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
    .dma_buf_count = 8,
    .dma_buf_len = 256,
    .use_apll = false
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

void setup() {
  Serial.begin(115200);
  delay(1000);

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  audioBuffer = (int16_t*) ps_malloc(SAMPLES_MAX * sizeof(int16_t));
  if (!audioBuffer) {
    Serial.println("PSRAM allocation failed! Enable PSRAM in board settings (Tools > PSRAM > OPI PSRAM).");
    while (1) delay(1000);
  }

  setupWiFi();
  setupMic();
  setupSpeaker();
  setupHardware();

  Serial.println("Ready. Hold the button and speak, then release.");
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
    "saaras:v3\r\n";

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

  size_t totalLen = modelField.length() + modeField.length() + langField.length() + fileHeader.length()
                     + sizeof(wavHeader) + pcmBytes + fileFooter.length();

  uint8_t* body = (uint8_t*) ps_malloc(totalLen);
  if (!body) {
    Serial.println("Failed to allocate STT body buffer!");
    http.end();
    return "";
  }

  size_t offset = 0;
  memcpy(body + offset, modelField.c_str(), modelField.length()); offset += modelField.length();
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

String askGroq(const String& userText) {
  HTTPClient http;
  // Standard Chat Completions endpoint (NOT /v1/responses). See MODEL NOTE
  // below for why the endpoint choice matters here too.
  http.begin("https://api.groq.com/openai/v1/chat/completions");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", "Bearer " + String(GROQ_API_KEY));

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

  JsonObject sysMsg = messages.add<JsonObject>();
  sysMsg["role"] = "system";
  sysMsg["content"] =
    "Your name is Ruby,You are a helpful, general-purpose voice assistant. You can chat, answer questions on any "
    "topic (science, history, general knowledge, advice, etc.), and you ALSO have direct GPIO/servo/OLED "
    "hardware control as an extra ability — hardware control is one thing you can do, not the only "
    "thing you are. Never refuse or deflect a question just because it isn't about hardware; answer "
    "normally like any knowledgeable assistant would, in your usual 1-3 short spoken sentences.\n"
    "When (and only when) the user actually asks for a hardware action, you can control it using "
    "these generic action tags:\n" +
    buildActionDescriptions() +   // concatenates every registered component's own prompt fragment
    getReservedPinsPromptText() +
    rgbGetStatusText() +   // live state, e.g. "currently ON, color R=255 G=0 B=0 (red)" — lets the
                            // model answer "what color is it right now" without any tag at all
    "If the user asks about current hardware state (e.g. \"what color is it\", \"is the LED on\"), "
    "answer directly from the state info above — do not emit any tags for a pure state question.\n"
    "Include the exact tag(s) anywhere in your reply when hardware action is needed, then give "
    "a short natural spoken confirmation that mentions everything you did. Only act when the user "
    "actually asked for it, and never invent actions the user didn't request. For non-hardware "
    "questions, just answer directly — do not include any tags at all.\n"
    "The user's message below is a Romanized (Latin-script) transliteration of speech that "
    "was detected as " + languageName(detectedLanguageCode) +
    ". Understand it as " + languageName(detectedLanguageCode) + " (or Hinglish if that's what it is), "
    "and reply in " + languageName(detectedLanguageCode) + ". " +
    (detectedLanguageCode == "en-IN" ?
      "Reply in plain English." :
      "Write your reply in " + languageName(detectedLanguageCode) + "'s native script (e.g. Devanagari for Hindi/Marathi), not Roman letters.") +
    " Keep replies in plain conversational text with no markdown, emojis, or special "
    "symbols, and keep them to 1-3 short sentences since they will be converted to speech.";

  // tiny rolling memory (one turn) so replies stay on-topic without ballooning token usage
  if (lastUserMsg.length() > 0) {
    JsonObject prevUser = messages.add<JsonObject>();
    prevUser["role"] = "user";
    prevUser["content"] = lastUserMsg;

    JsonObject prevAssistant = messages.add<JsonObject>();
    prevAssistant["role"] = "assistant";    prevAssistant["content"] = lastAssistantMsg;
  }

  JsonObject userMsg = messages.add<JsonObject>();
  userMsg["role"] = "user";
  userMsg["content"] = userText;

  String reqBody;
  serializeJson(req, reqBody);

  Serial.println("Asking Groq...");
  int httpCode = http.POST(reqBody);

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
    Serial.println(http.getString());
  }
  http.end();

  if (reply.length() > 0) {
    lastUserMsg = userText;
    lastAssistantMsg = reply;
  }
  return reply;
}

// ============================================================================
// STEP 3: Sarvam TTS — reply text -> WAV bytes -> play on MAX98357A
// ============================================================================

#define TTS_MAX_SECONDS 60
#define TTS_MAX_BYTES (TTS_SAMPLE_RATE * 2 * TTS_MAX_SECONDS)   // cap: 60s of 16-bit mono audio (~1.92MB), well within PSRAM headroom

void playWav(uint8_t* wavData, size_t wavLen);

void speakWithSarvamTTS(const String& text) {
  if (text.length() == 0) return;

  HTTPClient http;
  // /stream returns raw audio bytes directly (no JSON/base64 wrapper) -> simplest for the ESP32
  http.begin("https://api.sarvam.ai/text-to-speech/stream");
  http.addHeader("Content-Type", "application/json");
  http.addHeader("api-subscription-key", SARVAM_API_KEY);

  JsonDocument req;
  req["text"] = text;
  req["model"] = "bulbul:v3";
  req["target_language_code"] = ttsLanguageCode(detectedLanguageCode);   // matches the language the user actually spoke
  req["speaker"] = "simran";                // default voice for bulbul:v3; swap for any name from the list below
  // valid bulbul:v3 speakers: aditya, ritu, ashutosh, priya, neha, rahul, pooja, rohan,
  // simran, kavya, amit, dev, ishita, shreya, ratan, varun, manan, sumit, roopa, kabir,
  // aayan, shubh, advait, anand, tanya, tarun, sunny, mani, gokul, vijay, shruti, suhani,
  // mohit, kavitha, rehan, soham, rupali, niharika
  req["pace"] = 1;
  req["speech_sample_rate"] = TTS_SAMPLE_RATE;
  req["output_audio_codec"] = "wav";       // ask for WAV, not mp3 — ESP32 can't decode mp3 without extra libs

  String reqBody;
  serializeJson(req, reqBody);

  Serial.println("Sending to Sarvam TTS (stream)...");
  int httpCode = http.POST(reqBody);

  if (httpCode == 200) {
    uint8_t* wavBytes = (uint8_t*) ps_malloc(TTS_MAX_BYTES);
    if (!wavBytes) {
      Serial.println("Failed to allocate TTS audio buffer!");
      http.end();
      return;
    }

    BufferStream memStream(wavBytes, TTS_MAX_BYTES);
    int written = http.writeToStream(&memStream);   // handles chunked de-framing internally
    size_t total = memStream.len;

    if (written < 0) {
      Serial.printf("writeToStream error: %d\n", written);
    }

    Serial.printf("Received %u bytes of audio.\n", (unsigned)total);

    if (memStream.overflowed) {
      // The response was longer than TTS_MAX_BYTES (%d seconds) and got cut off mid-download.
      // Playing it would just repeat the old silent-truncation bug, so refuse instead.
      Serial.printf("TTS response exceeded the %ds buffer cap (TTS_MAX_BYTES) and was cut off "
                     "mid-download — refusing to play partial audio. "
                     "Increase TTS_MAX_SECONDS if replies are regularly this long.\n", TTS_MAX_SECONDS);
    } else if (total > 44) {
      playWav(wavBytes, total);
    } else {
      Serial.println("No usable audio data received, skipping playback.");
    }
    free(wavBytes);
  } else {
    Serial.printf("TTS HTTP error: %d\n", httpCode);
    Serial.println(http.getString());
  }
  http.end();
}

// Parses a WAV file's chunks to find the real "data" payload (instead of assuming a
// fixed 44-byte header — Sarvam's WAV can include extra chunks before the audio data,
// and blindly skipping 44 bytes misaligns every sample after it, which sounds like
// static/crackle). Also reads the actual sample rate from the "fmt " chunk and
// reconfigures I2S to match, in case it differs from what we requested.
void playWav(uint8_t* wavData, size_t wavLen) {
  if (wavLen < 12 || memcmp(wavData, "RIFF", 4) != 0 || memcmp(wavData + 8, "WAVE", 4) != 0) {
    Serial.println("Not a valid WAV file, skipping playback.");
    return;
  }

  size_t offset = 12;
  uint32_t sampleRate = TTS_SAMPLE_RATE;
  uint8_t* pcm = nullptr;
  size_t pcmBytes = 0;

  while (offset + 8 <= wavLen) {
    char chunkId[5] = {0};
    memcpy(chunkId, wavData + offset, 4);
    uint32_t chunkSize;
    memcpy(&chunkSize, wavData + offset + 4, 4);
    size_t chunkDataStart = offset + 8;

    if (memcmp(chunkId, "fmt ", 4) == 0 && chunkDataStart + 8 <= wavLen) {
      memcpy(&sampleRate, wavData + chunkDataStart + 4, 4);  // sampleRate is bytes 4..7 of fmt chunk
    } else if (memcmp(chunkId, "data", 4) == 0) {
      pcm = wavData + chunkDataStart;
      pcmBytes = min((size_t)chunkSize, wavLen - chunkDataStart);
      break;
    }

    offset = chunkDataStart + chunkSize + (chunkSize % 2);  // chunks are word-aligned
  }

  if (!pcm || pcmBytes == 0) {
    Serial.println("No 'data' chunk found in WAV, skipping playback.");
    return;
  }

  if (sampleRate != TTS_SAMPLE_RATE) {
    Serial.printf("WAV sample rate is %u, reconfiguring I2S (was %d)...\n", sampleRate, TTS_SAMPLE_RATE);
    i2s_set_sample_rates(I2S_SPK_PORT, sampleRate);
  }

  int16_t* samples = (int16_t*)pcm;
  size_t numSamples = pcmBytes / sizeof(int16_t);

  Serial.printf("Playing %.2f seconds of audio...\n", (float)numSamples / sampleRate);

  const size_t CHUNK = 256;
  int16_t stereoChunk[CHUNK * 2];
  size_t written = 0;

  while (written < numSamples) {
    size_t n = min(CHUNK, numSamples - written);
    for (size_t i = 0; i < n; i++) {
      stereoChunk[i * 2] = samples[written + i];       // left
      stereoChunk[i * 2 + 1] = samples[written + i];   // right
    }
    size_t bytesWritten = 0;
    i2s_write(I2S_SPK_PORT, stereoChunk, n * 2 * sizeof(int16_t), &bytesWritten, portMAX_DELAY);
    written += n;
  }

  // The I2S peripheral keeps cycling its DMA buffer ring continuously (it's the bus
  // master, so BCLK/WS never stop). Without this, the last ~2048 samples worth of
  // buffers keep re-transmitting their stale contents in a loop after real audio ends
  // — which is heard as the last word repeating. Pushing silence through flushes them.
  {
    const size_t SILENCE_SAMPLES = 256 * 8;  // matches dma_buf_len * dma_buf_count
    int16_t silenceChunk[256 * 2] = {0};
    size_t silenceWritten = 0;
    while (silenceWritten < SILENCE_SAMPLES) {
      size_t n = min((size_t)256, SILENCE_SAMPLES - silenceWritten);
      size_t bw = 0;
      i2s_write(I2S_SPK_PORT, silenceChunk, n * 2 * sizeof(int16_t), &bw, portMAX_DELAY);
      silenceWritten += n;
    }
  }

  if (sampleRate != TTS_SAMPLE_RATE) {
    i2s_set_sample_rates(I2S_SPK_PORT, TTS_SAMPLE_RATE);  // restore default for next call
  }
  Serial.println("Playback done.");
}

// ============================================================================
// MAIN LOOP — with per-stage latency timing (STT / Groq / TTS)
// ============================================================================

void loop() {
  // Note: continuous blinking no longer needs a call here — it runs on its
  // own FreeRTOS task on core 0 (started in setupHardware()), independent
  // of this loop. See blink_task.cpp.

  if (digitalRead(BUTTON_PIN) == LOW) {
    recordWhileHeld();

    if (samplesRecorded > SAMPLE_RATE / 4) {   // ignore accidental taps < 0.25s
      unsigned long sttStart = millis();
      String transcript = sendToSarvamSTT();
      unsigned long sttMs = millis() - sttStart;
      Serial.printf("[TIMING] STT: %lu ms\n", sttMs);

      if (transcript.length() > 0) {
        unsigned long groqStart = millis();
        String reply = askGroq(transcript);
        unsigned long groqMs = millis() - groqStart;
        Serial.printf("[TIMING] Groq: %lu ms\n", groqMs);

        reply = parseAndExecuteActions(reply);   // run any GPIO/servo/OLED action, strip tags before speaking

        // Note: this includes both the network download AND local speaker playback,
        // since that's the full "TTS step" as experienced. If you want just the wait
        // before audio starts (excluding playback time), add a split timestamp inside
        // speakWithSarvamTTS() right after http.writeToStream() returns.
        unsigned long ttsStart = millis();
        speakWithSarvamTTS(reply);
        unsigned long ttsMs = millis() - ttsStart;
        Serial.printf("[TIMING] TTS (download + playback): %lu ms\n", ttsMs);

        Serial.printf("[TIMING] Total (STT + Groq + TTS): %lu ms\n", sttMs + groqMs + ttsMs);
      } else {
        Serial.println("Empty transcript, skipping LLM/TTS calls to save credits.");
      }
    } else {
      Serial.println("Too short, ignored.");
    }
  }
  delay(20);
}