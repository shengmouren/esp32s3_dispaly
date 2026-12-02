#include "idle_movie.h"
#include "board.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "esp_jpeg_dec.h"
#include "esp_log.h"
#include "esp_timer.h"

enum { W = 320, H = 480, ROWS = 16, STRIPE = W * ROWS * 2, MAX_FRAMES = 256,
       FRAME_US = 40000 };

typedef struct {
    uint8_t *stream, *packet, *stripe[2];
    size_t offsets[MAX_FRAMES + 1];
    unsigned count, logged, displayed;
    int64_t start, window, last_slot, previous_frame, longest_gap;
    jpeg_dec_handle_t decoder;
    lv_timer_t *timer;
    lv_obj_t *overlay;
} movie_t;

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

static bool draw_frame(movie_t *m, unsigned frame)
{
    uint8_t *input = m->stream + m->offsets[frame];
    size_t len = m->offsets[frame+1] - m->offsets[frame];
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

static void release(movie_t *m)
{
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
    release(m);
}

static void advance(lv_timer_t *timer)
{
    movie_t *m = lv_timer_get_user_data(timer);
    int64_t now = esp_timer_get_time();
    int64_t slot = (now - m->start) / FRAME_US;
    if (slot == m->last_slot) return;
    m->last_slot = slot;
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

lv_obj_t *idle_movie_open(lv_obj_t *parent)
{
    movie_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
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
    if (!m->stripe[0] || jpeg_dec_open(&config, &m->decoder) != JPEG_ERR_OK ||
        !load_file(m) || !draw_frame(m, 0)) {
        ESP_LOGW("idle_movie", "MJPEG unavailable (DMA buffer %u bytes, largest PSRAM block %u)",
                 draw ? (unsigned)draw->data_size : 0U, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        board_wait_for_pixels();
        release(m);
        return NULL;
    }
    m->overlay = lv_obj_create(parent);
    if (!m->overlay) {
        release(m);
        lv_obj_invalidate(lv_screen_active());
        return NULL;
    }
    lv_obj_remove_style_all(m->overlay);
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
    ESP_LOGI("idle_movie", "Playing %u frames at 25 fps", m->count);
    return m->overlay;
}
