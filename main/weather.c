#include "weather.h"
#include "weather_cards.h"
#include "weather_places.h"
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
    weather_day_t days[7];
} observation_t;

static observation_t last;
static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
static unsigned revision, saved_revision, shown_revision;
static atomic_bool busy;
static bool manual_running;
static char page_message[WEATHER_REPORT_BYTES];
static lv_obj_t *page, *editor, *field, *summary, *headline, *detail;
static weather_card_t cards[7];
static int selected = -1;
static int64_t next_refresh;

static bool number(cJSON *obj, const char *key, double low, double high, double *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble < low || v->valuedouble > high) return false;
    *out = v->valuedouble;
    return true;
}

static esp_http_client_handle_t client(const char *url)
{
    esp_http_client_config_t cfg = {.url = url, .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "ZAFT-display/1.1 (+https://github.com/shengmouren/esp32s3_dispaly)",
        .timeout_ms = 25000, .buffer_size = 2048, .buffer_size_tx = 1024, .disable_auto_redirect = true};
    return esp_http_client_init(&cfg);
}

static cJSON *fetch_place(const char *url)
{
    esp_http_client_handle_t c = client(url);
    char *data = heap_caps_malloc(4097, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    cJSON *result = NULL;
    if (c && data && esp_http_client_open(c, 0) == ESP_OK && esp_http_client_fetch_headers(c) >= 0 &&
        esp_http_client_get_status_code(c) == 200) {
        int n = esp_http_client_read_response(c, data, 4096);
        if (n > 0 && esp_http_client_is_complete_data_received(c)) {
            data[n] = 0;
            result = cJSON_ParseWithOpts(data,NULL,true);
        }
    }
    if (c) esp_http_client_cleanup(c);
    free(data);
    return result;
}

static const char *locate(observation_t *o)
{
    char name[WEATHER_CITY_BYTES], encoded[3 * WEATHER_CITY_BYTES], url[384];
    strlcpy(name, o->query, sizeof(name));
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        if (isalnum(*p) || *p == '-') encoded[used++] = *p;
        else { snprintf(encoded + used, 4, "%%%02X", *p); used += 3; }
    }
    encoded[used] = 0;
    snprintf(url, sizeof(url), "https://geocoding-api.open-meteo.com/v1/search?name=%s&count=1&language=zh", encoded);
    cJSON *root = fetch_place(url);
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

static sky_t sky_type(const char *s)
{
    if (!s) return SKY_UNKNOWN;
    if (strstr(s,"thunder")) return SKY_STORM;
    if (strstr(s,"snow") || strstr(s,"sleet")) return SKY_SNOW;
    if (strstr(s,"rain")) return SKY_RAIN;
    if (strstr(s,"fog")) return SKY_FOG;
    if (strstr(s,"partlycloudy") || strstr(s,"fair")) return SKY_FAIR;
    if (strstr(s,"cloudy")) return SKY_CLOUD;
    return strstr(s,"clearsky") ? SKY_CLEAR : SKY_UNKNOWN;
}

// Walk ordered ISO hours with a UTC cursor. Beijing midnight defines the card boundaries.
typedef struct {
    time_t first, cursor;
    uint8_t distance[7];
    bool have_current;
} period_t;

static bool add_hour(period_t *p, observation_t *o, cJSON *entry)
{
    const char *stamp = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry,"time"));
    if (!stamp || strlen(stamp)!=20) return false;
    int day;
    struct tm t;
    for (;;) {
        time_t china=p->cursor+8*3600;
        day=(int)(china/86400-(p->first+8*3600)/86400);
        if (day>=7) return true;
        char iso[24];
        gmtime_r(&p->cursor,&t);
        strftime(iso,sizeof(iso),"%Y-%m-%dT%H:00:00Z",&t);
        int cmp=strcmp(stamp,iso);
        if (cmp<0) return false;
        if (!cmp) { gmtime_r(&china,&t); break; }
        p->cursor+=3600;
    }
    cJSON *data=cJSON_GetObjectItemCaseSensitive(entry,"data");
    cJSON *inst=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(data,"instant"),"details");
    cJSON *next=cJSON_GetObjectItemCaseSensitive(data,"next_1_hours");
    if (!next) next=cJSON_GetObjectItemCaseSensitive(data,"next_6_hours");
    const char *symbol=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(next,"summary"),"symbol_code"));
    double temp, humidity;
    if (!number(inst,"air_temperature",-100,80,&temp)) return false;
    if (p->cursor==p->first && number(inst,"relative_humidity",0,100,&humidity)) {
        p->have_current=true;
        o->temp=temp; o->humidity=(int)lround(humidity);
        strftime(o->time,sizeof(o->time),"%Y-%m-%d %H:%M",&t);
        strlcpy(o->condition, condition(symbol),sizeof(o->condition));
    }
    weather_day_t *d=&o->days[day];
    int value=(int)lround(temp*10);
    if (!d->day || value<d->low10) d->low10=value;
    if (!d->day || value>d->high10) d->high10=value;
    d->day=t.tm_mday; d->month=t.tm_mon+1; d->weekday=t.tm_wday;
    int distance=abs(t.tm_hour-12);
    if (symbol && distance<p->distance[day]) {
        d->sky=sky_type(symbol); p->distance[day]=distance;
    }
    return false;
}

