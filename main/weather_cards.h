#pragma once
#include "lvgl.h"
#include <stdint.h>

typedef enum { SKY_UNKNOWN, SKY_CLEAR, SKY_FAIR, SKY_CLOUD, SKY_RAIN, SKY_STORM, SKY_SNOW, SKY_FOG } sky_t;
typedef struct {
    int16_t low10, high10;
    uint8_t month, day, weekday, sky;
} weather_day_t;

typedef struct {
    lv_obj_t *box, *title, *date, *icon, *high, *low;
    sky_t sky;
} weather_card_t;

void weather_card_create(weather_card_t *card, lv_obj_t *parent, int column, lv_event_cb_t choose);
void weather_card_set(weather_card_t *card, const weather_day_t *day, bool selected);
const char *weather_sky_name(sky_t sky);
