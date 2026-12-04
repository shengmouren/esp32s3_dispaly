#include "voice_io.h"
#include "reply_echo.h"
#include "device_settings.h"
#include "esp_vad.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "third_party/dr_flac.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "voice";
static esp_codec_dev_handle_t codec;
static const gpio_num_t amp_enable_n = GPIO_NUM_1;
enum { BLOCK_SAMPLES = 320, DMA_BUFFERS = 6, DMA_FRAMES = 240 };
static SemaphoreHandle_t codec_config;
static unsigned speaker_volume;
static const float mic_gain_db = 36.0f;


static esp_err_t apply_volume(unsigned value)
{
    esp_err_t err = esp_codec_dev_set_out_vol(codec, value);
    if (err == ESP_OK) err = esp_codec_dev_set_out_mute(codec, value == 0);
    return err;
}

esp_err_t voice_set_volume(unsigned percent)
{
    if (percent > 100) return ESP_ERR_INVALID_ARG;
    if (!codec_config || !codec) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(codec_config, portMAX_DELAY);
    esp_err_t err = apply_volume(percent);
    if (err == ESP_OK) speaker_volume = percent;
    else apply_volume(speaker_volume);
    xSemaphoreGive(codec_config);
    return err;
}

static esp_err_t open_codec(unsigned rate)
{
    esp_codec_dev_sample_info_t format = {.sample_rate = rate, .channel = 1, .bits_per_sample = 16};
    ESP_RETURN_ON_ERROR(esp_codec_dev_open(codec, &format), TAG, "Open audio codec");
    ESP_RETURN_ON_ERROR(esp_codec_dev_set_in_gain(codec, mic_gain_db), TAG, "Microphone gain");
    return apply_volume(speaker_volume);
}

static esp_err_t change_rate(unsigned rate)
{
    xSemaphoreTake(codec_config, portMAX_DELAY);
    esp_err_t err = esp_codec_dev_close(codec);
    esp_err_t opened = open_codec(rate);
    xSemaphoreGive(codec_config);
    return err != ESP_OK ? err : opened;
}

// One-pole 80 Hz high-pass at 16 kHz. Seed the DC estimate from the last
// discarded sample so a constant mic offset does not create a startup click.
static inline float high_pass(int16_t sample, float *dc)
{
    *dc += 0.030928f * (sample - *dc);
    return sample - *dc;
}

static void condition_recording(int16_t *clip, size_t count, int16_t seed)
{
    float dc = seed;
    float peak = 0.0f;
    float active_energy = 0.0f;
    size_t active_samples = 0;
    size_t clipped = 0;
    for (size_t offset = 0; offset < count;) {
        size_t length = count - offset;
        if (length > BLOCK_SAMPLES) {
            length = BLOCK_SAMPLES;
        }
        float energy = 0.0f;
        for (size_t i = 0; i < length; ++i) {
            int16_t raw = clip[offset + i];
            clipped += raw == INT16_MIN || raw == INT16_MAX;
            float sample = high_pass(raw, &dc);
            peak = fmaxf(peak, fabsf(sample));
            energy += sample * sample;
        }
        // Ignore very quiet frames when estimating utterance loudness.
        if (energy >= length * 96.0f * 96.0f) {
            active_energy += energy;
            active_samples += length;
        }
        offset += length;
    }

    // One gain per clip preserves syllables and pauses. Require 60 ms of
    // activity to boost, target -20 dBFS RMS and cap the boost at about 9.5 dB.
    float gain = 1.0f;
    if (active_samples >= 3 * BLOCK_SAMPLES) {
        gain = fminf(3.0f, 3277.0f / sqrtf(active_energy / active_samples));
    }
    if (peak > 0.0f) {
        gain = fminf(gain, 29490.0f / peak); // 90% full scale
    }
    dc = seed;
    for (size_t i = 0; i < count; ++i) {
        clip[i] = (int16_t)lroundf(high_pass(clip[i], &dc) * gain);
    }
    ESP_LOGI(TAG, "Mic clip gain %.2fx, input samples at full scale %u", (double)gain, (unsigned)clipped);
}

