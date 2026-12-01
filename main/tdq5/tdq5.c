/* Authenticated MIoT login and property framing adapted from SmartLED (see LICENSE). */
#include "tdq5.h"
#include "miot_crypto.h"
#include "miot_spec.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_att.h"
#include "host/ble_gatt.h"
#include "nimble/nimble_port.h"

enum { CHAR_CTRL, CHAR_AUTH, CHAR_CMD, CHAR_DAT, CHAR_MCU };
enum { MIOT_MAX_NOTIFY = 256, AUTH_DMTU_MAX = 242 };
static const char *TAG = "tdq5";
static const uint16_t uuids[] = {0x0010, 0x0016, 0x001a, 0x001b, 0x001c};
struct notification {
    unsigned id;
    uint16_t handle, len;
    uint8_t data[MIOT_MAX_NOTIFY];
};
enum { JOB_LOGIN = TDQ5_ON + 1, JOB_END };
struct job {
    unsigned id;
    int action;
    uint16_t handles[TDQ5_CHANNEL_COUNT];
};
static QueueHandle_t jobs, notifications;
static SemaphoreHandle_t written;
static bool initialized;
static atomic_uint active_id;
/* conn, channels and descriptor lookup are owned by the NimBLE host task. */
static uint16_t conn;
static tdq5_channel_t channels[TDQ5_CHANNEL_COUNT];
static unsigned channel;
static uint16_t cccd;
static struct ble_npl_event send_event;
static struct notification outgoing;
static int send_rc;

/* Only the protocol worker accesses this session. */
static unsigned worker_id;
static uint16_t worker_handles[TDQ5_CHANNEL_COUNT], tid_counter, tx_counter, rx_counter;
static uint8_t session_key[64], auth_dmtu;
static bool rx_counter_seen;
static int write_encrypted_packet(const uint8_t *plain, size_t plain_len);
static int read_data_response(uint16_t expected_tid, uint8_t *plain, size_t capacity, size_t *plain_len);

int tdq5_channel_index(uint16_t uuid)
{
    for (int i = 0; i < TDQ5_CHANNEL_COUNT; ++i) if (uuids[i] == uuid) return i;
    return -1;
}

static bool session_live(void)
{
    return worker_id != 0 && worker_id == atomic_load(&active_id);
}

/* Dispatch writes on the host so a disconnected handle cannot be reused for a different peer. */
static void send_on_host(struct ble_npl_event *event)
{
    send_rc = outgoing.id == atomic_load(&active_id)
                  ? ble_gattc_write_no_rsp_flat(conn, outgoing.handle, outgoing.data, outgoing.len)
                  : BLE_HS_ENOTCONN;
    xSemaphoreGive(written);
}

static int write_no_rsp(uint16_t handle, const uint8_t *data, size_t len)
{
    if (!session_live() || !handle || len > sizeof(outgoing.data)) return -1;
    outgoing.id = worker_id;
    outgoing.handle = handle;
    outgoing.len = len;
    memcpy(outgoing.data, data, len);
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &send_event);
    xSemaphoreTake(written, portMAX_DELAY);
    return send_rc;
}

static int pump_one(uint32_t timeout_ms, struct notification *n)
{
    return xQueueReceive(notifications, n, pdMS_TO_TICKS(timeout_ms)) == pdTRUE &&
           n->id == worker_id && session_live() ? 0 : -1;
}

void tdq5_notify(const struct ble_gap_event *event)
{
    unsigned id = atomic_load(&active_id);
    if (!id || event->notify_rx.conn_handle != conn) return;
    uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
    if (len > MIOT_MAX_NOTIFY) return;
    struct notification n = {.id = id, .len = len, .handle = event->notify_rx.attr_handle};
    if (os_mbuf_copydata(event->notify_rx.om, 0, len, n.data) == 0)
        xQueueSend(notifications, &n, 0);
}

static void find_cccd(unsigned id);

static void discovery_error(unsigned id, int rc)
{
    ESP_LOGW(TAG, "Notification setup failed (%d)", rc);
    net_tdq5_report(id, "Could not prepare TDQ5 notifications. Reconnect to retry.", false);
}

static int subscribed(uint16_t handle, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    unsigned id = (uintptr_t)arg;
    if (id != atomic_load(&active_id)) return 0;
    if (err->status) discovery_error(id, err->status);
    else {
        ++channel;
        find_cccd(id);
    }
    return 0;
}

