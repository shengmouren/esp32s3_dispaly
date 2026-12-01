#include <stdbool.h>
#include <stdio.h>
#include "board.h"
#include "network_ui.h"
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

static lv_obj_t *status, *card_status;
static lv_obj_t *audio_buttons[3], *wifi_button, *ble_button, *chat_button;
static QueueHandle_t commands;

static void on_press(lv_event_t *event)
{
    action_t action = (action_t)(intptr_t)lv_event_get_user_data(event);
    static const char *const busy[] = {"Recording... speak now", "Playing...", "Saving WAV..."};
    if (xQueueSend(commands, &action, 0) == pdTRUE) {
        lv_indev_t *in = lv_indev_active();
        if (in) lv_indev_wait_release(in);
        for (int i = 0; i < 3; ++i) lv_obj_add_state(audio_buttons[i], LV_STATE_DISABLED);
        lv_obj_add_state(chat_button, LV_STATE_DISABLED);
        lv_label_set_text(status, busy[action]);
        ESP_LOGI(TAG, "%s", busy[action]);
    }
}

static void open_network(lv_event_t *event)
{
    network_page_open((radio_t)(intptr_t)lv_event_get_user_data(event));
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, int x, int y, int w,
                             lv_event_cb_t cb, lv_event_code_t code, int value)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, w, 46);
    lv_obj_set_style_pad_hor(button, 2, 0);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, cb, code, (void *)(intptr_t)value);
    lv_obj_add_state(button, LV_STATE_DISABLED);
    return button;
}

static lv_obj_t *control_label(lv_obj_t *screen, const char *text, int y)
{
    lv_obj_t *label = lv_label_create(screen);
    lv_obj_set_width(label, 224);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, 246, y);
    return label;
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
    lv_obj_set_size(logo, 226, 204);
    lv_image_set_inner_align(logo, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_align(logo, LV_ALIGN_TOP_LEFT, 8, 18);
    status = control_label(screen, "Starting audio...", 16);
    audio_buttons[RECORD] = make_button(screen, "Record 3 s", 246, 62, 109, on_press, LV_EVENT_PRESSED, RECORD);
    audio_buttons[PLAY] = make_button(screen, "Play", 362, 62, 108, on_press, LV_EVENT_PRESSED, PLAY);
    audio_buttons[SAVE] = make_button(screen, "Save WAV", 246, 121, 224, on_press, LV_EVENT_PRESSED, SAVE);
    chat_button = make_button(screen, "DeepSeek 语音对话", 246, 174, 224, talk_open, LV_EVENT_CLICKED, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(chat_button, 0), talk_font(), 0);
    card_status = control_label(screen, "Checking SD card...", 225);
    wifi_button = make_button(screen, "Wi-Fi", 10, 254, 224, open_network, LV_EVENT_CLICKED, RADIO_WIFI);
    ble_button = make_button(screen, "Bluetooth LE", 246, 254, 224, open_network, LV_EVENT_CLICKED, RADIO_BLE);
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
    if (card_ready) voice_key_setup_start();
    connections_start();
    vTaskDelayUntil(&splash_start, pdMS_TO_TICKS(1000));
    lvgl_port_lock(0);
    make_home(logo);
    lv_label_set_text(card_status, card_message);
    lv_label_set_text(status, audio_err == ESP_OK ? "Ready to record" : "Audio init failed - see USB log");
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
                snprintf(message, sizeof(message), "Recorded 3 s | Peak %u.%u%%", peak / 10, peak % 10);
            }
        } else if (action == PLAY) {
            err = voice_play(clip, CLIP_SAMPLES);
            snprintf(message, sizeof(message), "Playback complete");
        } else {
            storage_save(clip, CLIP_SAMPLES, message, sizeof(message));
        }
        if (err != ESP_OK) {
            snprintf(message, sizeof(message), "%s failed (0x%x)", action == RECORD ? "Record" : "Play", (unsigned)err);
        }
        ESP_LOGI(TAG, "%s", message);
        lvgl_port_lock(0);
        lv_label_set_text(status, message);
        lv_obj_remove_state(audio_buttons[RECORD], LV_STATE_DISABLED);
        lv_obj_remove_state(chat_button, LV_STATE_DISABLED);
        if (have_clip) lv_obj_remove_state(audio_buttons[PLAY], LV_STATE_DISABLED);
        if (have_clip && card_ready) lv_obj_remove_state(audio_buttons[SAVE], LV_STATE_DISABLED);
        lvgl_port_unlock();
    }
}
