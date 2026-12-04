#pragma once
#include "lvgl.h"

void talk_open(lv_event_t *event);
void talk_wake(void);
const lv_font_t *talk_font(void);
void talk_prepare_sleep(void);
bool talk_busy(void);
