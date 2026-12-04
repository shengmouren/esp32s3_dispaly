#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include "esp_err.h"
#include "driver/i2c_master.h"
#include "music.h"
#include <stdio.h>

// Signed 16-bit little-endian, mono PCM. Counts below are samples, not bytes.
#define VOICE_SAMPLE_RATE 16000

// Call once at boot. Serialize record and play on the audio worker.
esp_err_t voice_io_init(i2c_master_bus_handle_t bus);
esp_err_t voice_set_volume(unsigned percent);
esp_err_t voice_record(int16_t *samples, size_t count);
esp_err_t voice_record_until(int16_t *samples, size_t capacity, const atomic_bool *stop, size_t *used);
esp_err_t voice_record_question(int16_t *samples, size_t capacity, const atomic_bool *stop, size_t *used, bool followup);
esp_err_t voice_read_pcm(int16_t *samples, size_t count);
esp_err_t voice_play(const int16_t *samples, size_t count);
esp_err_t voice_play_reply(FILE *pcm24, bool (*take_interrupt)(void), bool *interrupted);
esp_err_t voice_media_start(unsigned rate);
esp_err_t voice_media_write(int16_t *pcm, size_t samples);
void voice_media_end(bool drain);
esp_err_t voice_play_video(FILE *pcm16, const atomic_bool *stop);
esp_err_t voice_play_song(int track, const atomic_bool *stop, uint64_t *position);
