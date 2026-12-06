#include "audio.h"
#include "config.h"
#include "faces.h"
#include "sounds.h"
#include <driver/i2s.h>
#include <FS.h>
#include <LittleFS.h>
#include <math.h>
#include <string.h>

// RMS that counts as "full volume" for the face animation (tune if bars/mouth look too weak/strong)
#define MIC_LEVEL_FULL_SCALE  2500.0f
#define TTS_LEVEL_FULL_SCALE  5000.0f

static bool i2sInRxMode = false;
static bool i2sInstalled = false;           // is an I2S driver currently installed on port 0?
static uint32_t txBytesAsked = 0, txBytesDone = 0, txErrors = 0;   // speaker diagnostics (see audioSpeakerTest)
static File recFile;
static bool recording = false;
static unsigned long recordStartMs = 0;
static uint32_t recordedBytes = 0;
static float lastRms = 0;
static uint32_t lastChunkMs = 0, chunkSeq = 0, vadSeenSeq = 0;
static float vadNoise = 0, vadThr = 400;
static uint32_t vadCalMs = 0, vadSpeechMs = 0, vadSilenceMs = 0, vadWaitMs = 0, vadTotalMs = 0;
static bool vadSpoke = false;

// ---------- WAV header helpers ----------
struct WavHeader {
  char riff[4] = {'R','I','F','F'};
  uint32_t chunkSize = 0;
  char wave[4] = {'W','A','V','E'};
  char fmt[4] = {'f','m','t',' '};
  uint32_t fmtSize = 16;
  uint16_t audioFormat = 1; // PCM
  uint16_t numChannels = 1;
  uint32_t sampleRate = MIC_SAMPLE_RATE;
  uint32_t byteRate = 0;
  uint16_t blockAlign = 0;
  uint16_t bitsPerSample = MIC_BITS_PER_SAMPLE;
  char data[4] = {'d','a','t','a'};
  uint32_t dataSize = 0;
};

static void writeWavHeaderPlaceholder(File &f, uint32_t sampleRate) {
  WavHeader h;
  h.sampleRate = sampleRate;
  h.byteRate = sampleRate * h.numChannels * (h.bitsPerSample / 8);
  h.blockAlign = h.numChannels * (h.bitsPerSample / 8);
  f.write((uint8_t*)&h, sizeof(h));
}

static void fixUpWavHeader(File &f, uint32_t dataBytes, uint32_t sampleRate) {
  WavHeader h;
  h.sampleRate = sampleRate;
  h.byteRate = sampleRate * h.numChannels * (h.bitsPerSample / 8);
  h.blockAlign = h.numChannels * (h.bitsPerSample / 8);
  h.dataSize = dataBytes;
  h.chunkSize = 36 + dataBytes;
  f.seek(0);
  f.write((uint8_t*)&h, sizeof(h));
}

// ---------- I2S mode switching ----------
static void i2sTeardown();
static bool i2sInstallRx() {
  i2sTeardown();                                      // v14: never install on top of a stale driver
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  cfg.sample_rate = MIC_SAMPLE_RATE;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT; // INMP441 outputs 24-bit in a 32-bit slot
  cfg.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 4;
  cfg.dma_buf_len = 256;
  cfg.use_apll = false;

  i2s_pin_config_t pins = {};
  pins.bck_io_num = PIN_I2S_BCLK;
  pins.ws_io_num = PIN_I2S_WS;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = PIN_I2S_DIN;

  pins.mck_io_num = I2S_PIN_NO_CHANGE;   // v12: a zero-initialised struct meant "MCLK on GPIO0" (the battery pin)
  esp_err_t e1 = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
  esp_err_t e2 = i2s_set_pin(I2S_NUM_0, &pins);
  if (e1 != ESP_OK || e2 != ESP_OK) Serial.printf("[AUDIO] mic I2S setup FAILED (install=%s, pins=%s)\n", esp_err_to_name(e1), esp_err_to_name(e2));
  i2sInstalled = (e1 == ESP_OK);
  i2sInRxMode = true;
  return e1 == ESP_OK && e2 == ESP_OK;
}

