#include "talk.h"
#include "power_settings.h"
#include "battery.h"
#include "ui_style.h"
#include "device_settings.h"
#include "file_manager.h"
#include "idle_movie.h"
#include "wake_word.h"
#include "reply_echo.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "deepseek.h"
#include "storage.h"
#include <unistd.h>
#include "network_ui.h"
#include "voice_io.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

enum { RECORD_LIMIT = 15 * VOICE_SAMPLE_RATE };
typedef enum { IDLE, RECORDING, BUSY, PLAYING, REPLY } state_t;
// Widgets and state are accessed under the LVGL lock. The audio task owns the buffers.
static lv_obj_t *page, *back, *wifi, *talk, *status, *conversation, *dialog_text;
static lv_obj_t *music, *prev, *next, *voice_command;
static lv_obj_t *weather_link;
static int current_track = MUSIC_DEFAULT, desired_track;
static unsigned available_tracks;
typedef enum { CONTINUE_MUSIC, STOP_MUSIC, ASK_MUSIC } music_exit_t;
static music_exit_t music_exit;
static atomic_bool interrupt_song;
static state_t state;
static atomic_bool stop, cancel, repeat_requested;
static bool interrupt_reply(void)
{
    if (device_sleep_pending()) return true;
    if (reply_echo_speech()) {
        wake_word_pause(true);
        atomic_store(&repeat_requested, true);
    } else if (wake_word_take()) atomic_store(&repeat_requested, true);
    return atomic_load(&repeat_requested);
}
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
    caption(talk, s == RECORDING ? "发送" : s == PLAYING ? "停止播放" : s == REPLY ? "打断并说话" : "开始说话");
    caption(back, s == RECORDING ? "取消" : "返回");
    lv_obj_set_state(talk, LV_STATE_DISABLED, s == BUSY);
    lv_obj_set_state(back, LV_STATE_DISABLED, s == BUSY || s == PLAYING || s == REPLY);
    lv_obj_set_state(wifi, LV_STATE_DISABLED, s != IDLE);
    bool playing = s == PLAYING;
    lv_obj_set_hidden(music, playing);
    lv_obj_set_state(music, LV_STATE_DISABLED, s != IDLE);
    lv_obj_set_hidden(prev, !playing);
    lv_obj_set_hidden(next, !playing);
    lv_obj_set_hidden(voice_command, !playing);
    lv_obj_set_width(talk, playing ? 106 : 302);
    lv_obj_set_x(talk, playing ? 362 : 12);
}

void talk_prepare_sleep(void)
{
    if (state == PLAYING) {
        music_exit = STOP_MUSIC;
        atomic_store(&interrupt_song, true);
    } else if (state == RECORDING) {
        atomic_store(&cancel, true);
        atomic_store(&stop, true);
    }
}

bool talk_busy(void)
{
    return page && state != IDLE;
}

// Only the audio worker decodes. UI callbacks update the request under the LVGL lock.
static void music_control(lv_event_t *event)
{
    if (state != PLAYING) return;
    lv_obj_t *button = lv_event_get_target_obj(event);
    if (button == voice_command) {
        music_exit = ASK_MUSIC;
        set_state(BUSY, "正在暂停音乐，准备收音");
    } else {
        desired_track = music_step(desired_track, button == prev ? -1 : 1, available_tracks);
    }
    atomic_store(&interrupt_song, true);
}

