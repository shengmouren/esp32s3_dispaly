#include "mp4_player.h"
#include "src/misc/cache/instance/lv_image_cache.h"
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

typedef struct {
    FILE *file;
    uint32_t size;
    esp_extractor_handle_t handle;
} track_t;

typedef struct {
    track_t picture, sound;
    char *path;
    lv_obj_t *overlay, *image;
    video_status_cb notify;
    lv_image_dsc_t frame[2];
    unsigned front, decoded, shown;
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

// The image is landscape RGB565 in LVGL coordinates. LVGL handles panel rotation.
static void convert_i420(const uint8_t *y, int stride, int rows, uint16_t *dst, int w, int h)
{
    const uint8_t *u = y + stride * rows, *v = u + stride * rows / 4;
    for (int row = 0; row < h; ++row) {
        int uv = (row / 2) * (stride / 2);
        for (int col = 0; col < w; ++col) {
            int luma = 298 * (y[row * stride + col] - 16) + 128;
            int cb = u[uv + col/2] - 128, cr = v[uv + col/2] - 128;
            unsigned r = clamp8((luma + 409 * cr) >> 8);
            unsigned g = clamp8((luma - 100 * cb - 208 * cr) >> 8);
            unsigned b = clamp8((luma + 516 * cb) >> 8);
            *dst++ = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
        }
    }
}

static bool present(player_t *p, esp_h264_dec_out_frame_t *out, uint32_t pts)
{
    esp_h264_dec_param_sw_handle_t param;
    esp_h264_resolution_t res;
    if (esp_h264_dec_sw_get_param_hd(p->decoder, &param) || esp_h264_dec_get_resolution(param, &res) ||
        res.width < p->width || res.height < p->height || res.width > 480 || res.height > 480 ||
        res.width * res.height * 3 / 2 > out->out_size) return false;
    // Always decode reference pictures. Omit a late presentation to catch up with sound.
    ++p->decoded;
    if (p->shown && p->decoded % 4 != 0 && esp_timer_get_time() - p->start - (int64_t)pts * 1000 > 130000)
        return true;
    lv_image_dsc_t *next = &p->frame[1 - p->front];
    convert_i420(out->outbuf, res.width, res.height, (uint16_t *)next->data, p->width, p->height);
    if (!wait_pts(p, pts)) return true;
    lvgl_port_lock(0);
    lv_image_set_src(p->image, next);
    if (!p->shown) {
        unsigned zx = 480 * 256 / p->width, zy = 320 * 256 / p->height;
        lv_image_set_scale(p->image, zx < zy ? zx : zy);
        lv_obj_center(p->image);
    }
    lvgl_port_unlock();
    p->front = 1 - p->front;
    ++p->shown;
    return true;
}

static bool decode_video(player_t *p, esp_extractor_frame_info_t *f)
{
    esp_h264_dec_in_frame_t in = {.raw_data = {.buffer=f->frame_buffer, .len=f->frame_size}, .pts=f->pts};
    while (in.raw_data.len && !atomic_load(&p->stop)) {
        esp_h264_dec_out_frame_t out = {0};
        if (esp_h264_dec_process(p->decoder, &in, &out) || in.consume > in.raw_data.len ||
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
    for (int i = 0; i < 2; ++i) {
        lv_image_dsc_t *d = &p->frame[i];
        d->header = (lv_image_header_t){.magic=LV_IMAGE_HEADER_MAGIC, .cf=LV_COLOR_FORMAT_RGB565,
                                         .w=p->width, .h=p->height, .stride=2*p->width};
        d->data_size = d->header.stride * p->height;
        d->data = heap_caps_malloc(d->data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!d->data) return "画面缓冲内存不足";
    }
    esp_h264_dec_cfg_sw_t cfg = {.pic_type=ESP_H264_RAW_FMT_I420};
    if (esp_h264_dec_sw_new(&cfg, &p->decoder) || esp_h264_dec_open(p->decoder))
        return "H.264 解码器启动失败";
    return NULL;
}

static void play_task(void *arg)
{
    player_t *p = arg;
    const char *error = prepare(p);
    bool audio_started = false;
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
                    audio_started = xTaskCreateWithCaps(sound_task, "mp4_sound", 10240, p, 5, NULL,
                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
                    if (!audio_started) error = "音轨任务内存不足";
                }
            }
        }
    }
    while (!error && !atomic_load(&p->stop)) {
        if (audio_started && atomic_load(&p->audio_done) && p->audio_error) { error = p->audio_error; break; }
        esp_extractor_frame_info_t f = {0};
        int ret = esp_extractor_read_frame(p->picture.handle, &f);
        if (ret == ESP_EXTRACTOR_ERR_EOS) break;
        if (ret) { error = "MP4 画面读取失败或单帧过大"; break; }
        bool eos = EXTRACTOR_IS_EOS(f.frame_flag);
        if (f.frame_buffer && f.frame_size && f.stream_idx == 0 && f.stream_type == ESP_EXTRACTOR_STREAM_TYPE_VIDEO &&
            !decode_video(p,&f)) error = "H.264 解码失败，请使用 Baseline 编码";
        if (f.frame_buffer) esp_extractor_release_frame(p->picture.handle, &f);
        if (eos) break;
    }
    if (!error && !p->shown && !atomic_load(&p->stop)) error = "MP4 没有可播放的画面";
    bool exited = atomic_load(&p->stop);
    if (error) atomic_store(&p->stop, true);
    while (audio_started && !atomic_load(&p->audio_done)) vTaskDelay(pdMS_TO_TICKS(10));
    if (!error && audio_started) error = p->audio_error;
    if (p->decoder) { esp_h264_dec_close(p->decoder); esp_h264_dec_del(p->decoder); }
    close_track(&p->picture);
    close_track(&p->sound);
    lvgl_port_lock(0);
    lv_obj_delete(p->overlay);
    for (int i = 0; i < 2; ++i) {
        lv_image_cache_drop(&p->frame[i]);
        free((void *)p->frame[i].data);
    }
    p->notify(error ? error : exited || atomic_load(&p->stop) ? "已退出播放" : "播放完毕");
    ESP_LOGI("mp4", "Finished, frames %u, audio %d, error %s", p->shown, audio_started, error ? error : "none");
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
    lv_obj_remove_style_all(p->overlay);
    lv_obj_set_size(p->overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_opa(p->overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(p->overlay, lv_color_black(), 0);
    lv_obj_set_scrollable(p->overlay,false);
    lv_obj_add_event_cb(p->overlay,stop,LV_EVENT_CLICKED,p);
    p->image = lv_image_create(p->overlay);
    lv_obj_set_clickable(p->image,false);
    wake_word_pause(true);
    active = p;
    if (xTaskCreateWithCaps(play_task,"mp4_video",12288,p,4,NULL,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT) == pdPASS)
        return true;
    active = NULL;
    wake_word_pause(false);
    lv_obj_delete(p->overlay);
    free(p->path);
    free(p);
    return false;
}