static bool i2sInstallTx(uint32_t sampleRate) {
  i2sTeardown();                                      // v14: never install on top of a stale driver
  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX);
  cfg.sample_rate = sampleRate;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT; // v12: both slots carry the sound (MAX98357A averages L+R, so mono-left was half as loud)
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 14;                          // v14: ~150 ms of audio queued, so a slow OLED refresh (I2C) can't starve the speaker
  cfg.dma_buf_len = 256;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;                   // v14: if the data ever runs late, play silence instead of a looping buzz

  i2s_pin_config_t pins = {};
  pins.bck_io_num = PIN_I2S_BCLK;
  pins.ws_io_num = PIN_I2S_WS;
  pins.data_out_num = PIN_I2S_DOUT;
  pins.data_in_num = I2S_PIN_NO_CHANGE;

  pins.mck_io_num = I2S_PIN_NO_CHANGE;
  esp_err_t e1 = i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
  esp_err_t e2 = i2s_set_pin(I2S_NUM_0, &pins);
  if (e1 != ESP_OK || e2 != ESP_OK) Serial.printf("[AUDIO] speaker I2S setup FAILED (install=%s, pins=%s)\n", esp_err_to_name(e1), esp_err_to_name(e2));
  i2sInstalled = (e1 == ESP_OK);
  if (i2sInstalled) i2s_zero_dma_buffer(I2S_NUM_0);
  i2sInRxMode = false;
  return e1 == ESP_OK && e2 == ESP_OK;
}

static void i2sTeardown() {
  if (!i2sInstalled) return;
  i2s_driver_uninstall(I2S_NUM_0);
  i2sInstalled = false;
}

bool audioTxBegin(uint32_t sampleRate) { return i2sInstallTx(sampleRate); }
// Mono samples in, stereo frames out (same sample on left and right slot).
static void i2sWriteMono(const int16_t* samples, size_t count) {
  if (!i2sInstalled) { txErrors++; return; }          // v14: no driver = nothing to write to (setup error was already printed)
  int16_t st[256];                                   // 128 mono samples -> 256 values = 512 bytes of stack
  while (count) {
    size_t n = count > 128 ? 128 : count;
    for (size_t i = 0; i < n; i++) { st[2 * i] = samples[i]; st[2 * i + 1] = samples[i]; }
    size_t written = 0;
    esp_err_t e = i2s_write(I2S_NUM_0, st, n * 2 * sizeof(int16_t), &written, 1000 / portTICK_PERIOD_MS);
    txBytesAsked += n * 2 * sizeof(int16_t); txBytesDone += written;
    static bool warned = false;
    if ((e != ESP_OK || written != n * 2 * sizeof(int16_t)) && !warned) {
      warned = true; txErrors++;
      Serial.printf("[AUDIO] i2s_write problem: %s (wrote %u of %u bytes)\n", esp_err_to_name(e), (unsigned)written, (unsigned)(n * 2 * sizeof(int16_t)));
    }
    samples += n; count -= n;
  }
}
void audioTxWrite(const int16_t* samples, size_t count) { i2sWriteMono(samples, count); }
void audioTxEnd() { i2sTeardown(); }

void audioInit() {
  if (!LittleFS.begin(true)) {
    Serial.println("[FS] LittleFS mount FAILED. Voice recording and AI speech cannot work.");
    Serial.println("[FS] Arduino IDE: Tools > Partition Scheme > 'Huge APP (3MB No OTA/1MB SPIFFS)' (or 'No OTA (2MB APP/2MB SPIFFS)').");
  } else {
    Serial.printf("[FS] LittleFS OK (%u KB free)\n", (unsigned)((LittleFS.totalBytes() - LittleFS.usedBytes()) / 1024));
  }
}

