#pragma once
#include <stddef.h>

typedef struct {
    const char *full, *short_name, *pinyin, *province, *province_py, *prefecture, *prefecture_py;
    short latitude100, longitude100, level;
} weather_place_t;

typedef enum { PLACE_UNKNOWN, PLACE_FOUND, PLACE_AMBIGUOUS } place_match_t;
place_match_t weather_find_place(const char *query, const weather_place_t **result, char *hint, size_t size);
void weather_place_label(const weather_place_t *place, char *out, size_t size);