esp_err_t voice_io_init(i2c_master_bus_handle_t bus)
{
    speaker_volume = device_volume();
    codec_config = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(codec_config, ESP_ERR_NO_MEM, TAG, "Codec configuration lock");
    ESP_RETURN_ON_ERROR(gpio_set_level(amp_enable_n, 1), TAG, "Disable speaker");
    ESP_RETURN_ON_ERROR(gpio_set_direction(amp_enable_n, GPIO_MODE_OUTPUT), TAG, "Amplifier GPIO");
    ESP_RETURN_ON_ERROR(i2c_master_probe(bus, ES8311_CODEC_DEFAULT_ADDR >> 1, 100), TAG, "ES8311 probe");
    i2s_chan_config_t channels = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channels.dma_desc_num = DMA_BUFFERS;
    channels.dma_frame_num = DMA_FRAMES;
    channels.auto_clear = true;
    i2s_chan_handle_t tx, rx;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channels, &tx, &rx), TAG, "Duplex I2S");
    const i2s_std_config_t serial = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(VOICE_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = GPIO_NUM_17, .bclk = GPIO_NUM_18, .ws = GPIO_NUM_21,
                     .dout = GPIO_NUM_15, .din = GPIO_NUM_16},
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &serial), TAG, "TX format");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &serial), TAG, "RX format");
    i2s_event_callbacks_t callbacks = {.on_sent = reply_echo_sent};
    ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(tx, &callbacks, NULL), TAG, "Echo reference");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "Start TX clocks");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "Start RX clocks");
    audio_codec_i2s_cfg_t stream = {.port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx};
    audio_codec_i2c_cfg_t control = {.port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = bus};
    const audio_codec_ctrl_if_t *ctrl = audio_codec_new_i2c_ctrl(&control);
    const audio_codec_gpio_if_t *gpio = audio_codec_new_gpio();
    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&stream);
    ESP_RETURN_ON_FALSE(ctrl && gpio && data, ESP_ERR_NO_MEM, TAG, "ES8311 interfaces");
    uint8_t reset = 0x1f;
    ESP_RETURN_ON_ERROR(ctrl->write_reg(ctrl, 0, 1, &reset, 1), TAG, "ES8311 reset");
    vTaskDelay(pdMS_TO_TICKS(10));
    es8311_codec_cfg_t chip = {
        .ctrl_if = ctrl, .gpio_if = gpio, .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .use_mclk = true, .pa_pin = -1, // We enable the active-low PA only during playback.
        .hw_gain = {.pa_voltage = 5.0f, .codec_dac_voltage = 3.3f},
    };
    const audio_codec_if_t *driver = es8311_codec_new(&chip);
    ESP_RETURN_ON_FALSE(driver, ESP_FAIL, TAG, "ES8311 setup");
    esp_codec_dev_cfg_t config = {.dev_type = ESP_CODEC_DEV_TYPE_IN_OUT, .codec_if = driver, .data_if = data};
    codec = esp_codec_dev_new(&config);
    ESP_RETURN_ON_FALSE(codec, ESP_ERR_NO_MEM, TAG, "ES8311 device");
    ESP_RETURN_ON_ERROR(open_codec(VOICE_SAMPLE_RATE), TAG, "Start duplex codec");
    ESP_LOGI(TAG, "ES8311 ready at 0x%02x, %d Hz mono; speaker %d/100, mic %.0f dB",
             ES8311_CODEC_DEFAULT_ADDR >> 1, VOICE_SAMPLE_RATE, (int)speaker_volume, (double)mic_gain_db);
    return ESP_OK;
}

esp_err_t voice_record(int16_t *samples, size_t count)
{
    size_t used;
    return voice_record_until(samples, count, NULL, &used);
}

esp_err_t voice_read_pcm(int16_t *samples, size_t count)
{
    xSemaphoreTake(codec_config, portMAX_DELAY);
    esp_err_t res = esp_codec_dev_read(codec, samples, count * sizeof(*samples));
    xSemaphoreGive(codec_config);
    return res;
}

