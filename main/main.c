#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "board.h"
#include "battery.h"
#include "power_settings.h"
#include "device_settings.h"
#include "file_manager.h"
#include "wake_word.h"
#include "weather.h"
#include "idle_movie.h"
#include "ui_style.h"
#include "network_ui.h"
#include "yueta_ui.h"
#include "storage.h"
#include "voice_io.h"
#include "voice_key.h"
#include "talk.h"
#include "esp_lvgl_port.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "lvgl.h"

enum { CLIP_SAMPLES = 3 * VOICE_SAMPLE_RATE };
typedef enum { RECORD, PLAY, SAVE } action_t;
static const char *TAG = "touch_audio";
extern const uint8_t _binary_startup_rgb565_start[];
static const lv_image_dsc_t startup = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
               .w = 308, .h = 260, .stride = 616},
    .data_size = 308 * 260 * 2, .data = _binary_startup_rgb565_start,
};

static lv_obj_t *status, *card_status, *flag_tile;
static bool home_audio_busy;
static lv_obj_t *wake_hint, *video_button;
static lv_obj_t *audio_buttons[3], *wifi_button, *ble_button, *chat_button;
static QueueHandle_t commands;
static lv_obj_t *idle_flag;
static unsigned flag_loops, flag_changes;
static uint16_t previous_pixels[8];
static bool have_pixels;
static bool flag_available;
static lv_image_dsc_t flag_source;

static void flag_deleted(lv_event_t *event)
{
    free((void *)flag_source.data);
    flag_source = (lv_image_dsc_t){0};
    idle_flag = NULL;
}

static const void *flag_data(void)
{
    const char *fallback = "S:/IDLE.GIF";
    struct stat st;
    if (stat("/sdcard/IDLE.GIF", &st) || st.st_size <= 0 ||
        (uint64_t)st.st_size + 512 * 1024 > heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM))
        return fallback;
    FILE *file = fopen("/sdcard/IDLE.GIF", "rb");
    if (!file) return fallback;
    size_t size = (size_t)st.st_size;
    uint8_t *data = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool loaded = data && fread(data, 1, size, file) == size;
    fclose(file);
    if (!loaded) {
        free(data);
        return fallback;
    }
    flag_source = (lv_image_dsc_t){
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RAW},
        .data_size = size, .data = data
    };
    return &flag_source;
}

// Sample the same patch in rendered RGB565 strips on their way to the panel.
// Stop collecting once three full loops have been checked.
static void sample_flag_flush(lv_event_t *event)
{
    if (!idle_flag || flag_loops >= 3) return;
    const lv_area_t *area = lv_event_get_param(event);
    if (area->x1 > 232 || area->x2 < 239 || area->y1 > 160 || area->y2 < 160) return;
    lv_display_t *disp = lv_event_get_target(event);
    const void *pixels = lv_draw_buf_goto_xy(lv_display_get_buf_active(disp), 232 - area->x1, 160 - area->y1);
    if (pixels) {
        if (have_pixels && memcmp(previous_pixels, pixels, sizeof(previous_pixels))) ++flag_changes;
        memcpy(previous_pixels, pixels, sizeof(previous_pixels));
        have_pixels = true;
    }
}

static void flag_loop_end(lv_event_t *event)
{
    if (flag_loops >= 3) return;
    ESP_LOGI("idle_flag", "Loop %u: panel buffer changed %u times", ++flag_loops, flag_changes);
    flag_changes = 0;
}

static void wake_display(lv_event_t *event)
{
    lv_display_trigger_activity(NULL);
    lv_obj_set_clickable(idle_flag, false);
    lv_obj_delete_async(idle_flag);
}

