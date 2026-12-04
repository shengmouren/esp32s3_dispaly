#include "idle_movie.h"
#include "mp4_player.h"
#include <strings.h>
#include "board.h"
#include "voice_io.h"
#include "wake_word.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"

enum { W = 320, H = 480, ROWS = 16, STRIPE = W * ROWS * 2, MAX_FRAMES = 256,
       FRAME_US = 40000, FRAME_LIMIT = 256 * 1024 };

typedef struct {
    uint8_t *stream, *packet, *stripe[2];
    size_t offsets[MAX_FRAMES + 1];
    unsigned count, logged, displayed;
    int64_t start, window, last_slot, previous_frame, longest_gap;
    jpeg_dec_handle_t decoder;
    lv_timer_t *timer;
    lv_obj_t *overlay;
    FILE *file, *sound;
    size_t begin, end, capacity;
    unsigned read_count, sent_count;
    video_status_cb notify;
    bool audio_task, closing;
    atomic_bool stop_audio, audio_done;
    esp_err_t audio_result;
    StreamBufferHandle_t ahead;
    uint8_t *scratch;
    bool reader_task, read_error;
    atomic_bool stop_reader, reader_done;
} movie_t;

static movie_t *playing;
static bool video_active;
bool video_movie_active(void) { return video_active || mp4_active(); }

// JPEG segments can contain marker-like bytes. Skip length-prefixed payloads,
// and only recognize unescaped markers inside an entropy-coded scan.
static size_t frame_length(const uint8_t *data, size_t len)
{
    if (len < 4 || data[0] != 0xff || data[1] != 0xd8) return 0;
    size_t i = 2;
    bool scan = false;
    while (i < len) {
        if (scan) {
            const uint8_t *marker = memchr(data + i, 0xff, len - i);
            if (!marker) return 0;
            i = marker - data;
        } else if (data[i] != 0xff) return 0;
        while (i < len && data[i] == 0xff) ++i;
        if (i == len) return 0;
        unsigned marker = data[i++];
        if (marker == 0xd9) return i;
        if (scan && (!marker || (marker >= 0xd0 && marker <= 0xd7))) continue;
        if (i + 2 > len) return 0;
        size_t bytes = (data[i] << 8) | data[i+1];
        if (bytes < 2 || bytes > len - i) return 0;
        i += bytes;
        scan = marker == 0xda;
    }
    return 0;
}

