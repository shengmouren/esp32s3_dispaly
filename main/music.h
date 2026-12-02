#pragma once

enum { MUSIC_COUNT = 6, MUSIC_DEFAULT = 0 };
// Nonnegative commands index music_tracks.
enum {
    MUSIC_NO_COMMAND = -4, MUSIC_STOP, MUSIC_PREVIOUS, MUSIC_NEXT
};

typedef struct {
    const char *id, *title, *aliases, *path;
} music_track_t;

extern const music_track_t music_tracks[MUSIC_COUNT];
unsigned music_available(void);
int music_step(int current, int direction, unsigned available);
