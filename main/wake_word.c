#include "wake_word.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_vad.h"
#include "model_path.h"
#include "voice_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static atomic_bool ready, failed, pending, paused;
static atomic_uint generation;

typedef struct {
    int16_t window[VOICE_SAMPLE_RATE / 100];
    size_t filled;
    vad_handle_t vad;
} speech_gate_t;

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
bool wake_word_take(void) { return atomic_exchange(&pending, false); }

void wake_word_pause(bool pause)
{
    atomic_store(&paused, pause);
    atomic_fetch_add(&generation, 1);
    atomic_store(&pending, false);
}

static void listen(void *arg)
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *name = models ? esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_CHINESE) : NULL;
    const esp_mn_iface_t *mn = name ? esp_mn_handle_from_name(name) : NULL;
    model_iface_data_t *model = mn ? mn->create(name, 6000) : NULL;
    int chunk = model ? mn->get_samp_chunksize(model) : 0;
    enum { PRE_ROLL = 3 };
    int16_t *buffers = chunk > 0 ? heap_caps_aligned_alloc(16, (PRE_ROLL+1) * chunk * sizeof(*buffers), MALLOC_CAP_8BIT) : NULL;
    int16_t *pcm = buffers;
    speech_gate_t gate = {.vad = vad_create(VAD_MODE_1)};
    bool allocated = buffers && gate.vad && esp_mn_commands_alloc(mn, model) == ESP_OK;
    if (!allocated || mn->get_samp_rate(model) != VOICE_SAMPLE_RATE ||
        esp_mn_commands_add(1, "da fei yu") != ESP_OK || esp_mn_commands_update()) {
        ESP_LOGE("wake", "Could not initialize the offline wake phrase");
        atomic_store(&failed, true);
        if (allocated) esp_mn_commands_free();
        if (gate.vad) vad_destroy(gate.vad);
        free(buffers);
        if (model) mn->destroy(model);
        if (models) esp_srmodel_deinit(models);
        vTaskDelete(NULL);
        return;
    }
    atomic_store(&ready, true);
    ESP_LOGI("wake", "Offline phrase ready (%s, %d samples)", name, chunk);
    unsigned epoch = atomic_load(&generation);
    unsigned history = 0, next = 0;
    int active_samples = 0;
    while (true) {
        if (atomic_load(&paused) || atomic_load(&pending)) {
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }
        unsigned current = atomic_load(&generation);
        if (current != epoch) {
            mn->clean(model);
            epoch = current;
            history = next = gate.filled = 0;
            active_samples = 0;
            // Drain queued microphone samples left by the speaker before listening again.
            for (int i = 0; i < 1600 && !atomic_load(&paused); i += chunk)
                if (voice_read_pcm(pcm, chunk) != ESP_OK) break;
        }
        if (voice_read_pcm(pcm, chunk) != ESP_OK) { vTaskDelay(pdMS_TO_TICKS(40)); continue; }
        if (atomic_load(&paused) || atomic_load(&generation) != epoch) continue;
        bool speech = contains_speech(&gate, pcm, chunk);
        if (!active_samples && !speech) {
            memcpy(buffers + (1 + next) * chunk, pcm, chunk * sizeof(*pcm));
            next = (next + 1) % PRE_ROLL;
            if (history < PRE_ROLL) ++history;
            continue;
        }
        if (!active_samples) {
            for (unsigned n = 0; n < history; ++n) {
                unsigned i = (next + PRE_ROLL - history + n) % PRE_ROLL;
                mn->detect(model, buffers + (1 + i) * chunk);
            }
            history = next = 0;
        }
        if (speech) active_samples = VOICE_SAMPLE_RATE;
        else active_samples = active_samples > chunk ? active_samples - chunk : 0;
        esp_mn_state_t state = mn->detect(model, pcm);
        if (state == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *r = mn->get_results(model);
            if (r && r->num && r->command_id[0] == 1 && !atomic_load(&paused) && atomic_load(&generation) == epoch) {
                ESP_LOGI("wake", "Wake phrase detected (%.2f)", (double)r->prob[0]);
                atomic_store(&pending, true);
            }
        }
        if (!active_samples || state != ESP_MN_STATE_DETECTING) mn->clean(model);
        vTaskDelay(1);
    }
}

void wake_word_start(void)
{
    if (xTaskCreatePinnedToCore(listen, "wake_word", 8192, NULL, 4, NULL, 1) != pdPASS) {
        atomic_store(&failed, true);
        ESP_LOGE("wake", "No memory for wake task");
    }
}
