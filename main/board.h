#pragma once

#include "driver/i2c_master.h"

// LCDwiki ES3C35P. Touch and ES8311 share this I2C bus.
void board_sleep(void);
esp_err_t board_start(i2c_master_bus_handle_t *bus);
esp_err_t board_set_brightness(unsigned percent);

// Native portrait rows, RGB565 big-endian. The caller must have exclusive panel access.
esp_err_t board_draw_rows(int y, int rows, const void *pixels);
esp_err_t board_wait_for_pixels(void);
