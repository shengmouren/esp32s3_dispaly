#include "board.h"
#include "esp_sleep.h"
#include "device_settings.h"
#include "driver/ledc.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77922.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "panel_init.h"

enum { WIDTH = 320, HEIGHT = 480, DRAW_PIXELS = HEIGHT * 24, TOUCH_ADDR = 0x55,
       TOUCH_HEADER_BYTES = 4, TOUCH_SLOT_BYTES = 7, MAX_TOUCH_SLOTS = 10 };
static const char *TAG = "es3c35p";
static i2c_master_dev_handle_t touch;
static esp_lcd_panel_io_handle_t io;
static esp_lcd_panel_handle_t panel;
static uint8_t touch_slots;
static int touch_width, touch_height;

static esp_err_t read_touch_register(uint16_t reg, uint8_t *buf, size_t size)
{
    const uint8_t address[] = {reg >> 8, (uint8_t)reg};
    return i2c_master_transmit_receive(touch, address, sizeof(address), buf, size, 30);
}

static void read_touch(lv_indev_t *indev, lv_indev_data_t *data)
{
    static lv_point_t last_point;
    static bool was_pressed;
    uint8_t report[TOUCH_HEADER_BYTES + TOUCH_SLOT_BYTES * MAX_TOUCH_SLOTS];
    data->point = last_point;
    // Read the header and all slots in one transaction to consume one coherent report.
    if (read_touch_register(0x0010, report, TOUCH_HEADER_BYTES + touch_slots * TOUCH_SLOT_BYTES) != ESP_OK) {
        data->state = was_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        return;
    }
    data->state = LV_INDEV_STATE_RELEASED;
    for (int slot = 0; slot < touch_slots; ++slot) {
        const uint8_t *point = &report[TOUCH_HEADER_BYTES + slot * TOUCH_SLOT_BYTES];
        int x = ((point[0] & 0x3f) << 8) | point[1];
        int y = ((point[2] & 0x3f) << 8) | point[3];
        if ((point[0] & 0x80) && x < touch_width && y < touch_height) {
            // LVGL rotates this native panel point when the pointer is processed.
            last_point = (lv_point_t){.x = x * WIDTH / touch_width, .y = y * HEIGHT / touch_height};
            data->point = last_point;
            data->state = LV_INDEV_STATE_PRESSED;
            break;
        }
    }
    bool pressed = data->state == LV_INDEV_STATE_PRESSED;
    if (pressed != was_pressed) {
        ESP_LOGD(TAG, "Touch %s", pressed ? "down" : "up");
        was_pressed = pressed;
    }
}

static void align_update_window(lv_area_t *area)
{
    area->x1 &= ~3;
    area->x2 |= 3;
    // In landscape the logical Y interval becomes the panel's QSPI column window.
    area->y1 &= ~3;
    area->y2 |= 3;
}

static uint32_t backlight_duty(unsigned percent)
{
    return (1023 * percent + 50) / 100;
}

void board_sleep(void)
{
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    gpio_set_direction(GPIO_NUM_41, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_NUM_41, 0);
    gpio_hold_en(GPIO_NUM_41);
    gpio_set_level(GPIO_NUM_1, 1);
    gpio_hold_en(GPIO_NUM_1);
    gpio_deep_sleep_hold_en();
    esp_deep_sleep_start();
}

esp_err_t board_set_brightness(unsigned percent)
{
    if (percent < BRIGHTNESS_MIN || percent > 100) return ESP_ERR_INVALID_ARG;
    // All changes come from the LVGL task; the duty takes effect on the next PWM cycle.
    esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, backlight_duty(percent));
    return err == ESP_OK ? ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0) : err;
}

