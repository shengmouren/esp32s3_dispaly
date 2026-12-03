#pragma once
#include "voice_key.h"
#include "music.h"
#include "weather.h"
#include "device_tools.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    char key[VOICE_KEY_SIZE];
    char error[128];
    bool (*interrupt_requested)(void);
    int music_command;
    bool weather_requested;
    device_tools_t device;
    char weather_city[WEATHER_CITY_BYTES];
} deepseek_t;

// Returned text belongs to the caller. TTS writes PCM to the supplied stream.
char *deepseek_transcribe(deepseek_t *ds, const int16_t *samples, size_t count);
char *deepseek_answer(deepseek_t *ds, const char *question, const char *last_q, const char *last_a, unsigned available, int current_track);
bool deepseek_speak(deepseek_t *ds, const char *answer, FILE *dest);
