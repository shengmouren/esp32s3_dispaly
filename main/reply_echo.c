#include "reply_echo.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "esp_vad.h"
#include "esp_aec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// TX and RX run on the same I2S clock. Keep sent samples, not queued WAV data.
enum { RING = 2048, FRAME = 512, DMA_FRAME = 240, LOOKBACK = 24 * FRAME };
static int16_t *history;
static uint32_t written, cursor;
static bool aligned;
static atomic_bool active;
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t processing;
static aec_handle_t *aec;
static int16_t *buffers, *preroll;
static size_t saved, oldest;
static vad_handle_t vad;
// Five independent speech-positive blocks out of ten tolerates unvoiced consonants.
static unsigned settled, speech_window;
static bool playback_audible;
static float noise, echo_gain;
static atomic_bool near_speech;

bool reply_echo_speech(void) { return atomic_load(&near_speech); }

size_t reply_echo_prefix(int16_t *dst, size_t capacity)
{
    if (!processing) return 0;
    xSemaphoreTake(processing, portMAX_DELAY);
    size_t n = saved < capacity ? saved : capacity;
    if (preroll && n) {
        size_t contiguous = LOOKBACK - oldest;
        size_t first = n < contiguous ? n : contiguous;
        memcpy(dst, preroll + oldest, first * sizeof(*dst));
        memcpy(dst + first, preroll, (n - first) * sizeof(*dst));
    }
    saved = oldest = 0;
    free(preroll);
    preroll = NULL;
    xSemaphoreGive(processing);
    return n;
}

// Estimate the remaining echo after cancellation. Require sustained speech above
// the learned floor; the rolling microphone buffer preserves its first syllable.
static void detect_speech(int16_t *near, const int16_t *ref)
{
    if (!vad || !preroll) return;
    float energy = 0, far_energy = 0;
    int previous = near[0];
    for (unsigned i = 1; i < FRAME; ++i) {
        int delta = (int)near[i] - previous;
        previous = near[i];
        energy += (float)delta * delta;
        far_energy += (float)ref[i] * ref[i];
    }
    float level = sqrtf(energy / (FRAME - 1));
    float far = sqrtf(far_energy / (FRAME - 1));
    // Pocket-size speakers and mounting differ. Follow background/echo slowly
    // upward and quickly downward, preserving brief increases from a nearby user.
    float threshold = fmaxf(24.0f, 2.5f * noise + 1.4f * echo_gain * far);
    // Count settling time from the first audible DMA block, allowing the filter
    // to learn the loudspeaker path even when the audio file has leading silence.
    if (far > 160) playback_audible = true;
    if (level < threshold || settled < 30) {
        if (far > 180) {
            float ratio = fminf(0.20f, level / far);
            echo_gain += (ratio - echo_gain) * (ratio < echo_gain ? 0.20f : 0.02f);
        } else {
            noise += (fminf(80.0f, level) - noise) * 0.08f;
        }
    }
    unsigned votes = 0;
    for (int i = 0; i < 3; ++i)
        votes += vad_process(vad, near + 160 * i, 16000, 10) == VAD_SPEECH;
    if (settled < 30) {
        if (playback_audible) ++settled;
    } else {
        speech_window = ((speech_window << 1) | (votes >= 2 && level > threshold)) & 0x3ff;
    }
    // Both lengths and the cursor are multiples of FRAME.
    size_t write = (oldest + saved) % LOOKBACK;
    memcpy(preroll + write, near, FRAME * sizeof(*near));
    if (saved == LOOKBACK) oldest = (oldest + FRAME) % LOOKBACK;
    else saved += FRAME;
    if (__builtin_popcount(speech_window) >= 5 && !atomic_exchange(&near_speech, true))
        ESP_LOGI("reply_echo", "Near-end speech interrupted playback");
}

