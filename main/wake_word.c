#include "wake_word.h"
#include "reply_echo.h"
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_timer.h"
#include "esp_vad.h"
#include "model_path.h"
#include "voice_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static atomic_bool ready, failed, pending, paused, reply_mode;

void wake_word_reply_mode(bool enabled) { atomic_store(&reply_mode, enabled); }
static atomic_uint generation;

enum { QUEUE_FRAMES = 48, HISTORY_FRAMES = 16 };

typedef struct {
    unsigned epoch, sequence;
    int16_t pcm[] __attribute__((aligned(16)));
} audio_frame_t;

typedef struct {
    QueueHandle_t queue;
    audio_frame_t *capture, *input;
    size_t chunk;
} mic_stream_t;
static mic_stream_t stream;

typedef struct {
    int16_t window[VOICE_SAMPLE_RATE / 100];
    size_t filled;
    vad_handle_t vad;
    float dc, gain;
} speech_gate_t;

// Remove mic DC and give quiet syllables headroom. Limit gain immediately on loud
// blocks and recover it slowly so consonants and vowels retain their relative level.
static int condition(speech_gate_t *gate, int16_t *pcm, size_t n)
{
    int peak = 0;
    for (size_t i = 0; i < n; ++i) {
        float x = pcm[i] - gate->dc;
        gate->dc += 0.01945f * x;
        pcm[i] = (int16_t)fminf(32767, fmaxf(-32767, x));
        int magnitude = abs(pcm[i]);
        if (magnitude > peak) peak = magnitude;
    }
    float target = fminf(4.0f, 29000.0f / (peak ? peak : 1));
    if (target < gate->gain) gate->gain = target;
    else gate->gain += 0.08f * (target - gate->gain);
    for (size_t i = 0; i < n; ++i) pcm[i] = (int16_t)(pcm[i] * gate->gain);
    return peak;
}

static bool contains_speech(speech_gate_t *gate, const int16_t *pcm, size_t count)
{
    const size_t frame = sizeof(gate->window) / sizeof(gate->window[0]);
    bool speech = false;
    while (count) {
        size_t n = frame - gate->filled;
        if (n > count) n = count;
        memcpy(gate->window + gate->filled, pcm, n * sizeof(*pcm));
        gate->filled += n; pcm += n; count -= n;
        if (gate->filled == frame) {
            if (vad_process(gate->vad, gate->window, VOICE_SAMPLE_RATE, 10) == VAD_SPEECH) speech = true;
            gate->filled = 0;
        }
    }
    return speech;
}

bool wake_word_ready(void) { return atomic_load(&ready); }
bool wake_word_failed(void) { return atomic_load(&failed); }

bool wake_word_take(void)
{
    if (!atomic_load(&pending)) return false;
    // Keep the reader stopped while the UI dismisses standby and opens the chat.
    wake_word_pause(true);
    return true;
}

void wake_word_pause(bool pause)
{
    if (atomic_exchange(&paused, pause) != pause) atomic_fetch_add(&generation, 1);
    atomic_store(&pending, false);
}

