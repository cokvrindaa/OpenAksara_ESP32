#pragma once

#include <Arduino.h>
#include <stddef.h>

/**
 * OpenAksara ESP32 (AksaraBuddy) - Speech-to-Text Engine
 * INMP441 I2S Microphone (SCK=26, WS=25, SD=33, Ch1) -> Live Streaming WAV -> Groq Whisper API
 *
 * Berjalan di Core 0 (terintegrasi dengan worker jaringan agar tidak bentrok TLS dengan Firebase)
 * dan melakukan live-streaming chunk 2 KB sehingga hemat RAM tanpa perlu PSRAM!
 */

enum SpeechSttState {
  STT_IDLE = 0,
  STT_CONNECTING,   // Menghubungkan TLS ke api.groq.com
  STT_RECORDING,    // Merekam suara dari INMP441 + streaming langsung ke Groq
  STT_PROCESSING,   // Menunggu teks hasil transkripsi dari Groq Whisper
  STT_DONE,         // Selesai: hasil teks siap dibaca via speech_stt_get_text()
  STT_ERROR         // Gagal: pesan kesalahan siap dibaca via speech_stt_get_error()
};

// Inisialisasi state & mutex STT
void speech_stt_init();

// Mulai sesi rekam + transkripsi (dipanggil dari Core 1 UI, non-blocking)
bool speech_stt_start(const char* prompt_hint = nullptr);

// Batalkan sesi berjalan atau reset state ke STT_IDLE
void speech_stt_reset();

// Cek apakah ada permintaan STT (dipakai worker Core 0 untuk prioritas TLS)
bool speech_stt_is_busy_or_pending();

// Eksekusi worker STT (dipanggil secara periodik dari Core 0 worker task)
void speech_stt_worker_poll();

// Query status real-time untuk UI LVGL (thread-safe)
SpeechSttState speech_stt_get_state();
int speech_stt_get_level();     // Level suara 0..100 untuk VU meter live
int speech_stt_get_progress();  // Progres rekaman 0..100%
void speech_stt_get_text(char* out, size_t len);
void speech_stt_get_error(char* out, size_t len);
void speech_stt_get_hint(char* out, size_t len);
int speech_stt_get_active_channel(); // 0 = Ch0, 1 = Ch1
int32_t speech_stt_get_last_peak();  // Peak audio terakhir (0..32767)

// Helper pencocokan pelafalan kata aksara (abaikan huruf besar, spasi, & tanda baca)
bool speech_stt_match_word(const char* spoken_text, const char* syl1, const char* syl2);
