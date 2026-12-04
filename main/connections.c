#include "connections.h"
#include "yueta.h"
#include "net_history.h"
#include "tdq5/tdq5.h"
#if __has_include("tdq5/local_address.h")
#include "tdq5/local_address.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gatt.h"
#include "host/util/util.h"

static const char *TAG = "connections";
static SemaphoreHandle_t lock;
static net_view_t views[2];
static char target[2][42];
static net_peer_t joining[2];
static char joining_password[65];
static TaskHandle_t wifi_worker;
static bool wifi_auto = true;
static bool editing_password;
static unsigned next_profile, failed_attempts;
static int64_t retry_at, join_deadline;
static void start_connection(radio_t radio, const net_peer_t *peer, const char *password, bool automatic);

// Called under the radio lock. Manual disconnect retains priority until the next join or boot.
static void retry_later(void)
{
    if (failed_attempts < 5) ++failed_attempts;
    unsigned seconds = 1U << failed_attempts;
    retry_at = esp_timer_get_time() + seconds * 1000000LL;
    ESP_LOGI("reconnect", "Next saved Wi-Fi attempt in %u s", seconds);
}
static uint8_t own_addr_type;
static uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
static TickType_t connected_at;
static bool selected_tdq5;
static bool selected_own;
static unsigned link_id;
static SemaphoreHandle_t power_lock;
static int desired_power = -1;
static bool power_confirmed, power_discovery_done;
static usb_state_t reported_power;
static uint16_t power_attribute;
static tdq5_channel_t plug_channels[TDQ5_CHANNEL_COUNT];
static int previous_channel;
static bool inspecting_services;
enum { TDQ5_PID = 38622, MI_SERVICE = 0xfe95, MESH_PROV = 0x1827, MESH_PROXY = 0x1828 };
static bool has_mi_service, has_proxy, has_provisioning;
static uint16_t mi_start, mi_end;
static unsigned mi_characteristics, public_services;
static bool is_own_plug(uint8_t type, const uint8_t address[6])
{
#ifdef TDQ5_OWN_ADDRESS_LE
    static const uint8_t own_address[6] = TDQ5_OWN_ADDRESS_LE;
    return type == BLE_ADDR_PUBLIC && memcmp(address, own_address, sizeof(own_address)) == 0;
#else
    return false;
#endif
}

static void set_locked(radio_t radio, net_phase_t phase, const char *text)
{
    views[radio].phase = phase;
    strlcpy(views[radio].status, text, sizeof(views[radio].status));
    ++views[radio].revision;
    if (radio == RADIO_WIFI && wifi_worker) xTaskNotifyGive(wifi_worker);
}

static void set_state(radio_t radio, net_phase_t phase, const char *text)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    set_locked(radio, phase, text);
    xSemaphoreGive(lock);
}

void net_snapshot(radio_t radio, net_view_t *out)
{
    if (!lock) {
        memset(out, 0, sizeof(*out));
        strlcpy(out->status, "Starting...", sizeof(out->status));
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = views[radio];
    xSemaphoreGive(lock);
}

static void wifi_scan_done(const wifi_event_sta_scan_done_t *done)
{
    uint16_t count = NET_LIMIT;
    wifi_ap_record_t *records = calloc(count, sizeof(*records));
    if (done->status || !records || esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) {
        free(records);
        esp_wifi_clear_ap_list();
        set_state(RADIO_WIFI, NET_IDLE, "扫描失败，请重试");
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    net_view_t *view = &views[RADIO_WIFI];
    view->count = 0;
    for (int i = 0; i < count; ++i) {
        if (!records[i].ssid[0]) continue;
        net_peer_t *p = &view->peers[view->count++];
        strlcpy(p->name, (const char *)records[i].ssid, sizeof(p->name));
        memcpy(p->addr, records[i].bssid, 6);
        p->type = records[i].authmode;
        p->rssi = records[i].rssi;
    }
    set_locked(RADIO_WIFI, NET_IDLE, view->count ? "点选要连接的网络" : "未发现网络");
    ESP_LOGI(TAG, "Wi-Fi scan: %d visible networks", view->count);
    xSemaphoreGive(lock);
    free(records);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    static bool clock_started;
    char msg[96];
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP && !clock_started) {
        esp_sntp_config_t ntp = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
            2, ESP_SNTP_SERVER_LIST("ntp.aliyun.com", "pool.ntp.org"));
        clock_started = esp_netif_sntp_init(&ntp) == ESP_OK;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        wifi_scan_done(data);
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    net_phase_t phase = views[RADIO_WIFI].phase;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP && (phase == NET_JOIN || phase == NET_UP)) {
        ip_event_got_ip_t *ip = data;
        snprintf(msg, sizeof(msg), "%s  " IPSTR, target[RADIO_WIFI], IP2STR(&ip->ip_info.ip));
        if (phase == NET_JOIN) {
            if (!history_save(RADIO_WIFI, &joining[RADIO_WIFI], joining_password))
                strlcat(msg, " (save failed)", sizeof(msg));
            explicit_bzero(joining_password, sizeof(joining_password));
        }
        wifi_auto = true;
        failed_attempts = next_profile = 0;
        set_locked(RADIO_WIFI, NET_UP, msg);
        ESP_LOGI(TAG, "Wi-Fi acquired an IP address");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED && phase == NET_JOIN) {
        set_locked(RADIO_WIFI, NET_JOIN, "已连上热点，正在获取 IP");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED && phase != NET_SCAN) {
        wifi_event_sta_disconnected_t *lost = data;
        explicit_bzero(joining_password, sizeof(joining_password));
        ESP_LOGI("reconnect", "Wi-Fi disconnected reason %u", lost->reason);
        if (wifi_auto) retry_later();
        snprintf(msg, sizeof(msg), "连接失败（%u），请检查信号和密码", lost->reason);
        set_locked(RADIO_WIFI, NET_IDLE, phase == NET_LEAVE && !wifi_auto ? "已断开" : msg);
    }
    xSemaphoreGive(lock);
}

