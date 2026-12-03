#pragma once
#include <stdint.h>
#include "lvgl.h"

enum { BRIGHTNESS_MIN = 5 };
typedef enum { LIGHT, SOUND, LEVEL_COUNT } device_level_t;
// Call under the LVGL lock. Report the actual value after applying and saving.
void device_level_command(device_level_t level, bool relative, int amount, char *report, size_t size);
void device_settings_load(void);
uint8_t device_brightness(void);
uint8_t device_volume(void);
void device_settings_open(lv_event_t *event);
