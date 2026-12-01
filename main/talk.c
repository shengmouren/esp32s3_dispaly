#include "talk.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "deepseek.h"
#include "network_ui.h"
#include "voice_io.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

enum { RECORD_LIMIT = 15 * VOICE_SAMPLE_RATE };
typedef enum { IDLE, RECORDING, BUSY } state_t;
// Widgets and state are accessed under the LVGL lock. The audio task owns the buffers.
static lv_obj_t *page, *back, *wifi, *talk, *status, *conversation, *dialog_text;
static state_t state;
static atomic_bool stop, cancel;
static char *previous_question, *previous_answer;
extern const uint8_t _binary_voice_font_bin_start[], _binary_voice_font_bin_end[];

const lv_font_t *talk_font(void)
{
    static const lv_font_t *font;
    if (!font) {
        lv_binfont_dsc_t source = {
            .buffer = _binary_voice_font_bin_start,
            .buffer_size = _binary_voice_font_bin_end - _binary_voice_font_bin_start,
            .dynamic_glyph_load = true,
        };
        font = lv_binfont_create_ex(&source);
        if (!font) {
            ESP_LOGE("talk", "Could not load Chinese font");
            font = &lv_font_source_han_sans_sc_14_cjk;
        }
    }
    return font;
}

static void caption(lv_obj_t *button, const char *text)
{
    lv_label_set_text(lv_obj_get_child(button, 0), text);
}

static void set_state(state_t s, const char *text)
{
    state = s;
    lv_label_set_text(status, text);
    caption(talk, s == RECORDING ? "发送" : "开始说话");
    caption(back, s == RECORDING ? "取消" : "返回");
    lv_obj_set_state(talk, LV_STATE_DISABLED, s == BUSY);
    lv_obj_set_state(back, LV_STATE_DISABLED, s == BUSY);
    lv_obj_set_state(wifi, LV_STATE_DISABLED, s != IDLE);
}

static void progress(const char *message, const char *question, const char *answer)
{
    lvgl_port_lock(0);
    set_state(BUSY, message);
    if (question) {
        lv_label_set_text_fmt(dialog_text, "你：%s\n\n%s%s", question, answer ? "回答：" : "", answer ? answer : "");
        lv_obj_scroll_to_y(conversation, 0, LV_ANIM_OFF);
    }
    lvgl_port_unlock();
}

static void ask(void *arg)
{
    deepseek_t ds = {0};
    char *question = NULL, *answer = NULL;
    const char *result = ds.error;
    size_t n = 0;
    int16_t *record = NULL, *reply = NULL;
    if (!voice_key_read(ds.key)) { result = "请检查 TF 卡上的 api_key.txt"; goto finish; }
    record = heap_caps_malloc(RECORD_LIMIT * sizeof(*record), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!record) { result = "录音内存不足"; goto finish; }
    if (voice_record_until(record, RECORD_LIMIT, &stop, &n) != ESP_OK) { result = "录音失败"; goto finish; }
    if (n == RECORD_LIMIT && !atomic_load(&stop)) {
        lvgl_port_lock(0);
        if (state == RECORDING) lv_label_set_text(status, "已录满 15 秒，点发送或取消");
        lvgl_port_unlock();
        while (!atomic_load(&stop)) vTaskDelay(pdMS_TO_TICKS(40));
    }
    if (atomic_load(&cancel)) { result = "已取消录音"; goto finish; }
    if (n < VOICE_SAMPLE_RATE / 3) { result = "录音太短，请再说一次"; goto finish; }
    if (time(NULL) < 1704067200) {
        progress("正在同步网络时间", NULL, NULL);
        esp_netif_sntp_sync_wait(pdMS_TO_TICKS(12000));
        if (time(NULL) < 1704067200) { result = "时间同步失败，请检查网络后重试"; goto finish; }
    }
    progress("正在识别语音", NULL, NULL);
    question = deepseek_transcribe(&ds, record, n);
    free(record); record = NULL;
    if (!question) goto finish;
    progress("DeepSeek 正在回答", question, NULL);
    answer = deepseek_answer(&ds, question, previous_question, previous_answer);
    if (!answer) goto finish;
    progress("正在合成语音", question, answer);
    free(previous_question); previous_question = question; question = NULL;
    free(previous_answer); previous_answer = answer; answer = NULL;
    reply = deepseek_speak(&ds, previous_answer, &n);
    if (!reply) goto finish;
    progress("正在播放回答", NULL, NULL);
    if (voice_play(reply, n) != ESP_OK) { result = "喇叭播放失败"; goto finish; }
    result = "播放完成，可以继续提问";
finish:
    free(record); free(reply); free(question); free(answer);
    explicit_bzero(ds.key, sizeof(ds.key));
    ESP_LOGI("talk", "%s", result);
    lvgl_port_lock(0);
    set_state(IDLE, result);
    lvgl_port_unlock();
    vTaskDelete(NULL);
}

static void tap(lv_event_t *e)
{
    if (state == RECORDING) {
        atomic_store(&stop, true);
        set_state(BUSY, "正在准备发送");
        return;
    }
    if (state != IDLE) return;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (!sta || !esp_netif_is_netif_up(sta) || esp_netif_get_ip_info(sta, &info) != ESP_OK || !info.ip.addr) {
        lv_label_set_text(status, "请先点 Wi-Fi，连接能上网的热点");
        return;
    }
    atomic_store(&stop, false);
    atomic_store(&cancel, false);
    set_state(RECORDING, "正在录音，说完点发送（最长 15 秒）");
    if (xTaskCreate(ask, "voice_chat", 12288, NULL, 4, NULL) != pdPASS)
        set_state(IDLE, "内存不足，请重试");
}

static void go_back(lv_event_t *e)
{
    if (state == RECORDING) {
        atomic_store(&cancel, true);
        atomic_store(&stop, true);
        set_state(BUSY, "正在取消");
    } else if (state == IDLE) {
        lv_obj_delete_async(page);
        page = NULL;
        free(previous_question); previous_question = NULL;
        free(previous_answer); previous_answer = NULL;
    }
}

static void open_wifi(lv_event_t *e)
{
    if (state == IDLE) network_page_open(RADIO_WIFI);
}

static lv_obj_t *button(const char *text, int x, int y, int w, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(page);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, 46);
    lv_obj_t *label = lv_label_create(b);
    lv_obj_set_style_text_font(label, talk_font(), 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

void talk_open(lv_event_t *event)
{
    if (page) return;
    page = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, lv_pct(100), lv_pct(100));
    lv_obj_set_scrollable(page, false);
    lv_obj_set_style_bg_color(page, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(page, talk_font(), 0);
    back = button("返回", 10, 8, 78, go_back);
    wifi = button("Wi-Fi", 390, 8, 80, open_wifi);
    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "DeepSeek 语音对话");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 22);
    conversation = lv_obj_create(page);
    lv_obj_set_pos(conversation, 10, 62);
    lv_obj_set_size(conversation, 460, 143);
    lv_obj_set_scroll_dir(conversation, LV_DIR_VER);
    dialog_text = lv_label_create(conversation);
    lv_obj_set_style_text_font(dialog_text, talk_font(), 0);
    lv_obj_set_width(dialog_text, lv_pct(100));
    lv_label_set_text(dialog_text, "点下方按钮开始提问。");
    status = lv_label_create(page);
    lv_obj_set_pos(status, 14, 217);
    lv_obj_set_width(status, 452);
    talk = button("开始说话", 10, 262, 460, tap);
    set_state(IDLE, "准备就绪");
}
