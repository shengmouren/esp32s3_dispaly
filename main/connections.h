#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { RADIO_WIFI, RADIO_BLE } radio_t;
typedef enum { NET_OFF, NET_IDLE, NET_SCAN, NET_JOIN, NET_UP, NET_LEAVE } net_phase_t;
enum { NET_LIMIT = 24, NET_HISTORY_LIMIT = 8 };

typedef struct {
    char name[33];
    uint8_t addr[6];       // Display order for Wi-Fi, native little endian for NimBLE.
    uint8_t type;          // Wi-Fi authentication mode or BLE address type.
    int8_t rssi;
    bool tdq5;             // Matches the configured plug or its advertised product ID.
    bool connectable;
} net_peer_t;

typedef struct {
    net_phase_t phase;
    unsigned revision;
    bool plug_session, plug_controls;
    bool yueta_session, yueta_ready, yueta_busy;
    char status[96];
    int count;
    net_peer_t peers[NET_LIMIT];
} net_view_t;

void connections_start(void);
void net_snapshot(radio_t radio, net_view_t *out);
void net_scan(radio_t radio);
void net_connect(radio_t radio, const net_peer_t *peer, const char *password);
void net_disconnect(radio_t radio);
void net_inspect_ble_services(void);
typedef enum { USB_UNKNOWN, USB_OFF, USB_ON } usb_state_t;
typedef struct {
    unsigned revision;
    usb_state_t power;
    bool can_control;
    char device[33], hint[112];
} yueta_status_t;
void net_yueta_status(yueta_status_t *status);
bool net_yueta_power(bool on, char *result, size_t size);
void net_plug_control(int action);
bool wifi_personal(const net_peer_t *peer);
void net_wifi_editing(bool editing);
net_phase_t net_wifi_phase(void);
int net_saved(radio_t radio, net_peer_t peers[NET_HISTORY_LIMIT]);
bool net_known(radio_t radio, const net_peer_t *peer);
bool net_forget(radio_t radio, const net_peer_t *peer);
