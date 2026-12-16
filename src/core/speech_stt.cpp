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
#include <string.h>
#include <ctype.h>

// Pin I2S INMP441 terverifikasi pada hardware AksaraBuddy
#define STT_I2S_SCK_PIN    26
#define STT_I2S_WS_PIN     25
#define STT_I2S_SD_PIN     33
#define STT_I2S_PORT       I2S_NUM_0

// Parameter Audio WAV (16 kHz, 16-bit Mono, 2.5 detik = 80.000 byte PCM, di-stream per 2 KB!)
#define STT_SAMPLE_RATE    16000
#define STT_PCM_SAMPLES    40000
#define STT_PCM_BYTES      (STT_PCM_SAMPLES * 2)
#define STT_WAV_BYTES      (44 + STT_PCM_BYTES)

static const char* GROQ_HOST = "api.groq.com";
static const char* STT_BOUNDARY = "----AksaraBuddySTTBoundary7MA4YW";

// Buffer statis kecil khusus Core 0 worker (mencegah fragmentasi heap sebelum TLS)
static char stt_req_head[768];
static char stt_req_tail[64];
static char stt_http_hdr[384];
static int32_t stt_i2s_raw[256];     // 1024 byte (128 frame stereo)
static int16_t stt_pcm_chunk[1024];  // 2048 byte (64 ms audio mono 16-bit)

// Shared state antar Core 1 (UI) dan Core 0 (Worker)
static SemaphoreHandle_t stt_mutex = nullptr;
static volatile SpeechSttState stt_state = STT_IDLE;
static volatile bool stt_start_requested = false;
static volatile bool stt_cancel_requested = false;
static volatile int stt_live_level = 0;
static volatile int stt_progress_pct = 0;
static char stt_prompt_buf[160] = {0};
static char stt_result_text[160] = {0};
static char stt_error_text[96] = {0};

