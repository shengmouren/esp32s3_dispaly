#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "host/ble_gap.h"

enum { TDQ5_CHANNEL_COUNT = 5 };
typedef struct {
    uint16_t value, end;
    uint8_t properties;
} tdq5_channel_t;
typedef enum { TDQ5_READ, TDQ5_OFF, TDQ5_ON } tdq5_action_t;

bool tdq5_init(void);
int tdq5_channel_index(uint16_t uuid);
void tdq5_begin(unsigned id, uint16_t conn, const tdq5_channel_t channels[TDQ5_CHANNEL_COUNT]);
void tdq5_notify(const struct ble_gap_event *event);
void tdq5_end(void);
bool tdq5_request(unsigned id, tdq5_action_t action);
void net_tdq5_report(unsigned id, const char *status, bool controls_enabled);
