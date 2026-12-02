#pragma once
#include <stdint.h>
#include "lvgl.h"

enum { BRIGHTNESS_MIN = 5 };
void device_settings_load(void);
uint8_t device_brightness(void);
uint8_t device_volume(void);
void device_settings_open(lv_event_t *event);