static esp_err_t wifi_start(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Network stack");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Event loop");
    ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_sta(), ESP_ERR_NO_MEM, TAG, "Station");
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "Wi-Fi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Wi-Fi config");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL), TAG, "Wi-Fi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL), TAG, "IP events");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "Station mode");
    return esp_wifi_start();
}

static bool tdq5_beacon(const uint8_t *data, size_t length, unsigned prefix)
{
    // MiBeacon starts with the service/company ID, frame control, PID, and counter.
    return data && length >= 7 && (data[0] | (data[1] << 8)) == prefix &&
           (data[3] >> 4) != 0 && (data[4] | (data[5] << 8)) == TDQ5_PID;
}

static void seen_ble(const struct ble_gap_disc_desc *disc)
{
    bool connectable = disc->event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                       disc->event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND;
    struct ble_hs_adv_fields fields = {0};
    int rc = ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data);
    bool own_plug = is_own_plug(disc->addr.type, disc->addr.val);
    bool tdq5 = own_plug || (rc == 0 &&
        (tdq5_beacon(fields.svc_data_uuid16, fields.svc_data_uuid16_len, MI_SERVICE) ||
         tdq5_beacon(fields.mfg_data, fields.mfg_data_len, 0x038f)));
    if (!connectable && !tdq5 && disc->event_type != BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    net_view_t *v = &views[RADIO_BLE];
    if (v->phase == NET_SCAN) {
        int i = 0;
        for (; i < v->count; ++i) {
            if (v->peers[i].type == disc->addr.type && !memcmp(v->peers[i].addr, disc->addr.val, 6)) break;
        }
        if (i == v->count && (connectable || tdq5)) {
            if (i == NET_LIMIT && tdq5) {
                // Keep an identified plug visible even in a crowded scan.
                while (i > 0 && v->peers[i - 1].tdq5) --i;
                i = i ? i - 1 : NET_LIMIT;
            }
            if (i == NET_LIMIT) { xSemaphoreGive(lock); return; }
            if (i == v->count) ++v->count;
            net_peer_t *p = &v->peers[i];
            memset(p, 0, sizeof(*p));
            p->type = disc->addr.type;
            memcpy(p->addr, disc->addr.val, 6);
        }
        if (i < v->count) {
            net_peer_t *p = &v->peers[i];
            p->rssi = disc->rssi;
            p->connectable |= connectable;
            p->tdq5 |= tdq5;
            if (p->tdq5) {
                strlcpy(p->name, own_plug ? "My USB switch (TDQ5)" : "Baijiang USB TDQ5", sizeof(p->name));
            } else if (!rc && fields.name_len && fields.name) {
                size_t n = fields.name_len < sizeof(p->name) ? fields.name_len : sizeof(p->name) - 1;
                memcpy(p->name, fields.name, n);
                p->name[n] = 0;
            }
        }
    }
    xSemaphoreGive(lock);
}

