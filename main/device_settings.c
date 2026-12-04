#include "device_settings.h"
#include "power_settings.h"
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "ui_style.h"
#include "voice_io.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *const keys[] = {"brightness", "volume"};
static uint8_t value[] = {100, 79}, saved[LEVEL_COUNT];
static lv_obj_t *page, *sliders[LEVEL_COUNT], *labels[LEVEL_COUNT], *feedback;

uint8_t device_brightness(void) { return value[LIGHT]; }
uint8_t device_volume(void) { return value[SOUND]; }

void device_settings_load(void)
{
    nvs_handle_t h;
    if (nvs_flash_init() == ESP_OK && nvs_open("device_levels", NVS_READONLY, &h) == ESP_OK) {
        for (int i = 0; i < LEVEL_COUNT; ++i) {
            uint8_t n;
            if (nvs_get_u8(h, keys[i], &n) == ESP_OK && n <= 100 && (i != LIGHT || n >= BRIGHTNESS_MIN))
                value[i] = n;
        }
        nvs_close(h);
    }
    memcpy(saved, value, sizeof(saved));
    ESP_LOGI("levels", "Brightness %u%%, speaker %u%%", value[LIGHT], value[SOUND]);
}

static bool save(void)
{
    if (!memcmp(value, saved, sizeof(saved))) return true;
    nvs_handle_t h;
    esp_err_t err = nvs_open("device_levels", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        for (int i = 0; i < LEVEL_COUNT && err == ESP_OK; ++i)
            if (saved[i] != value[i]) err = nvs_set_u8(h, keys[i], value[i]);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err == ESP_OK) memcpy(saved, value, sizeof(saved));
    if (page) lv_label_set_text(feedback, err == ESP_OK ? "已保存" : "已应用，保存失败");
    return err == ESP_OK;
}

static bool apply(int i, int n)
{
    esp_err_t err = ESP_OK;
    if (n < (i == LIGHT ? BRIGHTNESS_MIN : 0)) n = i == LIGHT ? BRIGHTNESS_MIN : 0;
    if (n > 100) n = 100;
    if (n != value[i]) {
        err = i == LIGHT ? board_set_brightness(n) : voice_set_volume(n);
        if (err == ESP_OK) value[i] = n;
        if (page) lv_label_set_text(feedback, err == ESP_OK ? "" : "调节失败");
    }
    if (page) {
        lv_slider_set_value(sliders[i], value[i], LV_ANIM_OFF);
        lv_label_set_text_fmt(labels[i], "%u%%", value[i]);
    }
    return err == ESP_OK;
}

void device_level_command(device_level_t level, bool relative, int amount, char *report, size_t size)
{
    const char *name = level == LIGHT ? "亮度" : "音量";
    if (!apply(level, relative ? value[level] + amount : amount))
        snprintf(report, size, "%s调节失败，当前为 %u%%", name, value[level]);
    else
        snprintf(report, size, "%s为 %u%%%s", name, value[level], save() ? "" : "，重启后可能无法保留");
}

static void slider_event(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_VALUE_CHANGED) apply(i, lv_slider_get_value(sliders[i]));
    else if (lv_event_get_code(e) == LV_EVENT_RELEASED) save();
}

static void step(lv_event_t *e)
{
    int action = (int)(intptr_t)lv_event_get_user_data(e);
    int i = action / 2;
    apply(i, value[i] + ((action % 2) ? 5 : -5));
    save();
}

static void close_page(lv_event_t *e)
{
    save();
    lv_obj_set_hidden(page, true);
    lv_obj_delete_async(page);
    page = NULL;
}

void device_settings_open(lv_event_t *event)
{
    if (page) { lv_obj_move_to_index(page, -1); return; }
    page = ui_page(lv_screen_active());
    ui_button_at(page, "返回", 12, 8, 70, 44, false, close_page, NULL);
    ui_label_at(page, "屏幕和声音", 97, 20, 174);
    ui_button_at(page, "睡眠与电量", 344, 8, 124, 44, false, power_settings_open, NULL);
    feedback = ui_label_at(page, "", 193, 20, 141);
    lv_obj_set_style_text_align(feedback, LV_TEXT_ALIGN_RIGHT, 0);
    for (int i = 0; i < LEVEL_COUNT; ++i) {
        lv_obj_t *box = lv_obj_create(page);
        ui_surface(box, true);
        lv_obj_set_pos(box, 12, 61 + 127 * i);
        lv_obj_set_size(box, 456, 116);
        lv_obj_set_style_pad_all(box, 0, 0);
        lv_obj_set_scrollable(box, false);
        ui_label_at(box, i == LIGHT ? "屏幕亮度" : "扬声器音量", 14, 12, 230);
        labels[i] = ui_label_at(box, "", 329, 12, 108);
        lv_obj_set_style_text_align(labels[i], LV_TEXT_ALIGN_RIGHT, 0);
        ui_button_at(box, "-", 12, 53, 50, 46, false, step, (void *)(intptr_t)(i * 2));
        ui_button_at(box, "+", 391, 53, 50, 46, false, step, (void *)(intptr_t)(i * 2 + 1));
        lv_obj_t *s = sliders[i] = lv_slider_create(box);
        lv_obj_set_pos(s, 88, 71); lv_obj_set_size(s, 277, 10);
        lv_obj_set_ext_click_area(s, 16);
        lv_slider_set_range(s, i == LIGHT ? BRIGHTNESS_MIN : 0, 100);
        lv_obj_set_style_bg_color(s, lv_color_hex(UI_ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(s, lv_color_hex(UI_ACCENT), LV_PART_KNOB);
        apply(i, value[i]);
        lv_obj_add_event_cb(s, slider_event, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
        lv_obj_add_event_cb(s, slider_event, LV_EVENT_RELEASED, (void *)(intptr_t)i);
    }
}
