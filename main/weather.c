#include "weather.h"
#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "cJSON.h"
#include "connections.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "talk.h"
#include "ui_style.h"

typedef struct {
    char query[WEATHER_CITY_BYTES], place[100], time[17];
    double lat, lon, temp;
    int humidity;
    char condition[32];
    time_t fetched;
} observation_t;

static observation_t last;
static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
static unsigned revision, saved_revision, shown_revision;
static atomic_bool busy;
static bool manual_running;
static char page_message[WEATHER_REPORT_BYTES];
static lv_obj_t *page, *field, *keyboard, *summary;
static int64_t next_refresh;

static bool number(cJSON *obj, const char *key, double low, double high, double *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < low || v->valuedouble > high) return false;
    *out = v->valuedouble;
    return true;
}

// The compact forecast contains several days. Decode just the matching UTC
// hour from the bounded prefix, allowing whitespace between JSON tokens.
static cJSON *current_hour(char *data)
{
    char *key = strstr(data, "\"timeseries\"");
    char *p = key ? strchr(key, '[') : NULL;
    if (!p) return NULL;
    time_t now = time(NULL);
    struct tm utc;
    gmtime_r(&now, &utc);
    char wanted[24];
    strftime(wanted, sizeof(wanted), "%Y-%m-%dT%H:00:00Z", &utc);
    do {
        const char *end = NULL;
        cJSON *hour = cJSON_ParseWithOpts(p + 1, &end, false);
        if (!hour) break;
        const char *time = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hour, "time"));
        if (time && !strcmp(time, wanted)) return hour;
        cJSON_Delete(hour);
        while (*end && isspace((unsigned char)*end)) ++end;
        p = (char *)end;
    } while (*p == ',');
    return NULL;
}

static cJSON *fetch(const char *url, bool hourly)
{
    esp_http_client_config_t cfg = {.url = url, .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "ZAFT-display/1.0 (+https://github.com/shengmouren/esp32s3_dispaly)",
        .timeout_ms = 12000, .buffer_size = 1024, .buffer_size_tx = 1024, .disable_auto_redirect = true};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    cJSON *json = NULL;
    char *data = heap_caps_malloc(4097, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (c && data && esp_http_client_open(c, 0) == ESP_OK) {
        int64_t len = esp_http_client_fetch_headers(c);
        int status = esp_http_client_get_status_code(c);
        if (len >= 0 && hourly && status == 200) {
            size_t used = 0;
            while (!json && used < 4096) {
                int n = esp_http_client_read(c, data + used, 1024);
                if (n <= 0) break;
                used += n;
                data[used] = 0;
                json = current_hour(data);
                if (used > 3072) break;
            }
        } else if (len >= 0 && len <= 4096 && status == 200) {
            int n = esp_http_client_read_response(c, data, 4096);
            if (n > 0 && esp_http_client_is_complete_data_received(c)) {
                data[n] = 0;
                json = cJSON_ParseWithOpts(data, NULL, true);
            }
        }
        ESP_LOGI("weather", "HTTPS %d, JSON %d", status, json != NULL);
    }
    if (c) esp_http_client_cleanup(c);
    free(data);
    return json;
}

static const char *locate(observation_t *o)
{
    char name[WEATHER_CITY_BYTES], encoded[3 * WEATHER_CITY_BYTES], url[384];
    strlcpy(name, o->query, sizeof(name));
    size_t len = strlen(name);
    if (len > strlen("市") && !strcmp(name + len - strlen("市"), "市")) name[len - strlen("市")] = 0;
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        if (isalnum(*p) || *p == '-') encoded[used++] = *p;
        else { snprintf(encoded + used, 4, "%%%02X", *p); used += 3; }
    }
    encoded[used] = 0;
    snprintf(url, sizeof(url), "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=1&language=zh", encoded);
    cJSON *root = fetch(url, false);
    if (!root) return "城市查询服务暂时不可用";
    cJSON *r = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "results"), 0);
    const char *city = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r, "name"));
    const char *region = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r, "admin1"));
    if (!region) region = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r, "country"));
    bool ok = city && *city && number(r, "latitude", -90, 90, &o->lat) && number(r, "longitude", -180, 180, &o->lon);
    if (ok && region && strcmp(region, city) && strlen(region) + strlen(city) + 2 < sizeof(o->place))
        snprintf(o->place, sizeof(o->place), "%s %s", region, city);
    else if (ok && strlen(city) < sizeof(o->place)) strlcpy(o->place, city, sizeof(o->place));
    else ok = false;
    cJSON_Delete(root);
    return ok ? NULL : "没有找到这个城市，可以换用城市拼音或英文名";
}