static int plug_characteristic(uint16_t handle, const struct ble_gatt_error *error,
                               const struct ble_gatt_chr *chr, void *arg)
{
    unsigned start_id = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (conn_handle == handle && inspecting_services && views[RADIO_BLE].phase == NET_UP) {
        if (!error->status && chr) {
            char uuid[BLE_UUID_STR_LEN];
            ++mi_characteristics;
            if (selected_own) {
                if (previous_channel >= 0) plug_channels[previous_channel].end = chr->def_handle - 1;
                previous_channel = tdq5_channel_index(ble_uuid_u16(&chr->uuid.u));
                if (previous_channel >= 0) {
                    plug_channels[previous_channel] = (tdq5_channel_t){
                        .value = chr->val_handle, .end = mi_end, .properties = chr->properties
                    };
                }
            }
            ESP_LOGI(TAG, "TDQ5 FE95 characteristic %s properties=0x%02x",
                     ble_uuid_to_str(&chr->uuid.u, uuid), chr->properties);
        } else if (error->status) {
            inspecting_services = false;
            char msg[96];
            if (error->status == BLE_HS_EDONE) {
                if (selected_own) {
                    views[RADIO_BLE].plug_session = true;
                    start_id = link_id;
                }
                snprintf(msg, sizeof(msg), "FE95: %u characteristics.%s", mi_characteristics,
                         start_id ? " Preparing notifications..." : "");
            } else {
                snprintf(msg, sizeof(msg), "FE95 discovery incomplete (%d), %u seen.", error->status, mi_characteristics);
            }
            ESP_LOGI(TAG, "%s", msg);
            set_locked(RADIO_BLE, NET_UP, msg);
        }
    }
    xSemaphoreGive(lock);
    if (start_id) tdq5_begin(start_id, handle, plug_channels);
    return 0;
}

static int plug_service(uint16_t handle, const struct ble_gatt_error *error,
                        const struct ble_gatt_svc *service, void *arg)
{
    uint16_t start = 0, end = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (conn_handle == handle && views[RADIO_BLE].phase == NET_UP && inspecting_services) {
        if (!error->status && service) {
            uint16_t uuid = ble_uuid_u16(&service->uuid.u);
            char id[BLE_UUID_STR_LEN];
            ++public_services;
            ESP_LOGI(TAG, "Public GATT service %s", ble_uuid_to_str(&service->uuid.u, id));
            has_mi_service |= uuid == MI_SERVICE;
            if (selected_tdq5 && uuid == MI_SERVICE) {
                mi_start = service->start_handle;
                mi_end = service->end_handle;
            }
            has_proxy |= uuid == MESH_PROXY;
            has_provisioning |= uuid == MESH_PROV;
        } else if (error->status == BLE_HS_EDONE) {
            ESP_LOGI(TAG, "Selected BLE peer: Mi=%d proxy=%d provisioning=%d", has_mi_service, has_proxy, has_provisioning);
            start = mi_start;
            end = mi_end;
            char summary[64];
            snprintf(summary, sizeof(summary), "已连接，发现 %u 个 GATT 服务", public_services);
            const char *info = start ? "Reading FE95 characteristics..." :
                               has_mi_service ? "Mi service present" :
                               has_proxy ? "Mesh proxy present; authorized network needed" :
                               has_provisioning ? "Mesh provisioning service present" : summary;
            set_locked(RADIO_BLE, NET_UP, info);
        } else {
            set_locked(RADIO_BLE, NET_UP, "已连接，服务查询失败");
        }
    }
    if (error->status && conn_handle == handle && !start) inspecting_services = false;
    xSemaphoreGive(lock);
    if (start) {
        int rc = ble_gattc_disc_all_chrs(handle, start, end, plug_characteristic, NULL);
        if (rc) {
            struct ble_gatt_error failure = {.status = rc};
            plug_characteristic(handle, &failure, NULL, NULL);
        }
    }
    return 0;
}