static int descriptor(uint16_t handle, const struct ble_gatt_error *err, uint16_t value,
                      const struct ble_gatt_dsc *dsc, void *arg)
{
    unsigned id = (uintptr_t)arg;
    if (id != atomic_load(&active_id)) return 0;
    if (!err->status && dsc) {
        if (value == channels[channel].value && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16)
            cccd = dsc->handle;
    } else if (err->status == BLE_HS_EDONE && cccd) {
        const uint8_t enable[] = {1, 0};
        int rc = ble_gattc_write_flat(handle, cccd, enable, sizeof(enable), subscribed, arg);
        if (rc) discovery_error(id, rc);
    } else discovery_error(id, err->status);
    return 0;
}

static void find_cccd(unsigned id)
{
    if (channel == TDQ5_CHANNEL_COUNT) {
        struct job start = {.id = id, .action = JOB_LOGIN};
        for (int i = 0; i < TDQ5_CHANNEL_COUNT; ++i) start.handles[i] = channels[i].value;
        ESP_LOGI(TAG, "Subscribed to all %d TDQ5 notification channels; ATT MTU %u",
                 TDQ5_CHANNEL_COUNT, ble_att_mtu(conn));
        xQueueOverwrite(jobs, &start);
        return;
    }
    cccd = 0;
    int rc = ble_gattc_disc_all_dscs(conn, channels[channel].value, channels[channel].end,
                                    descriptor, (void *)(uintptr_t)id);
    if (rc) discovery_error(id, rc);
}

static int mtu_done(uint16_t handle, const struct ble_gatt_error *err, uint16_t mtu, void *arg)
{
    unsigned id = (uintptr_t)arg;
    if (id == atomic_load(&active_id)) find_cccd(id);
    return 0;
}

void tdq5_begin(unsigned id, uint16_t handle, const tdq5_channel_t found[TDQ5_CHANNEL_COUNT])
{
    if (!initialized) {
        net_tdq5_report(id, "TDQ5 controller unavailable.", false);
        return;
    }
    const uint8_t required = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_WRITE_NO_RSP;
    for (int i = 0; i < TDQ5_CHANNEL_COUNT; ++i) {
        if (!found[i].value || found[i].end <= found[i].value || (found[i].properties & required) != required) {
            net_tdq5_report(id, "TDQ5 login channels do not match this device.", false);
            return;
        }
    }
    conn = handle;
    channel = 0;
    memcpy(channels, found, sizeof(channels));
    atomic_store(&active_id, id);
    xQueueReset(notifications);
    int rc = ble_gattc_exchange_mtu(handle, mtu_done, (void *)(uintptr_t)id);
    if (rc) find_cccd(id);  /* MTU may already have been negotiated. */
}

void tdq5_end(void)
{
    if (atomic_exchange(&active_id, 0)) {
        struct job stop = {.action = JOB_END};
        xQueueOverwrite(jobs, &stop);
    }
}

bool tdq5_request(unsigned id, tdq5_action_t action)
{
    if (!id || atomic_load(&active_id) != id) return false;
    struct job job = {.id = id, .action = action};
    return xQueueSend(jobs, &job, 0) == pdTRUE;
}

static void handle_auth_control(const struct notification *n)
{
    if (n->len < 4 || n->data[0] != 0 || n->data[1] != 0) return;
    const uint8_t kind = n->data[2], ident = n->data[3];
    if (kind == 4 && ident == 0 && n->len >= 6) {
        auth_dmtu = n->data[5] < AUTH_DMTU_MAX ? n->data[5] : AUTH_DMTU_MAX;
        const uint8_t response[] = {0, 0, 5, 0, 6, auth_dmtu};
        write_no_rsp(worker_handles[CHAR_AUTH], response, sizeof(response));
    } else if (kind == 4 && ident == 1) {
        uint8_t size = n->len >= 2 && n->len - 2 == auth_dmtu ? (uint8_t)(n->len - 2) : 18;
        if (size < 3 || size > AUTH_DMTU_MAX) size = 18;
        auth_dmtu = size;
        uint8_t response[MIOT_MAX_NOTIFY];
        response[0] = 0; response[1] = 0; response[2] = 5; response[3] = 1;
        memset(response + 4, size, size - 2);
        write_no_rsp(worker_handles[CHAR_AUTH], response, size + 2);
    } else if (kind == 0) {
        const uint8_t response[] = {0, 0, 1, ident, 1, 0};
        write_no_rsp(worker_handles[CHAR_AUTH], response, sizeof(response));
    }
}

