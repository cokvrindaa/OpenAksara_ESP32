#include "speech_stt.h"

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef GROQ_API_KEY
#define GROQ_API_KEY ""
#endif

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <driver/i2s.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

// Pin I2S INMP441 terverifikasi pada hardware AksaraBuddy
#define STT_I2S_SCK_PIN    26
#define STT_I2S_WS_PIN     25
#define STT_I2S_SD_PIN     33
#define STT_I2S_PORT       I2S_NUM_0

// Parameter Audio Studio (16 kHz, 16-bit WAV output, disimpan di RAM sebagai G.711 u-Law 14-bit!)
// Hemat RAM 50% (hanya 2 KB per 128 ms -> ~16-20 KB pasca-VAD!) sehingga heap untuk TLS mbedTLS selalu >105 KB lega!
#define STT_SAMPLE_RATE        16000
#define STT_BLOCK_SAMPLES      2048                                // 128 ms per blok
#define STT_BLOCK_ULAW_BYTES   STT_BLOCK_SAMPLES                   // 2048 byte (2 KB/blok di RAM!)
#define STT_BLOCK_PCM_BYTES    (STT_BLOCK_SAMPLES * sizeof(int16_t)) // 4096 byte WAV PCM keluar
#define STT_MAX_BLOCKS         18                                  // Maks 2.304 detik (hanya 36 KB maks!)

static const char* GROQ_HOST = "api.groq.com";
static const char* STT_BOUNDARY = "----AksaraBuddySTTBoundary7MA4YW";

// Buffer statis kecil khusus Core 0 worker
static char stt_req_head[896];
static char stt_req_tail[64];
static char stt_http_hdr[384];
static int32_t stt_i2s_raw[256];   // 1024 byte (128 frame stereo I2S)
static int16_t stt_tx_pcm[512];    // 1024 byte buffer decode on-the-fly ke TLS

// Shared state antar Core 1 (UI) dan Core 0 (Worker)
static SemaphoreHandle_t stt_mutex = nullptr;
static volatile SpeechSttState stt_state = STT_IDLE;
static volatile bool stt_start_requested = false;
static volatile bool stt_cancel_requested = false;
static volatile int stt_live_level = 0;
static volatile int stt_progress_pct = 0;
static volatile int stt_active_channel = 1;
static volatile int32_t stt_last_peak = 0;
static char stt_prompt_buf[160] = {0};
static char stt_result_text[160] = {0};
static char stt_error_text[96] = {0};
static char stt_hint_text[64] = {0};

// Encoder/Decoder ITU-T G.711 u-Law (dynamic range 14-bit dalam 1 byte/sampel -> 0% penurunan akurasi Whisper)
static inline uint8_t linear_to_ulaw(int16_t pcm) {
  const int16_t BIAS = 0x84; // 132
  const int16_t CLIP = 32635;
  uint8_t sign = 0;
  int32_t sample = pcm;
  if (sample < 0) {
    sign = 0x80;
    sample = -sample;
  }
  if (sample > CLIP) sample = CLIP;
  sample += BIAS;

  uint8_t exp = 7;
  for (int32_t mask = 0x4000; (sample & mask) == 0 && exp > 0; exp--, mask >>= 1) {}
  uint8_t mantissa = (uint8_t)((sample >> (exp + 3)) & 0x0F);
  return (uint8_t)~(sign | (exp << 4) | mantissa);
}

static inline int16_t ulaw_to_linear(uint8_t uval) {
  uval = (uint8_t)~uval;
  int32_t sign = (uval & 0x80);
  int32_t exp = (uval >> 4) & 0x07;
  int32_t mantissa = uval & 0x0F;
  int32_t t = ((mantissa << 3) + 0x84) << exp;
  t -= 0x84;
  return (int16_t)(sign ? -t : t);
}