static void set_error_msg(const char* msg) {
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(stt_error_text, msg ? msg : "Gagal STT", sizeof(stt_error_text) - 1);
  stt_error_text[sizeof(stt_error_text) - 1] = '\0';
  stt_state = STT_ERROR;
  stt_live_level = 0;
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

static void write_wav_header(uint8_t* hdr, uint32_t data_size) {
  uint32_t chunk_size = 36 + data_size;
  uint32_t sample_rate = STT_SAMPLE_RATE;
  uint16_t num_channels = 1;
  uint16_t bits_per_sample = 16;
  uint32_t byte_rate = sample_rate * num_channels * (bits_per_sample / 8);
  uint16_t block_align = num_channels * (bits_per_sample / 8);
  uint32_t subchunk1_size = 16;
  uint16_t audio_format = 1; // PCM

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
      if (millis() - start_ms > 2500) return false;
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
  if (prompt_hint && prompt_hint[0] != '\0') {
    strncpy(stt_prompt_buf, prompt_hint, sizeof(stt_prompt_buf) - 1);
    stt_prompt_buf[sizeof(stt_prompt_buf) - 1] = '\0';
  } else {
    strncpy(stt_prompt_buf, "Kata bahasa Indonesia dan aksara Jawa Bali.", sizeof(stt_prompt_buf) - 1);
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

// Dieksekusi HANYA oleh background worker di Core 0
void speech_stt_worker_poll() {
  if (!stt_start_requested) return;
  stt_start_requested = false;

  if (stt_cancel_requested) {
    stt_cancel_requested = false;
    stt_state = STT_IDLE;
    return;
  }

  // 1. Validasi GROQ_API_KEY & Wi-Fi
  if (strlen(GROQ_API_KEY) < 10 || strstr(GROQ_API_KEY, "MASUKKAN") != nullptr) {
    Serial.println(F("[STT] ⚠️ GROQ_API_KEY belum diisi di include/secrets.h!"));
    set_error_msg("Isi GROQ_API_KEY di include/secrets.h");
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("[STT] ⚠️ Wi-Fi belum terhubung!"));
    set_error_msg("Wi-Fi belum terhubung!");
    return;
  }

  // 2. Cek ketersediaan heap utuh untuk TLS
  vTaskDelay(pdMS_TO_TICKS(40));
  if (ESP.getMaxAllocHeap() < 32000) {
    vTaskDelay(pdMS_TO_TICKS(180));
    if (ESP.getMaxAllocHeap() < 28000) {
      Serial.printf("[STT] ⚠️ Heap terlalu sempit untuk TLS (MaxBlock: %u B)\n", (unsigned)ESP.getMaxAllocHeap());
      set_error_msg("Memori sibuk, coba lagi!");
      return;
    }
  }

  char local_prompt[160];
  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(local_prompt, stt_prompt_buf, sizeof(local_prompt) - 1);
  local_prompt[sizeof(local_prompt) - 1] = '\0';
  if (stt_mutex) xSemaphoreGive(stt_mutex);

  // 3. Buka koneksi HTTPS ke Groq Whisper SEBELUM menyalakan I2S
  //    (Live-streaming WAV -> 0 byte buffer 80KB di RAM!)
  Serial.printf("[STT] Menghubungkan ke %s (FreeHeap: %u B, MaxBlock: %u B)...\n",
                GROQ_HOST, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(15000);

  if (!client.connect(GROQ_HOST, 443)) {
    Serial.println(F("[STT] ❌ Gagal konek HTTPS ke api.groq.com!"));
    set_error_msg("Gagal konek ke server Groq");
    return;
  }

  if (stt_cancel_requested) {
    client.stop();
    stt_cancel_requested = false;
    stt_state = STT_IDLE;
    return;
  }

  // 4. Rakit multipart form-data header & hitung exact Content-Length
  int head_len = snprintf(
      stt_req_head, sizeof(stt_req_head),
      "--%s\r\n"
      "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
      "whisper-large-v3-turbo\r\n"
      "--%s\r\n"
      "Content-Disposition: form-data; name=\"language\"\r\n\r\n"
      "id\r\n"
      "--%s\r\n"
      "Content-Disposition: form-data; name=\"response_format\"\r\n\r\n"
      "text\r\n"
      "--%s\r\n"
      "Content-Disposition: form-data; name=\"prompt\"\r\n\r\n"
      "%s\r\n"
      "--%s\r\n"
      "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
      "Content-Type: audio/wav\r\n\r\n",
      STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY, STT_BOUNDARY, local_prompt, STT_BOUNDARY);

  int tail_len = snprintf(stt_req_tail, sizeof(stt_req_tail), "\r\n--%s--\r\n", STT_BOUNDARY);
  size_t total_len = (size_t)head_len + (size_t)STT_WAV_BYTES + (size_t)tail_len;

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
  write_wav_header(wav_hdr, STT_PCM_BYTES);

  if (!write_all_tls(client, (const uint8_t*)stt_http_hdr, (size_t)hdr_len) ||
      !write_all_tls(client, (const uint8_t*)stt_req_head, (size_t)head_len) ||
      !write_all_tls(client, wav_hdr, sizeof(wav_hdr))) {
    client.stop();
    if (stt_cancel_requested) {
      stt_cancel_requested = false;
      stt_state = STT_IDLE;
    } else {
      set_error_msg("Gagal kirim header ke Groq");
    }
    return;
  }

  // 5. Nyalakan Driver I2S INMP441 & Live-Stream 2.5 detik audio
  const i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = STT_SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,
    .channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT, // Ambil Ch1 (indeks ganjil i+1)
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

  if (i2s_driver_install(STT_I2S_PORT, &i2s_config, 0, NULL) != ESP_OK ||
      i2s_set_pin(STT_I2S_PORT, &pin_config) != ESP_OK) {
    i2s_driver_uninstall(STT_I2S_PORT);
    client.stop();
    set_error_msg("Gagal aktifkan mic INMP441");
    return;
  }

  i2s_zero_dma_buffer(STT_I2S_PORT);
  size_t bytes_read = 0;
  // Buang ~48 ms awal agar transien nyala mic hilang
  for (int k = 0; k < 6; k++) {
    i2s_read(STT_I2S_PORT, stt_i2s_raw, sizeof(stt_i2s_raw), &bytes_read, pdMS_TO_TICKS(100));
  }

  stt_state = STT_RECORDING;
  stt_progress_pct = 0;
  Serial.println(F("[STT] 🎙️ Merekam & live-streaming 2.5 detik dari INMP441 (Ch1)..."));

  int total_samples = 0;
  int chunk_fill = 0;
  bool stream_ok = true;
  int32_t overall_peak = 0;

  while (total_samples < STT_PCM_SAMPLES) {
    if (stt_cancel_requested) {
      stream_ok = false;
      break;
    }

    if (i2s_read(STT_I2S_PORT, stt_i2s_raw, sizeof(stt_i2s_raw), &bytes_read, pdMS_TO_TICKS(200)) == ESP_OK && bytes_read > 0) {
      int n32 = bytes_read / sizeof(int32_t);
      int32_t block_peak = 0;

      for (int i = 0; i + 1 < n32 && total_samples < STT_PCM_SAMPLES; i += 2) {
        // Ch1 = indeks ganjil i+1, geser >> 14 (gain 4x) agar jernih untuk Whisper
        int32_t val = stt_i2s_raw[i + 1] >> 14;
        if (val > 32767) val = 32767;
        if (val < -32768) val = -32768;
        int32_t mag = abs(val);
        if (mag > block_peak) block_peak = mag;
        if (mag > overall_peak) overall_peak = mag;

        stt_pcm_chunk[chunk_fill++] = (int16_t)val;
        total_samples++;

        if (chunk_fill >= 1024 || total_samples >= STT_PCM_SAMPLES) {
          if (!write_all_tls(client, (const uint8_t*)stt_pcm_chunk, (size_t)chunk_fill * sizeof(int16_t))) {
            stream_ok = false;
            break;
          }
          chunk_fill = 0;
        }
      }

      if (!stream_ok) break;

      // Update live VU level (0..100) dan progres rekaman (0..100) untuk UI
      int lvl = (int)((block_peak * 100) / 14000);
      if (lvl > 100) lvl = 100;
      stt_live_level = lvl;
      stt_progress_pct = (total_samples * 100) / STT_PCM_SAMPLES;
    }
  }

  // Lepas driver I2S segera setelah selesai merekam agar DMA RAM langsung kembali
  i2s_driver_uninstall(STT_I2S_PORT);
  stt_live_level = 0;

  if (!stream_ok) {
    client.stop();
    if (stt_cancel_requested) {
      stt_cancel_requested = false;
      stt_state = STT_IDLE;
    } else {
      set_error_msg("Streaming audio terputus");
    }
    return;
  }

  // 6. Kirim tail multipart & baca respons Groq Whisper
  stt_state = STT_PROCESSING;
  stt_progress_pct = 100;

  if (!write_all_tls(client, (const uint8_t*)stt_req_tail, (size_t)tail_len)) {
    client.stop();
    set_error_msg("Gagal menyelesaikan kirim audio");
    return;
  }

  unsigned long wait_start = millis();
  while (client.connected() && !client.available() && (millis() - wait_start < 12000)) {
    if (stt_cancel_requested) {
      client.stop();
      stt_cancel_requested = false;
      stt_state = STT_IDLE;
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }

  // Baca baris status HTTP (misal "HTTP/1.1 200 OK")
  char status_line[96] = {0};
  size_t s_len = client.readBytesUntil('\n', status_line, sizeof(status_line) - 1);
  status_line[s_len] = '\0';
  trim_inplace(status_line);

  // Lewati header HTTP sampai baris kosong
  char hdr_line[160];
  unsigned long hdr_start = millis();
  while ((client.connected() || client.available()) && (millis() - hdr_start < 5000)) {
    size_t n = client.readBytesUntil('\n', hdr_line, sizeof(hdr_line) - 1);
    hdr_line[n] = '\0';
    if (n == 0 || (n == 1 && hdr_line[0] == '\r')) break;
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

  Serial.printf("[STT] HTTP: %s | Peak: %ld | Teks: \"%s\"\n", status_line, (long)overall_peak, body_buf);

  if (strstr(status_line, " 200") == nullptr) {
    if (strstr(status_line, " 401") != nullptr) {
      set_error_msg("GROQ_API_KEY tidak valid (401)");
    } else if (strstr(status_line, " 429") != nullptr) {
      set_error_msg("Batas Groq penuh, tunggu sebentar");
    } else {
      set_error_msg("Server Groq error, coba lagi");
    }
    return;
  }

  if (overall_peak < 350 || body_buf[0] == '\0') {
    set_error_msg("Suara tidak terdengar, dekati mic");
    return;
  }

  if (stt_mutex) xSemaphoreTake(stt_mutex, portMAX_DELAY);
  strncpy(stt_result_text, body_buf, sizeof(stt_result_text) - 1);
  stt_result_text[sizeof(stt_result_text) - 1] = '\0';
  stt_state = STT_DONE;
  if (stt_mutex) xSemaphoreGive(stt_mutex);
}

// Normalisasi string menjadi huruf kecil a-z0-9 saja (buang spasi, titik, koma, tanda hubung)
static void normalize_word(const char* src, char* dst, size_t dst_sz) {
  if (!dst || dst_sz == 0) return;
  size_t j = 0;
  if (src) {
    for (size_t i = 0; src[i] != '\0' && j < dst_sz - 1; i++) {
      unsigned char c = (unsigned char)src[i];
      if (isalnum(c)) {
        dst[j++] = (char)tolower(c);
      }
    }
  }
  dst[j] = '\0';
}

bool speech_stt_match_word(const char* spoken_text, const char* syl1, const char* syl2) {
  if (!spoken_text || !syl1 || !syl2) return false;

  char clean_spoken[160];
  char raw_target[32];
  char clean_target[32];

  normalize_word(spoken_text, clean_spoken, sizeof(clean_spoken));
  snprintf(raw_target, sizeof(raw_target), "%s%s", syl1, syl2);
  normalize_word(raw_target, clean_target, sizeof(clean_target));

  if (clean_target[0] == '\0' || clean_spoken[0] == '\0') return false;

  // Cocok jika kata target muncul di dalam kalimat yang diucapkan (misal "kata baca" -> cocok "baca")
  if (strstr(clean_spoken, clean_target) != nullptr) return true;

  // Toleransi pelafalan Jawa nglegena (vokal 'a' dibaca 'o', misal "hana" -> "hono", "cara" -> "coro", "raja" -> "rojo")
  char target_o[32];
  size_t tlen = strlen(clean_target);
  for (size_t i = 0; i <= tlen && i < sizeof(target_o); i++) {
    target_o[i] = (clean_target[i] == 'a') ? 'o' : clean_target[i];
  }
  target_o[sizeof(target_o) - 1] = '\0';
  return (strstr(clean_spoken, target_o) != nullptr);
}