// ---------- Recording ----------
bool startRecording(const char* path) {
  if (!LittleFS.exists("/")) return false;
  soundStop();                                   // a sound effect may still be playing: stop it, then own the speaker/mic bus
  if (!audioBusLock(900)) return false;
  recFile = LittleFS.open(path, "w");
  if (!recFile) { audioBusUnlock(); return false; }
  writeWavHeaderPlaceholder(recFile, MIC_SAMPLE_RATE);
  if (!i2sInstallRx()) { recFile.close(); audioBusUnlock(); Serial.println("[AUDIO] could not start the microphone driver."); return false; }
  recording = true;
  recordStartMs = millis();
  recordedBytes = 0;
  return true;
}

void recordChunk() {
  if (!recording) return;

  static int32_t raw[256];      // 32-bit samples straight off the mic
  static int16_t pcm16[256];    // down-converted to 16-bit for the WAV file
  size_t bytesRead = 0;
  i2s_read(I2S_NUM_0, raw, sizeof(raw), &bytesRead, 20 / portTICK_PERIOD_MS);
  int samples = bytesRead / sizeof(int32_t);
  if (samples <= 0) return;

  for (int i = 0; i < samples; i++) {
    // INMP441 puts 24-bit data left-justified in the 32-bit word
    int32_t v = raw[i] >> MIC_GAIN_SHIFT;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    pcm16[i] = (int16_t)v;
  }
  // loudness -> face (listening bars)
  float acc = 0;
  for (int i = 0; i < samples; i++) acc += (float)pcm16[i] * (float)pcm16[i];
  lastRms = sqrtf(acc / samples);
  lastChunkMs = (uint32_t)samples * 1000UL / MIC_SAMPLE_RATE;
  chunkSeq++;
  audioNoteActivity();
  facesSetAudioLevel(lastRms / MIC_LEVEL_FULL_SCALE);

  recFile.write((uint8_t*)pcm16, samples * sizeof(int16_t));
  recordedBytes += samples * sizeof(int16_t);
}

unsigned long recordedMillis() {
  if (!recording) return 0;
  return millis() - recordStartMs;
}

bool recordingHitMaxLength() {
  return recordedMillis() > (unsigned long)MAX_RECORD_SECONDS * 1000UL;
}

void stopRecording() {
  if (!recording) return;
  recording = false;
  i2sTeardown();
  fixUpWavHeader(recFile, recordedBytes, MIC_SAMPLE_RATE);
  recFile.close();
  audioBusUnlock();
}

