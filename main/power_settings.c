#include "power_settings.h"
#include "battery.h"
#include "board.h"
#include "connections.h"
#include "idle_movie.h"
#include "talk.h"
#include "ui_style.h"
#include "wake_word.h"
#include <stdatomic.h>
#include <stdio.h>
#include "esp_lvgl_port.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static lv_obj_t *page, *status, *reminder, *lamp, *start_button;
static int64_t deadline;
static bool lamp_at_sleep, commanded_lamp, sending;
static atomic_bool pending;
static int previous_seconds = -1;
static char report[112];

bool device_sleep_pending(void) { return atomic_load(&pending); }

static void render(void)
{
    if (!page) return;
    int seconds = deadline ? (int)((deadline - esp_timer_get_time() + 999999) / 1000000) : 0;
    if (seconds < 0) seconds = 0;
    if (seconds == previous_seconds) return;
    previous_seconds = seconds;
    if (device_sleep_pending()) lv_label_set_text(status, sending ? "正在关闭粤塔灯…" : "正在结束播放，准备睡眠");
    else if (deadline) lv_label_set_text_fmt(status, "距睡眠 %02d:%02d", seconds/60, seconds%60);
    else lv_label_set_text(status, *report ? report : "睡眠后按 RESET 唤醒");
    lv_label_set_text(lv_obj_get_child(start_button, 0), deadline ? "取消倒计时" : "立即睡眠");
    lv_obj_set_state(start_button, LV_STATE_DISABLED, device_sleep_pending());
}

static void lamp_worker(void *arg)
{
    char result[112];
    bool ok = net_yueta_power(false, result, sizeof(result));
    lvgl_port_lock(0);
    sending = false;
    if (!ok) {
        atomic_store(&pending, false);
        snprintf(report, sizeof(report), "关灯失败，已取消睡眠");
    }
    previous_seconds = -1;
    render();
    lvgl_port_unlock();
    vTaskDeleteWithCaps(NULL);
}

void power_settings_tick(void)
{
    if (deadline && esp_timer_get_time() >= deadline) {
        deadline = 0;
        atomic_store(&pending, true);
        previous_seconds = -1;
    }
    render();
    if (!device_sleep_pending()) return;
    talk_prepare_sleep();
    video_movie_stop();
    if (talk_busy() || video_movie_active() || sending) return;
    if (lamp_at_sleep && !commanded_lamp) {
        commanded_lamp = sending = true;
        if (xTaskCreateWithCaps(lamp_worker, "sleep_lamp", 5500, NULL, 4, NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            sending = false;
            atomic_store(&pending, false);
            snprintf(report, sizeof(report), "无法启动关灯任务，已取消睡眠");
        }
        previous_seconds = -1;
        render();
        return;
    }
    wake_word_pause(true);
    board_sleep();
}

static void schedule(lv_event_t *event)
{
    if (device_sleep_pending()) return;
    unsigned minutes = (uintptr_t)lv_event_get_user_data(event);
    report[0] = 0;
    commanded_lamp = false;
    if (minutes) {
        deadline = esp_timer_get_time() + (int64_t)minutes * 60000000;
    } else if (deadline) {
        deadline = 0;
        snprintf(report, sizeof(report), "已取消倒计时");
    } else {
        atomic_store(&pending, true);
    }
    previous_seconds = -1;
    render();
}

static void toggle_lamp(lv_event_t *event)
{
    if (device_sleep_pending()) return;
    lamp_at_sleep = !lamp_at_sleep;
    lv_label_set_text(lv_obj_get_child(lamp,0), lamp_at_sleep ? "睡前关灯：开" : "睡前关灯：关");
}

static void toggle_reminder(lv_event_t *event)
{
    bool enable = !battery_alert_enabled();
    if (battery_alert_set(enable)) lv_label_set_text(lv_obj_get_child(reminder,0), enable ? "低电量提醒：开" : "低电量提醒：关");
    else lv_label_set_text(status, "保存提醒设置失败");
}

static void close_page(lv_event_t *event)
{
    lv_obj_delete_async(page);
    page = NULL;
}

void power_settings_open(lv_event_t *event)
{
    if (page) { lv_obj_move_to_index(page, -1); return; }
    page = ui_page(lv_screen_active());
    ui_button_at(page,"返回",12,8,72,44,false,close_page,NULL);
    ui_label_at(page,"睡眠与电量",100,20,157);
    battery_icon(page,295,19,true);
    status = ui_label_at(page,"",16,71,448);
    ui_button_at(page,"10 分钟",12,109,144,52,false,schedule,(void *)10);
    ui_button_at(page,"20 分钟",168,109,144,52,false,schedule,(void *)20);
    ui_button_at(page,"30 分钟",324,109,144,52,false,schedule,(void *)30);
    start_button = ui_button_at(page,"立即睡眠",12,177,221,54,true,schedule,NULL);
    lamp = ui_button_at(page,lamp_at_sleep ? "睡前关灯：开" : "睡前关灯：关",245,177,223,54,false,toggle_lamp,NULL);
    reminder = ui_button_at(page,battery_alert_enabled() ? "低电量提醒：开" : "低电量提醒：关",
                            12,249,220,50,false,toggle_reminder,NULL);
    ui_label_at(page,"低至 15% 时提醒一次",250,263,210);
    previous_seconds = -1;
    render();
}
