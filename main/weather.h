#pragma once
#include "lvgl.h"

enum { WEATHER_CITY_BYTES = 80, WEATHER_REPORT_BYTES = 448 };
void weather_start(void);
void weather_open(lv_event_t *event);
// Blocking; call from a worker task. An empty city repeats the last lookup.
void weather_query(const char *city, char report[WEATHER_REPORT_BYTES]);