static esp_err_t start_panel(lv_display_t **display)
{
    const spi_bus_config_t spi = ST77922_PANEL_BUS_QSPI_CONFIG(12, 11, 13, 14, 9, DRAW_PIXELS * 2);
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &spi, SPI_DMA_CH_AUTO), TAG, "QSPI bus");
    const esp_lcd_panel_io_spi_config_t io_cfg = ST77922_PANEL_IO_QSPI_CONFIG(10, NULL, NULL);
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_cfg, &io), TAG, "QSPI panel IO");
    st77922_vendor_config_t vendor = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags.use_qspi_interface = 1,
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1, // LCD reset is wired to CHIP_PU.
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st77922(io, &panel_cfg, &panel), TAG, "ST77922");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(panel), TAG, "LCD reset");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(panel), TAG, "LCD init");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), TAG, "LCD on");
    lvgl_port_cfg_t port = ESP_LVGL_PORT_INIT_CONFIG();
    port.task_stack = 10240;
    ESP_RETURN_ON_ERROR(lvgl_port_init(&port), TAG, "LVGL init");
    const lvgl_port_display_cfg_t cfg = {
        .io_handle = io,
        .panel_handle = panel,
        .buffer_size = DRAW_PIXELS,
        .hres = WIDTH,
        .vres = HEIGHT,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rounder_cb = align_update_window,
        .flags = {.buff_dma = 1, .swap_bytes = 1, .sw_rotate = 1},
    };
    *display = lvgl_port_add_disp(&cfg);
    ESP_RETURN_ON_FALSE(*display, ESP_ERR_NO_MEM, TAG, "LVGL display");
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(GPIO_NUM_1);
    ESP_RETURN_ON_ERROR(gpio_hold_dis(GPIO_NUM_41), TAG, "Release backlight");
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "Backlight PWM");
    const ledc_channel_config_t channel = {
        .gpio_num = GPIO_NUM_41, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0, .duty = backlight_duty(device_brightness()),
    };
    return ledc_channel_config(&channel);
}

esp_err_t board_draw_rows(int y, int rows, const void *pixels)
{
    return esp_lcd_panel_draw_bitmap(panel, 0, y, WIDTH, y + rows, pixels);
}

esp_err_t board_wait_for_pixels(void)
{
    // An empty SPI parameter transaction drains outstanding pixel DMA.
    return esp_lcd_panel_io_tx_param(io, -1, NULL, 0);
}

esp_err_t board_start(i2c_master_bus_handle_t *bus)
{
    const i2c_master_bus_config_t i2c = {
        .i2c_port = I2C_NUM_0, .sda_io_num = GPIO_NUM_38, .scl_io_num = GPIO_NUM_39,
        .clk_source = I2C_CLK_SRC_DEFAULT, .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = 1,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c, bus), TAG, "Shared I2C bus");
    lv_display_t *display;
    ESP_RETURN_ON_ERROR(start_panel(&display), TAG, "Display start");
    ESP_RETURN_ON_ERROR(gpio_set_direction(GPIO_NUM_48, GPIO_MODE_OUTPUT), TAG, "Touch reset GPIO");
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_NUM_48, 0), TAG, "Touch reset");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_NUM_48, 1), TAG, "Touch reset release");
    vTaskDelay(pdMS_TO_TICKS(150));
    ESP_RETURN_ON_ERROR(i2c_master_probe(*bus, TOUCH_ADDR, 100), TAG, "Touch missing at 0x55");
    const i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = TOUCH_ADDR, .scl_speed_hz = 400000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(*bus, &dev, &touch), TAG, "Touch I2C device");
    uint8_t geometry[5];
    ESP_RETURN_ON_ERROR(read_touch_register(0x0005, geometry, sizeof(geometry)), TAG, "Touch geometry");
    touch_width = ((geometry[0] & 0x3f) << 8) | geometry[1];
    touch_height = ((geometry[2] & 0x3f) << 8) | geometry[3];
    touch_slots = geometry[4];
    ESP_RETURN_ON_FALSE(touch_width && touch_height, ESP_ERR_INVALID_RESPONSE, TAG, "Empty touch geometry");
    ESP_RETURN_ON_FALSE(touch_slots && touch_slots <= MAX_TOUCH_SLOTS, ESP_ERR_INVALID_RESPONSE,
                        TAG, "Unexpected touch slot count %u", touch_slots);
    lvgl_port_lock(0);
    lv_display_set_rotation(display, LV_DISPLAY_ROTATION_90);
    int width = lv_display_get_horizontal_resolution(display);
    int height = lv_display_get_vertical_resolution(display);
    lv_indev_t *indev = lv_indev_create();
    if (indev) {
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(indev, display);
        lv_indev_set_read_cb(indev, read_touch);
        lv_timer_set_period(lv_indev_get_read_timer(indev), 16);
    }
    lvgl_port_unlock();
    ESP_RETURN_ON_FALSE(indev, ESP_ERR_NO_MEM, TAG, "Touch input");
    ESP_LOGI(TAG, "ST77922 landscape %dx%d, native touch %dx%d at 0x55 (%u slots)",
             width, height, touch_width, touch_height, touch_slots);
    return ESP_OK;
}