void net_inspect_ble_services(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    uint16_t handle = conn_handle;
    if (views[RADIO_BLE].phase != NET_UP || handle == BLE_HS_CONN_HANDLE_NONE || inspecting_services ||
        (views[RADIO_BLE].plug_session || views[RADIO_BLE].yueta_session)) {
        xSemaphoreGive(lock);
        return;
    }
    inspecting_services = true;
    has_mi_service = has_proxy = has_provisioning = false;
    mi_start = mi_end = 0;
    mi_characteristics = public_services = 0;
    previous_channel = -1;
    memset(plug_channels, 0, sizeof(plug_channels));
    set_locked(RADIO_BLE, NET_UP, "正在查询蓝牙服务…");
    xSemaphoreGive(lock);
    int rc = ble_gattc_disc_all_svcs(handle, plug_service, NULL);
    if (rc) {
        struct ble_gatt_error error = {.status = rc};
        plug_service(handle, &error, NULL, NULL);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_NOTIFY_RX) {
        yueta_notify(event);
        tdq5_notify(event);
        return 0;
    }
    if (event->type == BLE_GAP_EVENT_DISC) {
        seen_ble(&event->disc);
        return 0;
    }
    uint16_t cancel = BLE_HS_CONN_HANDLE_NONE;
    bool inspect = false;
    unsigned start_yueta = 0;
    char msg[96];
    xSemaphoreTake(lock, portMAX_DELAY);
    net_view_t *v = &views[RADIO_BLE];
    switch (event->type) {
    case BLE_GAP_EVENT_DISC_COMPLETE:
        if (v->phase == NET_SCAN) {
            set_locked(RADIO_BLE, NET_IDLE, v->count ? "点选要连接的蓝牙设备" : "未发现可连接的蓝牙设备");
            int plugs = 0;
            for (int i = 0; i < v->count; ++i) {
                plugs += v->peers[i].tdq5;
                if (i && is_own_plug(v->peers[i].type, v->peers[i].addr)) {
                    net_peer_t first = v->peers[0];
                    v->peers[0] = v->peers[i];
                    v->peers[i] = first;
                }
            }
            ESP_LOGI(TAG, "BLE scan: %d devices, %d TDQ5 matches", v->count, plugs);
        }
        break;
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            conn_handle = event->connect.conn_handle;
            if (++link_id == 0) ++link_id;
            connected_at = xTaskGetTickCount();
            ESP_LOGI(TAG, "BLE link established: %s", target[RADIO_BLE]);
            if (v->phase == NET_LEAVE) cancel = conn_handle;
            else {
                snprintf(msg, sizeof(msg), "已连接：%s", target[RADIO_BLE]);
                if (!history_save(RADIO_BLE, &joining[RADIO_BLE], NULL))
                    strlcat(msg, " (save failed)", sizeof(msg));
                set_locked(RADIO_BLE, NET_UP, msg);
                inspect = selected_tdq5;
                if (yueta_matches(joining[RADIO_BLE].name)) {
                    reported_power = USB_UNKNOWN;
                    power_discovery_done = false;
                    start_yueta = link_id;
                    v->yueta_session = true;
                    set_locked(RADIO_BLE, NET_UP, "正在连接粤塔开关…");
                }
            }
        } else {
            snprintf(msg, sizeof(msg), "连接结束（%d）", event->connect.status);
            ESP_LOGW(TAG, "%s", msg);
            set_locked(RADIO_BLE, NET_IDLE, msg);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT: {
        int reason = event->disconnect.reason;
        unsigned long ms = pdTICKS_TO_MS(xTaskGetTickCount() - connected_at);
        const char *source = reason == BLE_HS_HCI_ERR(0x13) ? "Peer ended link" :
                             reason == BLE_HS_HCI_ERR(0x08) ? "Link timed out" : "Link ended";
        bool hci = reason >= BLE_HS_ERR_HCI_BASE && reason < BLE_HS_ERR_HCI_BASE + 256;
        snprintf(msg, sizeof(msg), "%s after %lu.%lu s (%s 0x%02x)", source, ms / 1000, (ms / 100) % 10,
                 hci ? "HCI" : "NimBLE", hci ? reason - BLE_HS_ERR_HCI_BASE : reason);
        ESP_LOGI(TAG, "%s; local request=%d", msg, v->phase == NET_LEAVE);
        conn_handle = BLE_HS_CONN_HANDLE_NONE;
        yueta_end();
        v->yueta_session = v->yueta_ready = v->yueta_busy = false;
        power_attribute = 0;
        tdq5_end();
        v->plug_session = v->plug_controls = false;
        inspecting_services = false;
        set_locked(RADIO_BLE, NET_IDLE, v->phase == NET_LEAVE ? "已断开" : msg);
        break;
    }
    default: break;
    }
    xSemaphoreGive(lock);
    if (start_yueta) yueta_start(start_yueta, event->connect.conn_handle);
    if (inspect) net_inspect_ble_services();
    if (cancel != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(cancel, BLE_ERR_REM_USER_CONN_TERM);
    return 0;
}

static void ble_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (!rc) rc = ble_hs_id_infer_auto(0, &own_addr_type);
    set_state(RADIO_BLE, rc ? NET_OFF : NET_IDLE, rc ? "蓝牙地址不可用" : "可扫描附近设备");
    if (!rc) net_scan(RADIO_BLE);
}