static bool play_music(int first, uint64_t *position, char *result, size_t size)
{
    unsigned available = music_available();
    if (first < 0 || first >= MUSIC_COUNT || !(available & (1U << first))) {
        snprintf(result, size, "卡上找不到选定歌曲，请检查 MUSIC 目录");
        return false;
    }
    lvgl_port_lock(0);
    desired_track = first;
    music_exit = CONTINUE_MUSIC;
    for (;;) {
        current_track = desired_track;
        available_tracks = available;
        atomic_store(&interrupt_song, false);
        char label[96];
        snprintf(label, sizeof(label), "正在播放《%s》  %d/%d", music_tracks[current_track].title,
                 current_track + 1, MUSIC_COUNT);
        set_state(PLAYING, label);
        lvgl_port_unlock();
        ESP_LOGI("music", "Playing %s from frame %llu", music_tracks[current_track].id,
                 (unsigned long long)*position);
        esp_err_t err = voice_play_song(current_track, &interrupt_song, position);
        available = music_available();
        lvgl_port_lock(0);
        if (err != ESP_OK) {
            snprintf(result, size, "《%s》播放失败，请检查 TF 卡", music_tracks[current_track].title);
            break;
        }
        if (music_exit != CONTINUE_MUSIC) {
            if (desired_track != current_track) { current_track = desired_track; *position = 0; }
            snprintf(result, size, "已停止播放");
            break;
        }
        if (!atomic_load(&interrupt_song)) desired_track = music_step(current_track, 1, available);
        if (desired_track < 0 || !(available & (1U << desired_track))) {
            snprintf(result, size, "卡上没有可播放的歌曲");
            break;
        }
        *position = 0;
    }
    bool listen = music_exit == ASK_MUSIC;
    lvgl_port_unlock();
    return listen;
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

typedef struct {
    const device_tools_t *device;
    char *out;
    size_t size;
    SemaphoreHandle_t done;
} level_job_t;

// NVS writes must run on the internal-RAM LVGL task stack, as for touch changes.
static void apply_levels(void *arg)
{
    level_job_t *job = arg;
    char *out = job->out;
    size_t size = job->size;
    size_t used = 0;
    for (int i = 0; i < LEVEL_COUNT; ++i) {
        const level_change_t *change = &job->device->levels[i];
        if (!change->present) continue;
        if (used) strlcat(out, "，", size);
        used = strlen(out);
        device_level_command(i, change->relative, change->amount, out + used, size - used);
        used = strlen(out);
    }
    if (!used) snprintf(out, size, "当前亮度 %u%%，音量 %u%%", device_brightness(), device_volume());
    xSemaphoreGive(job->done);
}

static void run_levels(const device_tools_t *device, char *out, size_t size)
{
    level_job_t job = {.device = device, .out = out, .size = size, .done = xSemaphoreCreateBinary()};
    lvgl_port_lock(0);
    bool queued = job.done && lv_async_call(apply_levels, &job) == LV_RESULT_OK;
    lvgl_port_unlock();
    if (queued) xSemaphoreTake(job.done, portMAX_DELAY);
    else strlcpy(out, "调节任务内存不足，请重试", size);
    if (job.done) vSemaphoreDelete(job.done);
}

static int ask_once(char *message, size_t size, char **video, bool *interrupted, bool followup, bool *answered)
{
    deepseek_t ds = {.music_command = MUSIC_NO_COMMAND};
    char *question = NULL, *answer = NULL;
    const char *result = ds.error;
    size_t n = 0;
    int16_t *record = NULL;
    FILE *reply = NULL;
    char reply_path[STORAGE_REPLY_PATH];
    record = heap_caps_malloc(RECORD_LIMIT * sizeof(*record), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!record) { result = "录音内存不足"; goto finish; }
    if (voice_record_question(record, RECORD_LIMIT, &stop, &n, followup) != ESP_OK) { result = "录音失败"; goto finish; }
    if (atomic_load(&cancel)) { result = "已取消录音"; goto finish; }
    if (!n) { result = followup ? "本轮对话已结束" : "没有听到说话，请再喊大肥鱼"; goto finish; }
    if (n < VOICE_SAMPLE_RATE / 3) { result = "录音太短，请再说一次"; goto finish; }
    progress("录音完成，准备识别", NULL, NULL);
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info;
    if (!sta || !esp_netif_is_netif_up(sta) || esp_netif_get_ip_info(sta, &info) != ESP_OK || !info.ip.addr) {
        result = "录音完成，请连接 Wi-Fi 后重新提问"; goto finish;
    }
    if (!voice_key_read(ds.key)) { result = "请检查 TF 卡上的 api_key.txt"; goto finish; }
    if (time(NULL) < 1704067200) {
        progress("正在同步网络时间", NULL, NULL);
        esp_netif_sntp_sync_wait(pdMS_TO_TICKS(12000));
        if (time(NULL) < 1704067200) { result = "时间同步失败，请检查网络后重试"; goto finish; }
    }
    progress("正在识别语音", NULL, NULL);
    question = deepseek_transcribe(&ds, record, n);
    free(record); record = NULL;
    if (!question || device_sleep_pending()) goto finish;
    progress("DeepSeek 正在回答", question, NULL);
    answer = deepseek_answer(&ds, question, previous_question, previous_answer, music_available(), current_track);
    if (!answer || device_sleep_pending()) goto finish;
    if (ds.device.levels_requested || ds.device.video_requested || ds.device.power_requested) {
        free(answer);
        answer = calloc(1, 1024);
        if (!answer) { result = "处理设备指令时内存不足"; goto finish; }
        if (ds.device.power_requested) net_yueta_power(ds.device.power_on, answer, 1024);
        else if (ds.device.levels_requested) run_levels(&ds.device, answer, 1024);
        else *video = video_find(ds.device.video_title, ds.device.video_index, answer, 1024);
    }
    if (ds.weather_requested) {
        progress("正在查询天气", question, NULL);
        free(answer);
        answer = malloc(WEATHER_REPORT_BYTES);
        if (!answer) { result = "天气回答内存不足"; goto finish; }
        if (weather_query(ds.weather_city, answer)) {
            lvgl_port_lock(0);
            lv_obj_set_width(status, 340);
            lv_obj_set_hidden(weather_link, false);
            lvgl_port_unlock();
        }
    }
    bool silent_confirmation = false;
    if (ds.device.levels_requested) {
        lvgl_port_lock(0);
        silent_confirmation = device_volume() == 0;
        lvgl_port_unlock();
    }
    progress(*video ? "正在打开视频" : silent_confirmation ? "已处理设备指令" :
             ds.music_command != MUSIC_NO_COMMAND ? "正在处理音乐指令" : "正在合成语音", question, answer);
    free(previous_question); previous_question = question; question = NULL;
    free(previous_answer); previous_answer = answer; answer = NULL;
    if (*video || silent_confirmation) { result = previous_answer; goto finish; }
    if (ds.music_command != MUSIC_NO_COMMAND) { result = "已收到音乐指令"; goto finish; }
    reply = storage_create_reply(reply_path);
    if (!reply) { result = "无法写入语音缓存，请检查 TF 卡"; goto finish; }
    // Do not let a spoken explanation of the interrupt words interrupt itself.
    char *spoken = NULL;
    if (strstr(previous_answer, "大肥鱼") || strstr(previous_answer, "等一下")) {
        spoken = strdup(previous_answer);
        if (!spoken) { result = "语音合成内存不足"; goto finish; }
        for (char *p = spoken; (p = strstr(p, "大肥鱼")); p += strlen("唤醒词"))
            memcpy(p, "唤醒词", strlen("唤醒词"));
        for (char *p = spoken; (p = strstr(p, "等一下")); p += strlen("请稍候"))
            memcpy(p, "请稍候", strlen("请稍候"));
    }
    atomic_store(&repeat_requested, false);
    wake_word_reply_mode(true);
    wake_word_pause(false);
    lvgl_port_lock(0);
    set_state(REPLY, "正在合成，喊大肥鱼或点按可打断");
    lvgl_port_unlock();
    ds.interrupt_requested = interrupt_reply;
    bool synthesized = deepseek_speak(&ds, spoken ? spoken : previous_answer, reply);
    free(spoken);
    esp_err_t play_err = ESP_OK;
    *interrupted = interrupt_reply();
    if (synthesized && !*interrupted) {
        reply_echo_start();
        lvgl_port_lock(0);
        set_state(REPLY, "正在朗读，直接说下一句或喊「大肥鱼」可打断");
        lvgl_port_unlock();
        play_err = voice_play_reply(reply, interrupt_reply, interrupted);
        reply_echo_stop();
    }
    wake_word_pause(true);
    wake_word_reply_mode(false);
    if (*interrupted) { result = "正在听"; goto finish; }
    if (!synthesized) goto finish;
    if (play_err != ESP_OK) { result = "喇叭播放失败"; goto finish; }
    *answered = true;
    result = "播放完成，可以继续提问";
finish:
    if (reply) { fclose(reply); unlink(reply_path); }
    free(record); free(question); free(answer);
    explicit_bzero(ds.key, sizeof(ds.key));
    strlcpy(message, result, size);
    return ds.music_command;
}

static void begin_recording(void)
{
    lv_obj_set_hidden(weather_link, true);
    lv_obj_set_width(status, 452);
    atomic_store(&stop, false);
    atomic_store(&cancel, false);
    set_state(RECORDING, "正在听，停顿 3 秒自动发送");
}

static void video_feedback(const char *message)
{
    if (page) lv_label_set_text(status, message);
}

static void audio_worker(void *arg)
{
    int track = (int)(intptr_t)arg;
    uint64_t position = 0;
    char result[128] = "";
    char *video = NULL;
    for (;;) {
        if (track >= 0) {
            if (!play_music(track, &position, result, sizeof(result))) break;
            lvgl_port_lock(0);
            begin_recording();
            lvgl_port_unlock();
        }
        int command;
        bool interrupted, answered, followup = false;
        do {
            interrupted = answered = false;
            command = ask_once(result, sizeof(result), &video, &interrupted, followup, &answered);
            if (device_sleep_pending()) { interrupted = false; break; }
            followup = answered && track < 0;
            if (interrupted || followup) {
                ESP_LOGI("talk", "%s", followup ? "Listening for follow-up" : "Reply interrupted; starting next recording");
                lvgl_port_lock(0);
                lv_display_trigger_activity(NULL);
                if (followup) {
                    atomic_store(&stop, false);
                    atomic_store(&cancel, false);
                    set_state(RECORDING, "可以接着说，5 秒无人声结束");
                } else begin_recording();
                lvgl_port_unlock();
            }
        } while (interrupted || followup);
        if (device_sleep_pending()) { free(video); video = NULL; break; }
        if (video) break;
        if (command == MUSIC_STOP) { strlcpy(result, "已停止播放", sizeof(result)); break; }
        if (command == MUSIC_NO_COMMAND) {
            if (track < 0) break;
            track = current_track; // No new selection: resume the interrupted song.
        } else {
            position = 0;
            track = command >= 0 ? command :
                    music_step(current_track, command == MUSIC_NEXT ? 1 : -1, music_available());
            if (track < 0) { strlcpy(result, "卡上没有可播放的歌曲", sizeof(result)); break; }
        }
    }
    reply_echo_prefix(NULL, 0); // Discard pending speech if the next recording could not start.
    ESP_LOGI("talk", "%s", result);
    lvgl_port_lock(0);
    set_state(IDLE, result);
    if (video) {
        lv_display_trigger_activity(NULL);
        if (!video_movie_open(lv_layer_top(), video, video_feedback))
            video_feedback("视频打开失败，请检查文件格式和 TF 卡");
        free(video);
    }
    if (!video_movie_active()) wake_word_pause(false);
    lvgl_port_unlock();
    vTaskDeleteWithCaps(NULL);
}

static void start_worker(int track)
{
    wake_word_pause(true);
    if (track < 0) begin_recording();
    else set_state(BUSY, "正在打开歌曲");
    if (xTaskCreateWithCaps(audio_worker, "voice_chat", 12288, (void *)(intptr_t)track, 4, NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        set_state(IDLE, "内存不足，请重试");
        wake_word_pause(false);
    }
}

static void tap(lv_event_t *e)
{
    if (state == REPLY) {
        atomic_store(&repeat_requested, true);
        return;
    }
    if (state == PLAYING) {
        music_exit = STOP_MUSIC;
        atomic_store(&interrupt_song, true);
        set_state(BUSY, "正在停止播放");
        return;
    }
    if (state == RECORDING) {
        atomic_store(&stop, true);
        set_state(BUSY, "正在准备发送");
        return;
    }
    if (state != IDLE) return;
    start_worker(MUSIC_NO_COMMAND);
}

void talk_wake(void)
{
    if (talk_busy()) return;
    if (!page) talk_open(NULL);
    if (page) {
        lv_obj_move_to_index(page, -1);
        tap(NULL);
        ESP_LOGI("talk", "Wake opened conversation; recording=%d", state == RECORDING);
    } else wake_word_pause(false);
}

static void local_music(lv_event_t *e)
{
    if (state == IDLE) start_worker(MUSIC_DEFAULT);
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
    ui_button_style(b, cb == tap);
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
    ui_surface(page, false);
    back = button("返回", 10, 8, 78, go_back);
    wifi = button("Wi-Fi", 390, 8, 80, open_wifi);
    button("音量", 301, 8, 78, device_settings_open);
    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, "DeepSeek 对话");
    battery_icon(page, 230, 22, false);
    lv_obj_set_pos(title, 99, 20);
    conversation = lv_obj_create(page);
    ui_surface(conversation, true);
    lv_obj_set_pos(conversation, 12, 63);
    lv_obj_set_size(conversation, 456, 148);
    lv_obj_set_style_pad_all(conversation, 13, 0);
    lv_obj_set_scroll_dir(conversation, LV_DIR_VER);
    dialog_text = lv_label_create(conversation);
    lv_obj_set_style_text_font(dialog_text, talk_font(), 0);
    lv_obj_set_width(dialog_text, lv_pct(100));
    lv_label_set_text(dialog_text, "喊「大肥鱼」或点「开始说话」。停顿 3 秒自动发送，也可以手动发送。");
    status = lv_label_create(page);
    lv_obj_set_pos(status, 15, 218);
    lv_obj_set_style_text_color(status, lv_color_hex(UI_MUTED), 0);
    lv_obj_set_width(status, 452);
    talk = button("开始说话", 12, 262, 302, tap);
    weather_link = ui_button_at(page, "七日天气", 365, 214, 103, 43, false, weather_open, NULL);
    lv_obj_set_hidden(weather_link, true);
    music = button("本地播放", 324, 262, 144, local_music);
    prev = button("上一首", 12, 262, 96, music_control);
    next = button("下一首", 116, 262, 96, music_control);
    voice_command = button("语音点歌", 220, 262, 134, music_control);
    set_state(IDLE, "准备就绪");
}
