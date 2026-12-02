#pragma once
#include "voice_key.h"
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char key[VOICE_KEY_SIZE];
    char error[128];
    bool play_song;
} deepseek_t;

// Returned text and sample buffers belong to the caller.
char *deepseek_transcribe(deepseek_t *ds, const int16_t *samples, size_t count);
char *deepseek_answer(deepseek_t *ds, const char *question, const char *last_q, const char *last_a, bool song_available);
int16_t *deepseek_speak(deepseek_t *ds, const char *answer, size_t *count);
