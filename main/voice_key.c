#include "voice_key.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define KEY_PATH "/sdcard/api_key.txt"
#define TEMP_PATH "/sdcard/DSKEY.TMP"

static bool valid(const char *s, size_t n)
{
    if (n < 8 || n >= VOICE_KEY_SIZE) return false;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)s[i] < 33 || (unsigned char)s[i] > 126) return false;
    return true;
}

bool voice_key_read(char key[VOICE_KEY_SIZE])
{
    FILE *f = fopen(KEY_PATH, "rb");
    if (!f) return false;
    char input[VOICE_KEY_SIZE + 6];
    size_t n = fread(input, 1, sizeof(input), f);
    bool complete = !ferror(f) && feof(f);
    fclose(f);
    while (n && (input[n-1] == '\n' || input[n-1] == '\r')) --n;
    size_t start = n >= 3 && !memcmp(input, "\xef\xbb\xbf", 3) ? 3 : 0;
    bool ok = complete && valid(input + start, n - start);
    if (ok) {
        memcpy(key, input + start, n - start);
        key[n-start] = 0;
    }
    explicit_bzero(input, sizeof(input));
    return ok;
}

// First-time setup accepts a key only over the physical USB console, and only
// when the card does not already have one. Incoming characters are never echoed.
static void provision(void *arg)
{
    char line[VOICE_KEY_SIZE + 10];
    size_t used = 0;
    bool ready = false;
    bool done = false;
    while (!done) {
        char c;
        while (read(STDIN_FILENO, &c, 1) == 1) {
            if (c == '\r') continue;
            if (c != '\n') {
                if (used < sizeof(line)) line[used++] = c;
                continue;
            }
            if (used == 6 && !memcmp(line, "DSKEY?", 6)) {
                ready = access(KEY_PATH, F_OK) < 0 && errno == ENOENT;
                ESP_LOGI("voice_key", "%s", ready ? "DSKEY READY" : "DSKEY EXISTS");
            } else if (ready && used > 6 && used < sizeof(line) && !memcmp(line, "DSKEY!", 6)) {
                ready = false;
                if (valid(line + 6, used - 6) && access(KEY_PATH, F_OK) < 0 && errno == ENOENT) {
                    FILE *f = fopen(TEMP_PATH, "wb");
                    if (f) {
                        bool ok = fwrite(line + 6, 1, used - 6, f) == used - 6;
                        if (fclose(f) != 0) ok = false;
                        done = ok && rename(TEMP_PATH, KEY_PATH) == 0;
                        if (!done) unlink(TEMP_PATH);
                    }
                }
                ESP_LOGI("voice_key", "%s", done ? "DSKEY SAVED" : "DSKEY FAILED");
            }
            explicit_bzero(line, sizeof(line));
            used = 0;
            if (done) break;
        }
        vTaskDelay(pdMS_TO_TICKS(40));
    }
    vTaskDelete(NULL);
}

void voice_key_setup_start(void)
{
    char key[VOICE_KEY_SIZE];
    bool valid_key = voice_key_read(key);
    explicit_bzero(key, sizeof(key));
    ESP_LOGI("voice_key", "TF card API key: %s", valid_key ? "ready" : "missing or invalid");
    if (access(KEY_PATH, F_OK) < 0 && errno == ENOENT) {
        xTaskCreate(provision, "key_setup", 4096, NULL, 2, NULL);
    }
}
