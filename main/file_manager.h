#pragma once
#include "lvgl.h"

void file_manager_open(lv_event_t *event);
void video_library_open(lv_event_t *event);
// Caller owns the returned path. Index follows the browser's one-based directory order.
char *video_find(const char *title, int index, char *message, size_t size);