static esp_err_t capture(int16_t *samples, size_t count, const atomic_bool *stop, size_t *used, vad_handle_t vad, bool followup)
{
    ESP_RETURN_ON_FALSE(samples && count && used, ESP_ERR_INVALID_ARG, TAG, "Empty capture buffer");
    *used = vad ? reply_echo_prefix(samples, count) : 0;
    // RX stays clocked. Discard queued frames and a possible partial frame buffer
    // so the clip contains only samples acquired after the button press.
    int16_t discard[DMA_FRAMES] = {0};
    for (int i = 0; !*used && i < DMA_BUFFERS + 1; ++i) {
        ESP_RETURN_ON_ERROR(voice_read_pcm(discard, DMA_FRAMES), TAG, "Flush input");
    }
    size_t last_voice = *used;
    unsigned voiced = 0;
    bool heard = *used != 0;
    while (*used < count && (!stop || !atomic_load(stop))) {
        size_t remaining = count - *used;
        size_t n = remaining < BLOCK_SAMPLES ? remaining : BLOCK_SAMPLES;
        ESP_RETURN_ON_ERROR(voice_read_pcm(samples + *used, n), TAG, "Read input");
        *used += n;
        if (vad) {
            bool speech = n == BLOCK_SAMPLES && vad_process(vad, samples + *used - n, VOICE_SAMPLE_RATE, 20) == VAD_SPEECH;
            voiced = speech ? voiced + 1 : 0;
            if (voiced >= 3) heard = true;
            if (speech && heard) last_voice = *used;
            size_t timeout = (!heard && followup ? 5 : 3) * VOICE_SAMPLE_RATE;
            if (*used - last_voice >= timeout) break;
        }
    }
    if (vad && !heard) { *used = 0; return ESP_OK; }
    if (vad && *used > last_voice + VOICE_SAMPLE_RATE / 4) *used = last_voice + VOICE_SAMPLE_RATE / 4;
    condition_recording(samples, *used, discard[DMA_FRAMES - 1]);
    return ESP_OK;
}

esp_err_t voice_record_until(int16_t *samples, size_t count, const atomic_bool *stop, size_t *used)
{
    return capture(samples, count, stop, used, NULL, false);
}

esp_err_t voice_record_question(int16_t *samples, size_t count, const atomic_bool *stop, size_t *used, bool followup)
{
    vad_handle_t vad = vad_create(VAD_MODE_2);
    if (!vad) return ESP_ERR_NO_MEM;
    esp_err_t err = capture(samples, count, stop, used, vad, followup);
    vad_destroy(vad);
    return err;
}

esp_err_t voice_play(const int16_t *samples, size_t count)
{
    ESP_RETURN_ON_FALSE(samples && count, ESP_ERR_INVALID_ARG, TAG, "Empty audio clip");
    esp_err_t err = gpio_set_level(amp_enable_n, 0);
    // The codec can apply volume in place. Keep the original recording intact.
    int16_t block[BLOCK_SAMPLES];
    while (err == ESP_OK && count > 0) {
        size_t n = count < BLOCK_SAMPLES ? count : BLOCK_SAMPLES;
        memcpy(block, samples, n * sizeof(*samples));
        err = esp_codec_dev_write(codec, block, n * sizeof(*samples));
        samples += n;
        count -= n;
    }
    if (err == ESP_OK) {
        // Allow the ~90 ms DMA queue to drain before muting the amplifier.
        vTaskDelay(pdMS_TO_TICKS(110));
    }
    esp_err_t mute_err = gpio_set_level(amp_enable_n, 1);
    return err == ESP_OK ? mute_err : err;
}

