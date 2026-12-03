#pragma once
#include <stdbool.h>
#include <stdint.h>
struct ble_gap_event;
bool yueta_matches(const char *name);
void yueta_start(unsigned link, uint16_t handle);
void yueta_end(void);
void yueta_notify(const struct ble_gap_event *event);
int yueta_write(uint16_t handle, uint16_t value, bool on);
// Called from the NimBLE host task.
void net_yueta_ready(unsigned link, uint16_t value);
void net_yueta_ack(unsigned link, bool on);