static void show_flag(lv_event_t *event)
{
    if (idle_flag || !flag_available || talk_busy() || video_movie_active()) return;
    flag_loops = flag_changes = 0;
    have_pixels = false;
    idle_flag = idle_movie_open(lv_layer_top());
    if (idle_flag) {
        lv_obj_add_event_cb(idle_flag, flag_deleted, LV_EVENT_DELETE, NULL);
        lv_obj_add_event_cb(idle_flag, wake_display, LV_EVENT_CLICKED, NULL);
        return;
    }
    idle_flag = lv_gif_create(lv_layer_top());
    lv_obj_add_event_cb(idle_flag, flag_deleted, LV_EVENT_DELETE, NULL);
    lv_gif_set_color_format(idle_flag, LV_COLOR_FORMAT_RGB565);
    lv_gif_set_src(idle_flag, flag_data());
    if (!lv_gif_is_loaded(idle_flag)) {
        ESP_LOGW(TAG, "Cannot open /sdcard/IDLE.GIF");
        lv_obj_delete(idle_flag);
        lv_display_trigger_activity(NULL);
        return;
    }
    // LVGL 9.6 uses the GIF repeat convention: zero loops forever, negative stops at EOF.
    lv_gif_set_loop_count(idle_flag, 0);
    lv_obj_center(idle_flag);
    lv_obj_set_clickable(idle_flag, true);
    lv_obj_set_scrollable(idle_flag, false);
    lv_obj_add_event_cb(idle_flag, flag_loop_end, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(idle_flag, wake_display, LV_EVENT_CLICKED, NULL);
}

static void check_home(lv_timer_t *timer)
{
    if (!home_audio_busy)
        power_settings_tick();
    if (device_sleep_pending()) return;
    static unsigned last_card_revision;
    unsigned revision = storage_revision();
    if (revision != last_card_revision) {
        char text[64];
        storage_capacity_label(text, sizeof(text));
        lv_label_set_text(card_status, text);
        last_card_revision = revision;
    }
    static net_phase_t previous = NET_OFF;
    net_phase_t phase = net_wifi_phase();
    if (phase != previous) {
        lv_obj_t *label = lv_obj_get_child(wifi_button, 0);
        lv_label_set_text(label, phase == NET_UP ? "Wi-Fi  已连接" :
                          phase == NET_JOIN ? "Wi-Fi  连接中" : "Wi-Fi  设置");
        lv_obj_set_style_text_color(label, lv_color_hex(phase == NET_UP ? UI_CONNECTED : UI_INK), 0);
        lv_obj_center(label);
        previous = phase;
    }
    if (lv_display_get_inactive_time(NULL) >= 60000) show_flag(NULL);
}

static void check_wake(lv_timer_t *timer)
{
    static bool shown;
    if (!shown && (wake_word_ready() || wake_word_failed())) {
        lv_label_set_text(wake_hint, wake_word_ready() ? "喊「大肥鱼」开始对话" : "唤醒不可用，可点语音对话");
        shown = true;
    }
    if (device_sleep_pending() || video_movie_active() || talk_busy() || lv_obj_has_state(audio_buttons[RECORD], LV_STATE_DISABLED) || !wake_word_take()) return;
    if (idle_flag) lv_obj_delete(idle_flag);
    lv_display_trigger_activity(NULL);
    talk_wake();
}

static void on_press(lv_event_t *event)
{
    action_t action = (action_t)(intptr_t)lv_event_get_user_data(event);
    static const char *const busy[] = {"正在录音，请说话…", "正在回放…", "正在保存 WAV…"};
    if (xQueueSend(commands, &action, 0) == pdTRUE) {
        home_audio_busy = true;
        wake_word_pause(true);
        lv_indev_t *in = lv_indev_active();
        if (in) lv_indev_wait_release(in);
        for (int i = 0; i < 3; ++i) lv_obj_add_state(audio_buttons[i], LV_STATE_DISABLED);
        lv_obj_add_state(chat_button, LV_STATE_DISABLED);
        lv_obj_add_state(video_button, LV_STATE_DISABLED);
        lv_label_set_text(status, busy[action]);
        ESP_LOGI(TAG, "%s", busy[action]);
    }
}

static void open_network(lv_event_t *event)
{
    network_page_open((radio_t)(intptr_t)lv_event_get_user_data(event));
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, int x, int y, int w, int h,
                             lv_event_cb_t cb, lv_event_code_t code, int value)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, h);
    ui_button_style(button, cb == talk_open);
    lv_obj_set_style_pad_hor(button, 2, 0);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, cb, code, (void *)(intptr_t)value);
    lv_obj_add_state(button, LV_STATE_DISABLED);
    return button;
}

static lv_obj_t *home_label(lv_obj_t *screen, const char *text, int x, int y, int width)
{
    lv_obj_t *label = lv_label_create(screen);
    lv_obj_set_width(label, width);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    return label;
}

static void button_icon(lv_obj_t *button, const char *symbol, lv_align_t align, int offset)
{
    lv_obj_t *icon = lv_label_create(button);
    lv_obj_set_style_text_font(icon, LV_FONT_DEFAULT, 0);
    lv_label_set_text(icon, symbol);
    lv_obj_align(icon, align, offset, 0);
}

