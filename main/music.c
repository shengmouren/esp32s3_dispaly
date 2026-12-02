#include "music.h"
#include <sys/stat.h>

const music_track_t music_tracks[MUSIC_COUNT] = {
    {"akatsuki", "晓之车", "暁の車、晓之车轮、Akatsuki no Kuruma", "/sdcard/MUSIC/AKATSUKI.FLAC"},
    {"honoo", "焰之扉", "焔の扉、焰之门、Honoo no Tobira", "/sdcard/MUSIC/HONOO.FLAC"},
    {"shinkai", "深海的孤独", "深海の孤独、深海之孤独、Shinkai no Kodoku", "/sdcard/MUSIC/SHINKAI.FLAC"},
    {"reason", "Reason", "玉置成实的 Reason", "/sdcard/MUSIC/REASON.FLAC"},
    {"believe", "Believe", "玉置成实的 Believe", "/sdcard/MUSIC/BELIEVE.FLAC"},
    {"annani", "曾经那么亲密", "See-Saw、あんなに一緒だったのに、我们曾经如此亲密、Anna ni Issho Datta no ni", "/sdcard/MUSIC/ANNANI.FLAC"},
};

unsigned music_available(void)
{
    unsigned mask = 0;
    struct stat st;
    for (int i = 0; i < MUSIC_COUNT; ++i)
        if (stat(music_tracks[i].path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
            mask |= 1U << i;
    return mask;
}

int music_step(int current, int direction, unsigned available)
{
    for (int i = 0; i < MUSIC_COUNT; ++i) {
        current = (current + direction + MUSIC_COUNT) % MUSIC_COUNT;
        if (available & (1U << current)) return current;
    }
    return MUSIC_NO_COMMAND;
}
