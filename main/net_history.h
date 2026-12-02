#pragma once
#include "connections.h"

// Call under the connections lock after NVS initialization.
void history_open(void);
int history_list(radio_t radio, net_peer_t *peers);
bool history_lookup(radio_t radio, const net_peer_t *peer, char *password);
bool history_save(radio_t radio, const net_peer_t *peer, const char *password);
bool history_forget(radio_t radio, const net_peer_t *peer);
