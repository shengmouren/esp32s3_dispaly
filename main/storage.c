#include "storage.h"
#include "esp_random.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include "driver/sdmmc_host.h"
#include "esp_vfs_fat.h"
#include "esp_log.h"
#include "sdmmc_cmd.h"
#include "voice_io.h"
#include "diskio_sdmmc.h"

static sdmmc_card_t *card;
static unsigned next_file = 1;
static char drive[8];
static atomic_uint revision;
unsigned storage_revision(void) { return atomic_load(&revision); }
void storage_changed(void) { atomic_fetch_add(&revision, 1); }

const char *storage_root(void) { return card ? drive : NULL; }

bool storage_capacity(uint64_t *total, uint64_t *available)
{
    return card && esp_vfs_fat_info("/sdcard", total, available) == ESP_OK;
}

void storage_capacity_label(char *message, size_t size)
{
    uint64_t total, avail;
    if (!storage_capacity(&total, &avail)) {
        snprintf(message, size, "%s", card ? "TF 卡已就绪" : "TF 卡未就绪");
        return;
    }
    unsigned long long tenths = (avail * 10) >> 30;
    if (tenths >= 10) snprintf(message, size, "TF 卡可用 %llu.%llu GiB", tenths / 10, tenths % 10);
    else snprintf(message, size, "TF 卡可用 %llu MiB", (unsigned long long)(avail >> 20));
}

bool storage_mount(char *message, size_t size)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    // Keep a DMA sector available even while speech recognition and LVGL are active.
    host.flags |= SDMMC_HOST_FLAG_ALLOC_ALIGNED_BUF;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = 5; slot.cmd = 4;
    slot.d0 = 6; slot.d1 = 7; slot.d2 = 2; slot.d3 = 3;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {.format_if_mount_failed = false, .max_files = 3};
    esp_err_t err = esp_vfs_fat_sdmmc_mount("/sdcard", &host, &slot, &mount, &card);
    if (err != ESP_OK) {
        snprintf(message, size, "TF 卡未就绪");
        ESP_LOGW("storage", "Mount: %s", esp_err_to_name(err));
        return false;
    }
    snprintf(drive, sizeof(drive), "%u:/", (unsigned)ff_diskio_get_pdrv_card(card));
    storage_capacity_label(message, size);
    ESP_LOGI("storage", "%s", message);
    return true;
}

FILE *storage_create_reply(char path[STORAGE_REPLY_PATH])
{
    if (!card) return NULL;
    int fd;
    do {
        snprintf(path, STORAGE_REPLY_PATH, "/sdcard/TTS%08lx.TMP", (unsigned long)esp_random());
        fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    } while (fd < 0 && errno == EEXIST);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "w+b");
    if (!f) { close(fd); unlink(path); }
    return f;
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
        snprintf(message, size, "保存失败，请检查 TF 卡");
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
        snprintf(message, size, "保存失败，请检查剩余空间");
        return false;
    }
    snprintf(message, size, "已保存 %s", path + 8);
    storage_changed();
    ESP_LOGI("storage", "%s", message);
    return true;
}
