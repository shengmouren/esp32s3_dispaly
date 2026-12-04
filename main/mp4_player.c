#include "mp4_player.h"
#include "board.h"
#include "voice_io.h"
#include "wake_word.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_extractor.h"
#include "esp_mp4_extractor.h"
#include "esp_h264_dec_sw.h"
#include "esp_h264_dec_param.h"
#include "esp_aac_dec.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

typedef struct {
    FILE *file;
    uint32_t size;
    void *cache;
    esp_extractor_handle_t handle;
} track_t;

enum { STRIP_ROWS = 16, PANEL_WIDTH = 320, PANEL_HEIGHT = 480 };

typedef struct {
    uint8_t *i420;
    size_t capacity;
    int stride, rows;
    uint32_t pts;
} picture_frame_t;

typedef struct {
    track_t picture, sound;
    char *path;
    lv_obj_t *overlay;
    video_status_cb notify;
    picture_frame_t frame[2];
    uint16_t *rgb, *stripe[2];
    int16_t source_x[PANEL_HEIGHT], source_y[PANEL_WIDTH];
    QueueHandle_t available, pending;
    atomic_bool display_done, display_error;
    unsigned decoded;
    uint32_t last_queued_pts;
    atomic_uint shown;
    int64_t demux_us, decode_us, convert_us, display_us, max_gap_us, max_late_us, last_log;
    unsigned previous_shown;
    bool drawing;
    int width, height;
    int64_t start;
    atomic_bool stop, audio_done;
    const char *audio_error;
    esp_h264_dec_handle_t decoder;
    esp_extractor_audio_stream_info_t audio;
} player_t;

static player_t *active;
static bool registered;
void mp4_stop(void) { if (active) atomic_store(&active->stop, true); }
bool mp4_active(void) { return active != NULL; }

static int read_bytes(void *dst, uint32_t n, void *arg)
{
    track_t *t = arg;
    return fread(dst, 1, n, t->file);
}

static int seek_bytes(uint32_t pos, void *arg)
{
    track_t *t = arg;
    return fseek(t->file, pos, SEEK_SET);
}

static uint32_t file_size(void *arg) { return ((track_t *)arg)->size; }

