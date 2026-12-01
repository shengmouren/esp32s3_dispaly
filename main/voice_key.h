#pragma once
#include <stdbool.h>

enum { VOICE_KEY_SIZE = 256 };
bool voice_key_read(char key[VOICE_KEY_SIZE]);
void voice_key_setup_start(void);