static void ble_reset(int reason)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    conn_handle = BLE_HS_CONN_HANDLE_NONE;
    yueta_end();
    views[RADIO_BLE].yueta_session = views[RADIO_BLE].yueta_ready = views[RADIO_BLE].yueta_busy = false;
    power_attribute = 0;
    tdq5_end();
    views[RADIO_BLE].plug_session = views[RADIO_BLE].plug_controls = false;
    inspecting_services = false;
    set_locked(RADIO_BLE, NET_OFF, "蓝牙重启中…");
    xSemaphoreGive(lock);
}

static void ble_host(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void reconnect_saved(void *arg)
{
    net_peer_t saved[NET_HISTORY_LIMIT];
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        int choice = -1;
        bool expired = false;
        xSemaphoreTake(lock, portMAX_DELAY);
        net_phase_t phase = views[RADIO_WIFI].phase;
        if (wifi_auto && phase == NET_JOIN) {
            int64_t delay_us = join_deadline - esp_timer_get_time();
            if (delay_us > 0) wait = pdMS_TO_TICKS((uint32_t)(delay_us / 1000)) + 1;
            else {
                set_locked(RADIO_WIFI, NET_LEAVE, "自动连接超时，正在重试…");
                expired = true;
            }
        } else if (wifi_auto && !editing_password && phase == NET_IDLE) {
            int count = history_list(RADIO_WIFI, saved);
            if (count > 0) {
                int64_t delay_us = retry_at - esp_timer_get_time();
                if (delay_us <= 0) choice = next_profile % count;
                else wait = pdMS_TO_TICKS((uint32_t)(delay_us / 1000)) + 1;
            }
        }
        xSemaphoreGive(lock);
        if (expired) {
            ESP_LOGW("reconnect", "Saved Wi-Fi did not obtain an IP within 30 s");
            if (esp_wifi_disconnect() != ESP_OK) {
                xSemaphoreTake(lock, portMAX_DELAY);
                if (views[RADIO_WIFI].phase == NET_LEAVE && wifi_auto) {
                    retry_later();
                    set_locked(RADIO_WIFI, NET_IDLE, "等待重新连接 Wi-Fi");
                }
                xSemaphoreGive(lock);
            }
            continue;
        }
        if (choice >= 0) {
            start_connection(RADIO_WIFI, &saved[choice], NULL, true);
            continue;
        }
        ulTaskNotifyTake(pdTRUE, wait);
    }
}

void connections_start(void)
{
    lock = xSemaphoreCreateMutex();
    if (!lock) return;
    if (nvs_flash_init() != ESP_OK) {
        set_state(RADIO_WIFI, NET_OFF, "设置存储不可用");
        set_state(RADIO_BLE, NET_OFF, "设置存储不可用");
        return;
    }
    history_open();
    power_lock = xSemaphoreCreateMutex();
    esp_err_t err = wifi_start();
    set_state(RADIO_WIFI, err ? NET_OFF : NET_IDLE, err ? esp_err_to_name(err) : "可扫描附近设备");
    if (!err) {
        net_peer_t saved[NET_HISTORY_LIMIT];
        if (!history_list(RADIO_WIFI, saved)) net_scan(RADIO_WIFI);
        if (xTaskCreate(reconnect_saved, "wifi_rejoin", 4096, NULL, 4, &wifi_worker) != pdPASS)
            ESP_LOGE("reconnect", "Cannot start saved Wi-Fi worker");
    }
    set_state(RADIO_BLE, NET_OFF, "正在启动蓝牙…");
    if (nimble_port_init() != ESP_OK) {
        set_state(RADIO_BLE, NET_OFF, "蓝牙初始化失败");
        return;
    }
    ble_hs_cfg.reset_cb = ble_reset;
    if (!tdq5_init()) ESP_LOGE(TAG, "TDQ5 controller initialization failed");
    ble_hs_cfg.sync_cb = ble_sync;
    nimble_port_freertos_init(ble_host);
}

