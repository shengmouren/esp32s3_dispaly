#pragma once
#include "lvgl.h"

void power_settings_open(lv_event_t *event);
void power_settings_tick(void);
bool device_sleep_pending(void);