static const char *condition(const char *symbol)
{
    if (!symbol) return "天气类型未知";
    const struct { const char *key, *text; } names[] = {
        {"thunder", "雷暴"}, {"sleet", "雨夹雪"}, {"snowshowers", "阵雪"}, {"snow", "有雪"},
        {"rainshowers", "阵雨"}, {"heavyrain", "大雨"}, {"lightrain", "小雨"}, {"rain", "有雨"},
        {"fog", "雾"}, {"partlycloudy", "多云"}, {"fair", "少云"}, {"cloudy", "阴"}, {"clearsky", "晴"}
    };
    for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); ++i)
        if (strstr(symbol, names[i].key)) return names[i].text;
    return "天气类型未知";
}

static bool forecast(observation_t *o)
{
    char url[180];
    snprintf(url, sizeof(url), "https://api.met.no/weatherapi/locationforecast/2.0/compact?lat=%.4f&lon=%.4f", o->lat, o->lon);
    cJSON *hour = fetch(url, true);
    cJSON *data = cJSON_GetObjectItemCaseSensitive(hour, "data");
    cJSON *instant = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(data, "instant"), "details");
    cJSON *summary = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(data, "next_1_hours"), "summary");
    const char *symbol = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(summary, "symbol_code"));
    const char *stamp = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(hour, "time"));
    double humidity, temp;
    bool ok = stamp && number(instant, "air_temperature", -100, 80, &temp) &&
              number(instant, "relative_humidity", 0, 100, &humidity);
    if (ok) {
        o->temp = temp;
        o->fetched = time(NULL);
        // current_hour matched UTC. Use the record's hour even across a query-time rollover.
        time_t hour_utc = o->fetched - o->fetched % 3600;
        struct tm utc;
        gmtime_r(&hour_utc, &utc);
        if (utc.tm_hour != atoi(stamp + 11)) hour_utc -= 3600;
        time_t china = hour_utc + 8 * 3600;
        gmtime_r(&china, &utc);
        strftime(o->time, sizeof(o->time), "%Y-%m-%d %H:%M", &utc);
        o->humidity = (int)lround(humidity);
        strlcpy(o->condition, condition(symbol), sizeof(o->condition));
    }
    cJSON_Delete(hour);
    return ok;
}

static void describe(const observation_t *o, const char *prefix, char *out)
{
    snprintf(out, WEATHER_REPORT_BYTES, "%s%s，%s，气温 %.1f 摄氏度，湿度 %d%%。北京时间 %s。",
             prefix, o->place, o->condition, o->temp, o->humidity, o->time);
}

void weather_query(const char *city, char report[WEATHER_REPORT_BYTES])
{
    if (atomic_exchange(&busy, true)) { strlcpy(report, "天气正在查询，请稍后再试", WEATHER_REPORT_BYTES); return; }
    portENTER_CRITICAL(&guard);
    observation_t o = last;
    portEXIT_CRITICAL(&guard);
    bool same = !*city || !strcasecmp(city, o.query) || !strcmp(city, o.place);
    const char *err = NULL;
    if (!same) memset(&o, 0, sizeof(o));
    if (!same && strlen(city) >= sizeof(o.query)) err = "城市名太长";
    else if (!same) strlcpy(o.query, city, sizeof(o.query));
    if (!err) {
        if (!o.query[0]) err = "你想查哪个城市的天气？";
        else if (net_wifi_phase() != NET_UP) err = "请连接 Wi-Fi";
        else if (time(NULL) < 1704067200) err = "请等网络时间同步后再试";
    }
    if (!err && !o.place[0]) err = locate(&o);
    time_t age = time(NULL) - o.fetched;
    if (!err && !(same && o.fetched && age >= 0 && age < 1800) && !forecast(&o)) err = "天气服务暂时不可用";
    if (err && same && o.time[0]) {
        char prefix[100];
        snprintf(prefix, sizeof(prefix), "%s。上次记录：", err);
        describe(&o, prefix, report);
    } else if (err) strlcpy(report, err, WEATHER_REPORT_BYTES);
    else {
        describe(&o, "", report);
        portENTER_CRITICAL(&guard);
        if (memcmp(&last, &o, sizeof(o))) { last = o; ++revision; }
        portEXIT_CRITICAL(&guard);
    }
    ESP_LOGI("weather", "Lookup %s", err ? "unavailable" : "complete");
    atomic_store(&busy, false);
}

static void close_page(lv_event_t *event)
{
    lv_obj_delete_async(page);
    page = field = keyboard = summary = NULL;
}

