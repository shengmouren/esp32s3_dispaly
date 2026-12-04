#include "yueta_ui.h"
#include "network_ui.h"
#include "ui_style.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"


static lv_obj_t *page, *device, *indicator, *power_label, *hint, *on_button, *off_button, *choose_button;
static lv_timer_t *timer;
static unsigned rendered, generation, command_page;
static bool sending;

// Only the LVGL task or a caller holding the LVGL lock touches these widgets.
static void draw(const yueta_status_t *state)
{
    rendered = state->revision;
    lv_label_set_text(device, state->device[0] ? state->device : "尚未选定设备");
    usb_state_t power = sending ? USB_UNKNOWN : state->power;
    lv_label_set_text(indicator, power == USB_ON ? "ON" : power == USB_OFF ? "OFF" : "--");
    lv_obj_set_style_text_color(indicator, lv_color_hex(power == USB_ON ? UI_CONNECTED : UI_MUTED), 0);
    lv_label_set_text(power_label, sending ? "正在操作" :
                      power == USB_ON ? "USB 供电已开启" : power == USB_OFF ? "USB 供电已关闭" : "USB 供电待确认");
    lv_label_set_text(hint, sending ? "正在连接或等待插座确认…" : state->hint);
    lv_obj_set_state(on_button, LV_STATE_DISABLED, sending || !state->can_control);
    lv_obj_set_state(off_button, LV_STATE_DISABLED, sending || !state->can_control);
    lv_obj_set_state(choose_button, LV_STATE_DISABLED, sending);
}

static void refresh(lv_timer_t *unused)
{
    yueta_status_t state;
    net_yueta_status(&state);
    if (!unused || rendered != state.revision) draw(&state);
}

static void send_command(void *arg)
{
    char result[112];
    bool confirmed = net_yueta_power((uintptr_t)arg != 0, result, sizeof(result));
    lvgl_port_lock(0);
    sending = false;
    if (page) {
        yueta_status_t state;
        net_yueta_status(&state);
        draw(&state);
        if (generation == command_page && !confirmed)
            lv_label_set_text(hint, result);
    }
    lvgl_port_unlock();
    vTaskDeleteWithCaps(NULL);
}

static void power_tap(lv_event_t *event)
{
    if (sending) return;
    sending = true;
    command_page = generation;
    refresh(NULL);
    if (xTaskCreateWithCaps(send_command, "yueta_panel", 5500, lv_event_get_user_data(event),
                            4, NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        sending = false;
        refresh(NULL);
        lv_label_set_text(hint, "内存不足，请重试");
    }
}

static void choose(lv_event_t *event)
{
    network_page_open(RADIO_BLE);
}

static void close_page(lv_event_t *event)
{
    if (timer) lv_timer_delete(timer);
    timer = NULL;
    lv_obj_delete_async(page);
    page = NULL;
}

void yueta_ui_open(lv_event_t *event)
{
    if (page) return;
    ++generation;
    page = ui_page(lv_screen_active());
    ui_button_at(page, "返回", 12, 8, 72, 46, false, close_page, NULL);
    ui_label_at(page, "粤塔开关", 102, 20, 160);
    choose_button = ui_button_at(page, "选择设备", 357, 8, 111, 46, false, choose, NULL);

    lv_obj_t *card = lv_obj_create(page);
    ui_surface(card, true);
    lv_obj_set_scrollable(card, false);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_set_pos(card, 12, 68);
    lv_obj_set_size(card, 456, 151);
    device = ui_label_at(card, "", 17, 13, 416);
    lv_obj_set_style_text_color(device, lv_color_hex(UI_MUTED), 0);
    indicator = ui_label_at(card, "", 17, 49, 75);
    lv_obj_set_style_text_font(indicator, &lv_font_montserrat_22, 0);
    power_label = ui_label_at(card, "", 97, 51, 326);
    hint = ui_label_at(card, "", 17, 91, 420);
    lv_obj_set_style_text_color(hint, lv_color_hex(UI_MUTED), 0);
    on_button = ui_button_at(page, "开灯", 12, 232, 221, 74, true, power_tap, (void *)(uintptr_t)1);
    off_button = ui_button_at(page, "关灯", 245, 232, 223, 74, false, power_tap, NULL);
    refresh(NULL);
    timer = lv_timer_create(refresh, 200, NULL);
}
