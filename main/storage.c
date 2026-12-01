#include "storage.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "driver/sdmmc_host.h"
#include "esp_vfs_fat.h"
#include "esp_log.h"
#include "sdmmc_cmd.h"
#include "voice_io.h"

static sdmmc_card_t *card;
static unsigned next_file = 1;

bool storage_mount(char *message, size_t size)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = 5; slot.cmd = 4;
    slot.d0 = 6; slot.d1 = 7; slot.d2 = 2; slot.d3 = 3;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {.format_if_mount_failed = false, .max_files = 3};
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mount, &card);
    if (err != ESP_OK) {
        snprintf(message, size, "SD unavailable");
        ESP_LOGW("storage", "Mount: %s", esp_err_to_name(err));
        return false;
    }
    uint64_t total, avail;
    if (esp_vfs_fat_info("/sdcard", &total, &avail) == ESP_OK) {
        snprintf(message, size, "SD: %llu MiB free", (unsigned long long)(avail >> 20));
    } else {
        snprintf(message, size, "SD ready");
    }
    ESP_LOGI("storage", "%s", message);
    return true;
}

static void put32(uint8_t *dst, uint32_t value)
{
    for (int i = 0; i < 4; ++i) dst[i] = value >> (i * 8);
}

void storage_wav_header(uint8_t header[44], size_t samples)
{
    uint32_t bytes = samples * sizeof(int16_t);
    memset(header, 0, 44);
    memcpy(header, "RIFF", 4); put32(header + 4, bytes + 36);
    memcpy(header + 8, "WAVEfmt ", 8); put32(header + 16, 16);
    header[20] = 1; header[22] = 1;
    put32(header + 24, VOICE_SAMPLE_RATE); put32(header + 28, VOICE_SAMPLE_RATE * 2);
    header[32] = 2; header[34] = 16;
    memcpy(header + 36, "data", 4); put32(header + 40, bytes);
}

bool storage_save(const int16_t *clip, size_t samples, char *message, size_t size)
{
    char path[32];
    int fd = -1;
    while (next_file <= 99999) {
        snprintf(path, sizeof(path), "/sdcard/REC%05u.WAV", next_file++);
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) {
        snprintf(message, size, "Save failed - check SD card");
        return false;
    }
    uint32_t bytes = samples * sizeof(*clip);
    uint8_t header[44];
    storage_wav_header(header, samples);
    bool ok = write(fd, header, sizeof(header)) == sizeof(header) &&
              write(fd, clip, bytes) == bytes && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (!ok) {
        unlink(path);
        snprintf(message, size, "Save failed - check free space");
        return false;
    }
    snprintf(message, size, "Saved %s", path + 8);
    ESP_LOGI("storage", "%s", message);
    return true;
}