static bool forecast(observation_t *o, bool *retry)
{
    char url[180];
    snprintf(url,sizeof(url),"https://api.met.no/weatherapi/locationforecast/2.0/compact?lat=%.4f&lon=%.4f",o->lat,o->lon);
    esp_http_client_handle_t c=client(url);
    enum { WINDOW=4096 };
    char *buf=heap_caps_malloc(WINDOW+1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    period_t p={.first=time(NULL)};
    p.first-=p.first%3600; p.cursor=p.first;
    memset(p.distance,255,sizeof(p.distance));
    observation_t next=*o;
    memset(next.days,0,sizeof(next.days));
    bool array=false, end=false;
    size_t used=0, received=0;
    int status=0;
    if (c && buf && esp_http_client_open(c,0)==ESP_OK && esp_http_client_fetch_headers(c)>=0)
        status=esp_http_client_get_status_code(c);
    if (status==200) {
        while (!end && used<WINDOW && received<192*1024) {
            int got=esp_http_client_read(c,buf+used,WINDOW-used);
            if (got<=0) break;
            used+=got; received+=got; buf[used]=0;
            char *pos=buf;
            if (!array) {
                char *key=strstr(buf,"\"timeseries\"");
                if (!key || !(pos=strchr(key,'['))) continue;
                ++pos; array=true;
            }
            while (*pos) {
                while (*pos && (isspace((unsigned char)*pos) || *pos==',')) ++pos;
                if (*pos==']') { end=true; break; }
                if (*pos!='{') break;
                const char *after=NULL;
                cJSON *entry=cJSON_ParseWithOpts(pos,&after,false);
                if (!entry) break;  // Partial record stays in the window for the next read.
                end=add_hour(&p,&next,entry);
                cJSON_Delete(entry);
                pos=(char *)after;
                if (end) break;
            }
            used-=(size_t)(pos-buf);
            memmove(buf,pos,used);
        }
    }
    bool can_retry=c && buf && (status<=0 || (status==200 && !end));
    if (c) esp_http_client_cleanup(c);
    free(buf);
    if (!end || !p.have_current) {
        *retry=can_retry;
        ESP_LOGW("weather","Forecast HTTP %d, read %u bytes, current %d, end %d",status,(unsigned)received,p.have_current,end);
        return false;
    }
    next.fetched=time(NULL);
    *o=next;
    return true;
}

static void describe(const observation_t *o, const char *prefix, char *out)
{
    snprintf(out, WEATHER_REPORT_BYTES, "%s%s，%s，气温 %.1f 摄氏度，湿度 %d%%。北京时间 %s。",
             prefix, o->place, o->condition, o->temp, o->humidity, o->time);
}

static bool at_place(const observation_t *o, const weather_place_t *p)
{
    return o->time[0] && fabs(o->lat - p->latitude100/100.0) < 0.12 &&
           fabs(o->lon - p->longitude100/100.0) < 0.12;
}

bool weather_query(const char *city, char report[WEATHER_REPORT_BYTES])
{
    if (atomic_exchange(&busy,true)) { strlcpy(report,"天气正在查询，请稍后再试",WEATHER_REPORT_BYTES); return false; }
    portENTER_CRITICAL(&guard);
    observation_t o=last;
    portEXIT_CRITICAL(&guard);
    char query[WEATHER_CITY_BYTES];
    size_t length=strlcpy(query,*city ? city : o.query,sizeof(query));
    const weather_place_t *place=NULL;
    const char *err=NULL;
    if (length>=sizeof(query)) err="城市名太长";
    else if (!length) err="你想查哪个城市的天气？";
    place_match_t match=err ? PLACE_UNKNOWN : weather_find_place(query,&place,report,WEATHER_REPORT_BYTES);
    if (match==PLACE_AMBIGUOUS) { atomic_store(&busy,false); return false; }
    char label[sizeof(o.place)];
    if (place) weather_place_label(place,label,sizeof(label));
    bool same=place ? !strcmp(o.place,label) && at_place(&o,place) :
                      !strcasecmp(query,o.query) || !strcmp(query,o.place);
    if (!same) memset(&o,0,sizeof(o));
    strlcpy(o.query,query,sizeof(o.query));
    if (place) {
        strlcpy(o.place,label,sizeof(o.place));
        o.lat=place->latitude100/100.0; o.lon=place->longitude100/100.0;
    }
    if (!err && net_wifi_phase()!=NET_UP) err="请连接 Wi-Fi";
    if (!err && time(NULL)<1704067200) err="请等网络时间同步后再试";
    if (!err && !o.place[0]) err=locate(&o);
    time_t age=time(NULL)-o.fetched;
    bool fresh=same && o.days[0].day && age>=0 && age<1800 &&
        (o.fetched+8*3600)/86400==(time(NULL)+8*3600)/86400;
    if (!err && !fresh) {
        bool retry=false;
        if (!forecast(&o,&retry) && !(retry && net_wifi_phase()==NET_UP && forecast(&o,&retry)))
            err="天气服务暂时不可用";
    }
    if (err && same && o.time[0]) {
        char prefix[100]; snprintf(prefix,sizeof(prefix),"%s。上次记录：",err);
        describe(&o,prefix,report);
    } else if (err) strlcpy(report,err,WEATHER_REPORT_BYTES);
    else {
        describe(&o,"",report);
        portENTER_CRITICAL(&guard);
        if (memcmp(&last,&o,sizeof(o))) { last=o; ++revision; }
        portEXIT_CRITICAL(&guard);
    }
    ESP_LOGI("weather","Lookup %s",err ? "unavailable" : "complete");
    atomic_store(&busy,false);
    return !err;
}

static lv_obj_t *place_label, *temperature;
static observation_t snapshot(void)
{
    portENTER_CRITICAL(&guard);
    observation_t o=last;
    portEXIT_CRITICAL(&guard);
    return o;
}

static void render(void)
{
    if (!page) return;
    observation_t o=snapshot();
    lv_label_set_text(place_label,o.place[0] ? o.place : "城市天气");
    const weather_day_t *day=selected>=0 && selected<7 && o.days[selected].day ? o.days+selected : NULL;
    char value[32]="--";
    if (day) snprintf(value,sizeof(value),"%d° / %d°",(int)lround(day->high10/10.0),(int)lround(day->low10/10.0));
    else if (o.time[0]) snprintf(value,sizeof(value),"%.1f°C",o.temp);
    lv_label_set_text(temperature,value);
    if (day) lv_label_set_text_fmt(headline,"%d月%d日  %s",day->month,day->day,weather_sky_name(day->sky));
    else if (o.time[0]) lv_label_set_text_fmt(headline,"%s     湿度 %d%%",o.condition,o.humidity);
    else lv_label_set_text(headline,"选择城市查看预报");
    for (int i=0;i<7;i++) weather_card_set(&cards[i],&o.days[i],selected==i);
    lv_label_set_text(summary,*page_message ? page_message : o.days[0].day ?
        (net_wifi_phase()==NET_UP ? "上排最高温   下排最低温    今天为剩余时段" : "离线缓存    上排最高温   下排最低温") :
        "点换城市输入拼音，或点语音查询");
    if (o.time[0]) {
        struct tm t; time_t local=o.fetched+8*3600; gmtime_r(&local,&t);
        lv_label_set_text_fmt(detail,"预报 %s   获取 %02d:%02d   北京时间",o.time+5,t.tm_hour,t.tm_min);
    } else lv_label_set_text(detail,"北京时间");
}

static void choose_day(lv_event_t *event)
{
    int day=(int)(intptr_t)lv_event_get_user_data(event);
    selected=day==selected ? -1 : day;
    render();
}

static void close_page(lv_event_t *event)
{
    lv_obj_delete_async(page);
    page=editor=field=NULL;
}

static void query_worker(void *arg)
{
    char result[WEATHER_REPORT_BYTES];
    bool ok=weather_query(arg,result);
    free(arg);
    lvgl_port_lock(0);
    manual_running=false;
    strlcpy(page_message,ok ? "" : result,sizeof(page_message));
    selected=-1;
    render();
    lvgl_port_unlock();
    vTaskDeleteWithCaps(NULL);
}

static void start_query(const char *city)
{
    if (manual_running || atomic_load(&busy)) return;
    char *copy=strdup(city);
    if (copy && xTaskCreateWithCaps(query_worker,"weather",10240,copy,3,NULL,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)==pdPASS) {
        manual_running=true;
        strlcpy(page_message,"正在更新天气…",sizeof(page_message));
    } else { free(copy); strlcpy(page_message,"内存不足，请稍后重试",sizeof(page_message)); }
    lv_label_set_text(summary,page_message);
    next_refresh=esp_timer_get_time()+30LL*60*1000000;
}

static void dismiss_editor(lv_event_t *event)
{
    if (editor) { lv_obj_delete_async(editor); editor=field=NULL; }
}

static void search(lv_event_t *event)
{
    if (!field) return;
    start_query(lv_textarea_get_text(field));
    dismiss_editor(NULL);
}

static void edit(lv_event_t *event)
{
    if (editor) return;
    editor=ui_page(page);
    ui_button_at(editor,"返回",9,6,64,43,false,dismiss_editor,NULL);
    ui_label_at(editor,"选择城市",90,17,160);
    ui_button_at(editor,"查询",385,6,84,43,true,search,NULL);
    field=lv_textarea_create(editor);
    lv_obj_set_pos(field,10,57); lv_obj_set_size(field,460,47);
    lv_textarea_set_one_line(field,true);
    lv_textarea_set_max_length(field,60);
    lv_textarea_set_placeholder_text(field,"输入拼音或英文，例如 huaian");
    lv_obj_t *kb=lv_keyboard_create(editor);
    lv_obj_set_size(kb,480,200); lv_obj_align(kb,LV_ALIGN_BOTTOM_MID,0,0);
    lv_obj_set_style_text_font(kb,LV_FONT_DEFAULT,LV_PART_ITEMS);
    lv_keyboard_set_textarea(kb,field);
    lv_obj_add_event_cb(kb,search,LV_EVENT_READY,NULL);
    lv_obj_add_event_cb(kb,dismiss_editor,LV_EVENT_CANCEL,NULL);
}

static void voice(lv_event_t *event) { talk_wake(); }

static void tick(lv_timer_t *timer)
{
    portENTER_CRITICAL(&guard);
    observation_t o=last; unsigned ver=revision;
    portEXIT_CRITICAL(&guard);
    if (ver!=saved_revision) {
        nvs_handle_t h;
        if (nvs_open("weather",NVS_READWRITE,&h)==ESP_OK) {
            if (nvs_set_blob(h,"week_v2",&o,sizeof(o))==ESP_OK && nvs_commit(h)==ESP_OK) saved_revision=ver;
            nvs_close(h);
        }
    }
    if (ver!=shown_revision) {
        shown_revision=ver;
        if (!manual_running) page_message[0]=0;
        selected=-1; render();
    }
    if (page && !editor && !manual_running && o.query[0] && esp_timer_get_time()>=next_refresh &&
        !atomic_load(&busy) && !talk_busy() && net_wifi_phase()==NET_UP) start_query("");
}

void weather_start(void)
{
    nvs_handle_t h;
    if (nvs_open("weather",NVS_READONLY,&h)==ESP_OK) {
        observation_t o={0}; size_t size=sizeof(o);
        esp_err_t rc=nvs_get_blob(h,"week_v2",&o,&size);
        bool valid=rc==ESP_OK && size==sizeof(o);
        if (rc==ESP_ERR_NVS_NOT_FOUND) {
            size=sizeof(o);
            valid=nvs_get_blob(h,"current_v1",&o,&size)==ESP_OK && size==offsetof(observation_t,days);
        }
        if (valid && memchr(o.query,0,sizeof(o.query)) && memchr(o.place,0,sizeof(o.place)) &&
            memchr(o.condition,0,sizeof(o.condition)) && o.time[16]==0 && o.time[0]) {
            const weather_place_t *p=NULL;
            place_match_t m=weather_find_place(o.query,&p,NULL,0);
            if (m==PLACE_AMBIGUOUS || (p && !at_place(&o,p))) {
                strlcpy(last.query,o.query,sizeof(last.query));
                strlcpy(page_message,"旧地点需要重新匹配，请联网更新",sizeof(page_message));
            } else {
                last=o;
                if (p) weather_place_label(p,last.place,sizeof(last.place));
                strlcpy(page_message,"上次保存的预报",sizeof(page_message));
                ESP_LOGI("weather","Restored cached observation");
            }
        }
        nvs_close(h);
    }
    lv_timer_create(tick,1000,NULL);
}

void weather_open(lv_event_t *event)
{
    if (page) { lv_obj_move_to_index(page,-1); return; }
    selected=-1;
    page=ui_page(lv_screen_active());
    lv_obj_set_style_bg_color(page,lv_color_hex(0xEDF5F8),0);
    ui_button_at(page,"返回",8,5,62,42,false,close_page,NULL);
    place_label=ui_label_at(page,"",81,18,195);
    lv_label_set_long_mode(place_label,LV_LABEL_LONG_MODE_DOTS);
    ui_button_at(page,"换城市",282,5,83,42,false,edit,NULL);
    ui_button_at(page,"语音查询",372,5,100,42,false,voice,NULL);
    temperature=ui_label_at(page,"",13,61,145);
    lv_obj_set_style_text_font(temperature,&lv_font_montserrat_22,0);
    headline=ui_label_at(page,"",163,64,307);
    for (int i=0;i<7;i++) weather_card_create(cards+i,page,i,choose_day);
    summary=ui_label_at(page,"",12,261,456);
    lv_label_set_long_mode(summary,LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    detail=ui_label_at(page,"",12,291,342);
    lv_label_set_long_mode(detail,LV_LABEL_LONG_MODE_DOTS);
    lv_obj_t *source=ui_label_at(page,"MET Norway",362,291,108);
    lv_obj_set_style_text_align(source,LV_TEXT_ALIGN_RIGHT,0);
    lv_obj_set_style_text_color(detail,lv_color_hex(UI_MUTED),0);
    lv_obj_set_style_text_color(source,lv_color_hex(UI_MUTED),0);
    render();
}