static void pump_background(const struct notification *n)
{
    if (n->handle == worker_handles[CHAR_AUTH]) handle_auth_control(n);
    else if (n->handle == worker_handles[CHAR_DAT] && n->len >= 4 &&
             memcmp(n->data, "\0\0\x02\0", 4) == 0) {
        const uint8_t ack[] = {0, 0, 3, 0};
        write_no_rsp(worker_handles[CHAR_DAT], ack, sizeof(ack));
    }
}

static void pump_for(uint32_t duration_ms)
{
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(duration_ms);
    while (session_live() && (int32_t)(until - xTaskGetTickCount()) > 0) {
        struct notification n;
        uint32_t remaining = (uint32_t)((until - xTaskGetTickCount()) * portTICK_PERIOD_MS);
        if (pump_one(remaining > 50 ? 50 : remaining, &n) == 0) pump_background(&n);
    }
}

static int wait_matching(uint16_t handle, const uint8_t *prefix, size_t prefix_len,
                         uint32_t timeout_ms, struct notification *matched)
{
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (session_live() && (int32_t)(until - xTaskGetTickCount()) > 0) {
        struct notification n;
        uint32_t remaining = (uint32_t)((until - xTaskGetTickCount()) * portTICK_PERIOD_MS);
        if (pump_one(remaining > 100 ? 100 : remaining, &n) != 0) continue;
        if (n.handle == handle && n.len >= prefix_len && memcmp(n.data, prefix, prefix_len) == 0) {
            if (matched != NULL) *matched = n;
            return 0;
        }
        pump_background(&n);
    }
    return -1;
}

static int send_auth_package(uint8_t package_id, const uint8_t *payload, size_t len)
{
    uint16_t mtu = auth_dmtu < 3 ? 18 : auth_dmtu;
    uint16_t count = (uint16_t)((len + mtu - 1) / mtu);
    if (count == 0) count = 1;
    uint8_t header[] = {0, 0, 0, package_id, (uint8_t)count, (uint8_t)(count >> 8)};
    if (write_no_rsp(worker_handles[CHAR_AUTH], header, sizeof(header)) != 0) return -1;
    vTaskDelay(pdMS_TO_TICKS(350));
    for (uint16_t seq = 0; seq < count; ++seq) {
        size_t offset = (size_t)seq * mtu;
        size_t chunk_len = len > offset ? len - offset : 0;
        if (chunk_len > mtu) chunk_len = mtu;
        uint8_t frame[MIOT_MAX_NOTIFY];
        frame[0] = (uint8_t)(seq + 1);
        frame[1] = (uint8_t)((seq + 1) >> 8);
        if (chunk_len) memcpy(frame + 2, payload + offset, chunk_len);
        if (write_no_rsp(worker_handles[CHAR_AUTH], frame, chunk_len + 2) != 0) return -1;
        vTaskDelay(pdMS_TO_TICKS(120));
    }
    return 0;
}

static int wait_device_public(uint8_t public_key[64])
{
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(6000);
    while (session_live() && (int32_t)(until - xTaskGetTickCount()) > 0) {
        struct notification n;
        uint32_t remaining = (uint32_t)((until - xTaskGetTickCount()) * portTICK_PERIOD_MS);
        if (pump_one(remaining > 100 ? 100 : remaining, &n) != 0) continue;
        if (n.handle == worker_handles[CHAR_AUTH] && n.len >= 68 &&
            memcmp(n.data, "\0\0\x02\x03", 4) == 0) {
            memcpy(public_key, n.data + 4, 64);
            return 0;
        }
        pump_background(&n);
    }
    return -1;
}

static int wait_login_success(void)
{
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(6000);
    while (session_live() && (int32_t)(until - xTaskGetTickCount()) > 0) {
        struct notification n;
        uint32_t remaining = (uint32_t)((until - xTaskGetTickCount()) * portTICK_PERIOD_MS);
        if (pump_one(remaining > 100 ? 100 : remaining, &n) != 0) continue;
        if (n.handle == worker_handles[CHAR_CTRL] && n.len >= 1) {
            if (n.data[0] == 0x51) return 0;
            if (n.data[0] == 0x52) return -2;
        }
        pump_background(&n);
    }
    return -1;
}