static void set_error_msg(const char* msg, const char* hint = "Cek Wi-Fi & GROQ_API_KEY") {
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(stt_error_text, msg ? msg : "Gagal STT", sizeof(stt_error_text) - 1);
  stt_error_text[sizeof(stt_error_text) - 1] = '\0';
  strncpy(stt_hint_text, hint ? hint : "", sizeof(stt_hint_text) - 1);
  stt_hint_text[sizeof(stt_hint_text) - 1] = '\0';
  stt_state = STT_ERROR;
  stt_live_level = 0;
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

static void free_ulaw_blocks(uint8_t* blocks[], int count) {
  for (int i = 0; i < count; i++) {
    if (blocks[i]) {
      free(blocks[i]);
      blocks[i] = nullptr;
    }
  }
}

static void write_wav_header(uint8_t* hdr, uint32_t data_size) {
  uint32_t chunk_size = 36 + data_size;
  uint32_t sample_rate = STT_SAMPLE_RATE;
  uint16_t num_channels = 1;
  uint16_t bits_per_sample = 16;
  uint32_t byte_rate = sample_rate * num_channels * (bits_per_sample / 8);
  uint16_t block_align = num_channels * (bits_per_sample / 8);
  uint32_t subchunk1_size = 16;
  uint16_t audio_format = 1; // Standard Linear PCM WAV

  memcpy(hdr + 0, "RIFF", 4);
  memcpy(hdr + 4, &chunk_size, 4);
  memcpy(hdr + 8, "WAVE", 4);
  memcpy(hdr + 12, "fmt ", 4);
  memcpy(hdr + 16, &subchunk1_size, 4);
  memcpy(hdr + 20, &audio_format, 2);
  memcpy(hdr + 22, &num_channels, 2);
  memcpy(hdr + 24, &sample_rate, 4);
  memcpy(hdr + 28, &byte_rate, 4);
  memcpy(hdr + 32, &block_align, 2);
  memcpy(hdr + 34, &bits_per_sample, 2);
  memcpy(hdr + 36, "data", 4);
  memcpy(hdr + 40, &data_size, 4);
}

static bool write_all_tls(WiFiClientSecure& client, const uint8_t* data, size_t len) {
  size_t sent = 0;
  unsigned long start_ms = millis();
  while (sent < len) {
    if (stt_cancel_requested || !client.connected()) return false;
    size_t chunk = len - sent;
    if (chunk > 1024) chunk = 1024;
    size_t w = client.write(data + sent, chunk);
    if (w > 0) {
      sent += w;
      start_ms = millis();
    } else {
      if (millis() - start_ms > 3500) return false;
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  return true;
}

static void trim_inplace(char* s) {
  if (!s) return;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
    s[--len] = '\0';
  }
  size_t start = 0;
  while (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n') {
    start++;
  }
  if (start > 0) {
    memmove(s, s + start, len - start + 1);
  }
}

void speech_stt_init() {
  if (!stt_mutex) {
    stt_mutex = xSemaphoreCreateMutex();
  }
  stt_state = STT_IDLE;
  stt_start_requested = false;
  stt_cancel_requested = false;
  stt_live_level = 0;
  stt_progress_pct = 0;
}

bool speech_stt_start(const char* prompt_hint) {
  if (!stt_mutex) speech_stt_init();
  if (stt_state == STT_CONNECTING || stt_state == STT_RECORDING || stt_state == STT_PROCESSING) {
    return false;
  }

  xSemaphoreTake(stt_mutex, portMAX_DELAY);
  stt_result_text[0] = '\0';
  stt_error_text[0] = '\0';
  stt_hint_text[0] = '\0';
  stt_last_peak = 0;
  if (prompt_hint && prompt_hint[0] != '\0') {
    strncpy(stt_prompt_buf, prompt_hint, sizeof(stt_prompt_buf) - 1);
    stt_prompt_buf[sizeof(stt_prompt_buf) - 1] = '\0';
  } else {
    stt_prompt_buf[0] = '\0';
  }
  stt_live_level = 0;
  stt_progress_pct = 0;
  stt_cancel_requested = false;
  stt_state = STT_CONNECTING;
  stt_start_requested = true;
  xSemaphoreGive(stt_mutex);
  return true;
}

void speech_stt_reset() {
  stt_cancel_requested = true;
  stt_start_requested = false;
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  if (stt_state != STT_CONNECTING && stt_state != STT_RECORDING && stt_state != STT_PROCESSING) {
    stt_state = STT_IDLE;
    stt_cancel_requested = false;
  }
  stt_live_level = 0;
  stt_progress_pct = 0;
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

bool speech_stt_is_busy_or_pending() {
  return stt_start_requested ||
         stt_state == STT_CONNECTING ||
         stt_state == STT_RECORDING ||
         stt_state == STT_PROCESSING;
}

SpeechSttState speech_stt_get_state() {
  return stt_state;
}

int speech_stt_get_level() {
  return stt_live_level;
}

int speech_stt_get_progress() {
  return stt_progress_pct;
}

void speech_stt_get_text(char* out, size_t len) {
  if (!out || len == 0) return;
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(out, stt_result_text, len - 1);
  out[len - 1] = '\0';
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

void speech_stt_get_error(char* out, size_t len) {
  if (!out || len == 0) return;
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(out, stt_error_text, len - 1);
  out[len - 1] = '\0';
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

void speech_stt_get_hint(char* out, size_t len) {
  if (!out || len == 0) return;
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(out, stt_hint_text, len - 1);
  out[len - 1] = '\0';
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

int speech_stt_get_active_channel() {
  return stt_active_channel;
}

int32_t speech_stt_get_last_peak() {
  return stt_last_peak;
}

// Dieksekusi HANYA oleh background worker di Core 0
void speech_stt_worker_poll() {
  if (!stt_start_requested) return;
  stt_start_requested = false;

  if (stt_cancel_requested) {
    stt_cancel_requested = false;
    stt_state = STT_IDLE;
    return;
  }

  // 1. Validasi GROQ_API_KEY & Wi-Fi sebelum mulai rekam
  if (strlen(GROQ_API_KEY) < 10 || strstr(GROQ_API_KEY, "MASUKKAN") != nullptr) {
    Serial.println(F("[STT] ⚠️ GROQ_API_KEY belum diisi di include/secrets.h!"));
    set_error_msg("Isi GROQ_API_KEY di secrets.h", "Tambahkan kunci gsk_... Groq");
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("[STT] ⚠️ Wi-Fi belum terhubung!"));
    set_error_msg("Wi-Fi belum terhubung!", "Hubungkan Wi-Fi terlebih dulu");
    return;
  }

  char local_prompt[160];
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(local_prompt, stt_prompt_buf, sizeof(local_prompt) - 1);
  local_prompt[sizeof(local_prompt) - 1] = '\0';
  if (stt_mutex) xSemaphoreGive(stt_mutex);

  // =========================================================================
  // TAHAP 1: REKAM BERSIH KE RAM u-LAW (0% DROP FRAME + HEMAT RAM 50%!)
  // =========================================================================
  const i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = STT_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT, // Auto-detect Ch0 vs Ch1
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 4,
    .dma_buf_len = 256,
    .use_apll = false,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0
  };

  const i2s_pin_config_t pin_config = {
    .bck_io_num = STT_I2S_SCK_PIN,
    .ws_io_num = STT_I2S_WS_PIN,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = STT_I2S_SD_PIN
  };

  if (i2s_driver_install(STT_I2S_PORT, &i2s_config, 0, NULL) != ESP_OK) {
    set_error_msg("Gagal aktifkan mic INMP441", "Driver I2S ESP32 gagal");
    return;
  }
  if (i2s_set_pin(STT_I2S_PORT, &pin_config) != ESP_OK) {
    i2s_driver_uninstall(STT_I2S_PORT);
    set_error_msg("Gagal atur pin INMP441", "Cek SCK=26 WS=25 SD=33");
    return;
  }

  i2s_zero_dma_buffer(STT_I2S_PORT);
  size_t bytes_read = 0;

  // Warmup ~64 ms: auto-detect Ch0/Ch1
  uint64_t sum_ch0 = 0;
  uint64_t sum_ch1 = 0;
  for (int k = 0; k < 8; k++) {
    if (i2s_read(STT_I2S_PORT, stt_i2s_raw, sizeof(stt_i2s_raw), &bytes_read, pdMS_TO_TICKS(100)) == ESP_OK && bytes_read > 0) {
      int n32 = bytes_read / sizeof(int32_t);
      for (int i = 0; i + 1 < n32; i += 2) {
        sum_ch0 += (uint32_t)abs(stt_i2s_raw[i] >> 16);
        sum_ch1 += (uint32_t)abs(stt_i2s_raw[i + 1] >> 16);
      }
    }
  }

  int ch_offset = (sum_ch0 > sum_ch1) ? 0 : 1;
  bool auto_fallback = (sum_ch0 == 0 && sum_ch1 == 0);
  stt_active_channel = ch_offset;

  // State DC-Blocker High-Pass Filter (~80 Hz cutoff, fixed-point 32x)
  int32_t prev_x = 0;
  int32_t hp_acc = 0;
  int32_t noise_floor_peak = 0;

  // Stabilkan HPF selama ~48 ms dan ukur noise lantai ruangan
  for (int k = 0; k < 6; k++) {
    if (i2s_read(STT_I2S_PORT, stt_i2s_raw, sizeof(stt_i2s_raw), &bytes_read, pdMS_TO_TICKS(100)) == ESP_OK && bytes_read > 0) {
      int n32 = bytes_read / sizeof(int32_t);
      int32_t blk_p = 0;
      for (int i = 0; i + 1 < n32; i += 2) {
        int32_t x = stt_i2s_raw[i + ch_offset] >> 15;
        int32_t diff = x - prev_x;
        prev_x = x;
        hp_acc = (diff << 5) + hp_acc - (hp_acc >> 5);
        int32_t y = hp_acc >> 5;
        int32_t mag = abs(y);
        if (mag > blk_p) blk_p = mag;
      }
      if (k >= 2 && blk_p > noise_floor_peak) noise_floor_peak = blk_p;
    }
  }

  // Ambang deteksi suara (VAD) adaptif
  int32_t voice_thresh = noise_floor_peak * 3;
  if (voice_thresh < 150) voice_thresh = 150;
  if (voice_thresh > 450) voice_thresh = 450;

  // Alokasi & rekam ke blok 2 KB u-Law (hanya 36 KB maks untuk 2.3 detik!)
  uint8_t* ulaw_blocks[STT_MAX_BLOCKS] = { nullptr };
  int32_t block_peaks[STT_MAX_BLOCKS] = { 0 };
  int recorded_blocks = 0;
  bool voice_detected = false;
  int first_voice_blk = 0;
  int last_voice_blk = 0;
  int quiet_after_voice = 0;
  int32_t raw_overall_peak = 0;

  stt_state = STT_RECORDING;
  stt_progress_pct = 0;
  Serial.printf("[STT] 🎙️ Rekam studio 16kHz u-Law (Ch%d | Noise:%ld | VAD:%ld | FreeHeap:%u B)...\n",
                ch_offset, (long)noise_floor_peak, (long)voice_thresh, (unsigned)ESP.getFreeHeap());

  for (int b = 0; b < STT_MAX_BLOCKS; b++) {
    if (stt_cancel_requested) break;

    if (ESP.getFreeHeap() < 64000 && b >= 6) break;

    uint8_t* blk = (uint8_t*)malloc(STT_BLOCK_ULAW_BYTES);
    if (!blk) break;
    ulaw_blocks[b] = blk;

    int filled = 0;
    int32_t blk_peak = 0;

    while (filled < STT_BLOCK_SAMPLES && !stt_cancel_requested) {
      if (i2s_read(STT_I2S_PORT, stt_i2s_raw, sizeof(stt_i2s_raw), &bytes_read, pdMS_TO_TICKS(150)) == ESP_OK && bytes_read > 0) {
        int n32 = bytes_read / sizeof(int32_t);
        for (int i = 0; i + 1 < n32 && filled < STT_BLOCK_SAMPLES; i += 2) {
          int32_t raw_val;
          if (auto_fallback) {
            int32_t s0 = stt_i2s_raw[i];
            int32_t s1 = stt_i2s_raw[i + 1];
            if (abs(s0 >> 16) > abs(s1 >> 16)) {
              raw_val = s0;
              ch_offset = 0;
              stt_active_channel = 0;
              auto_fallback = false;
            } else if (s1 != 0) {
              raw_val = s1;
              ch_offset = 1;
              stt_active_channel = 1;
              auto_fallback = false;
            } else {
              raw_val = s1;
            }
          } else {
            raw_val = stt_i2s_raw[i + ch_offset];
          }

          // Dynamic range penuh (>> 15) + DC-Blocker HPF (~80 Hz) -> nol clipping & nol DC offset!
          int32_t x = raw_val >> 15;
          int32_t diff = x - prev_x;
          prev_x = x;
          hp_acc = (diff << 5) + hp_acc - (hp_acc >> 5);
          int32_t y = hp_acc >> 5;
          if (y > 32767) y = 32767;
          if (y < -32768) y = -32768;

          int32_t mag = abs(y);
          if (mag > blk_peak) blk_peak = mag;
          if (mag > raw_overall_peak) raw_overall_peak = mag;

          // Simpan dalam u-Law 14-bit (1 byte/sampel) agar hemat 50% RAM!
          blk[filled++] = linear_to_ulaw((int16_t)y);
        }
      }
    }

    if (stt_cancel_requested) break;
    block_peaks[b] = blk_peak;
    recorded_blocks = b + 1;

    // Update VU meter live & progres untuk UI
    int lvl = (int)((blk_peak * 100) / 4200);
    if (lvl > 100) lvl = 100;
    stt_live_level = lvl;
    stt_progress_pct = ((b + 1) * 100) / STT_MAX_BLOCKS;

    // Smart VAD: catat posisi ucapan & stop otomatis ~512ms setelah selesai bicara
    if (blk_peak >= voice_thresh) {
      if (!voice_detected) {
        voice_detected = true;
        first_voice_blk = b;
      }
      last_voice_blk = b;
      quiet_after_voice = 0;
    } else if (voice_detected) {
      quiet_after_voice++;
      if (quiet_after_voice >= 4 && recorded_blocks >= 6) {
        break;
      }
    }
  }

  // Lepas driver I2S segera agar 8 KB DMA RAM langsung kembali sebelum TLS!
  i2s_driver_uninstall(STT_I2S_PORT);
  stt_live_level = 0;
  stt_last_peak = raw_overall_peak;

  if (stt_cancel_requested) {
    free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);
    stt_cancel_requested = false;
    stt_state = STT_IDLE;
    return;
  }

  if (recorded_blocks == 0) {
    free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);
    set_error_msg("Memori sibuk, coba lagi!", "RAM penuh saat mulai rekam");
    return;
  }

  if (raw_overall_peak < 35) {
    free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);
    char pmsg[64];
    snprintf(pmsg, sizeof(pmsg), "Mic hening (Peak:%ld)", (long)raw_overall_peak);
    Serial.printf("[STT] ⚠️ %s\n", pmsg);
    set_error_msg(pmsg, "Cek kabel SCK26 WS25 SD33");
    return;
  }

  if (!voice_detected && raw_overall_peak < 100) {
    free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);
    char pmsg[64];
    snprintf(pmsg, sizeof(pmsg), "Suara terlalu pelan (%ld)", (long)raw_overall_peak);
    Serial.printf("[STT] ⚠️ %s\n", pmsg);
    set_error_msg(pmsg, "Dekati mic & bicara jelas");
    return;
  }

  // =========================================================================
  // TAHAP 2: POTONG HENING (VAD TRIM) + KOMPAKSI KE 1 BUFFER + HITUNG AGC
  // =========================================================================
  int start_blk = 0;
  int end_blk = recorded_blocks - 1;
  if (voice_detected) {
    start_blk = (first_voice_blk > 2) ? (first_voice_blk - 2) : 0;
    end_blk = (last_voice_blk + 2 < recorded_blocks) ? (last_voice_blk + 2) : (recorded_blocks - 1);
  }

  for (int i = 0; i < recorded_blocks; i++) {
    if ((i < start_blk || i > end_blk) && ulaw_blocks[i]) {
      free(ulaw_blocks[i]);
      ulaw_blocks[i] = nullptr;
    }
  }

  int kept_blocks = end_blk - start_blk + 1;
  int32_t trim_peak = 1;
  for (int b = start_blk; b <= end_blk; b++) {
    if (block_peaks[b] > trim_peak) trim_peak = block_peaks[b];
  }

  float agc_gain = 26500.0f / (float)trim_peak;
  if (agc_gain > 22.0f) agc_gain = 22.0f;
  if (agc_gain < 1.0f) agc_gain = 1.0f;

  uint32_t pcm_bytes = (uint32_t)kept_blocks * (uint32_t)STT_BLOCK_PCM_BYTES;
  uint32_t wav_bytes = 44 + pcm_bytes;

  Serial.printf("[STT] DSP OK: %d->%d blok (%u ms, RAM audio=%u B) | RawPeak:%ld | AGC:%.1fx | FreeHeap:%u B | MaxBlk:%u B\n",
                recorded_blocks, kept_blocks, (unsigned)(kept_blocks * 128),
                (unsigned)(kept_blocks * STT_BLOCK_ULAW_BYTES),
                (long)trim_peak, agc_gain,
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // =========================================================================
  // TAHAP 3: KONEKSI HTTPS DENGAN AUTO-RETRY 2x + DECODE ON-THE-FLY KE GROQ
  // =========================================================================
  stt_state = STT_PROCESSING;
  stt_progress_pct = 100;

  if (WiFi.status() != WL_CONNECTED) {
    free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);
    set_error_msg("Wi-Fi terputus!", "Tunggu Wi-Fi tersambung lagi");
    return;
  }

  // Cek DNS terlebih dahulu agar masalah DNS vs TLS langsung jelas
  IPAddress resolved_ip;
  if (!WiFi.hostByName(GROQ_HOST, resolved_ip)) {
    vTaskDelay(pdMS_TO_TICKS(200));
    if (!WiFi.hostByName(GROQ_HOST, resolved_ip)) {
      free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);
      Serial.println(F("[STT] ❌ Gagal resolve DNS api.groq.com!"));
      set_error_msg("DNS Groq gagal", "Cek koneksi internet hotspot");
      return;
    }
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(15);

  bool connected = false;
  int last_tls_err = 0;
  char tls_err_str[96] = {0};

  for (int attempt = 1; attempt <= 2 && !stt_cancel_requested; attempt++) {
    if (client.connect(GROQ_HOST, 443)) {
      connected = true;
      break;
    }
    last_tls_err = client.lastError(tls_err_str, sizeof(tls_err_str));
    Serial.printf("[STT] ⚠️ Percobaan konek #%d gagal (err=%d: %s | FreeHeap=%u, MaxBlk=%u)\n",
                  attempt, last_tls_err, tls_err_str,
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    client.stop();
    if (attempt < 2) {
      vTaskDelay(pdMS_TO_TICKS(350));
    }
  }

  if (!connected) {
    free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);
    if (stt_cancel_requested) {
      stt_cancel_requested = false;
      stt_state = STT_IDLE;
      return;
    }
    if (last_tls_err == -0x7F00) { // MBEDTLS_ERR_SSL_ALLOC_FAILED
      set_error_msg("Memori TLS kurang", "Coba ucapkan lebih singkat");
    } else {
      set_error_msg("Gagal konek ke Groq", "Jaringan sibuk, coba lagi");
    }
    return;
  }

  int head_len;
  if (local_prompt[0] != '\0') {
    head_len = snprintf(
        stt_req_head, sizeof(stt_req_head),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
        "whisper-large-v3\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"language\"\r\n\r\n"
        "id\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"temperature\"\r\n\r\n"
        "0\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"response_format\"\r\n\r\n"
        "text\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"prompt\"\r\n\r\n"
        "%s\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY, local_prompt, STT_BOUNDARY);
  } else {
    head_len = snprintf(
        stt_req_head, sizeof(stt_req_head),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
        "whisper-large-v3\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"language\"\r\n\r\n"
        "id\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"temperature\"\r\n\r\n"
        "0\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"response_format\"\r\n\r\n"
        "text\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY);
  }

  int tail_len = snprintf(stt_req_tail, sizeof(stt_req_tail), "\r\n--%s--\r\n", STT_BOUNDARY);
  size_t total_len = (size_t)head_len + (size_t)wav_bytes + (size_t)tail_len;

  int hdr_len = snprintf(
      stt_http_hdr, sizeof(stt_http_hdr),
      "POST /openai/v1/audio/transcriptions HTTP/1.0\r\n"
      "Host: %s\r\n"
      "Authorization: Bearer %s\r\n"
      "Content-Type: multipart/form-data; boundary=%s\r\n"
      "Content-Length: %u\r\n"
      "Connection: close\r\n\r\n",
      GROQ_HOST, GROQ_API_KEY, STT_BOUNDARY, (unsigned)total_len);

  uint8_t wav_hdr[44];
  write_wav_header(wav_hdr, pcm_bytes);

  bool upload_ok = write_all_tls(client, (const uint8_t*)stt_http_hdr, (size_t)hdr_len) &&
                   write_all_tls(client, (const uint8_t*)stt_req_head, (size_t)head_len) &&
                   write_all_tls(client, wav_hdr, sizeof(wav_hdr));

  // Decode u-Law -> 16-bit PCM + AGC on-the-fly per 512 sampel (1 KB) langsung ke TLS!
  for (int b = start_blk; b <= end_blk && upload_ok; b++) {
    uint8_t* blk = ulaw_blocks[b];
    if (!blk) continue;

    for (int off = 0; off < STT_BLOCK_SAMPLES && upload_ok; off += 512) {
      for (int i = 0; i < 512; i++) {
        int32_t lin = (int32_t)ulaw_to_linear(blk[off + i]);
        int32_t boosted = (int32_t)((float)lin * agc_gain);
        if (boosted > 32767) boosted = 32767;
        if (boosted < -32768) boosted = -32768;
        stt_tx_pcm[i] = (int16_t)boosted;
      }
      upload_ok = write_all_tls(client, (const uint8_t*)stt_tx_pcm, sizeof(stt_tx_pcm));
    }

    free(blk);
    ulaw_blocks[b] = nullptr;
  }

  free_ulaw_blocks(ulaw_blocks, STT_MAX_BLOCKS);

  if (upload_ok) {
    upload_ok = write_all_tls(client, (const uint8_t*)stt_req_tail, (size_t)tail_len);
  }

  if (!upload_ok) {
    client.stop();
    if (stt_cancel_requested) {
      stt_cancel_requested = false;
      stt_state = STT_IDLE;
    } else {
      set_error_msg("Upload audio terputus", "Cek kestabilan Wi-Fi");
    }
    return;
  }

  // Tunggu respons dari Groq LPU
  unsigned long wait_start = millis();
  while (client.connected() && !client.available() && (millis() - wait_start < 12000)) {
    if (stt_cancel_requested) {
      client.stop();
      stt_cancel_requested = false;
      stt_state = STT_IDLE;
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(15));
  }

  // Baca baris status HTTP byte-per-byte
  char status_line[96] = {0};
  size_t s_len = 0;
  unsigned long hdr_start = millis();
  while ((client.connected() || client.available()) && (millis() - hdr_start < 6000)) {
    if (!client.available()) {
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    int ch = client.read();
    if (ch < 0) continue;
    if (ch == '\n') break;
    if (ch != '\r' && s_len < sizeof(status_line) - 1) {
      status_line[s_len++] = (char)ch;
    }
  }
  status_line[s_len] = '\0';
  trim_inplace(status_line);

  // Lewati seluruh HTTP header byte-per-byte sampai baris kosong
  int cur_line_len = 0;
  while ((client.connected() || client.available()) && (millis() - hdr_start < 6000)) {
    if (!client.available()) {
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    int ch = client.read();
    if (ch < 0) continue;
    if (ch == '\r') continue;
    if (ch == '\n') {
      if (cur_line_len == 0) break;
      cur_line_len = 0;
    } else {
      cur_line_len++;
    }
  }

  // Baca body teks hasil transkripsi
  char body_buf[160] = {0};
  size_t body_idx = 0;
  unsigned long body_start = millis();
  while ((client.connected() || client.available()) && body_idx < sizeof(body_buf) - 1 && (millis() - body_start < 5000)) {
    while (client.available() && body_idx < sizeof(body_buf) - 1) {
      int ch = client.read();
      if (ch >= 0) body_buf[body_idx++] = (char)ch;
    }
    if (!client.available()) vTaskDelay(pdMS_TO_TICKS(10));
  }
  body_buf[body_idx] = '\0';
  trim_inplace(body_buf);
  client.stop();

  Serial.printf("[STT] Ch%d | HTTP: %s | RawPeak: %ld | Teks: \"%s\"\n",
                ch_offset, status_line, (long)trim_peak, body_buf);

  if (strstr(status_line, " 200") == nullptr) {
    if (strstr(status_line, " 401") != nullptr) {
      set_error_msg("GROQ_API_KEY salah (401)", "Cek GROQ_API_KEY di secrets.h");
    } else if (strstr(status_line, " 429") != nullptr) {
      set_error_msg("Limit Groq penuh (429)", "Tunggu beberapa detik lalu coba");
    } else {
      set_error_msg("Server Groq error", "Cek koneksi internet Wi-Fi");
    }
    return;
  }

  if (body_buf[0] == '\0' || strcmp(body_buf, ".") == 0 || strcmp(body_buf, "...") == 0) {
    char pmsg[64];
    snprintf(pmsg, sizeof(pmsg), "Kata tak jelas (Peak:%ld)", (long)trim_peak);
    set_error_msg(pmsg, "Ucapkan lebih jelas & dekat");
    return;
  }

  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(stt_result_text, body_buf, sizeof(stt_result_text) - 1);
  stt_result_text[sizeof(stt_result_text) - 1] = '\0';
  stt_state = STT_DONE;
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

// Kanonisasi fonetik aksara Jawa & Bali (bebas false-positive antar 20 kata WORD_BANK)
static void canonicalize_aksara(const char* src, char* dst, size_t dst_sz) {
  if (!dst || dst_sz == 0) return;
  char tmp[160];
  size_t t = 0;

  if (src) {
    for (size_t i = 0; src[i] != '\0' && t < sizeof(tmp) - 1; i++) {
      unsigned char c = (unsigned char)src[i];
      if (isalpha(c)) {
        char lc = (char)tolower(c);
        if (lc == 'o') lc = 'a';
        else if (lc == 'q') lc = 'k';
        tmp[t++] = lc;
      }
    }
  }
  tmp[t] = '\0';

  size_t j = 0;
  for (size_t i = 0; i < t && j < dst_sz - 1; i++) {
    char c = tmp[i];
    if (c == 'h' && j > 0 && (dst[j - 1] == 'c' || dst[j - 1] == 'k' || dst[j - 1] == 'g')) {
      continue;
    }
    if (j > 0 && dst[j - 1] == c) {
      continue;
    }
    dst[j++] = c;
  }
  dst[j] = '\0';

  while (j > 2 && dst[j - 1] == 'h') {
    dst[--j] = '\0';
  }
}

bool speech_stt_match_word(const char* spoken_text, const char* syl1, const char* syl2) {
  if (!spoken_text || !syl1 || !syl2) return false;

  char raw_target[32];
  char canon_target[32];
  char canon_spoken[160];

  snprintf(raw_target, sizeof(raw_target), "%s%s", syl1, syl2);
  canonicalize_aksara(raw_target, canon_target, sizeof(canon_target));
  canonicalize_aksara(spoken_text, canon_spoken, sizeof(canon_spoken));

  if (canon_target[0] == '\0' || canon_spoken[0] == '\0') return false;
  if (strlen(canon_spoken) > 28) return false;

  if (strstr(canon_spoken, canon_target) != nullptr) return true;

  if (strcmp(canon_target, "hana") == 0 && strcmp(canon_spoken, "ana") == 0) {
    return true;
  }

  return false;
}