static void capture_audio(void *arg)
{
    audio_frame_t *f = stream.capture;
    unsigned sequence = 0, epoch = atomic_load(&generation);
    size_t discard = 0;
    for (;;) {
        if (atomic_load(&paused) || atomic_load(&pending)) {
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
        f->epoch = atomic_load(&generation);
        if (epoch != f->epoch) {
            epoch = f->epoch;
            discard = VOICE_SAMPLE_RATE / 10;
        }
        f->sequence = sequence++;
        if (voice_read_pcm(f->pcm, stream.chunk) != ESP_OK) { vTaskDelay(pdMS_TO_TICKS(40)); continue; }
        if (discard) {
            discard = discard > stream.chunk ? discard - stream.chunk : 0;
            continue;
        }
        if (atomic_load(&paused) || atomic_load(&generation) != epoch) continue;
        reply_echo_filter(f->pcm, stream.chunk);
        // Never block the I2S reader on inference. Sequence numbers expose a full queue.
        xQueueSend(stream.queue, f, 0);
    }
}

static bool detect(const esp_mn_iface_t *mn, model_iface_data_t *model, int16_t *pcm, unsigned epoch)
{
    esp_mn_state_t state = mn->detect(model, pcm);
    bool hit = false;
    if (state == ESP_MN_STATE_DETECTED) {
        esp_mn_results_t *r = mn->get_results(model);
        if (r && r->num && (r->command_id[0] == 1 || (r->command_id[0] == 2 && atomic_load(&reply_mode))) && !atomic_load(&paused) && atomic_load(&generation) == epoch) {
            atomic_store(&pending, true);
            ESP_LOGI("wake", "Wake phrase detected (%.2f)", (double)r->prob[0]);
            hit = true;
        }
    }
    if (state != ESP_MN_STATE_DETECTING) mn->clean(model);
    vTaskDelay(1);
    return hit;
}

static void listen(void *arg)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *name = models ? esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_CHINESE) : NULL;
    const esp_mn_iface_t *mn = name ? esp_mn_handle_from_name(name) : NULL;
    model_iface_data_t *model = mn ? mn->create(name, 3000) : NULL;
    int chunk = model ? mn->get_samp_chunksize(model) : 0;
    bool commands = false;
    int16_t *history = NULL;
    speech_gate_t gate = {.gain = 4.0f};
    if (chunk <= 0 || mn->get_samp_rate(model) != VOICE_SAMPLE_RATE) goto error;
    stream.chunk = chunk;
    size_t bytes = sizeof(audio_frame_t) + chunk * sizeof(int16_t);
    stream.capture = heap_caps_aligned_alloc(16, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    stream.input = heap_caps_aligned_alloc(16, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    stream.queue = xQueueCreateWithCaps(QUEUE_FRAMES, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    history = heap_caps_aligned_alloc(16, HISTORY_FRAMES * chunk * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    gate.vad = vad_create(VAD_MODE_1);
    commands = esp_mn_commands_alloc(mn, model) == ESP_OK;
    if (!stream.capture || !stream.input || !stream.queue || !history || !gate.vad || !commands ||
        esp_mn_commands_add(1, "da fei yu") != ESP_OK || esp_mn_commands_add(2, "deng yi xia") != ESP_OK || esp_mn_commands_update()) goto error;
    if (xTaskCreatePinnedToCoreWithCaps(capture_audio, "wake_mic", 8192, NULL, 6, NULL, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) goto error;
    atomic_store(&ready, true);
    ESP_LOGI("wake", "Offline phrase ready (%s, %d samples)", name, chunk);

    unsigned epoch = atomic_load(&generation), expected = 0, count = 0, next = 0;
    size_t tail = 0;
    int64_t last_log = -10000000;
    audio_frame_t *f = stream.input;
    for (;;) {
        if (xQueueReceive(stream.queue, f, portMAX_DELAY) != pdTRUE) continue;
        if (atomic_load(&paused) || atomic_load(&pending) || f->epoch != atomic_load(&generation)) continue;
        if (f->epoch != epoch || f->sequence != expected) {
            if (f->epoch == epoch) ESP_LOGW("wake", "Microphone stream gap: %u frames", f->sequence - expected);
            mn->clean(model);
            epoch = f->epoch;
            count = next = gate.filled = tail = 0;
            gate.dc = f->pcm[0]; gate.gain = 4.0f;
        }
        expected = f->sequence + 1;
        int peak = condition(&gate, f->pcm, chunk);
        bool speech = contains_speech(&gate, f->pcm, chunk);
        if (!tail && !speech) {
            memcpy(history + next * chunk, f->pcm, chunk * sizeof(int16_t));
            next = (next + 1) % HISTORY_FRAMES;
            if (count < HISTORY_FRAMES) ++count;
            continue;
        }
        if (!tail) {
            int64_t now = esp_timer_get_time();
            if (now - last_log >= 10000000) {
                ESP_LOGI("wake", "Speech gate opened (mic peak %d)", peak);
                last_log = now;
            }
            bool hit = false;
            for (unsigned i = 0; i < count && !hit && atomic_load(&generation) == epoch; ++i) {
                unsigned slot = (next + HISTORY_FRAMES - count + i) % HISTORY_FRAMES;
                hit = detect(mn, model, history + slot * chunk, epoch);
            }
            count = next = 0;
            if (hit || atomic_load(&generation) != epoch) continue;
        }
        if (speech) tail = VOICE_SAMPLE_RATE * 3 / 2;
        else tail = tail > stream.chunk ? tail - stream.chunk : 0;
        detect(mn, model, f->pcm, epoch);
        if (!tail) mn->clean(model);
    }

error:
    ESP_LOGE("wake", "Could not initialize microphone or offline wake model");
    atomic_store(&failed, true);
    if (commands) esp_mn_commands_free();
    if (gate.vad) vad_destroy(gate.vad);
    if (stream.queue) vQueueDeleteWithCaps(stream.queue);
    free(stream.capture); free(stream.input); free(history);
    if (model) mn->destroy(model);
    if (models) esp_srmodel_deinit(models);
    vTaskDelete(NULL);
}

void wake_word_start(void)
{
    if (xTaskCreatePinnedToCore(listen, "wake_word", 8192, NULL, 4, NULL, 1) != pdPASS) {
        atomic_store(&failed, true);
        ESP_LOGE("wake", "No memory for wake task");
    }
}
