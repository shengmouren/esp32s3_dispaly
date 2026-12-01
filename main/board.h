#pragma once

#include "driver/i2c_master.h"

// LCDwiki ES3C35P. Touch and ES8311 share this I2C bus.
esp_err_t board_start(i2c_master_bus_handle_t *bus);