void net_scan(radio_t radio)
{
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (views[radio].phase != NET_IDLE) { xSemaphoreGive(lock); return; }
    if (radio == RADIO_WIFI) retry_at = esp_timer_get_time() + 15000000;
    views[radio].count = 0;
    set_locked(radio, NET_SCAN, "正在扫描…");
    xSemaphoreGive(lock);
    int rc;
    if (radio == RADIO_WIFI) rc = esp_wifi_scan_start(NULL, false);
    else {
        struct ble_gap_disc_params scan = {.passive = 0, .filter_duplicates = 1};
        rc = ble_gap_disc(own_addr_type, 5000, &scan, gap_event, NULL);
    }
    if (rc) set_state(radio, NET_IDLE, "扫描失败，请重试");
}

bool wifi_personal(const net_peer_t *p)
{
    return p->type == WIFI_AUTH_WPA_PSK || p->type == WIFI_AUTH_WPA2_PSK ||
           p->type == WIFI_AUTH_WPA_WPA2_PSK || p->type == WIFI_AUTH_WPA3_PSK ||
           p->type == WIFI_AUTH_WPA2_WPA3_PSK;
}

static void start_connection(radio_t radio, const net_peer_t *p, const char *password, bool automatic)
{
    if (radio == RADIO_BLE && !p->connectable) return;
    wifi_config_t cfg = {0};
    xSemaphoreTake(lock, portMAX_DELAY);
    if (views[radio].phase != NET_IDLE) { xSemaphoreGive(lock); return; }
    if (automatic && (!wifi_auto || editing_password || retry_at > esp_timer_get_time())) {
        xSemaphoreGive(lock);
        return;
    }
    joining[radio] = *p;
    if (radio == RADIO_WIFI) {
        if (password) strlcpy(joining_password, password, sizeof(joining_password));
        else if (!history_lookup(radio, p, joining_password)) { xSemaphoreGive(lock); return; }
        memcpy(cfg.sta.password, joining_password, strnlen(joining_password, sizeof(cfg.sta.password)));
        wifi_auto = automatic;
        if (automatic) {
            ++next_profile;
            join_deadline = esp_timer_get_time() + 30000000;
            ESP_LOGI("reconnect", "Joining saved Wi-Fi");
        }
    }
    if (radio == RADIO_BLE) {
        selected_tdq5 = p->tdq5;
        selected_own = is_own_plug(p->type, p->addr);
    }
    strlcpy(target[radio], p->name[0] ? p->name : "BLE device", sizeof(target[radio]));
    set_locked(radio, NET_JOIN, automatic ? "正在连接已保存的 Wi-Fi…" : "正在连接…");
    int rc;
    if (radio == RADIO_WIFI) {
        memcpy(cfg.sta.ssid, p->name, strnlen(p->name, sizeof(cfg.sta.ssid)));
        memcpy(cfg.sta.bssid, p->addr, 6);
        cfg.sta.bssid_set = password != NULL;
        cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        cfg.sta.failure_retry_cnt = 1;
        cfg.sta.threshold.authmode = p->type;
        // A saved transition-mode network may advertise either member of the pair.
        if (!password && p->type == WIFI_AUTH_WPA2_WPA3_PSK) cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        if (!password && p->type == WIFI_AUTH_WPA_WPA2_PSK) cfg.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
        cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        cfg.sta.pmf_cfg.capable = true;
        rc = esp_wifi_set_config(WIFI_IF_STA, &cfg);
        explicit_bzero(&cfg, sizeof(cfg));
        if (!rc) rc = esp_wifi_connect();
    } else {
        ble_addr_t addr = {.type = p->type};
        memcpy(addr.val, p->addr, 6);
        xSemaphoreGive(lock);
        rc = ble_gap_connect(own_addr_type, &addr, 15000, NULL, gap_event, NULL);
        if (!rc) return;
        xSemaphoreTake(lock, portMAX_DELAY);
    }
    if (rc) {
        char msg[72];
        snprintf(msg, sizeof(msg), "连接失败（%d）", rc);
        if (radio == RADIO_WIFI && wifi_auto) retry_later();
        set_locked(radio, NET_IDLE, msg);
    }
    xSemaphoreGive(lock);
}

void net_connect(radio_t radio, const net_peer_t *p, const char *password)
{
    start_connection(radio, p, password, false);
}

void net_wifi_editing(bool editing)
{
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    editing_password = editing;
    if (wifi_worker) xTaskNotifyGive(wifi_worker);
    xSemaphoreGive(lock);
}

