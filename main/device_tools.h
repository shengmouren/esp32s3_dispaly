#pragma once
#include "cJSON.h"
#include "device_settings.h"

typedef struct {
    bool present, relative;
    int amount;
} level_change_t;

typedef struct {
    level_change_t levels[LEVEL_COUNT];
    bool levels_requested, video_requested, power_requested, power_on;
    int video_index;
    char video_title[256];
} device_tools_t;

bool device_tools_register(cJSON *tools);
bool device_tool_parse(device_tools_t *command, const char *name, const cJSON *args);
