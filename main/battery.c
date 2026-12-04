#include "battery.h"
#include "nvs.h"
#include "talk.h"
#include "idle_movie.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ui_style.h"

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t calibration;
static adc_channel_t channel;
enum { WINDOW = 5, FILTER_SCALE = 16 };
static int samples[WINDOW], sample_count, sample_index;
static int latest_mv, filtered_q4, shown_pct = -1;
static int64_t next_log;
static lv_timer_t *sampler;

static bool alerts, warned;
static unsigned low_samples;
static lv_obj_t *banner;

bool battery_alert_enabled(void) { return alerts; }

bool battery_alert_set(bool enable)
{
    nvs_handle_t h;
    if (nvs_open("device_levels", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_u8(h, "battery_alert", enable);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return false;
    alerts = enable;
    warned = false;
    low_samples = 0;
    if (!enable && banner) lv_obj_delete(banner);
    return true;
}

static void banner_deleted(lv_event_t *event) { banner = NULL; }

static void low_battery(int pct)
{
    if (!alerts || pct < 0 || pct > 15) {
        low_samples = 0;
        if (pct >= 20) warned = false;
        return;
    }
    if (low_samples < 3) ++low_samples;
    if (low_samples < 3 || warned || banner || video_movie_active() ||
        lv_obj_get_child_count(lv_layer_top()) || lv_display_get_inactive_time(NULL) >= 59000) return;
    banner = lv_label_create(lv_layer_top());
    lv_obj_set_style_text_font(banner, talk_font(), 0);
    lv_obj_set_style_bg_opa(banner, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(banner, lv_color_hex(UI_ACCENT), 0);
    lv_obj_set_style_text_color(banner, lv_color_white(), 0);
    lv_obj_set_style_pad_all(banner, 9, 0);
    lv_label_set_text_fmt(banner, "电量约 %d%%，请充电", pct);
    lv_obj_align(banner, LV_ALIGN_TOP_MID, 0, 4);
    lv_obj_add_event_cb(banner, banner_deleted, LV_EVENT_DELETE, NULL);
    lv_obj_delete_delayed(banner, 7000);
    warned = true;
}

void battery_init(void)
{
    nvs_handle_t h;
    if (nvs_open("device_levels", NVS_READONLY, &h) == ESP_OK) {
        uint8_t enabled = 0;
        if (nvs_get_u8(h, "battery_alert", &enabled) == ESP_OK) alerts = enabled == 1;
        nvs_close(h);
    }
    adc_unit_t unit;
    esp_err_t err = adc_oneshot_io_to_channel(8, &unit, &channel);
    if (err == ESP_OK) {
        adc_oneshot_unit_init_cfg_t cfg = {.unit_id = unit};
        err = adc_oneshot_new_unit(&cfg, &adc);
    }
    if (err == ESP_OK) {
        adc_oneshot_chan_cfg_t cfg = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
        err = adc_oneshot_config_channel(adc, channel, &cfg);
    }
    if (err == ESP_OK) {
        adc_cali_curve_fitting_config_t cfg = {
            .unit_id = unit, .chan = channel, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT
        };
        err = adc_cali_create_scheme_curve_fitting(&cfg, &calibration);
    }
    if (err != ESP_OK) {
        ESP_LOGW("battery", "ADC unavailable: %s", esp_err_to_name(err));
        if (adc) { adc_oneshot_del_unit(adc); adc = NULL; }
    }
}

// Voltage-only approximation for a single 3.7 V Li-poly cell.
static int percent(int mv)
{
    static const struct { int mv, pct; } curve[] = {
        {3300,0}, {3500,5}, {3650,12}, {3720,25}, {3790,45},
        {3870,60}, {3980,78}, {4100,90}, {4200,100}
    };
    if (mv <= curve[0].mv) return 0;
    for (size_t i = 1; i < sizeof(curve)/sizeof(curve[0]); ++i) {
        if (mv <= curve[i].mv)
            return curve[i-1].pct + (mv-curve[i-1].mv)*(curve[i].pct-curve[i-1].pct)/(curve[i].mv-curve[i-1].mv);
    }
    return 100;
}

// A median rejects short load steps. The slower estimate follows sustained changes.
static void update_estimate(int mv)
{
    if (mv < 2700 || mv > 4350) {
        latest_mv = filtered_q4 = sample_count = sample_index = 0;
        shown_pct = -1;
        return;
    }
    latest_mv = mv;
    samples[sample_index] = mv;
    sample_index = (sample_index + 1) % WINDOW;
    if (sample_count < WINDOW) ++sample_count;
    if (sample_count < 3) return;
    int sorted[WINDOW];
    for (int i = 0; i < sample_count; ++i) {
        int j = i;
        while (j > 0 && sorted[j-1] > samples[i]) {
            sorted[j] = sorted[j-1];
            --j;
        }
        sorted[j] = samples[i];
    }
    int middle = sorted[sample_count / 2];
    int target = middle * FILTER_SCALE;
    if (!filtered_q4 || (middle <= 3500 && target < filtered_q4)) {
        filtered_q4 = target;
    } else {
        int delta = target - filtered_q4;
        int step = (abs(delta) + FILTER_SCALE - 1) / FILTER_SCALE;
        filtered_q4 += delta < 0 ? -step : step;
    }
    shown_pct = percent((filtered_q4 + FILTER_SCALE / 2) / FILTER_SCALE);
}

// Shared by all widgets on the LVGL task.
static void sample(lv_timer_t *timer)
{
    int64_t now = esp_timer_get_time();
    if (!calibration) return;
    int total = 0, low = 4096, high = 0, mv = 0;
    for (int i = 0; i < 16; ++i) {
        int raw;
        if (adc_oneshot_read(adc, channel, &raw) != ESP_OK) { update_estimate(0); low_samples = 0; return; }
        total += raw;
        if (raw < low) low = raw;
        if (raw > high) high = raw;
    }
    if (adc_cali_raw_to_voltage(calibration, (total-low-high)/14, &mv) != ESP_OK) { update_estimate(0); low_samples = 0; return; }
    mv *= 2; // R14 and R15 are both 100 kOhm.
    update_estimate(mv);
    low_battery(shown_pct);
    if (now >= next_log) {
        ESP_LOGI("battery", "BAT %d mV, filtered %d mV, estimated %d%%",
                 mv, filtered_q4 / FILTER_SCALE, shown_pct);
        next_log = now + 30000000;
    }
}

static void refresh(lv_timer_t *timer)
{
    lv_obj_t *label = lv_timer_get_user_data(timer);
    const int pct = shown_pct;
    const char *icon = pct >= 88 ? LV_SYMBOL_BATTERY_FULL : pct >= 63 ? LV_SYMBOL_BATTERY_3 :
                       pct >= 38 ? LV_SYMBOL_BATTERY_2 : pct >= 13 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
    char text[40];
    if (pct >= 0) snprintf(text, sizeof(text), "%s ~%d%%", icon, pct);
    else snprintf(text, sizeof(text), "%s --", icon);
    if (lv_obj_has_flag(label, LV_OBJ_FLAG_USER_1)) {
        size_t used = strlen(text);
        int centivolts = (latest_mv + 5) / 10;
        if (latest_mv) snprintf(text + used, sizeof(text) - used, "    %d.%02d V",
                                centivolts / 100, centivolts % 100);
        else snprintf(text + used, sizeof(text) - used, "    -- V");
    }
    if (strcmp(lv_label_get_text(label), text)) {
        lv_label_set_text(label, text);
        lv_obj_set_style_text_color(label, lv_color_hex(pct < 0 ? UI_MUTED : pct <= 10 ? 0xb35036 : UI_INK), 0);
    }
}

static void remove_timer(lv_event_t *event) { lv_timer_delete(lv_event_get_user_data(event)); }

void battery_icon(lv_obj_t *parent, int x, int y, bool show_voltage)
{
    if (!sampler) {
        sampler = lv_timer_create(sample, 3000, NULL);
        sample(NULL);
    }
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_font(label, LV_FONT_DEFAULT, 0);
    if (show_voltage) lv_obj_add_flag(label, LV_OBJ_FLAG_USER_1);
    lv_label_set_text(label, LV_SYMBOL_BATTERY_EMPTY " --");
    lv_timer_t *timer = lv_timer_create(refresh, 3000, label);
    if (timer) {
        lv_obj_add_event_cb(label, remove_timer, LV_EVENT_DELETE, timer);
        refresh(timer);
    }
}