esp_err_t voice_play_reply(FILE *pcm24, bool (*take_interrupt)(void), bool *interrupted)
{
    // Each triple of 24 kHz samples yields two 16 kHz samples. Keep the
    // blocks divisible by three so the conversion stays continuous at boundaries.
    int16_t pcm[960];
    *interrupted = false;
    esp_err_t err = gpio_set_level(amp_enable_n, 0);
    while (err == ESP_OK) {
        if (take_interrupt()) { *interrupted = true; break; }
        size_t n = fread(pcm, sizeof(*pcm), 960, pcm24);
        size_t out = 0;
        for (size_t i = 0; i + 2 < n; i += 3) {
            int a = pcm[i], b = pcm[i+1], c = pcm[i+2];
            pcm[out++] = (2*a+b)/3;
            pcm[out++] = (b+2*c)/3;
        }
        if (out) err = esp_codec_dev_write(codec, pcm, out * sizeof(*pcm));
        if (n < 960) { if (ferror(pcm24)) err = ESP_FAIL; break; }
    }
    for (int ms = 0; err == ESP_OK && !*interrupted && ms < 110; ms += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
        *interrupted = take_interrupt();
    }
    esp_err_t mute = gpio_set_level(amp_enable_n, 1);
    return err == ESP_OK ? mute : err;
}

esp_err_t voice_media_start(unsigned rate)
{
    if (!codec) return ESP_ERR_INVALID_STATE;
    esp_err_t err = change_rate(rate);
    if (err == ESP_OK) err = gpio_set_level(amp_enable_n, 0);
    if (err != ESP_OK) change_rate(VOICE_SAMPLE_RATE);
    return err;
}

esp_err_t voice_media_write(int16_t *pcm, size_t samples)
{
    return esp_codec_dev_write(codec, pcm, samples * sizeof(*pcm));
}

void voice_media_end(bool drain)
{
    if (drain) vTaskDelay(pdMS_TO_TICKS(110));
    gpio_set_level(amp_enable_n, 1);
    change_rate(VOICE_SAMPLE_RATE);
}

esp_err_t voice_play_video(FILE *pcm16, const atomic_bool *stop)
{
    if (!codec) return ESP_ERR_INVALID_STATE;
    int16_t pcm[640];
    esp_err_t err = gpio_set_level(amp_enable_n, 0);
    while (err == ESP_OK && !atomic_load(stop)) {
        size_t n = fread(pcm, 1, sizeof(pcm), pcm16);
        if (ferror(pcm16) || n % 2) { err = ESP_FAIL; break; }
        if (!n) break;
        err = esp_codec_dev_write(codec, pcm, n);
    }
    if (!atomic_load(stop) && err == ESP_OK) vTaskDelay(pdMS_TO_TICKS(110));
    esp_err_t mute = gpio_set_level(amp_enable_n, 1);
    return err == ESP_OK ? mute : err;
}

enum { SONG_FRAMES = 1024, SONG_BLOCKS = 16 };
typedef struct { uint16_t count; int16_t mono[SONG_FRAMES]; } song_block_t;
typedef struct {
    drflac *decoder;
    QueueHandle_t blocks;
    SemaphoreHandle_t primed, done;
    atomic_bool quit;
    int16_t *stereo;
    song_block_t input;
} song_reader_t;

static void decode_song(void *arg)
{
    song_reader_t *r = arg;
    drflac *song = r->decoder;
    unsigned queued = 0;
    float bass = 0.0f;
    while (!atomic_load(&r->quit)) {
        int16_t *pcm = song->channels == 1 ? r->input.mono : r->stereo;
        r->input.count = drflac_read_pcm_frames_s16(song, SONG_FRAMES, pcm);
        // Roll off sub-bass at 80 Hz to reduce excursion of the small on-board
        // speaker. Compress only peaks above -2 dBFS, leaving quiet music intact.
        for (unsigned i = 0; i < r->input.count; ++i) {
            int mono = song->channels == 1 ? pcm[i] : ((int)pcm[2*i] + pcm[2*i+1]) / 2;
            bass += 0.01133f * (mono - bass);
            float filtered = mono - bass;
            float peak = fabsf(filtered);
            if (peak > 26000.0f)
                filtered = copysignf(fminf(32000.0f, 26000.0f + (peak - 26000.0f) * 0.5f), filtered);
            r->input.mono[i] = (int16_t)filtered;
        }
        while (!atomic_load(&r->quit) && xQueueSend(r->blocks, &r->input, pdMS_TO_TICKS(20)) != pdTRUE) {}
        if (++queued == SONG_BLOCKS / 2 || !r->input.count) xSemaphoreGive(r->primed);
        if (!r->input.count) break;
    }
    xSemaphoreGive(r->done);
    vTaskDeleteWithCaps(NULL);
}

