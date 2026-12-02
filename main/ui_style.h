#pragma once
#include "lvgl.h"

enum {
    UI_PAPER = 0xF4F2ED, UI_CARD = 0xFFFFFF, UI_INK = 0x202D39,
    UI_MUTED = 0x526473, UI_LINE = 0xD5DADD, UI_ACCENT = 0x8E2336,
    UI_PRESSED = 0x661C2B, UI_CONNECTED = 0x216649
};
void ui_surface(lv_obj_t *obj, bool card);
void ui_button_style(lv_obj_t *obj, bool primary);
lv_obj_t *ui_page(lv_obj_t *parent);
lv_obj_t *ui_label_at(lv_obj_t *parent, const char *text, int x, int y, int width);
lv_obj_t *ui_button_at(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                       bool primary, lv_event_cb_t click, void *data);
