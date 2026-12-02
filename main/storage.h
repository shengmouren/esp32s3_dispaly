#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum { STORAGE_REPLY_PATH = 32 };
FILE *storage_create_reply(char path[STORAGE_REPLY_PATH]);

bool storage_mount(char *message, size_t size);
bool storage_capacity(uint64_t *total, uint64_t *available);
void storage_capacity_label(char *message, size_t size);
unsigned storage_revision(void);
void storage_changed(void);
const char *storage_root(void);
void storage_wav_header(uint8_t header[44], size_t samples);
bool storage_save(const int16_t *clip, size_t samples, char *message, size_t size);
