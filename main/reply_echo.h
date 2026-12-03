#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/i2s_common.h"

bool reply_echo_sent(i2s_chan_handle_t channel, i2s_event_data_t *event, void *arg);
void reply_echo_start(void);
void reply_echo_filter(int16_t *mic, size_t samples);
void reply_echo_stop(void);
bool reply_echo_speech(void);
size_t reply_echo_prefix(int16_t *dst, size_t capacity);
