#include "net_history.h"
#include <string.h>
#include "esp_log.h"
#include "nvs.h"

typedef struct {
    net_peer_t peer;
    char password[65];
} entry_t;
typedef struct {
    unsigned count;
    entry_t entries[NET_HISTORY_LIMIT];
} history_t;

static history_t saved[2];
static history_t next;  // Protected by the radio lock; keep NVS writes off the BLE task's stack.
static nvs_handle_t store;
static const char *const keys[] = {"wifi_v1", "ble_v1"};

void history_open(void)
{
    if (nvs_open("radio_history", NVS_READWRITE, &store) != ESP_OK) {
        ESP_LOGW("history", "Cannot open radio history");
        return;
    }
    for (int r = 0; r < 2; r++) {
        size_t size = sizeof(history_t);
        history_t *h = &saved[r];
        if (nvs_get_blob(store, keys[r], h, &size) != ESP_OK || size != sizeof(*h) ||
            h->count > NET_HISTORY_LIMIT) memset(h, 0, sizeof(*h));
        for (unsigned i = 0; i < h->count; i++) {
            h->entries[i].peer.name[32] = 0;
            h->entries[i].password[64] = 0;
        }
    }
    ESP_LOGI("history", "Loaded %u Wi-Fi, %u BLE", saved[0].count, saved[1].count);
}

static int find(radio_t radio, const net_peer_t *p)
{
    history_t *h = &saved[radio];
    for (unsigned i = 0; i < h->count; ++i) {
        const net_peer_t *q = &h->entries[i].peer;
        if (p->type == q->type && (radio == RADIO_WIFI ? !strcmp(p->name, q->name) :
                                   !memcmp(p->addr, q->addr, 6))) return (int)i;
    }
    return -1;
}

bool history_lookup(radio_t radio, const net_peer_t *p, char *password)
{
    int index = find(radio, p);
    if (index >= 0 && password) strlcpy(password, saved[radio].entries[index].password, 65);
    return index >= 0;
}

int history_list(radio_t radio, net_peer_t *peers)
{
    history_t *h = &saved[radio];
    for (unsigned i = 0; i < h->count; ++i) peers[i] = h->entries[i].peer;
    return (int)h->count;
}

static bool persist(radio_t radio, const history_t *next)
{
    if (!store || nvs_set_blob(store, keys[radio], next, sizeof(*next)) != ESP_OK ||
        nvs_commit(store) != ESP_OK) {
        ESP_LOGW("history", "Could not save radio history");
        return false;
    }
    saved[radio] = *next;
    return true;
}

bool history_save(radio_t radio, const net_peer_t *p, const char *password)
{
    int index = find(radio, p);
    next = saved[radio];
    if (index < 0) {
        if (next.count < NET_HISTORY_LIMIT) ++next.count;
        index = (int)next.count - 1;
    }
    memmove(next.entries + 1, next.entries, index * sizeof(entry_t));
    entry_t *e = &next.entries[0];
    *e = (entry_t){.peer = *p};
    e->peer.rssi = 0;
    if (password) strlcpy(e->password, password, sizeof(e->password));
    bool ok = !memcmp(&next, &saved[radio], sizeof(next)) || persist(radio, &next);
    explicit_bzero(&next, sizeof(next));
    return ok;
}

bool history_forget(radio_t radio, const net_peer_t *p)
{
    int i = find(radio, p);
    if (i < 0) return true;
    next = saved[radio];
    --next.count;
    memmove(next.entries + i, next.entries + i + 1, (next.count - i) * sizeof(entry_t));
    memset(&next.entries[next.count], 0, sizeof(entry_t));
    bool ok = persist(radio, &next);
    explicit_bzero(&next, sizeof(next));
    return ok;
}