static lv_obj_t *show_splash(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_set_scrollable(screen, false);
    lv_obj_t *logo = lv_image_create(screen);
    lv_image_set_src(logo, &startup);
    lv_obj_center(logo);
    return logo;
}

static void make_home(lv_obj_t *logo)
{
    lv_obj_t *screen = lv_screen_active();
    ui_surface(screen, false);
    lv_obj_t *brand = home_label(screen, "ZAFT", 14, 10, 64);
    lv_obj_set_style_text_font(brand, &lv_font_montserrat_22, 0);
    battery_icon(screen, 80, 14, false);
    card_status = home_label(screen, "", 149, 14, 184);
    lv_obj_set_style_text_align(card_status, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(card_status, lv_color_hex(UI_MUTED), 0);
    ui_button_at(screen, "TF 卡管理", 343, 3, 125, 44, false, file_manager_open, NULL);

    flag_tile = lv_button_create(screen);
    ui_button_style(flag_tile, false);
    lv_obj_set_pos(flag_tile, 12, 52);
    lv_obj_set_size(flag_tile, 165, 136);
    lv_obj_set_style_pad_all(flag_tile, 0, 0);
    lv_obj_set_parent(logo, flag_tile);
    lv_obj_set_clickable(logo, false);
    lv_obj_set_size(logo, 135, 88);
    lv_image_set_inner_align(logo, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_align(logo, LV_ALIGN_TOP_MID, 0, 8);
    lv_obj_t *flag_caption = lv_label_create(flag_tile);
    lv_label_set_text(flag_caption, "播放待机旗帜");
    lv_obj_align(flag_caption, LV_ALIGN_BOTTOM_MID, 0, -12);
    ui_button_at(screen, "天气", 12, 196, 78, 44, false, weather_open, NULL);
    video_button = ui_button_at(screen, "视频", 97, 196, 80, 44, false, video_library_open, NULL);

    chat_button = make_button(screen, "DeepSeek  语音对话", 189, 52, 279, 58, talk_open, LV_EVENT_CLICKED, 0);
    button_icon(chat_button, LV_SYMBOL_RIGHT, LV_ALIGN_RIGHT_MID, -13);
    lv_obj_t *audio = lv_obj_create(screen);
    ui_surface(audio, true);
    lv_obj_set_pos(audio, 189, 120);
    lv_obj_set_size(audio, 279, 120);
    lv_obj_set_style_pad_all(audio, 0, 0);
    lv_obj_set_scrollable(audio, false);
    status = home_label(audio, "", 10, 9, 257);
    lv_obj_set_height(status, 24);
    lv_obj_set_style_text_color(status, lv_color_hex(UI_MUTED), 0);
    wake_hint = home_label(audio, "正在启动语音唤醒", 10, 33, 258);
    lv_obj_set_style_text_color(wake_hint, lv_color_hex(UI_MUTED), 0);
    audio_buttons[RECORD] = make_button(audio, "录 3 秒", 8, 59, 82, 47, on_press, LV_EVENT_PRESSED, RECORD);
    audio_buttons[PLAY] = make_button(audio, "回放", 97, 59, 82, 47, on_press, LV_EVENT_PRESSED, PLAY);
    audio_buttons[SAVE] = make_button(audio, "存到卡", 186, 59, 82, 47, on_press, LV_EVENT_PRESSED, SAVE);
    wifi_button = make_button(screen, "Wi-Fi  设置", 12, 252, 130, 54, open_network, LV_EVENT_CLICKED, RADIO_WIFI);
    ble_button = make_button(screen, "蓝牙设备", 149, 252, 91, 54, open_network, LV_EVENT_CLICKED, RADIO_BLE);
    ui_button_at(screen, "粤塔开关", 247, 252, 103, 54, false, yueta_ui_open, NULL);
    ui_button_at(screen, "屏幕和声音", 357, 252, 111, 54, false, device_settings_open, NULL);
}

static unsigned peak_permille(const int16_t *clip)
{
    int peak = 0;
    for (size_t i = 0; i < CLIP_SAMPLES; ++i) {
        int magnitude = clip[i] < 0 ? -(int)clip[i] : clip[i];
        if (magnitude > peak) peak = magnitude;
    }
    return (unsigned)(peak * 1000 + 16384) / 32768;
}


void app_main(void)
{
    device_settings_load();
    battery_init();
    i2c_master_bus_handle_t bus;
    if (board_start(&bus) != ESP_OK) {
        ESP_LOGE(TAG, "Display/touch initialization failed");
        return;
    }
    lvgl_port_lock(0);
    lv_obj_t *logo = show_splash();
    TickType_t splash_start = xTaskGetTickCount();
    lvgl_port_unlock();

    commands = xQueueCreate(1, sizeof(action_t));
    int16_t *clip = heap_caps_malloc(CLIP_SAMPLES * sizeof(*clip), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t audio_err = commands && clip ? voice_io_init(bus) : ESP_ERR_NO_MEM;
    char card_message[64];
    bool card_ready = storage_mount(card_message, sizeof(card_message));
    if (card_ready) ESP_LOGI(TAG, "Local music files: %d/%d", __builtin_popcount(music_available()), MUSIC_COUNT);
    if (card_ready) voice_key_setup_start();
    connections_start();
    vTaskDelayUntil(&splash_start, pdMS_TO_TICKS(1000));
    lvgl_port_lock(0);
    make_home(logo);
    weather_start();
    flag_available = card_ready;
    if (card_ready) {
        lv_obj_add_event_cb(flag_tile, show_flag, LV_EVENT_CLICKED, NULL);
        lv_display_add_event_cb(lv_display_get_default(), sample_flag_flush, LV_EVENT_FLUSH_START, NULL);
    } else lv_obj_add_state(flag_tile, LV_STATE_DISABLED);
    lv_timer_create(check_home, 500, NULL);
    lv_timer_create(check_wake, 45, NULL);
    lv_label_set_text(card_status, card_message);
    lv_label_set_text(status, audio_err == ESP_OK ? "录音机已就绪" : "音频初始化失败");
    if (audio_err != ESP_OK) lv_label_set_text(wake_hint, "麦克风不可用");
    if (audio_err == ESP_OK) lv_obj_remove_state(audio_buttons[RECORD], LV_STATE_DISABLED);
    if (audio_err == ESP_OK) lv_obj_remove_state(chat_button, LV_STATE_DISABLED);
    lv_obj_remove_state(wifi_button, LV_STATE_DISABLED);
    lv_obj_remove_state(ble_button, LV_STATE_DISABLED);
    lvgl_port_unlock();
    ESP_LOGI(TAG, "Home ready, DeepSeek button %s", audio_err == ESP_OK ? "enabled" : "disabled");
    if (audio_err != ESP_OK) {
        ESP_LOGE(TAG, "Audio init: %s", esp_err_to_name(audio_err));
        return;
    }
    wake_word_start();

    bool have_clip = false;
    action_t action;
    while (xQueueReceive(commands, &action, portMAX_DELAY) == pdTRUE) {
        char message[64];
        esp_err_t err = ESP_OK;
        if (action == RECORD) {
            err = voice_record(clip, CLIP_SAMPLES);
            have_clip = err == ESP_OK;
            if (have_clip) {
                unsigned peak = peak_permille(clip);
                snprintf(message, sizeof(message), "已录 3 秒，峰值 %u.%u%%", peak / 10, peak % 10);
            }
        } else if (action == PLAY) {
            err = voice_play(clip, CLIP_SAMPLES);
            snprintf(message, sizeof(message), "回放完成");
        } else {
            storage_save(clip, CLIP_SAMPLES, message, sizeof(message));
        }
        if (err != ESP_OK) {
            snprintf(message, sizeof(message), "%s失败 (0x%x)", action == RECORD ? "录音" : "回放", (unsigned)err);
        }
        ESP_LOGI(TAG, "%s", message);
        lvgl_port_lock(0);
        home_audio_busy = false;
        lv_label_set_text(status, message);
        lv_obj_remove_state(audio_buttons[RECORD], LV_STATE_DISABLED);
        lv_obj_remove_state(chat_button, LV_STATE_DISABLED);
        lv_obj_remove_state(video_button, LV_STATE_DISABLED);
        wake_word_pause(false);
        if (have_clip) lv_obj_remove_state(audio_buttons[PLAY], LV_STATE_DISABLED);
        if (have_clip && card_ready) lv_obj_remove_state(audio_buttons[SAVE], LV_STATE_DISABLED);
        lvgl_port_unlock();
    }
}