net_phase_t net_wifi_phase(void)
{
    if (!lock) return NET_OFF;
    xSemaphoreTake(lock, portMAX_DELAY);
    net_phase_t phase = views[RADIO_WIFI].phase;
    xSemaphoreGive(lock);
    return phase;
}

int net_saved(radio_t radio, net_peer_t peers[NET_HISTORY_LIMIT])
{
    if (!lock) return 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    int count = history_list(radio, peers);
    xSemaphoreGive(lock);
    return count;
}

bool net_known(radio_t radio, const net_peer_t *peer)
{
    if (!lock) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool found = history_lookup(radio, peer, NULL);
    xSemaphoreGive(lock);
    return found;
}

bool net_forget(radio_t radio, const net_peer_t *peer)
{
    if (!lock) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = history_forget(radio, peer);
    ++views[radio].revision;
    xSemaphoreGive(lock);
    return ok;
}

void net_disconnect(radio_t radio)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    net_phase_t prev = views[radio].phase;
    if (prev != NET_UP && prev != NET_JOIN) { xSemaphoreGive(lock); return; }
    uint16_t handle = conn_handle;
    if (radio == RADIO_WIFI) wifi_auto = false;
    set_locked(radio, NET_LEAVE, "正在断开…");
    xSemaphoreGive(lock);
    int rc;
    if (radio == RADIO_WIFI) rc = esp_wifi_disconnect();
    else if (handle == BLE_HS_CONN_HANDLE_NONE) rc = ble_gap_conn_cancel();
    else rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    if (rc) {
        xSemaphoreTake(lock, portMAX_DELAY);
        if (views[radio].phase == NET_LEAVE) set_locked(radio, prev, "断开失败，请重试");
        xSemaphoreGive(lock);
    }
}

void net_tdq5_report(unsigned id, const char *status, bool controls_enabled)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    net_view_t *v = &views[RADIO_BLE];
    if (id == link_id && v->plug_session && v->phase == NET_UP) {
        v->plug_controls = controls_enabled;
        set_locked(RADIO_BLE, NET_UP, status);
        ESP_LOGI(TAG, "TDQ5: %s", status);
    }
    xSemaphoreGive(lock);
}

void net_plug_control(int action)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    net_view_t *v = &views[RADIO_BLE];
    if (v->phase == NET_UP && v->plug_controls &&
        (action == TDQ5_READ || action == TDQ5_OFF || action == TDQ5_ON) && tdq5_request(link_id, action)) {
        v->plug_controls = false;
        set_locked(RADIO_BLE, NET_UP, action == TDQ5_READ ? "正在读取 USB 开关…" : "正在切换 USB 开关…");
    }
    xSemaphoreGive(lock);
}

void net_yueta_ready(unsigned id, uint16_t value)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    net_view_t *v = &views[RADIO_BLE];
    if (v->phase == NET_UP && v->yueta_session && link_id == id) {
        power_discovery_done = true;
        power_attribute = value;
        v->yueta_ready = value != 0;
        set_locked(RADIO_BLE, NET_UP, value ? "粤塔 USB 开关已连接" : "粤塔通知订阅失败，请重新连接");
    }
    xSemaphoreGive(lock);
}

void net_yueta_ack(unsigned id, bool on)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    net_view_t *v = &views[RADIO_BLE];
    if (v->phase == NET_UP && v->yueta_session && link_id == id) {
        usb_state_t state = on ? USB_ON : USB_OFF;
        if (state != reported_power) {
            reported_power = state;
            ++v->revision;
        }
        if (v->yueta_busy && desired_power == (int)on) {
            power_confirmed = true;
            ESP_LOGI(TAG, "Yueta USB confirmed %s", on ? "ON" : "OFF");
        }
    }
    xSemaphoreGive(lock);
}

// Return a stable peer identity. Only an explicitly connected or uniquely saved Yueta is eligible.
static const char *power_target(net_peer_t *peer, bool *connect)
{
    net_view_t *v = &views[RADIO_BLE];
    if (v->phase == NET_UP || v->phase == NET_JOIN) {
        *peer = joining[RADIO_BLE];
        return yueta_matches(peer->name) ? NULL : "蓝牙正在连接其他设备，请先断开";
    }
    if (v->phase != NET_IDLE) return "蓝牙正在忙，请稍后重试";
    net_peer_t saved[NET_HISTORY_LIMIT];
    int found = 0, n = history_list(RADIO_BLE, saved);
    for (int i = 0; i < n; ++i) {
        if (yueta_matches(saved[i].name)) { *peer = saved[i]; ++found; }
    }
    *connect = found == 1;
    return *connect ? NULL : found ? "有多个粤塔开关，请先在蓝牙页选一个" : "请先在蓝牙页连接一次粤塔开关";
}

