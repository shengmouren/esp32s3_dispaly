#pragma once
#include "idle_movie.h"

bool mp4_open(lv_obj_t *parent, const char *path, video_status_cb status);
void mp4_stop(void);
bool mp4_active(void);