// ---------- Playback ----------
bool playAudioFile(const char* path, uint32_t sampleRate) {
  soundStop();
  if (!audioBusLock(2500)) { Serial.println("[AUDIO] playback skipped: the speaker bus is busy (mic or a sound effect still holds it)."); return false; }
  File f = LittleFS.open(path, "r");
  if (!f) { Serial.printf("[AUDIO] playback skipped: %s does not exist.\n", path); audioBusUnlock(); return false; }

  // If it's a WAV file, read its real sample rate / channels / bit depth out of the header and skip
  // past the header; a mismatched sample rate makes speech sound sped-up or slowed-down, so we trust
  // the file over the caller's guess. If it's raw PCM, use the caller-supplied sampleRate.
  uint8_t header[128];
  size_t got = f.read(header, sizeof(header));
  bool isWav = (got >= 44 && memcmp(header, "RIFF", 4) == 0);
  uint32_t effectiveRate = sampleRate;
  uint16_t wavChannels = 1, wavBits = 16, wavFormat = 1;
  size_t dataOffset = 0;
  if (isWav) {
    dataOffset = 44;
    size_t p = 12;
    while (p + 8 <= got) {
      uint32_t csz; memcpy(&csz, header + p + 4, 4);
      if (memcmp(header + p, "fmt ", 4) == 0 && p + 24 <= got) {
        uint32_t wavRate; memcpy(&wavRate, header + p + 12, 4);
        memcpy(&wavFormat, header + p + 8, 2);
        memcpy(&wavChannels, header + p + 10, 2);
        memcpy(&wavBits, header + p + 22, 2);
        if (wavRate >= 8000 && wavRate <= 48000) effectiveRate = wavRate;
      } else if (memcmp(header + p, "data", 4) == 0) {
        dataOffset = p + 8;
        break;
      }
      p += 8 + csz + (csz & 1);
    }
  }
  if (wavChannels < 1 || wavChannels > 2) wavChannels = 1;
  if (isWav && (wavBits != 16 || (wavFormat != 1 && wavFormat != 0xFFFE)))
    Serial.printf("[AUDIO] warning: WAV is format %u / %u-bit; only 16-bit PCM plays correctly.\n", (unsigned)wavFormat, (unsigned)wavBits);
  f.seek(dataOffset);
  Serial.printf("[AUDIO] playing %s: %s, %u Hz, %u ch, %u-bit, %u bytes of audio\n", path, isWav ? "WAV" : "raw PCM",
                (unsigned)effectiveRate, (unsigned)wavChannels, (unsigned)wavBits, (unsigned)(f.size() > dataOffset ? f.size() - dataOffset : 0));

  if (!i2sInstallTx(effectiveRate)) {
    Serial.println("[AUDIO] playback failed: the speaker I2S driver would not start (see the error above).");
    f.close(); audioBusUnlock(); return false;
  }
  txBytesAsked = txBytesDone = 0;

  alignas(4) uint8_t buf[512];
  static int16_t mono[256];
  int frame = 0;
  uint32_t playedSamples = 0;
  while (f.available()) {
    int n = f.read(buf, sizeof(buf));
    if (n <= 0) break;
    const int16_t* smp = (const int16_t*)buf;
    int ns = n / 2;
    if (wavChannels == 2) {                          // stereo file -> mono (average the two channels)
      int m = ns / 2;
      for (int i = 0; i < m; i++) mono[i] = (int16_t)(((int32_t)smp[2 * i] + (int32_t)smp[2 * i + 1]) / 2);
      smp = mono; ns = m;
    }
    // Apply the same persisted master volume to spoken TTS and local sound effects.
    // Scale a working buffer so the WAV file remains untouched.
    static int16_t scaled[256];
    float gain = (float)soundMasterVolume() / 100.0f;
    if (ns > 256) ns = 256;
    for (int i = 0; i < ns; i++) {
      int32_t v = (int32_t)((float)smp[i] * gain);
      if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
      scaled[i] = (int16_t)v;
    }
    smp = scaled;
    float acc = 0;
    for (int i = 0; i < ns; i++) acc += (float)smp[i] * (float)smp[i];
    if (ns > 0) facesSetAudioLevel(sqrtf(acc / ns) / TTS_LEVEL_FULL_SCALE);
    i2sWriteMono(smp, ns);
    playedSamples += ns;
    audioNoteActivity();
    if (++frame % 2 == 0) facesUpdate();  // facesUpdate() limits itself to ~28 fps
  }
  f.close();
  vTaskDelay(pdMS_TO_TICKS(250));                    // let the last DMA buffers play out before the driver goes away
  i2sTeardown();
  facesSetAudioLevel(0);
  audioBusUnlock();
  Serial.printf("[AUDIO] playback done: %u samples sent to the speaker (%u of %u bytes accepted by I2S)\n",
                (unsigned)playedSamples, (unsigned)txBytesDone, (unsigned)txBytesAsked);
  return playedSamples > 0;
}