esp_err_t voice_play_song(int track, const atomic_bool *stop, uint64_t *position)
{
    if (track < 0 || track >= MUSIC_COUNT) return ESP_ERR_INVALID_ARG;
    drflac *song = drflac_open_file(music_tracks[track].path, NULL);
    if (!song) return ESP_ERR_NOT_FOUND;
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    song_reader_t *r = NULL;
    song_block_t *block = NULL;
    uint64_t played = *position;
    if ((song->channels != 1 && song->channels != 2) || song->sampleRate != 44100) goto out;
    if (played && !drflac_seek_to_pcm_frame(song, played)) { err = ESP_FAIL; goto out; }
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    err = ESP_ERR_NO_MEM;
    r = heap_caps_calloc(1, sizeof(*r), caps);
    if (!r) goto out;
    r->decoder = song;
    r->blocks = xQueueCreateWithCaps(SONG_BLOCKS, sizeof(song_block_t), caps);
    r->primed = xSemaphoreCreateBinary();
    r->done = xSemaphoreCreateBinary();
    r->stereo = heap_caps_malloc(SONG_FRAMES * 2 * sizeof(int16_t), caps);
    block = heap_caps_malloc(sizeof(*block), caps);
    if (!r->blocks || !r->primed || !r->done || !block || !r->stereo ||
        xTaskCreatePinnedToCoreWithCaps(decode_song, "flac_read", 8192, r, 4, NULL, 1, caps) != pdPASS) goto out;
    xSemaphoreTake(r->primed, portMAX_DELAY);
    err = change_rate(song->sampleRate);
    int16_t silence[240] = {0}, last = 0;
    if (err == ESP_OK) err = esp_codec_dev_write(codec, silence, sizeof(silence));
    if (err == ESP_OK) err = gpio_set_level(amp_enable_n, 0);
    unsigned fade = 0, long_waits = 0;
    int64_t max_wait = 0;
    while (err == ESP_OK && !atomic_load(stop)) {
        int64_t start = esp_timer_get_time();
        xQueueReceive(r->blocks, block, portMAX_DELAY);
        int64_t wait = esp_timer_get_time() - start;
        if (wait > max_wait) max_wait = wait;
        if (wait > DMA_BUFFERS * DMA_FRAMES * 1000000LL / 44100) ++long_waits;
        if (!block->count) {
            if (!played || (song->totalPCMFrameCount && played != song->totalPCMFrameCount)) err = ESP_FAIL;
            break;
        }
        for (unsigned i = 0; i < block->count && fade < 240; ++i)
            block->mono[i] = (int)block->mono[i] * ++fade / 240;
        last = block->mono[block->count-1];
        err = esp_codec_dev_write(codec, block->mono, block->count * sizeof(int16_t));
        if (err == ESP_OK) played += block->count;
    }
    atomic_store(&r->quit, true);
    if (err == ESP_OK) {
        for (unsigned i = 0; i < 240; ++i) silence[i] = (int)last * (239-(int)i) / 240;
        err = esp_codec_dev_write(codec, silence, sizeof(silence));
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    esp_err_t mute = gpio_set_level(amp_enable_n, 1);
    esp_err_t restore = change_rate(VOICE_SAMPLE_RATE);
    xSemaphoreTake(r->done, portMAX_DELAY);
    *position = played;
    if (err == ESP_OK) err = mute != ESP_OK ? mute : restore;
    ESP_LOGI(TAG, "Local FLAC: %llu frames, max PCM wait %lld us, long waits %u, voice format restore %d",
             (unsigned long long)played, (long long)max_wait, long_waits, (int)restore);
out:
    if (r) {
        if (r->blocks) vQueueDeleteWithCaps(r->blocks);
        if (r->done) vSemaphoreDelete(r->done);
        if (r->primed) vSemaphoreDelete(r->primed);
        free(r->stereo);
        free(r);
    }
    free(block);
    drflac_close(song);
    return err;
}