static void query_worker(void *arg)
{
    char result[WEATHER_REPORT_BYTES];
    weather_query(arg, result);
    free(arg);
    lvgl_port_lock(0);
    manual_running = false;
    strlcpy(page_message, result, sizeof(page_message));
    if (page) lv_label_set_text(summary, page_message);
    lvgl_port_unlock();
    vTaskDeleteWithCaps(NULL);
}

static void start_query(const char *city)
{
    if (manual_running || atomic_load(&busy)) return;
    char *copy = strdup(city);
    if (copy && xTaskCreateWithCaps(query_worker, "weather", 8192, copy, 3, NULL,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        manual_running = true;
        lv_label_set_text(summary, "正在查询天气…");
    } else { free(copy); lv_label_set_text(summary, "内存不足，请稍后重试"); }
    next_refresh = esp_timer_get_time() + 30LL * 60 * 1000000;
}

static void search(lv_event_t *event)
{
    lv_obj_set_hidden(keyboard, true);
    lv_obj_clear_state(field, LV_STATE_FOCUSED);
    start_query(lv_textarea_get_text(field));
}

static void edit(lv_event_t *event) { lv_obj_set_hidden(keyboard, false); }
static void hide_keys(lv_event_t *event) { lv_obj_set_hidden(keyboard, true); }
static void voice(lv_event_t *event) { talk_wake(); }

static void tick(lv_timer_t *timer)
{
    portENTER_CRITICAL(&guard);
    observation_t o = last;
    unsigned ver = revision;
    portEXIT_CRITICAL(&guard);
    if (ver != saved_revision) {
        nvs_handle_t h;
        if (nvs_open("weather", NVS_READWRITE, &h) == ESP_OK) {
            if (nvs_set_blob(h, "current_v1", &o, sizeof(o)) == ESP_OK && nvs_commit(h) == ESP_OK) saved_revision = ver;
            nvs_close(h);
        }
    }
    if (ver != shown_revision) {
        describe(&o, "", page_message);
        if (page) lv_label_set_text(summary, page_message);
        shown_revision = ver;
    }
    if (page && o.query[0] && esp_timer_get_time() >= next_refresh && !atomic_load(&busy) &&
        !talk_busy() && net_wifi_phase() == NET_UP && lv_obj_is_hidden(keyboard))
        start_query("");
}

void weather_start(void)
{
    nvs_handle_t h;
    if (nvs_open("weather", NVS_READONLY, &h) == ESP_OK) {
        observation_t o;
        size_t len = sizeof(o);
        if (nvs_get_blob(h, "current_v1", &o, &len) == ESP_OK && len == sizeof(o) &&
            memchr(o.query, 0, sizeof(o.query)) && memchr(o.place, 0, sizeof(o.place)) &&
            memchr(o.condition, 0, sizeof(o.condition)) && o.time[16] == 0 && o.time[0]) {
            last = o;
            describe(&o, "上次记录：", page_message);
            ESP_LOGI("weather", "Restored cached observation");
        }
        nvs_close(h);
    }
    lv_timer_create(tick, 1000, NULL);
}

void weather_open(lv_event_t *event)
{
    if (page) { lv_obj_move_to_index(page, -1); return; }
    page = ui_page(lv_screen_active());
    ui_button_at(page, "返回", 12, 6, 68, 44, false, close_page, NULL);
    ui_label_at(page, "当前天气", 97, 18, 180);
    ui_button_at(page, "语音查询", 350, 6, 118, 44, false, voice, NULL);
    field = lv_textarea_create(page);
    lv_obj_set_pos(field, 12, 60); lv_obj_set_size(field, 330, 46);
    lv_textarea_set_one_line(field, true);
    lv_textarea_set_max_length(field, 60);
    lv_textarea_set_placeholder_text(field, "输入城市拼音或英文名");
    ui_button_at(page, "查天气", 350, 60, 118, 46, true, search, NULL);
    summary = ui_label_at(page, *page_message ? page_message : "输入城市，或点语音查询说“杭州现在天气怎么样”。", 19, 131, 442);
    ui_label_at(page, "天气  MET Norway     地点  Open-Meteo / GeoNames", 19, 279, 450);
    keyboard = lv_keyboard_create(page);
    lv_obj_set_size(keyboard, 480, 196);
    lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(keyboard, LV_FONT_DEFAULT, LV_PART_ITEMS);
    lv_keyboard_set_textarea(keyboard, field);
    lv_obj_set_hidden(keyboard, true);
    lv_obj_add_event_cb(field, edit, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(keyboard, search, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(keyboard, hide_keys, LV_EVENT_CANCEL, NULL);
}

