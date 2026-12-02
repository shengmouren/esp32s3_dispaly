#pragma once
#include "lvgl.h"

// Returns the full-screen touch target. Deleting it restores LVGL rendering.
lv_obj_t *idle_movie_open(lv_obj_t *parent);