static int miot_login(const uint8_t ltmk[32])
{
    if (miot_crypto_init() != 0) return -1;
    const uint8_t mcu_packets[][3] = {{0x00, 0, 0}, {0x08, 0x01, 0}, {0x03, 0, 0}};
    const uint8_t mcu_lengths[] = {1, 3, 1};
    for (int i = 0; i < 3; ++i) {
        if (write_no_rsp(worker_handles[CHAR_MCU], mcu_packets[i], mcu_lengths[i]) != 0) return -1;
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    const uint8_t start_mng = 0xa4;
    if (write_no_rsp(worker_handles[CHAR_CTRL], &start_mng, 1) != 0) return -1;
    pump_for(2200);

    const uint8_t request_login[] = {0x50, 0, 0, 0};
    if (write_no_rsp(worker_handles[CHAR_CTRL], request_login, sizeof(request_login)) != 0) return -1;
    vTaskDelay(pdMS_TO_TICKS(200));

    uint8_t host_public[64], device_public[64];
    if (miot_crypto_make_public_key(host_public) != 0) {
        ESP_LOGE(TAG, "cannot create ephemeral ECDH key");
        return -1;
    }
    if (send_auth_package(3, host_public, sizeof(host_public)) != 0) {
        ESP_LOGE(TAG, "cannot send host ECDH key package");
        return -1;
    }
    if (wait_device_public(device_public) != 0) {
        ESP_LOGE(TAG, "timed out waiting for device ECDH key package");
        return -1;
    }
    const uint8_t auth_ack[] = {0, 0, 3, 0};
    write_no_rsp(worker_handles[CHAR_AUTH], auth_ack, sizeof(auth_ack));
    if (miot_crypto_derive_session(device_public, ltmk, session_key) != 0) return -1;
    uint8_t proof[8];
    if (miot_crypto_make_login_proof(session_key, device_public, proof) != 0 ||
        send_auth_package(5, proof, sizeof(proof)) != 0) return -1;
    int rc = wait_login_success();
    memset(host_public, 0, sizeof(host_public));
    memset(device_public, 0, sizeof(device_public));
    memset(proof, 0, sizeof(proof));
    if (rc != 0) return rc;
    /* MIoT BLE v2 requires F0 immediately after login. Use counter 0; later
     * property requests continue from counter 1 with no nonce reuse. */
    tx_counter = 0;
    const uint8_t version_exchange[] = {0x05, 0x20, 0x01, 0x00, 0xf0};
    uint8_t version_reply[32]; size_t version_reply_len = 0;
    if (write_encrypted_packet(version_exchange, sizeof(version_exchange)) != 0 ||
        read_data_response(1, version_reply, sizeof(version_reply), &version_reply_len) != 0 ||
        version_reply_len != 5 || version_reply[2] != 1 || version_reply[3] != 0 ||
        version_reply[4] != 0xf0) {
        ESP_LOGE(TAG, "MIoT protocol version exchange failed");
        return -1;
    }
    ESP_LOGI(TAG, "MIoT BLE login succeeded");
    return 0;
}

static int write_encrypted_packet(const uint8_t *plain, size_t plain_len)
{
    if (tx_counter == UINT16_MAX || plain_len > MIOT_MAX_NOTIFY - 10) return -1;
    const uint8_t ready[] = {0, 0, 1, 1};
    const uint8_t tx_header[] = {0, 0, 0, 0, 1, 0};
    if (write_no_rsp(worker_handles[CHAR_CMD], tx_header, sizeof(tx_header)) != 0 ||
        wait_matching(worker_handles[CHAR_CMD], ready, sizeof(ready), 1800, NULL) != 0) return -1;
    uint8_t frame[MIOT_MAX_NOTIFY];
    frame[0] = 1; frame[1] = 0;
    frame[2] = (uint8_t)tx_counter;
    frame[3] = (uint8_t)(tx_counter >> 8);
    size_t encrypted_len = 0;
    int rc = miot_crypto_encrypt(session_key, tx_counter, 0, plain, plain_len,
                                 frame + 4, sizeof(frame) - 4, &encrypted_len);
    if (rc != 0) return rc;
    ++tx_counter;
    return write_no_rsp(worker_handles[CHAR_CMD], frame, encrypted_len + 4);
}

static int read_data_response(uint16_t expected_tid, uint8_t *plain,
                              size_t capacity, size_t *plain_len)
{
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(5000);
    while (session_live() && (int32_t)(until - xTaskGetTickCount()) > 0) {
        struct notification n;
        uint32_t remaining = (uint32_t)((until - xTaskGetTickCount()) * portTICK_PERIOD_MS);
        if (pump_one(remaining > 100 ? 100 : remaining, &n) != 0) continue;
        if (n.handle == worker_handles[CHAR_DAT] && n.len >= 10 &&
            memcmp(n.data, "\0\0\x02\0", 4) == 0) {
            const uint8_t ack[] = {0, 0, 3, 0};
            write_no_rsp(worker_handles[CHAR_DAT], ack, sizeof(ack));
            uint16_t counter = (uint16_t)n.data[4] | ((uint16_t)n.data[5] << 8);
            size_t decoded_len = 0;
            int rc = miot_crypto_decrypt(session_key, counter, n.data + 6, n.len - 6,
                                         plain, capacity, &decoded_len);
            if (rc != 0 || decoded_len < 5 || (rx_counter_seen && counter <= rx_counter)) continue;
            rx_counter = counter;
            rx_counter_seen = true;
            uint16_t response_tid = (uint16_t)plain[2] | ((uint16_t)plain[3] << 8);
            if (response_tid != expected_tid) continue;
            *plain_len = decoded_len;
            return 0;
        }
        pump_background(&n);
    }
    return -1;
}

static bool get_property_value(const uint8_t *packet, size_t len, uint8_t siid,
                               uint16_t piid, uint16_t *status_out,
                               uint16_t *type_out, uint32_t *value_out)
{
    if (len < 6 || packet[4] != 3 ||
        (((uint16_t)packet[0] | ((uint16_t)packet[1] << 8)) >> 12) != 2 ||
        (((uint16_t)packet[0] | ((uint16_t)packet[1] << 8)) & 0x0fff) != len) return false;
    size_t offset = 6;
    uint8_t count = packet[5];
    for (uint8_t i = 0; i < count; ++i) {
        if (offset + 5 > len) return false;
        uint8_t item_siid = packet[offset++];
        uint16_t item_piid = (uint16_t)packet[offset] | ((uint16_t)packet[offset + 1] << 8);
        offset += 2;
        uint16_t status = (uint16_t)packet[offset] | ((uint16_t)packet[offset + 1] << 8);
        offset += 2;
        uint16_t type_len = 0;
        uint32_t value = 0;
        if (status == 0) {
            if (offset + 2 > len) return false;
            type_len = (uint16_t)packet[offset] | ((uint16_t)packet[offset + 1] << 8);
            offset += 2;
            uint16_t width = type_len & 0x0fff;
            if (width > 4 || (item_siid == siid && item_piid == piid && width != 1) || offset + width > len) return false;
            for (uint16_t b = 0; b < width; ++b) value |= (uint32_t)packet[offset + b] << (8 * b);
            offset += width;
        }
        if (item_siid == siid && item_piid == piid) {
            if (status_out) *status_out = status;
            if (type_out) *type_out = type_len >> 12;
            if (value_out) *value_out = value;
            return true;
        }
    }
    return false;
}

static int read_power(uint32_t *value)
{
    const uint16_t piid = 1;
    uint8_t request[16];
    uint16_t tid = ++tid_counter;
    size_t request_len = miot_build_get_property(request, sizeof(request), tid, 2, piid);
    if (request_len == 0 || write_encrypted_packet(request, request_len) != 0) return -1;
    uint8_t response[MIOT_MAX_NOTIFY]; size_t response_len = 0;
    if (read_data_response(tid, response, sizeof(response), &response_len) != 0) return -1;
    uint16_t status = 0xffff, type = 0;
    if (response_len < 6 || response[4] != 3 ||
        ((uint16_t)response[2] | ((uint16_t)response[3] << 8)) != tid ||
        !get_property_value(response, response_len, 2, piid, &status, &type, value) || status != 0 || type != 0 || *value > 1) return -1;
    return 0;
}

static int set_power(bool on)
{
    uint32_t current;
    if (read_power(&current) != 0 || current > 1) return -1;
    if (current == (uint32_t)on) return 0;
    uint8_t request[20];
    uint16_t tid = ++tid_counter;
    size_t len = miot_build_set_bool(request, sizeof(request), tid, 2, 1, on);
    if (len == 0 || write_encrypted_packet(request, len) != 0) return -1;
    uint8_t response[MIOT_MAX_NOTIFY]; size_t response_len = 0;
    if (read_data_response(tid, response, sizeof(response), &response_len) != 0 ||
        response_len != 11 || response[0] != 11 || response[1] != 0x20 || response[4] != 1 || response[5] != 1 ||
        response[6] != 2 || response[7] != 1 || response[8] != 0 ||
        response[9] != 0 || response[10] != 0) return -1;
    return 0; /* The worker performs the read-back before publishing a state. */
}

static void wipe(void *data, size_t length)
{
    volatile uint8_t *p = data;
    while (length--) *p++ = 0;
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static const char *load_owner_key(uint8_t key[32])
{
    FILE *f = fopen("/sdcard/TDQ5.KEY", "rb");
    if (!f) return "Owner key unavailable. Check SD / TDQ5.KEY.";
    bool valid = true;
    for (unsigned i = 0; i < 32; ++i) {
        int hi = hex_digit(fgetc(f));
        int lo = hex_digit(fgetc(f));
        if (hi < 0 || lo < 0) { valid = false; break; }
        key[i] = (uint8_t)((hi << 4) | lo);
    }
    int c = fgetc(f);
    if (c == '\r') c = fgetc(f);
    if (c == '\n') c = fgetc(f);
    valid = valid && c == EOF && !ferror(f);
    fclose(f);
    return valid ? NULL : "Invalid TDQ5.KEY. Expected 64 hex digits.";
}

static void run_controller(void *arg)
{
    struct job job;
    bool logged_in = false;
    for (;;) {
        if (xQueueReceive(jobs, &job, logged_in ? pdMS_TO_TICKS(100) : portMAX_DELAY) != pdTRUE) {
            struct notification n;
            for (unsigned i = 0; i < 12 && pump_one(0, &n) == 0; ++i) pump_background(&n);
            continue;
        }
        if (job.action == JOB_LOGIN || job.action == JOB_END) {
            logged_in = false;
            wipe(session_key, sizeof(session_key));
            miot_crypto_forget_ephemeral();
            worker_id = job.id;
        }
        if (job.id != worker_id || !session_live()) continue;
        if (job.action == JOB_LOGIN) {
            memcpy(worker_handles, job.handles, sizeof(worker_handles));
            auth_dmtu = 18;
            tid_counter = 1;
            rx_counter_seen = false;
            uint8_t key[32] = {0};
            const char *error = load_owner_key(key);
            if (!error && session_live()) {
                net_tdq5_report(job.id, "Logging in with the device owner key...", false);
                int rc = miot_login(key);
                if (rc) error = rc == -2 ? "Device rejected login. Check owner key." :
                                           "Owner login incomplete. Reconnect to retry.";
            }
            wipe(key, sizeof(key));
            miot_crypto_forget_ephemeral();
            if (error) {
                wipe(session_key, sizeof(session_key));
                net_tdq5_report(job.id, error, false);
                continue;
            }
            logged_in = session_live();
        }
        if (!logged_in || !session_live()) continue;
        if (job.action == TDQ5_ON || job.action == TDQ5_OFF) {
            if (set_power(job.action == TDQ5_ON) != 0) {
                net_tdq5_report(job.id, "Switch result unknown. Tap Read to check.", true);
                continue;
            }
        }
        uint32_t power;
        if (read_power(&power) != 0) {
            net_tdq5_report(job.id, "Logged in. USB state unknown. Tap Read to retry.", true);
        } else if ((job.action == TDQ5_ON && !power) || (job.action == TDQ5_OFF && power)) {
            net_tdq5_report(job.id, power ? "Still ON after OFF request." : "Still OFF after ON request.", true);
        } else {
            net_tdq5_report(job.id, power ? "USB power: ON (read from plug)" : "USB power: OFF (read from plug)", true);
        }
    }
}

bool tdq5_init(void)
{
    jobs = xQueueCreate(1, sizeof(struct job));
    notifications = xQueueCreate(12, sizeof(struct notification));
    written = xSemaphoreCreateBinary();
    if (jobs && notifications && written) {
        ble_npl_event_init(&send_event, send_on_host, NULL);
        initialized = xTaskCreate(run_controller, "tdq5", 8192, NULL, 5, NULL) == pdPASS;
    }
    if (!initialized) {
        if (jobs) vQueueDelete(jobs);
        if (notifications) vQueueDelete(notifications);
        if (written) vSemaphoreDelete(written);
    }
    return initialized;
}

