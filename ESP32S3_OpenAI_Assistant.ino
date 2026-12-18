
/*
 ==========================================================
       JARVIS AI VOICE ASSISTANT - STANDALONE V1
 ==========================================================

 BOARD       : ESP32-S3 N16R8
 MICROPHONE  : INMP441
 AMPLIFIER   : MAX98357A
 SPEAKER     : 8 Ohm / 0.5 Watt

 FEATURES:
 - Automatic speech detection
 - Automatic recording
 - OpenAI Whisper STT
 - GPT-4o-mini AI
 - Google TTS
 - Automatic repeat listening
 - No computer required after flashing
 - No button / no OLED

 LIBRARIES:
 - ArduinoJson
 - ESP32-audioI2S

 ESP32 Arduino Core: 3.x
 PSRAM: OPI PSRAM
 ==========================================================
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "Audio.h"
#include "driver/i2s_std.h"
#include "driver/i2s_common.h"
#include <math.h>
#include <cstring>

// ==========================================================
// 1. EDIT ONLY THESE THREE SETTINGS
// ==========================================================

const char* WIFI_SSID = "YOUR_WIFI";
const char* WIFI_PASS = "YOUR_PASSWORD";
const char* OPENAI_API_KEY = "YOUR_OPENAI_API_KEY";

// ==========================================================
// 2. YOUR ORIGINAL CIRCUIT - DO NOT CHANGE
// ==========================================================

// INMP441
#define MIC_BCLK 6
#define MIC_WS   5
#define MIC_SD   4

// MAX98357A
#define SPK_BCLK 15
#define SPK_LRC  7
#define SPK_DIN  16

// ==========================================================
// 3. AUDIO CONFIGURATION
// ==========================================================

static const uint32_t SAMPLE_RATE = 16000;

static const int MAX_RECORD_SECONDS = 8;

static const int MAX_SAMPLES =
  SAMPLE_RATE * MAX_RECORD_SECONDS;

static const int VAD_THRESHOLD = 650;

// Silence required to finish recording
static const uint32_t SILENCE_MS = 1200;

// Minimum recording duration
static const uint32_t MIN_RECORD_MS = 600;

// Maximum wait for speech after boot
static const uint32_t MAX_WAIT_MS = 30000;

// Conservative starting volume
static const uint8_t SPEAKER_VOLUME = 5;

Audio audio;

i2s_chan_handle_t mic_chan = NULL;

bool micReady = false;
bool speakerBusy = false;

int16_t* pcmBuffer = nullptr;

// ==========================================================
// 4. WAV HEADER
// ==========================================================

struct __attribute__((packed)) WavHeader {

  char riff[4];
  uint32_t chunkSize;

  char wave[4];
  char fmt[4];

  uint32_t subchunk1Size;
  uint16_t audioFormat;
  uint16_t numChannels;

  uint32_t sampleRate;
  uint32_t byteRate;

  uint16_t blockAlign;
  uint16_t bitsPerSample;

  char data[4];
  uint32_t dataSize;
};

// ==========================================================
// 5. MICROPHONE INITIALIZATION
// ==========================================================

bool initMicrophone() {

  i2s_chan_config_t channelConfig =
    I2S_CHANNEL_DEFAULT_CONFIG(
      I2S_NUM_1,
      I2S_ROLE_MASTER
    );

  channelConfig.dma_desc_num = 8;
  channelConfig.dma_frame_num = 256;
  channelConfig.auto_clear = true;

  esp_err_t result = i2s_new_channel(
    &channelConfig,
    NULL,
    &mic_chan
  );

  if (result != ESP_OK) {
    Serial.printf("MIC CHANNEL ERROR: %d\n", result);
    return false;
  }

  i2s_std_config_t config = {

    .clk_cfg =
      I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),

    .slot_cfg =
      I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        I2S_DATA_BIT_WIDTH_32BIT,
        I2S_SLOT_MODE_MONO
      ),

    .gpio_cfg = {

      .mclk = I2S_GPIO_UNUSED,

      .bclk = (gpio_num_t)MIC_BCLK,

      .ws = (gpio_num_t)MIC_WS,

      .dout = I2S_GPIO_UNUSED,

      .din = (gpio_num_t)MIC_SD,

      .invert_flags = {
        .mclk_inv = false,
        .bclk_inv = false,
        .ws_inv = false
      }
    }
  };

  // INMP441 L/R must be connected to GND.
  config.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

  result = i2s_channel_init_std_mode(
    mic_chan,
    &config
  );

  if (result != ESP_OK) {
    Serial.printf("MIC CONFIG ERROR: %d\n", result);
    return false;
  }

  result = i2s_channel_enable(mic_chan);

  if (result != ESP_OK) {
    Serial.printf("MIC ENABLE ERROR: %d\n", result);
    return false;
  }

  Serial.println("INMP441 READY");

  return true;
}

// ==========================================================
// 6. MICROPHONE READ + VOICE ACTIVITY DETECTION
// ==========================================================

bool readMicChunk(
  int16_t* output,
  size_t* sampleCount,
  float* level
) {

  int32_t raw[256];

  size_t bytesRead = 0;

  esp_err_t result = i2s_channel_read(
    mic_chan,
    raw,
    sizeof(raw),
    &bytesRead,
    100 / portTICK_PERIOD_MS
  );

  if (result != ESP_OK || bytesRead == 0) {
    return false;
  }

  size_t count = bytesRead / sizeof(int32_t);

  if (count > 256) count = 256;

  double sum = 0;

  for (size_t i = 0; i < count; i++) {

    // Convert INMP441 24-bit sample to signed 16-bit PCM.
    int16_t sample = (int16_t)(raw[i] >> 14);

    output[i] = sample;

    sum += (double)sample * sample;
  }

  *sampleCount = count;

  *level = sqrt(sum / count);

  return true;
}

// ==========================================================
// 7. AUTOMATIC SPEECH RECORDING
// ==========================================================

bool captureSpeech(
  uint8_t** output,
  size_t* outputLength
) {

  if (!pcmBuffer) {
    Serial.println("PSRAM BUFFER NOT AVAILABLE");
    return false;
  }

  int16_t temporary[256];

  size_t count = 0;

  float level = 0;

  size_t written = 0;

  bool recording = false;

  int voiceChunks = 0;

  uint32_t recordingStart = 0;

  uint32_t lastVoice = 0;

  uint32_t waitStart = millis();

  Serial.println();
  Serial.println("JARVIS LISTENING...");
  Serial.println("Speak normally.");

  while (true) {

    size_t samples = 0;

    if (!readMicChunk(
      temporary,
      &samples,
      &level
    )) {
      continue;
    }

    uint32_t now = millis();

    bool voiceDetected =
      level > VAD_THRESHOLD;

    // ------------------------------------------------------
    // WAIT FOR SPEECH
    // ------------------------------------------------------

    if (!recording) {

      if (voiceDetected) {

        voiceChunks++;

      } else {

        voiceChunks = 0;

      }

      if (voiceChunks >= 2) {

        recording = true;

        recordingStart = now;
        lastVoice = now;

        Serial.println("SPEECH DETECTED!");
      }

      if (now - waitStart > MAX_WAIT_MS) {

        waitStart = now;

        Serial.println("Still listening...");

      }

      continue;
    }

    // ------------------------------------------------------
    // RECORD SPEECH
    // ------------------------------------------------------

    if (voiceDetected) {
      lastVoice = now;
    }

    for (size_t i = 0; i < samples; i++) {

      if (written < MAX_SAMPLES) {

        pcmBuffer[written++] = temporary[i];

      }

    }

    uint32_t duration = now - recordingStart;

    // Stop after silence, or maximum recording duration.
    if (
      (now - lastVoice >= SILENCE_MS &&
       duration >= MIN_RECORD_MS) ||

      duration >= MAX_RECORD_SECONDS * 1000UL
    ) {

      break;

    }
  }

  Serial.println("RECORDING FINISHED");

  if (written < SAMPLE_RATE / 2) {
    Serial.println("RECORDING TOO SHORT");
    return false;
  }

  // --------------------------------------------------------
  // BUILD WAV FILE
  // --------------------------------------------------------

  size_t dataBytes = written * sizeof(int16_t);

  size_t wavLength =
    sizeof(WavHeader) + dataBytes;

  uint8_t* wav = (uint8_t*)ps_malloc(wavLength);

  if (!wav) {
    Serial.println("WAV ALLOCATION FAILED");
    return false;
  }

  WavHeader header = {};

  memcpy(header.riff, "RIFF", 4);
  memcpy(header.wave, "WAVE", 4);
  memcpy(header.fmt, "fmt ", 4);
  memcpy(header.data, "data", 4);

  header.subchunk1Size = 16;
  header.audioFormat = 1;
  header.numChannels = 1;

  header.sampleRate = SAMPLE_RATE;
  header.bitsPerSample = 16;

  header.blockAlign = 2;
  header.byteRate = SAMPLE_RATE * 2;

  header.dataSize = dataBytes;
  header.chunkSize = 36 + dataBytes;

  memcpy(wav, &header, sizeof(header));

  memcpy(
    wav + sizeof(header),
    pcmBuffer,
    dataBytes
  );

  *output = wav;
  *outputLength = wavLength;

  Serial.printf(
    "WAV READY: %u bytes\n",
    (unsigned)wavLength
  );

  return true;
}

// ==========================================================
// 8. OPENAI SPEECH TO TEXT
// ==========================================================

String transcribeAudio(
  uint8_t* wav,
  size_t wavLength
) {

  if (WiFi.status() != WL_CONNECTED) {
    return "";
  }

  WiFiClientSecure client;

  client.setInsecure();

  HTTPClient http;

  http.setTimeout(45000);

  if (!http.begin(
    client,
    "https://api.openai.com/v1/audio/transcriptions"
  )) {

    Serial.println("WHISPER CONNECTION FAILED");

    return "";
  }

  String boundary = "----JARVIS_AUDIO_BOUNDARY";

  String head =
    "--" + boundary + "\r\n"
    "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
    "whisper-1\r\n"
    "--" + boundary + "\r\n"
    "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
    "Content-Type: audio/wav\r\n\r\n";

  String tail =
    "\r\n--" + boundary + "--\r\n";

  size_t totalLength =
    head.length() + wavLength + tail.length();

  uint8_t* payload =
    (uint8_t*)ps_malloc(totalLength);

  if (!payload) {

    http.end();

    Serial.println("UPLOAD BUFFER FAILED");

    return "";
  }

  size_t offset = 0;

  memcpy(
    payload + offset,
    head.c_str(),
    head.length()
  );

  offset += head.length();

  memcpy(
    payload + offset,
    wav,
    wavLength
  );

  offset += wavLength;

  memcpy(
    payload + offset,
    tail.c_str(),
    tail.length()
  );

  http.addHeader(
    "Authorization",
    String("Bearer ") + OPENAI_API_KEY
  );

  http.addHeader(
    "Content-Type",
    "multipart/form-data; boundary=" + boundary
  );

  Serial.println("SENDING AUDIO TO OPENAI...");

  int status = http.POST(
    payload,
    totalLength
  );

  free(payload);

  String transcript = "";

  if (status == 200) {

    String response = http.getString();

    DynamicJsonDocument doc(8192);

    if (
      deserializeJson(doc, response) ==
      DeserializationError::Ok
    ) {

      transcript = doc["text"] | "";

    }

  } else {

    Serial.printf("WHISPER ERROR: %d\n", status);

    Serial.println(http.getString());

  }

  http.end();

  transcript.trim();

  return transcript;
}

// ==========================================================
// 9. GPT-4o-mini
// ==========================================================

String askAI(const String& question) {

  if (WiFi.status() != WL_CONNECTED) {
    return "";
  }

  WiFiClientSecure client;

  client.setInsecure();

  HTTPClient http;

  http.setTimeout(30000);

  if (!http.begin(
    client,
    "https://api.openai.com/v1/chat/completions"
  )) {
    return "";
  }

  http.addHeader(
    "Content-Type",
    "application/json"
  );

  http.addHeader(
    "Authorization",
    String("Bearer ") + OPENAI_API_KEY
  );

  DynamicJsonDocument requestDoc(4096);

  requestDoc["model"] = "gpt-4o-mini";

  requestDoc["max_tokens"] = 180;

  JsonArray messages =
    requestDoc.createNestedArray("messages");

  JsonObject system =
    messages.createNestedObject();

  system["role"] = "system";

  system["content"] =
    "You are JARVIS, a friendly voice assistant. "
    "Answer in the same language as the user. "
    "Support Hindi, English and Hinglish. "
    "Keep answers concise and natural for speech.";

  JsonObject user =
    messages.createNestedObject();

  user["role"] = "user";

  user["content"] = question;

  String body;

  serializeJson(requestDoc, body);

  Serial.println("ASKING GPT-4o-mini...");

  int status = http.POST(body);

  String answer = "";

  if (status == 200) {

    String response = http.getString();

    DynamicJsonDocument responseDoc(8192);

    if (
      deserializeJson(responseDoc, response) ==
      DeserializationError::Ok
    ) {

      answer =
        responseDoc["choices"][0]["message"]["content"]
        | "";

    }

  } else {

    Serial.printf("GPT ERROR: %d\n", status);

    Serial.println(http.getString());

  }

  http.end();

  answer.trim();

  return answer;
}

// ==========================================================
// 10. TEXT TO SPEECH
// ==========================================================

void speakAnswer(String text) {

  text.trim();

  if (!text.length()) return;

  speakerBusy = true;

  // Mic is disabled before speaker playback.
  i2s_channel_disable(mic_chan);

  audio.stopSong();

  audio.setPinout(
    SPK_BCLK,
    SPK_LRC,
    SPK_DIN
  );

  audio.setVolume(SPEAKER_VOLUME);

  Serial.println();
  Serial.println("JARVIS SPEAKING...");

  // Sentence-based chunks.
  int start = 0;

  while (start < text.length()) {

    int end = text.indexOf('.', start);

    if (end < 0) {
      end = text.length() - 1;
    }

    String part = text.substring(
      start,
      end + 1
    );

    part.trim();

    if (part.length()) {

      Serial.println(part);

      bool ok = audio.connecttospeech(
        part.c_str(),
        "en"
      );

      if (ok) {

        uint32_t startedAt = millis();

        bool playbackStarted = false;

        while (millis() - startedAt < 25000) {

          audio.loop();

          if (audio.isRunning()) {
            playbackStarted = true;
          }

          if (
            playbackStarted &&
            !audio.isRunning()
          ) {
            break;
          }

          delay(2);
        }

      } else {

        Serial.println("TTS CONNECTION FAILED");

      }
    }

    start = end + 1;

    while (
      start < text.length() &&
      text[start] == ' '
    ) {
      start++;
    }
  }

  audio.stopSong();

  delay(100);

  speakerBusy = false;

  i2s_channel_enable(mic_chan);

  Serial.println("SPEAKER FINISHED");
}

// ==========================================================
// 11. WIFI
// ==========================================================

void connectWiFi() {

  WiFi.mode(WIFI_STA);

  WiFi.setSleep(false);

  WiFi.begin(
    WIFI_SSID,
    WIFI_PASS
  );

  Serial.print("CONNECTING TO WIFI");

  uint32_t start = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - start < 30000
  ) {

    Serial.print(".");

    delay(500);

  }

  if (WiFi.status() == WL_CONNECTED) {

    Serial.println();
    Serial.println("WIFI CONNECTED");

    Serial.print("IP ADDRESS: ");

    Serial.println(WiFi.localIP());

  } else {

    Serial.println();
    Serial.println("WIFI CONNECTION FAILED");

  }
}

// ==========================================================
// 12. MAIN AI PROCESS
// ==========================================================

void processVoice() {

  uint8_t* wav = nullptr;

  size_t wavLength = 0;

  // 1. Automatic speech capture.
  bool ok = captureSpeech(
    &wav,
    &wavLength
  );

  if (!ok) {
    return;
  }

  // 2. Pause microphone during network processing.
  i2s_channel_disable(mic_chan);

  // 3. Speech to text.
  String question = transcribeAudio(
    wav,
    wavLength
  );

  free(wav);

  if (!question.length()) {

    Serial.println("NO TRANSCRIPTION");

    speakAnswer(
      "Sorry, I could not understand you."
    );

    return;
  }

  Serial.println();
  Serial.println("YOU: " + question);

  // 4. AI response.
  String answer = askAI(question);

  if (!answer.length()) {

    Serial.println("NO AI RESPONSE");

    speakAnswer(
      "Sorry, I could not get an answer."
    );

    return;
  }

  Serial.println();
  Serial.println("AI: " + answer);

  // 5. Text to speech.
  speakAnswer(answer);
}

// ==========================================================
// 13. SETUP
// ==========================================================

void setup() {

  Serial.begin(115200);

  delay(1000);

  Serial.println();
  Serial.println("=================================");
  Serial.println("       JARVIS AI ASSISTANT");
  Serial.println("       STANDALONE VERSION 1");
  Serial.println("=================================");

  if (!psramFound()) {

    Serial.println("ERROR: PSRAM NOT FOUND");

    while (true) {
      delay(1000);
    }

  }

  Serial.println("PSRAM AVAILABLE");

  pcmBuffer = (int16_t*)ps_malloc(
    MAX_SAMPLES * sizeof(int16_t)
  );

  if (!pcmBuffer) {

    Serial.println("PSRAM BUFFER ERROR");

    while (true) {
      delay(1000);
    }

  }

  connectWiFi();

  audio.setPinout(
    SPK_BCLK,
    SPK_LRC,
    SPK_DIN
  );

  audio.setVolume(SPEAKER_VOLUME);

  micReady = initMicrophone();

  if (!micReady) {

    Serial.println("MICROPHONE INITIALIZATION FAILED");

    while (true) {
      delay(1000);
    }

  }

  Serial.println();
  Serial.println("=================================");
  Serial.println("       JARVIS IS READY");
  Serial.println("       AUTOMATIC LISTENING");
  Serial.println("=================================");

}

// ==========================================================
// 14. LOOP
// ==========================================================

void loop() {

  if (WiFi.status() != WL_CONNECTED) {

    Serial.println("WIFI LOST. RECONNECTING...");

    WiFi.disconnect();

    WiFi.begin(
      WIFI_SSID,
      WIFI_PASS
    );

    uint32_t start = millis();

    while (
      WiFi.status() != WL_CONNECTED &&
      millis() - start < 20000
    ) {
      delay(250);
    }

    if (WiFi.status() != WL_CONNECTED) {
      delay(3000);
      return;
    }

    Serial.println("WIFI RESTORED");
  }

  if (!micReady || speakerBusy) {
    delay(10);
    return;
  }

  // Automatic listening. No button or serial command.
  processVoice();

  delay(50);
}