static esp_extractor_err_t open_track(track_t *t, const char *path, int mask)
{
    struct stat st;
    if (stat(path, &st) || st.st_size <= 0 || st.st_size > INT32_MAX) return ESP_EXTRACTOR_ERR_READ;
    t->size = st.st_size;
    t->file = fopen(path, "rb");
    if (!t->file) return ESP_EXTRACTOR_ERR_READ;
    size_t cache_size = mask == ESP_EXTRACT_MASK_AUDIO ? 4096 : 8192;
    t->cache = heap_caps_malloc(cache_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (t->cache) setvbuf(t->file, t->cache, _IOFBF, cache_size);
    esp_extractor_config_t cfg = {
        .type = ESP_EXTRACTOR_TYPE_MP4, .extract_mask = mask, .in_ctx = t,
        .in_read_cb = read_bytes, .in_seek_cb = seek_bytes, .in_size_cb = file_size,
        .out_pool_size = mask == ESP_EXTRACT_MASK_AUDIO ? 16384 : 128 * 1024
    };
    esp_extractor_err_t err = esp_extractor_open(&cfg, &t->handle);
    if (err) return err;
    bool dynamic = true;
    esp_extractor_ctrl(t->handle, ESP_EXTRACTOR_CTRL_TYPE_SET_DYNAMIC_INDEXING, &dynamic, sizeof(dynamic));
    return esp_extractor_parse_stream(t->handle);
}

static void close_track(track_t *t)
{
    if (t->handle) esp_extractor_close(t->handle);
    if (t->file) fclose(t->file);
    free(t->cache);
}

static bool wait_pts(player_t *p, uint32_t pts)
{
    int64_t target = p->start + (int64_t)pts * 1000;
    while (!atomic_load(&p->stop)) {
        int64_t left = target - esp_timer_get_time();
        if (left <= 0) return true;
        vTaskDelay(pdMS_TO_TICKS(left > 20000 ? 20 : left / 1000) + 1);
    }
    return false;
}

static inline unsigned clamp8(int x) { return x < 0 ? 0 : x > 255 ? 255 : x; }

// Convert 2x2 luma blocks together: one chroma lookup serves all four pixels.
static inline uint16_t pixel(int y, int red, int green, int blue)
{
    int light = 298 * (y - 16) + 128;
    unsigned value = ((clamp8((light + red) >> 8) >> 3) << 11) |
                     ((clamp8((light + green) >> 8) >> 2) << 5) | (clamp8((light + blue) >> 8) >> 3);
    return __builtin_bswap16((uint16_t)value);
}

static void convert_i420(const uint8_t *src, int stride, int rows, uint16_t *dst, int w, int h)
{
    const uint8_t *u = src + stride * rows, *v = u + stride * rows / 4;
    for (int y = 0; y < h; y += 2) {
        const uint8_t *line = src + y * stride;
        uint16_t *out = dst + y * w;
        for (int x = 0; x < w; x += 2) {
            int uv = (y / 2) * (stride / 2) + x / 2;
            int cb = (int)u[uv] - 128, cr = (int)v[uv] - 128;
            int red = 409 * cr, green = -100 * cb - 208 * cr, blue = 516 * cb;
            out[x] = pixel(line[x], red, green, blue);
            if (x+1 < w) out[x+1] = pixel(line[x+1], red, green, blue);
            if (y+1 < h) {
                out[w+x] = pixel(line[stride+x], red, green, blue);
                if (x+1 < w) out[w+x+1] = pixel(line[stride+x+1], red, green, blue);
            }
        }
    }
}

static void fit_screen(player_t *p)
{
    int w = PANEL_HEIGHT, h = w * p->height / p->width;
    if (h > PANEL_WIDTH) { h = PANEL_WIDTH; w = h * p->width / p->height; }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int left = (PANEL_HEIGHT - w)/2, top = (PANEL_WIDTH - h)/2;
    for (int y = 0; y < PANEL_HEIGHT; ++y) {
        int x = PANEL_HEIGHT - 1 - y - left;
        p->source_x[y] = x < 0 || x >= w ? -1 : x * p->width / w;
    }
    for (int x = 0; x < PANEL_WIDTH; ++x) {
        int y = x - top;
        p->source_y[x] = y < 0 || y >= h ? -1 : y * p->height / h;
    }
}

// Writes are strided only within internal DMA RAM. Reads from each source row
// remain adjacent even though the physical panel is mounted in portrait.
static bool draw_frame(player_t *p, const uint16_t *src)
{
    for (int y = 0; y < PANEL_HEIGHT && !atomic_load(&p->stop); y += STRIP_ROWS) {
        uint16_t *stripe = p->stripe[(y / STRIP_ROWS) % 2];
        for (int x = 0; x < PANEL_WIDTH; ++x) {
            int sy = p->source_y[x];
            const uint16_t *row = sy < 0 ? NULL : src + sy * p->width;
            for (int i = 0; i < STRIP_ROWS; ++i) {
                int sx = p->source_x[y+i];
                stripe[i*PANEL_WIDTH+x] = row && sx >= 0 ? row[sx] : 0;
            }
        }
        if (board_draw_rows(y, STRIP_ROWS, stripe) != ESP_OK) return false;
    }
    return board_wait_for_pixels() == ESP_OK;
}

static void display_task(void *arg)
{
    player_t *p = arg;
    int slot;
    int64_t last = 0;
    while (xQueueReceive(p->pending, &slot, portMAX_DELAY) && slot >= 0) {
        picture_frame_t *frame = &p->frame[slot];
        int64_t due = p->start + (int64_t)frame->pts * 1000;
        int next;
        bool superseded = esp_timer_get_time() > due + 100000 &&
                          xQueuePeek(p->pending, &next, 0) && next >= 0;
        if (!superseded && !atomic_load(&p->stop)) {
            int64_t begin = esp_timer_get_time();
            convert_i420(frame->i420, frame->stride, frame->rows, p->rgb, p->width, p->height);
            p->convert_us += esp_timer_get_time() - begin;
            if (wait_pts(p, frame->pts)) {
                begin = esp_timer_get_time();
                if (!draw_frame(p, p->rgb)) atomic_store(&p->display_error, true);
                int64_t now = esp_timer_get_time();
                if (!atomic_load(&p->stop) && !atomic_load(&p->display_error)) {
                    atomic_fetch_add(&p->shown, 1);
                    if (last && now - last > p->max_gap_us) p->max_gap_us = now - last;
                    if (now - due > p->max_late_us) p->max_late_us = now - due;
                    last = now;
                    p->display_us += now - begin;
                }
            }
        }
        xQueueSend(p->available, &slot, 0);
    }
    atomic_store(&p->display_done, true);
    vTaskDeleteWithCaps(NULL);
}

static bool present(player_t *p, esp_h264_dec_out_frame_t *out, uint32_t pts)
{
    esp_h264_dec_param_sw_handle_t param;
    esp_h264_resolution_t res;
    if (esp_h264_dec_sw_get_param_hd(p->decoder, &param) || esp_h264_dec_get_resolution(param, &res) ||
        res.width < p->width || res.height < p->height || res.width > 480 || res.height > 480 ||
        res.width * res.height * 3 / 2 > out->out_size || atomic_load(&p->display_error)) return false;
    ++p->decoded;
    // Preserve reference decoding; give it the bus when the presentation clock falls behind.
    int64_t late = esp_timer_get_time() - p->start - (int64_t)pts * 1000;
    if (p->decoded > 1 && late > 140000 && pts >= p->last_queued_pts &&
        pts - p->last_queued_pts < 150) return true;
    p->last_queued_pts = pts;
    int slot;
    xQueueReceive(p->available, &slot, portMAX_DELAY);
    picture_frame_t *f = &p->frame[slot];
    if (f->capacity < out->out_size) {
        uint8_t *buf = heap_caps_realloc(f->i420, out->out_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) return false;
        f->i420 = buf;
        f->capacity = out->out_size;
    }
    // The decoder reuses its output as a reference. Copy it before decoding ahead.
    memcpy(f->i420, out->outbuf, out->out_size);
    f->stride = res.width;
    f->rows = res.height;
    f->pts = pts;
    xQueueSend(p->pending, &slot, portMAX_DELAY);
    return true;
}

static bool decode_video(player_t *p, esp_extractor_frame_info_t *f)
{
    esp_h264_dec_in_frame_t in = {.raw_data = {.buffer=f->frame_buffer, .len=f->frame_size}, .pts=f->pts};
    while (in.raw_data.len && !atomic_load(&p->stop)) {
        esp_h264_dec_out_frame_t out = {0};
        int64_t start = esp_timer_get_time();
        esp_h264_err_t decoded = esp_h264_dec_process(p->decoder, &in, &out);
        p->decode_us += esp_timer_get_time() - start;
        if (decoded || in.consume > in.raw_data.len ||
            (!in.consume && !out.out_size)) return false;
        if (out.out_size && !present(p, &out, f->pts)) return false;
        in.raw_data.buffer += in.consume;
        in.raw_data.len -= in.consume;
    }
    return true;
}

// Independent file cursors let audio drain at the codec clock and preserve video timing.
static void sound_task(void *arg)
{
    player_t *p = arg;
    void *aac = NULL;
    bool output = false;
    int16_t *pcm = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const char *error = pcm ? NULL : "音频解码内存不足";
    while (!error && !atomic_load(&p->stop)) {
        esp_extractor_frame_info_t f = {0};
        int ret = esp_extractor_read_frame(p->sound.handle, &f);
        if (ret == ESP_EXTRACTOR_ERR_EOS) break;
        if (ret) { error = "MP4 音轨读取失败"; break; }
        bool eos = EXTRACTOR_IS_EOS(f.frame_flag);
        if (f.frame_buffer && f.frame_size && f.stream_idx == 0 && f.stream_type == ESP_EXTRACTOR_STREAM_TYPE_AUDIO) {
            if (!aac) {
                bool adts = f.frame_size > 2 && f.frame_buffer[0] == 0xff && (f.frame_buffer[1] & 0xf6) == 0xf0;
                esp_aac_dec_cfg_t cfg = {.sample_rate=p->audio.sample_rate, .channel=p->audio.channel,
                                         .bits_per_sample=16, .no_adts_header=!adts};
                if (esp_aac_dec_open(&cfg, sizeof(cfg), &aac)) error = "AAC 音轨不受支持";
            }
            esp_audio_dec_in_raw_t raw = {.buffer=f.frame_buffer, .len=f.frame_size};
            while (!error && raw.len && !atomic_load(&p->stop)) {
                esp_audio_dec_out_frame_t out = {.buffer=(uint8_t *)pcm, .len=8192};
                esp_audio_dec_info_t info = {0};
                if (esp_aac_dec_decode(aac, &raw, &out, &info) || !raw.consumed || raw.consumed > raw.len) {
                    error = "AAC 音轨解码失败"; break;
                }
                raw.buffer += raw.consumed;
                raw.len -= raw.consumed;
                if (!out.decoded_size) continue;
                if (info.bits_per_sample != 16 || (info.channel != 1 && info.channel != 2) ||
                    info.sample_rate != p->audio.sample_rate) { error = "音轨采样格式不受支持"; break; }
                size_t samples = out.decoded_size / (2 * info.channel);
                if (info.channel == 2)
                    for (size_t i = 0; i < samples; ++i) pcm[i] = ((int)pcm[2*i] + pcm[2*i+1]) / 2;
                if (!output) {
                    if (!wait_pts(p, f.pts)) break;
                    if (voice_media_start(info.sample_rate) != ESP_OK) { error = "音轨输出启动失败"; break; }
                    output = true;
                }
                if (voice_media_write(pcm, samples) != ESP_OK) error = "音轨播放失败";
            }
        }
        if (f.frame_buffer) esp_extractor_release_frame(p->sound.handle, &f);
        if (eos) break;
    }
    if (output) voice_media_end(!atomic_load(&p->stop));
    if (aac) esp_aac_dec_close(aac);
    free(pcm);
    p->audio_error = error;
    atomic_store(&p->audio_done, true);
    vTaskDeleteWithCaps(NULL);
}

static const char *prepare(player_t *p)
{
    if (!registered) registered = esp_mp4_extractor_register() == ESP_EXTRACTOR_ERR_OK;
    if (!registered || open_track(&p->picture, p->path, ESP_EXTRACT_MASK_VIDEO))
        return "无法读取 MP4 索引或视频轨";
    esp_extractor_stream_info_t info;
    if (esp_extractor_get_stream_info(p->picture.handle, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, 0, &info) ||
        info.video_info.format != ESP_EXTRACTOR_VIDEO_FORMAT_H264) return "此 MP4 需要 H.264 Baseline 视频轨";
    p->width = info.video_info.width;
    p->height = info.video_info.height;
    if (p->width < 2 || p->height < 2 || p->width > 480 || p->height > 480 ||
        p->width * p->height > 480 * 320) return "视频分辨率过高，建议转为 320×240";
    p->available = xQueueCreate(2, sizeof(int));
    p->pending = xQueueCreate(2, sizeof(int));
    if (!p->available || !p->pending) return "画面队列内存不足";
    p->rgb = heap_caps_malloc(p->width * p->height * sizeof(*p->rgb), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p->rgb) return "画面缓冲内存不足";
    for (int i = 0; i < 2; ++i) xQueueSend(p->available, &i, 0);
    fit_screen(p);
    lvgl_port_lock(0);
    lv_display_t *display = lv_obj_get_display(p->overlay);
    lv_draw_buf_t *buf = lv_display_get_buf_active(display);
    uintptr_t raw = buf ? (uintptr_t)buf->data : 0;
    uintptr_t base = (raw + 15) & ~(uintptr_t)15;
    if (buf && base + 4*PANEL_WIDTH*STRIP_ROWS <= raw + buf->data_size && board_wait_for_pixels() == ESP_OK) {
        p->stripe[0] = (uint16_t *)base;
        p->stripe[1] = p->stripe[0] + PANEL_WIDTH*STRIP_ROWS;
        lv_display_enable_invalidation(display, false);
        lv_timer_pause(lv_display_get_refr_timer(display));
        p->drawing = true;
    }
    lvgl_port_unlock();
    if (!p->drawing) return "送屏缓冲不可用";
    esp_h264_dec_cfg_sw_t cfg = {.pic_type=ESP_H264_RAW_FMT_I420};
    if (esp_h264_dec_sw_new(&cfg, &p->decoder) || esp_h264_dec_open(p->decoder))
        return "H.264 解码器启动失败";
    return NULL;
}

static void play_task(void *arg)
{
    player_t *p = arg;
    const char *error = prepare(p);
    bool audio_started = false, display_started = false;
    if (!error) {
        display_started = xTaskCreatePinnedToCoreWithCaps(display_task, "mp4_screen", 4608, p, 4, NULL, 0,
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
        if (!display_started) error = "送屏任务内存不足";
    }
    p->start = esp_timer_get_time();
    if (!error) {
        // Audio-only parsing may report no stream for silent clips.
        esp_extractor_err_t opened = open_track(&p->sound, p->path, ESP_EXTRACT_MASK_AUDIO);
        if (opened && opened != ESP_EXTRACTOR_ERR_NOT_FOUND) error = "无法打开 MP4 音轨索引";
        if (!opened) {
            esp_extractor_stream_info_t info;
            if (!esp_extractor_get_stream_info(p->sound.handle, ESP_EXTRACTOR_STREAM_TYPE_AUDIO, 0, &info)) {
                p->audio = info.audio_info;
                if (p->audio.format != ESP_EXTRACTOR_AUDIO_FORMAT_AAC) error = "此 MP4 需要 AAC 音轨或无音轨";
                else {
                    p->start = esp_timer_get_time();
                    audio_started = xTaskCreateWithCaps(sound_task, "mp4_sound", 10240, p, 5, NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
                    if (!audio_started) error = "音轨任务内存不足";
                }
            }
        }
    }
    while (!error && !atomic_load(&p->stop)) {
        if (audio_started && atomic_load(&p->audio_done) && p->audio_error) { error = p->audio_error; break; }
        esp_extractor_frame_info_t f = {0};
        int64_t read_start = esp_timer_get_time();
        if (p->last_log == 0) p->last_log = read_start;
        if (read_start-p->last_log >= 3000000) {
            unsigned shown = atomic_load(&p->shown);
            ESP_LOGI("mp4","Panel %.1f fps, decoded %u, displayed %u",
                     (double)(shown-p->previous_shown)*1000000/(read_start-p->last_log), p->decoded, shown);
            p->last_log = read_start;
            p->previous_shown = shown;
        }
        int ret = esp_extractor_read_frame(p->picture.handle, &f);
        p->demux_us += esp_timer_get_time() - read_start;
        if (ret == ESP_EXTRACTOR_ERR_EOS) break;
        if (ret) { error = "MP4 画面读取失败或单帧过大"; break; }
        bool eos = EXTRACTOR_IS_EOS(f.frame_flag);
        if (f.frame_buffer && f.frame_size && f.stream_idx == 0 && f.stream_type == ESP_EXTRACTOR_STREAM_TYPE_VIDEO &&
            !decode_video(p,&f)) error = "H.264 解码失败，请使用 Baseline 编码";
        if (f.frame_buffer) esp_extractor_release_frame(p->picture.handle, &f);
        if (eos) break;
    }
    if (!error && !p->decoded && !atomic_load(&p->stop)) error = "MP4 没有可播放的画面";
    bool exited = atomic_load(&p->stop);
    if (error) atomic_store(&p->stop, true);
    while (audio_started && !atomic_load(&p->audio_done)) vTaskDelay(pdMS_TO_TICKS(10));
    if (!error && audio_started) error = p->audio_error;
    if (display_started) {
        int end = -1;
        xQueueSend(p->pending, &end, portMAX_DELAY);
        while (!atomic_load(&p->display_done)) vTaskDelay(1);
        if (atomic_load(&p->display_error)) error = "视频送屏失败";
    }
    if (p->decoder) { esp_h264_dec_close(p->decoder); esp_h264_dec_del(p->decoder); }
    close_track(&p->picture);
    close_track(&p->sound);
    lvgl_port_lock(0);
    if (p->drawing) {
        board_wait_for_pixels();
        lv_display_t *display = lv_obj_get_display(p->overlay);
        lv_display_enable_invalidation(display, true);
        lv_timer_resume(lv_display_get_refr_timer(display));
        lv_obj_invalidate(lv_screen_active());
    }
    lv_obj_delete(p->overlay);
    if (p->available) vQueueDelete(p->available);
    if (p->pending) vQueueDelete(p->pending);
    free(p->frame[0].i420);
    free(p->frame[1].i420);
    free(p->rgb);
    unsigned n = p->decoded ? p->decoded : 1, shown = atomic_load(&p->shown);
    ESP_LOGI("mp4","Mean ms: input %.1f decode %.1f convert %.1f panel %.1f; max gap %.0f late %.0f ms",
             (double)p->demux_us/n/1000, (double)p->decode_us/n/1000,
             (double)p->convert_us/(shown ? shown : 1)/1000, (double)p->display_us/(shown ? shown : 1)/1000,
             (double)p->max_gap_us/1000, (double)p->max_late_us/1000);
    p->notify(error ? error : exited || atomic_load(&p->stop) ? "已退出播放" : "播放完毕");
    ESP_LOGI("mp4", "Finished, frames %u, audio %d, error %s", shown, audio_started, error ? error : "none");
    active = NULL;
    lv_display_trigger_activity(NULL);
    wake_word_pause(false);
    lvgl_port_unlock();
    free(p->path);
    free(p);
    vTaskDeleteWithCaps(NULL);
}

static void stop(lv_event_t *event)
{
    player_t *p = lv_event_get_user_data(event);
    atomic_store(&p->stop, true);
}

bool mp4_open(lv_obj_t *parent, const char *path, video_status_cb notify)
{
    player_t *p = calloc(1,sizeof(*p));
    if (!p) return false;
    p->path = strdup(path);
    if (!p->path) { free(p); return false; }
    p->notify = notify;
    p->overlay = lv_obj_create(parent);
    if (!p->overlay) { free(p->path); free(p); return false; }
    lv_obj_remove_style_all(p->overlay);
    lv_obj_set_size(p->overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(p->overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(p->overlay, lv_color_black(), 0);
    lv_obj_set_scrollable(p->overlay,false);
    lv_obj_add_event_cb(p->overlay,stop,LV_EVENT_CLICKED,p);
    lv_obj_update_layout(p->overlay);
    wake_word_pause(true);
    active = p;
    if (xTaskCreatePinnedToCoreWithCaps(play_task, "mp4_video", 12288, p, 4, NULL, 1,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS)
        return true;
    active = NULL;
    wake_word_pause(false);
    lv_obj_delete(p->overlay);
    free(p->path);
    free(p);
    return false;
}
