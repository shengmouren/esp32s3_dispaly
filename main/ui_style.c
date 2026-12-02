#include "ui_style.h"
#include "talk.h"

lv_obj_t *ui_page(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    ui_surface(obj, false);
    lv_obj_set_size(obj, lv_pct(100), lv_pct(100));
    lv_obj_set_scrollable(obj, false);
    return obj;
}

lv_obj_t *ui_label_at(lv_obj_t *parent, const char *text, int x, int y, int width)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_width(label, width);
    lv_label_set_text(label, text);
    return label;
}

lv_obj_t *ui_button_at(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                       bool primary, lv_event_cb_t click, void *data)
{
    lv_obj_t *btn = lv_button_create(parent);
    ui_button_style(btn, primary);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    lv_obj_add_event_cb(btn, click, LV_EVENT_CLICKED, data);
    return btn;
}

void ui_surface(lv_obj_t *obj, bool card)
{
    lv_obj_set_style_bg_color(obj, lv_color_hex(card ? UI_CARD : UI_PAPER), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(UI_INK), 0);
    lv_obj_set_style_text_font(obj, talk_font(), 0);
    lv_obj_set_style_border_width(obj, card ? 1 : 0, 0);
    lv_obj_set_style_border_color(obj, lv_color_hex(UI_LINE), 0);
    lv_obj_set_style_radius(obj, card ? 10 : 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

void ui_button_style(lv_obj_t *obj, bool primary)
{
    lv_obj_set_style_text_font(obj, talk_font(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(primary ? UI_ACCENT : UI_CARD), 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(primary ? UI_PRESSED : 0xDDE5E9), LV_STATE_PRESSED);
    lv_obj_set_style_text_color(obj, lv_color_hex(primary ? UI_CARD : UI_INK), 0);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_border_color(obj, lv_color_hex(primary ? UI_ACCENT : UI_LINE), 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 9, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0xE5E6E3), LV_STATE_DISABLED);
    lv_obj_set_style_text_color(obj, lv_color_hex(0x606A70), LV_STATE_DISABLED);
    lv_obj_set_style_border_color(obj, lv_color_hex(UI_LINE), LV_STATE_DISABLED);
}