void net_yueta_status(yueta_status_t *status)
{
    *status = (yueta_status_t){0};
    if (!lock) {
        strlcpy(status->hint, "蓝牙尚未就绪", sizeof(status->hint));
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    const net_view_t *v = &views[RADIO_BLE];
    net_peer_t peer = {0};
    bool reconnect = false;
    const char *hint = power_target(&peer, &reconnect);
    status->revision = v->revision;
    if (!hint) {
        strlcpy(status->device, peer.name, sizeof(status->device));
        status->can_control = reconnect || (v->yueta_ready && !v->yueta_busy);
        if (v->phase == NET_UP && v->yueta_ready) status->power = reported_power;
        if (reconnect) hint = "已保存 · 点开灯或关灯时自动连接";
        else if (v->yueta_ready && !v->yueta_busy) hint = "蓝牙已连接";
        else hint = v->status;
    }
    strlcpy(status->hint, hint, sizeof(status->hint));
    xSemaphoreGive(lock);
}

bool net_yueta_power(bool on, char *result, size_t size)
{
    if (!power_lock || !xSemaphoreTake(power_lock, 0)) {
        strlcpy(result, "蓝牙控制未就绪或正在执行，请稍后重试", size);
        return false;
    }
    net_view_t *v = &views[RADIO_BLE];
    net_peer_t peer = {0};
    bool connect = false, confirmed = false;
    xSemaphoreTake(lock, portMAX_DELAY);
    const char *message = power_target(&peer, &connect);
    xSemaphoreGive(lock);
    if (message) goto done;
    if (connect) net_connect(RADIO_BLE, &peer, NULL);
    int64_t deadline = esp_timer_get_time() + 18000000;
    unsigned id = 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    while (!memcmp(peer.addr, joining[RADIO_BLE].addr, 6) && peer.type == joining[RADIO_BLE].type &&
           (v->phase == NET_JOIN || (v->phase == NET_UP && v->yueta_session && !power_discovery_done)) &&
           esp_timer_get_time() < deadline) {
        xSemaphoreGive(lock);
        vTaskDelay(pdMS_TO_TICKS(60));
        xSemaphoreTake(lock, portMAX_DELAY);
    }
    if (v->phase != NET_UP || !v->yueta_ready || memcmp(peer.addr, joining[RADIO_BLE].addr, 6) ||
        peer.type != joining[RADIO_BLE].type) {
        message = v->phase == NET_UP && v->yueta_session && !v->yueta_ready ?
                  "粤塔开关通道未就绪，请在蓝牙页重新连接" : "未连上粤塔开关，请检查供电并断开手机连接";
    } else {
        id = link_id;
        v->yueta_busy = true;
        reported_power = USB_UNKNOWN;
        power_confirmed = false;
        desired_power = on;
        set_locked(RADIO_BLE, NET_UP, "正在等待粤塔开关确认…");
        int rc = yueta_write(conn_handle, power_attribute, on);
        deadline = esp_timer_get_time() + 2500000;
        while (!rc && link_id == id && v->phase == NET_UP && !power_confirmed && esp_timer_get_time() < deadline) {
            xSemaphoreGive(lock);
            vTaskDelay(pdMS_TO_TICKS(25));
            xSemaphoreTake(lock, portMAX_DELAY);
        }
        confirmed = power_confirmed && link_id == id && !rc;
        message = confirmed ? (on ? "粤塔 USB 灯已开启" : "粤塔 USB 灯已关闭") :
                  "粤塔开关未确认，供电状态未知";
        if (link_id == id && v->phase == NET_UP) {
            if (!power_confirmed || rc) reported_power = USB_UNKNOWN;
            v->yueta_busy = false;
            set_locked(RADIO_BLE, NET_UP, message);
            // A late acknowledgement must never confirm a future command on this link.
            if (!power_confirmed && !rc) {
                v->yueta_ready = false;
                ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
        }
        desired_power = -1;
    }
    xSemaphoreGive(lock);
done:
    strlcpy(result, message, size);
    xSemaphoreGive(power_lock);
    return confirmed;
}