static bool load_file(movie_t *m)
{
    const char *path = "/sdcard/IDLE.MJP";
    struct stat st;
    if (stat(path, &st) || st.st_size < 4 || st.st_size > 5 * 1024 * 1024) return false;
    size_t size = st.st_size;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    m->stream = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool complete = m->stream && fread(m->stream, 1, size, f) == size;
    fclose(f);
    if (!complete) return false;
    size_t pos = 0, largest = 0;
    while (pos < size && m->count < MAX_FRAMES) {
        size_t len = frame_length(m->stream + pos, size - pos);
        if (!len) return false;
        if (len > largest) largest = len;
        pos += len;
        m->offsets[++m->count] = pos;
    }
    if (pos != size || m->count < 2) return false;
    // Prefer internal RAM for the compressed frame; the decoder also accepts PSRAM input.
    m->packet = heap_caps_malloc(largest, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return true;
}

static bool draw_jpeg(movie_t *m, uint8_t *input, size_t len)
{
    if (m->packet) memcpy(m->packet, input, len);
    jpeg_dec_io_t io = {.inbuf = m->packet ? m->packet : input, .inbuf_len = len};
    jpeg_dec_header_info_t header;
    int bytes, blocks;
    if (jpeg_dec_parse_header(m->decoder, &io, &header) != JPEG_ERR_OK ||
        header.width != W || header.height != H ||
        jpeg_dec_get_outbuf_len(m->decoder, &bytes) != JPEG_ERR_OK || bytes != STRIPE ||
        jpeg_dec_get_process_count(m->decoder, &blocks) != JPEG_ERR_OK || blocks != H / ROWS) return false;
    for (int n = 0; n < blocks; ++n) {
        io.outbuf = m->stripe[n % 2];
        if (jpeg_dec_process(m->decoder, &io) != JPEG_ERR_OK || io.out_size != STRIPE) return false;
        // Setting the next LCD address window waits for the preceding pixel transfer.
        if (board_draw_rows(n * ROWS, ROWS, io.outbuf) != ESP_OK) return false;
    }
    return board_wait_for_pixels() == ESP_OK;
}

static bool draw_frame(movie_t *m, unsigned frame)
{
    return draw_jpeg(m, m->stream + m->offsets[frame], m->offsets[frame+1] - m->offsets[frame]);
}

// Read in aligned groups of eight sectors while the other core draws the picture.
static void prefetch(void *arg)
{
    movie_t *m = arg;
    while (!atomic_load(&m->stop_reader)) {
        size_t got = fread(m->scratch, 1, 4096, m->file);
        size_t sent = 0;
        while (sent < got && !atomic_load(&m->stop_reader))
            sent += xStreamBufferSend(m->ahead, m->scratch + sent, got - sent, pdMS_TO_TICKS(20));
        if (got < 4096) { m->read_error = ferror(m->file); break; }
    }
    atomic_store(&m->reader_done, true);
    vTaskDeleteWithCaps(NULL);
}

static void start_reader(movie_t *m)
{
    setvbuf(m->file, NULL, _IONBF, 0);
    m->scratch = heap_caps_malloc(4096, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!m->scratch) return;
    m->ahead = xStreamBufferCreateWithCaps(96 * 1024, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (m->ahead) m->reader_task = xTaskCreateWithCaps(prefetch, "video_read", 4608, m, 3, NULL,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
}

// 1 = complete frame, 0 = clean EOF, -1 = broken stream, 2 = waiting for the card.
static int read_frame(movie_t *m, uint8_t **input, size_t *bytes)
{
    for (;;) {
        size_t left = m->end - m->begin;
        if (left >= 2 && (m->stream[m->begin] != 0xff || m->stream[m->begin + 1] != 0xd8)) return -1;
        size_t size = left ? frame_length(m->stream + m->begin, left) : 0;
        if (size) {
            *input = m->stream + m->begin;
            *bytes = size;
            m->begin += size;
            ++m->read_count;
            return 1;
        }
        if (m->begin && left) memmove(m->stream, m->stream + m->begin, left);
        m->begin = 0;
        m->end = left;
        if (left == m->capacity) {
            if (left == FRAME_LIMIT) return -1;
            size_t cap = left ? left * 2 : 32768;
            uint8_t *p = heap_caps_realloc(m->stream, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!p) return -1;
            m->stream = p;
            m->capacity = cap;
        }
        size_t n;
        if (m->reader_task) {
            bool done = atomic_load(&m->reader_done);
            n = xStreamBufferReceive(m->ahead, m->stream + left, m->capacity - left,
                                     done ? 0 : pdMS_TO_TICKS(m->overlay ? 12 : 150));
            if (!n && done) return left || m->read_error ? -1 : 0;
            if (!n && m->overlay) return 2;  // Slow card: let LVGL process touch before retrying.
        } else {
            n = fread(m->stream + left, 1, m->capacity - left, m->file);
            if (ferror(m->file)) return -1;
            if (!n) return left ? -1 : 0;
        }
        m->end += n;
    }
}

static void audio_worker(void *arg)
{
    movie_t *m = arg;
    m->audio_result = voice_play_video(m->sound, &m->stop_audio);
    atomic_store(&m->audio_done, true);
    vTaskDeleteWithCaps(NULL);
}

static void release(movie_t *m)
{
    atomic_store(&m->stop_reader, true);
    if (m->reader_task)
        while (!atomic_load(&m->reader_done)) vTaskDelay(pdMS_TO_TICKS(5));
    if (m->ahead) vStreamBufferDeleteWithCaps(m->ahead);
    free(m->scratch);
    if (m->audio_task) {
        atomic_store(&m->stop_audio, true);
        while (!atomic_load(&m->audio_done)) vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (m->sound) fclose(m->sound);
    if (m->file) fclose(m->file);
    if (m->decoder) jpeg_dec_close(m->decoder);
    free(m->packet);
    free(m->stream);
    free(m);
}

static void deleted(lv_event_t *event)
{
    movie_t *m = lv_event_get_user_data(event);
    lv_timer_delete(m->timer);
    board_wait_for_pixels();
    lv_display_t *disp = lv_obj_get_display(m->overlay);
    lv_display_enable_invalidation(disp, true);
    lv_timer_resume(lv_display_get_refr_timer(disp));
    lv_obj_invalidate(lv_display_get_screen_active(disp));
    bool was_video = m->notify != NULL;
    if (was_video) {
        ESP_LOGI("video", "Read %u frames, displayed %u in %lld ms, audio %d",
                 m->read_count, m->sent_count, (long long)((esp_timer_get_time() - m->start) / 1000), m->audio_task);
        playing = NULL;
        video_active = false;
    }
    release(m);
    if (was_video) wake_word_pause(false);
}

static void finish_video(movie_t *m, const char *message)
{
    if (m->closing) return;
    m->closing = true;
    atomic_store(&m->stop_audio, true);
    lv_timer_pause(m->timer);
    m->notify(message);
    lv_display_trigger_activity(NULL);
    lv_obj_delete_async(m->overlay);
}

void video_movie_stop(void)
{
    if (playing) finish_video(playing, "已停止播放");
    mp4_stop();
}

static void stop_video(lv_event_t *event) { finish_video(lv_event_get_user_data(event), "已退出播放"); }

static void advance_video(movie_t *m, unsigned slot)
{
    if (m->audio_task && atomic_load(&m->audio_done) && m->audio_result != ESP_OK) {
        finish_video(m, "音轨读取或播放失败"); return;
    }
    uint8_t *input = NULL;
    size_t size = 0;
    for (unsigned i = 0; i < 4 && m->read_count <= slot; ++i) {
        int read = read_frame(m, &input, &size);
        if (read == 2) return;
        if (!read && input) break;  // Present the last frame before returning to the list.
        if (read <= 0) {
            finish_video(m, read == 0 ? "播放完毕" : "视频损坏、读取失败或单帧过大"); return;
        }
    }
    if (input && draw_jpeg(m, input, size)) ++m->sent_count;
    else if (input) finish_video(m, "画面格式不符，请使用项目转换工具");
}

static void advance(lv_timer_t *timer)
{
    movie_t *m = lv_timer_get_user_data(timer);
    int64_t now = esp_timer_get_time();
    int64_t slot = (now - m->start) / FRAME_US;
    if (slot == m->last_slot) return;
    m->last_slot = slot;
    if (m->file) { advance_video(m, (unsigned)slot); return; }
    if (!draw_frame(m, slot % m->count)) {
        ESP_LOGW("idle_movie", "Invalid MJPEG frame or panel transfer");
        lv_timer_pause(timer);
        lv_display_trigger_activity(NULL);
        lv_obj_delete_async(m->overlay);
        return;
    }
    now = esp_timer_get_time();
    if (m->logged < 3) {
        if (m->previous_frame && now - m->previous_frame > m->longest_gap)
            m->longest_gap = now - m->previous_frame;
        m->previous_frame = now;
        ++m->displayed;
        if (now - m->window >= 3000000) {
            ESP_LOGI("idle_movie", "%u frames sent in %ld ms, max gap %ld ms", m->displayed,
                     (long)((now - m->window) / 1000), (long)(m->longest_gap / 1000));
            m->window = now;
            m->displayed = 0;
            m->longest_gap = 0;
            ++m->logged;
        }
    }
}

static lv_obj_t *open_movie(lv_obj_t *parent, const char *path, video_status_cb notify)
{
    movie_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->notify = notify;
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    config.block_enable = true;
    // The panel and LVGL normally share this DMA draw buffer. During full-screen
    // playback the same LVGL task has exclusive access, including both stripes.
    lv_draw_buf_t *draw = lv_display_get_buf_active(lv_obj_get_display(parent));
    if (draw && board_wait_for_pixels() == ESP_OK) {
        uintptr_t base = ((uintptr_t)draw->data + 15) & ~(uintptr_t)15;
        if (base + 2 * STRIPE <= (uintptr_t)draw->data + draw->data_size) {
            m->stripe[0] = (uint8_t *)base;
            m->stripe[1] = m->stripe[0] + STRIPE;
        }
    }
    bool ok = m->stripe[0] && jpeg_dec_open(&config, &m->decoder) == JPEG_ERR_OK;
    if (ok && path) {
        uint8_t *input;
        size_t bytes;
        m->file = fopen(path, "rb");
        if (m->file) start_reader(m);
        ok = m->file && read_frame(m, &input, &bytes) == 1 && draw_jpeg(m, input, bytes);
        if (ok) m->sent_count = 1;
    } else if (ok) ok = load_file(m) && draw_frame(m, 0);
    if (!ok) {
        ESP_LOGW("idle_movie", "MJPEG unavailable (DMA buffer %u bytes, largest PSRAM block %u)",
                 draw ? (unsigned)draw->data_size : 0U, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        board_wait_for_pixels();
        release(m);
        lv_obj_invalidate(lv_screen_active());
        return NULL;
    }
    m->overlay = lv_obj_create(parent);
    if (!m->overlay) {
        release(m);
        lv_obj_invalidate(lv_screen_active());
        return NULL;
    }
    lv_obj_remove_style_all(m->overlay);
    lv_obj_set_clickable(m->overlay, true);
    lv_obj_set_size(m->overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_scrollable(m->overlay, false);
    lv_obj_update_layout(m->overlay);
    m->timer = lv_timer_create(advance, 2, m);
    if (!m->timer) {
        lv_obj_delete(m->overlay);
        release(m);
        lv_obj_invalidate(lv_screen_active());
        return NULL;
    }
    lv_display_t *disp = lv_obj_get_display(m->overlay);
    lv_display_enable_invalidation(disp, false);
    lv_timer_pause(lv_display_get_refr_timer(disp));
    m->start = m->window = esp_timer_get_time();
    lv_obj_add_event_cb(m->overlay, deleted, LV_EVENT_DELETE, m);
    if (path) {
        playing = m;
        video_active = true;
        wake_word_pause(true);
        lv_obj_add_event_cb(m->overlay, stop_video, LV_EVENT_CLICKED, m);
        const char *ext = strrchr(path, '.');
        char *audio_path = NULL;
        if (!ext || asprintf(&audio_path, "%.*s.pcm", (int)(ext-path), path) < 0) {
            finish_video(m, "音轨路径内存不足");
        } else {
            m->sound = fopen(audio_path, "rb");
            int open_error = errno;
            free(audio_path);
            if (m->sound) {
                m->audio_task = xTaskCreateWithCaps(audio_worker, "video_audio", 5120, m, 4, NULL,
                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
                if (!m->audio_task) finish_video(m, "音轨启动失败，请稍后再试");
            } else if (open_error != ENOENT) finish_video(m, "无法读取配套音轨");
        }
        ESP_LOGI("video", "Started SD stream, audio %d, prefetch %d", m->audio_task, m->reader_task);
    } else ESP_LOGI("idle_movie", "Playing %u frames at 25 fps", m->count);
    return m->overlay;
}

lv_obj_t *idle_movie_open(lv_obj_t *parent) { return open_movie(parent, NULL, NULL); }

bool video_movie_open(lv_obj_t *parent, const char *path, video_status_cb status)
{
    if (video_movie_active() || !path || !status) return false;
    const char *ext = strrchr(path, '.');
    if (ext && !strcasecmp(ext, ".mp4")) return mp4_open(parent, path, status);
    return open_movie(parent, path, status) != NULL;
}
