#pragma once
#include <stdbool.h>

void wake_word_start(void);
void wake_word_reply_mode(bool enabled);
void wake_word_pause(bool pause);
bool wake_word_take(void);
bool wake_word_ready(void);
bool wake_word_failed(void);