bool reply_echo_sent(i2s_chan_handle_t channel, i2s_event_data_t *event, void *arg)
{
    if (!atomic_load(&active)) return false;
    size_t n = event->size / sizeof(int16_t);
    if (!n || n > RING) return false;
    const int16_t *samples = event->dma_buf;
    portENTER_CRITICAL_ISR(&mux);
    if (!atomic_load(&active)) {
        portEXIT_CRITICAL_ISR(&mux);
        return false;
    }
    unsigned slot = written % RING;
    size_t first = n < RING - slot ? n : RING - slot;
    memcpy(history + slot, samples, first * sizeof(*samples));
    memcpy(history, samples + first, (n - first) * sizeof(*samples));
    written += n;
    portEXIT_CRITICAL_ISR(&mux);
    return false;
}

void reply_echo_start(void)
{
    if (!processing) processing = xSemaphoreCreateMutex();
    if (!processing) return;
    xSemaphoreTake(processing, portMAX_DELAY);
    aec_config_t cfg = {
        .mic_num=1, .ref_num=1, .out_num=1, .filter_length=4, .sample_rate=16000,
        .caps=MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, .mode=AEC_MODE_FD_LOW_COST, .nlp_level=AEC_NLP_LEVEL_NORMAL
    };
    history = heap_caps_malloc(RING * sizeof(*history), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    aec = aec_create_from_config(&cfg);
    buffers = heap_caps_aligned_alloc(16, 2 * FRAME * sizeof(int16_t), cfg.caps);
    free(preroll);
    preroll = heap_caps_malloc(LOOKBACK * sizeof(*preroll), cfg.caps);
    vad = vad_create(VAD_MODE_3);
    saved = oldest = settled = speech_window = 0;
    playback_audible = false;
    noise = 8.0f;
    echo_gain = .015f;
    atomic_store(&near_speech, false);
    if (aec && history && buffers && aec_get_chunksize(aec) == FRAME) {
        written = cursor = 0;
        aligned = false;
        atomic_store(&active, true);
        ESP_LOGI("reply_echo", "Playback echo reference active");
    } else ESP_LOGW("reply_echo", "Echo filter unavailable; keyword input remains active");
    xSemaphoreGive(processing);
}

void reply_echo_filter(int16_t *mic, size_t samples)
{
    if (samples != FRAME || !atomic_load(&active)) return;
    xSemaphoreTake(processing, portMAX_DELAY);
    bool have = false;
    if (atomic_load(&active)) {
        portENTER_CRITICAL(&mux);
        if (written >= FRAME + DMA_FRAME) {
            // Lead the microphone slightly. The adaptive filter models the remaining acoustic delay.
            uint32_t end = written - DMA_FRAME;
            if (!aligned || written - cursor > FRAME + 3 * DMA_FRAME || written - cursor < FRAME)
                cursor = end - FRAME;
            aligned = true;
            unsigned slot = cursor % RING;
            size_t first = FRAME < RING - slot ? FRAME : RING - slot;
            memcpy(buffers, history + slot, first * sizeof(*mic));
            memcpy(buffers + first, history, (FRAME - first) * sizeof(*mic));
            cursor += FRAME;
            have = true;
        }
        portEXIT_CRITICAL(&mux);
    }
    if (have) {
        aec_process(aec, mic, buffers, buffers + FRAME);
        memcpy(mic, buffers + FRAME, FRAME * sizeof(*mic));
        detect_speech(mic, buffers);
    }
    xSemaphoreGive(processing);
}

void reply_echo_stop(void)
{
    if (!processing) return;
    xSemaphoreTake(processing, portMAX_DELAY);
    portENTER_CRITICAL(&mux);
    atomic_store(&active, false);
    portEXIT_CRITICAL(&mux);
    free(history);
    history = NULL;
    if (!atomic_exchange(&near_speech, false)) {
        saved = oldest = 0;
        free(preroll);
        preroll = NULL;
    }
    if (vad) vad_destroy(vad);
    vad = NULL;
    if (aec) aec_destroy(aec);
    aec = NULL;
    free(buffers);
    buffers = NULL;
    xSemaphoreGive(processing);
}