// ---------- Speaker self-test (Serial 'P', and once at boot) ----------
// Plays three loud tones straight to the I2S pins (no sound-effect task, no Wi-Fi, no AI) and reports
// exactly what the ESP32 did. If this prints OK but you hear nothing, the ESP32 side is fine and the
// problem is the amplifier board / its power / the speaker wiring.
bool audioSpeakerTest(bool quick) {
  soundStop();
  if (!audioBusLock(2500)) { Serial.println("[AUDIO] speaker test: the speaker bus is busy, try again."); return false; }
  Serial.printf("[AUDIO] speaker test: BCLK=GPIO%d  WS/LRC=GPIO%d  DOUT->amp DIN=GPIO%d\n", PIN_I2S_BCLK, PIN_I2S_WS, PIN_I2S_DOUT);
  const uint32_t SR = 16000;
  if (!i2sInstallTx(SR)) {
    Serial.println("[AUDIO] speaker test FAILED: the I2S driver would not start (error above).");
    audioBusUnlock();
    return false;
  }
  txBytesAsked = txBytesDone = 0; txErrors = 0;
  static const uint16_t tones[3] = {660, 990, 1320};
  const uint32_t perTone = quick ? 110 : 450;           // ms
  static int16_t b[128];
  float ph = 0;
  for (int k = 0; k < 3; k++) {
    const float inc = 6.2831853f * tones[k] / SR;
    const uint32_t total = SR * perTone / 1000UL;
    for (uint32_t i = 0; i < total; ) {
      uint32_t n = total - i > 128 ? 128 : total - i;
      for (uint32_t j = 0; j < n; j++, i++) {
        float env = 1.0f;
        if (i < 120) env = i / 120.0f;
        if (total - i < 120) env = (total - i) / 120.0f;
        const float masterGain = (float)soundMasterVolume() / 100.0f;
        b[j] = (int16_t)(sinf(ph) * 26000.0f * env * masterGain);
        ph += inc; if (ph > 6.2831853f) ph -= 6.2831853f;
      }
      i2sWriteMono(b, n);
    }
  }
  memset(b, 0, sizeof(b));
  for (int i = 0; i < 6; i++) i2sWriteMono(b, 128);       // trailing silence
  vTaskDelay(pdMS_TO_TICKS(300));
  i2sTeardown();
  audioBusUnlock();
  const bool ok = (txErrors == 0 && txBytesAsked > 0 && txBytesDone == txBytesAsked);
  Serial.printf("[AUDIO] speaker test %s: %u of %u bytes accepted by I2S, %u errors.\n", ok ? "OK" : "PROBLEM", (unsigned)txBytesDone, (unsigned)txBytesAsked, (unsigned)txErrors);
  if (ok && !quick) Serial.println("[AUDIO] The ESP32 sent three rising beeps. If you heard NOTHING: check the amp (see AUDIO_TROUBLESHOOTING.txt) - power VIN, GND, SD pin, DIN=GPIO7, speaker on SPK+/SPK-.");
  return ok;
}

// ---------- Voice activity detection ----------
float recordLevelRms() { return lastRms; }

void vadReset() {
  vadNoise = 0; vadThr = MIC_VAD_MIN_RMS; vadCalMs = vadSpeechMs = vadSilenceMs = vadWaitMs = vadTotalMs = 0;
  vadSpoke = false; vadSeenSeq = chunkSeq;
}

VadState vadUpdate() {
  if (chunkSeq == vadSeenSeq) return vadSpoke ? VAD_SPEAKING : VAD_WAITING;     // no new audio since the last call
  vadSeenSeq = chunkSeq;
  const uint32_t ms = lastChunkMs;
  vadTotalMs += ms;
  if (vadCalMs < 350) {                                  // the first moments measure the room noise
    vadNoise = (vadCalMs == 0) ? lastRms : vadNoise * 0.8f + lastRms * 0.2f;
    vadCalMs += ms;
    if (vadCalMs >= 350) { vadThr = vadNoise * 2.4f + 80.0f; if (vadThr < MIC_VAD_MIN_RMS) vadThr = MIC_VAD_MIN_RMS; }
    return VAD_WAITING;
  }
  const bool loud = lastRms > vadThr;
  if (!vadSpoke) {
    vadWaitMs += ms;
    if (loud) { vadSpeechMs += ms; if (vadSpeechMs >= 140) { vadSpoke = true; vadSilenceMs = 0; } }
    else vadSpeechMs = 0;
    if (vadWaitMs > VAD_WAIT_FOR_SPEECH_MS) return VAD_TIMEOUT;
    return VAD_WAITING;
  }
  if (loud) vadSilenceMs = 0; else vadSilenceMs += ms;
  if (vadSilenceMs >= VAD_END_SILENCE_MS) return VAD_DONE;
  return VAD_SPEAKING;
}
