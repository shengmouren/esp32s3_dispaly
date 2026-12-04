#pragma once
#include "lvgl.h"

bool battery_alert_enabled(void);
bool battery_alert_set(bool enable);
void battery_init(void);
void battery_icon(lv_obj_t *parent, int x, int y, bool show_voltage);
