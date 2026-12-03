#include "yueta.h"
#include <ctype.h>
#include <string.h>
#include "host/ble_hs.h"
#include "host/ble_gatt.h"

// Only the NimBLE host task owns discovery. The callback token identifies this connection.
static unsigned session;
static uint16_t connection, first, last, value, descriptor_end, cccd;

bool yueta_matches(const char *name)
{
    const char prefix[] = "LA_USBA";
    if (strncmp(name, prefix, sizeof(prefix)-1)) return false;
    const char *suffix = name + sizeof(prefix)-1;
    if (strlen(suffix) != 8) return false;
    for (int i = 0; i < 8; ++i) if (!isxdigit((unsigned char)suffix[i])) return false;
    return true;
}

void yueta_end(void) { session = 0; }

static bool current(uint16_t handle, void *arg)
{
    return session && session == (uintptr_t)arg && connection == handle;
}

static int subscribed(uint16_t h, const struct ble_gatt_error *e, struct ble_gatt_attr *attr, void *arg)
{
    if (current(h, arg)) net_yueta_ready(session, e->status ? 0 : value);
    return 0;
}

static int descriptor(uint16_t h, const struct ble_gatt_error *e, uint16_t owner,
                      const struct ble_gatt_dsc *d, void *arg)
{
    if (!current(h,arg)) return 0;
    if (!e->status && d) {
        if (owner == value && ble_uuid_u16(&d->uuid.u) == 0x2902) cccd = d->handle;
        return 0;
    }
    const uint8_t enable[] = {1, 0};
    if (e->status != BLE_HS_EDONE || !cccd ||
        ble_gattc_write_flat(h, cccd, enable, sizeof(enable), subscribed, arg)) net_yueta_ready(session, 0);
    return 0;
}

static int characteristic(uint16_t h, const struct ble_gatt_error *e, const struct ble_gatt_chr *c, void *arg)
{
    if (!current(h,arg)) return 0;
    if (!e->status && c) {
        if (value && c->def_handle > value && c->def_handle <= descriptor_end) descriptor_end = c->def_handle - 1;
        const unsigned required = BLE_GATT_CHR_PROP_WRITE_NO_RSP | BLE_GATT_CHR_PROP_NOTIFY;
        if (ble_uuid_u16(&c->uuid.u) == 0xfff1 && (c->properties & required) == required) value = c->val_handle;
        return 0;
    }
    if (e->status != BLE_HS_EDONE || !value || value >= descriptor_end ||
        ble_gattc_disc_all_dscs(h, value, descriptor_end, descriptor, arg)) net_yueta_ready(session, 0);
    return 0;
}

static int service(uint16_t h, const struct ble_gatt_error *e, const struct ble_gatt_svc *s, void *arg)
{
    if (!current(h,arg)) return 0;
    if (!e->status && s) {
        first = s->start_handle;
        last = descriptor_end = s->end_handle;
        return 0;
    }
    if (e->status != BLE_HS_EDONE || !first ||
        ble_gattc_disc_all_chrs(h, first, last, characteristic, arg)) net_yueta_ready(session, 0);
    return 0;
}

void yueta_start(unsigned link, uint16_t handle)
{
    session = link;
    connection = handle;
    first = last = value = descriptor_end = cccd = 0;
    ble_uuid16_t uuid = BLE_UUID16_INIT(0xfff0);
    if (ble_gattc_disc_svc_by_uuid(handle, &uuid.u, service, (void *)(uintptr_t)link)) net_yueta_ready(link, 0);
}

int yueta_write(uint16_t handle, uint16_t attribute, bool on)
{
    return ble_gattc_write_no_rsp_flat(handle, attribute, on ? "{#1:Y00}" : "{#1:N00}", 8);
}

void yueta_notify(const struct ble_gap_event *event)
{
    const struct os_mbuf *om = event->notify_rx.om;
    if (!session || event->notify_rx.conn_handle != connection || event->notify_rx.attr_handle != value ||
        event->notify_rx.indication || OS_MBUF_PKTLEN(om) != 8) return;
    char frame[8];
    if (os_mbuf_copydata(om, 0, sizeof(frame), frame)) return;
    if (!memcmp(frame, "{$1:Y00}", 8)) net_yueta_ack(session, true);
    else if (!memcmp(frame, "{$1:N00}", 8)) net_yueta_ack(session, false);
}
