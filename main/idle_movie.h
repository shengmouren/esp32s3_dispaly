#pragma once
#include "lvgl.h"

// Returns the full-screen touch target. Deleting it restores LVGL rendering.
lv_obj_t *idle_movie_open(lv_obj_t *parent);
typedef void (*video_status_cb)(const char *message);
bool video_movie_open(lv_obj_t *parent, const char *path, video_status_cb status);
void video_movie_stop(void);
bool video_movie_active(void);
