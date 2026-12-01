#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool storage_mount(char *message, size_t size);
void storage_wav_header(uint8_t header[44], size_t samples);
bool storage_save(const int16_t *clip, size_t samples, char *message, size_t size);
