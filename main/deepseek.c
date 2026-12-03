#include "deepseek.h"
#include "storage.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"

typedef struct { const void *data; size_t size; } part_t;
enum { JSON_LIMIT = 32768, PCM_LIMIT = 60 * 24000 * 2 };

static esp_err_t save_type(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(event->header_key, "Content-Type")) {
        strlcpy(event->user_data, event->header_value, 64);
    }
    return ESP_OK;
}

static bool post(deepseek_t *ds, const char *path, const char *type,
                     const part_t *parts, size_t n, uint8_t **json, FILE *audio, size_t *received)
{
    char url[96], auth[VOICE_KEY_SIZE + 8], mime[64] = {0};
    snprintf(url, sizeof(url), "https://api.deepseek.com%s", path);
    esp_http_client_config_t cfg = {
        .url = url, .method = HTTP_METHOD_POST, .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 45000, .buffer_size = 4096, .buffer_size_tx = 2048,
        .disable_auto_redirect = true, .max_authorization_retries = -1,
        .event_handler = save_type, .user_data = mime,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    uint8_t *body = NULL;
    size_t total = 0, used = 0;
    bool success = false;
    *received = 0;
    strlcpy(ds->error, "网络连接失败，请检查 Wi-Fi 和网络时间", sizeof(ds->error));
    if (json) *json = NULL;
    if (!client) return false;
    snprintf(auth, sizeof(auth), "Bearer %s", ds->key);
    esp_err_t err = esp_http_client_set_header(client, "Authorization", auth);
    explicit_bzero(auth, sizeof(auth));
    if (err != ESP_OK || esp_http_client_set_header(client, "Content-Type", type) != ESP_OK) goto out;
    for (size_t i = 0; i < n; ++i) total += parts[i].size;
    if (esp_http_client_open(client, total) != ESP_OK) goto out;
    for (size_t i = 0; i < n; ++i) {
        const char *p = parts[i].data;
        for (size_t sent = 0; sent < parts[i].size;) {
            size_t len = parts[i].size - sent;
            const size_t chunk = !strcmp(type, "application/json") ? 1024 : 4096;
            if (len > chunk) len = chunk;
            int written = esp_http_client_write(client, p + sent, len);
            if (written <= 0) goto out;
            sent += written;
        }
    }
    int64_t announced = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    ESP_LOGI("deepseek", "%s HTTP %d", path, status);
    if (status > 0 && status != 200) {
        const char *hint = status == 401 || status == 403 ? "请检查卡上的密钥" :
                           status == 402 ? "请检查账户余额" :
                           status == 429 ? "请求过多，请稍后再试" : "服务请求失败，请重试";
        snprintf(ds->error, sizeof(ds->error), "HTTP %d  %s", status, hint);
        goto out;
    }
    if (announced < 0 || status != 200) goto out;
    bool correct_type = audio ? (!strncasecmp(mime, "audio/pcm", 9) ||
                                 !strncasecmp(mime, "application/octet-stream", 24)) :
                                !strncasecmp(mime, "application/json", 16);
    if (!correct_type) {
        strlcpy(ds->error, "服务返回格式错误", sizeof(ds->error));
        goto out;
    }
    size_t cap = audio ? PCM_LIMIT : JSON_LIMIT;
    if (announced > cap) {
        strlcpy(ds->error, "回复过长，请尝试更短的问题", sizeof(ds->error));
        goto out;
    }
    if (announced > 0) cap = announced;
    body = heap_caps_malloc(audio ? 4096 : cap + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) {
        strlcpy(ds->error, "音频内存不足", sizeof(ds->error));
        goto out;
    }
    for (;;) {
        if (ds->interrupt_requested && ds->interrupt_requested()) goto out;
        size_t room = cap + 1 - used;
        int got = esp_http_client_read(client, (char *)body + (audio ? 0 : used), room > 4096 ? 4096 : room);
        if (got < 0) goto out;
        if (!got) break;
        used += got;
        if (used > cap) {
            strlcpy(ds->error, "回复过长，请尝试更短的问题", sizeof(ds->error));
            goto out;
        }
        if (audio && fwrite(body, 1, got, audio) != (size_t)got) {
            strlcpy(ds->error, "语音缓存写入失败，请检查 TF 卡空间", sizeof(ds->error));
            goto out;
        }
    }
    if (!used || !esp_http_client_is_complete_data_received(client)) goto out;
    if (json) body[used] = 0;
    *received = used;
    success = true;
out:
    esp_http_client_cleanup(client);
    if (success && json) *json = body;
    else free(body);
    return success;
}

static int parse_music_command(const char *name, const cJSON *args, unsigned available)
{
    if (!name || strcmp(name, "control_music") || !cJSON_IsObject(args)) return MUSIC_NO_COMMAND;
    const cJSON *choice = args->child;
    if (!choice) return (available & (1U << MUSIC_DEFAULT)) ? MUSIC_DEFAULT : MUSIC_NO_COMMAND;
    if (choice->next || strcmp(choice->string, "selection") || !cJSON_IsString(choice)) return MUSIC_NO_COMMAND;
    const char *id = choice->valuestring;
    if (!strcmp(id, "next")) return MUSIC_NEXT;
    if (!strcmp(id, "previous")) return MUSIC_PREVIOUS;
    if (!strcmp(id, "stop")) return MUSIC_STOP;
    for (int i = 0; i < MUSIC_COUNT; ++i)
        if ((available & (1U << i)) && !strcmp(id, music_tracks[i].id)) return i;
    return MUSIC_NO_COMMAND;
}

static char *extract_text(deepseek_t *ds, uint8_t *body, bool chat, unsigned available)
{
    if (!body) return NULL;
    cJSON *root = cJSON_Parse((const char *)body);
    free(body);
    cJSON *obj = root;
    bool has_call = false;
    if (chat) {
        cJSON *choice = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(root, "choices"), 0);
        obj = cJSON_GetObjectItemCaseSensitive(choice, "message");
        cJSON *calls = cJSON_GetObjectItemCaseSensitive(obj, "tool_calls");
        has_call = cJSON_GetArraySize(calls) > 0;
        if (has_call && cJSON_GetArraySize(calls) == 1) {
            cJSON *fn = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(calls, 0), "function");
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "name"));
            const char *args = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "arguments"));
            cJSON *parsed = args ? cJSON_ParseWithOpts(args, NULL, true) : NULL;
            if (name && !strcmp(name, "get_current_weather") && cJSON_IsObject(parsed)) {
                cJSON *item = parsed->child;
                if (!item || (!item->next && !strcmp(item->string, "city") && cJSON_IsString(item) &&
                              strlen(item->valuestring) < sizeof(ds->weather_city))) {
                    ds->weather_requested = true;
                    strlcpy(ds->weather_city, item ? item->valuestring : "", sizeof(ds->weather_city));
                }
            } else if (!device_tool_parse(&ds->device, name, parsed) && available)
                ds->music_command = parse_music_command(name, parsed, available);
            cJSON_Delete(parsed);
        }
    }
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, chat ? "content" : "text"));
    char *copy = has_call ? (ds->weather_requested ? strdup("正在查询天气") :
                             ds->device.levels_requested || ds->device.video_requested || ds->device.power_requested ? strdup("正在执行设备指令") :
                             ds->music_command != MUSIC_NO_COMMAND ? strdup("已收到音乐指令") : NULL) :
                 value && *value ? strdup(value) : NULL;
    if (!copy) strlcpy(ds->error, has_call ? "指令无效，请一次说一个操作" :
                       chat ? "没有收到文字回答" : "没有识别到说话，请再试一次", sizeof(ds->error));
    cJSON_Delete(root);
    return copy;
}

char *deepseek_transcribe(deepseek_t *ds, const int16_t *samples, size_t count)
{
    char boundary[32], type[80], prefix[180], suffix[48];
    snprintf(boundary, sizeof(boundary), "esp32-%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    snprintf(type, sizeof(type), "multipart/form-data; boundary=%s", boundary);
    snprintf(prefix, sizeof(prefix), "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"ask.wav\"\r\nContent-Type: audio/wav\r\n\r\n", boundary);
    snprintf(suffix, sizeof(suffix), "\r\n--%s--\r\n", boundary);
    uint8_t wav[44];
    storage_wav_header(wav, count);
    part_t parts[] = {{prefix, strlen(prefix)}, {wav, sizeof(wav)}, {samples, count * 2}, {suffix, strlen(suffix)}};
    size_t size;
    uint8_t *body = NULL;
    post(ds, "/v1/tools/asr", type, parts, 4, &body, NULL, &size);
    return extract_text(ds, body, false, 0);
}

static bool add_message(cJSON *array, const char *role, const char *text)
{
    cJSON *message = cJSON_CreateObject();
    if (!message || !cJSON_AddItemToArray(array, message)) { cJSON_Delete(message); return false; }
    return cJSON_AddStringToObject(message, "role", role) && cJSON_AddStringToObject(message, "content", text);
}

static bool post_json(deepseek_t *ds, const char *path, cJSON **json, uint8_t **body, FILE *audio, size_t *size)
{
    char *encoded = cJSON_PrintUnformatted(*json);
    cJSON_Delete(*json); // TLS and its DMA buffers need internal RAM during the request.
    *json = NULL;
    if (!encoded) return false;
    part_t part = {encoded, strlen(encoded)};
    bool ok = post(ds, path, "application/json", &part, 1, body, audio, size);
    cJSON_free(encoded);
    return ok;
}

char *deepseek_answer(deepseek_t *ds, const char *question, const char *last_q, const char *last_a, unsigned available, int current_track)
{
    ds->music_command = MUSIC_NO_COMMAND;
    ds->weather_requested = false;
    ds->device = (device_tools_t){0};
    ds->weather_city[0] = 0;
    cJSON *request = cJSON_CreateObject();
    cJSON *messages = cJSON_AddArrayToObject(request, "messages");
    cJSON *thinking = cJSON_AddObjectToObject(request, "thinking");
    uint8_t *body = NULL;
    size_t size;
    strlcpy(ds->error, "对话内存不足", sizeof(ds->error));
    char catalog[1024];
    size_t used = snprintf(catalog, sizeof(catalog),
        "播放音乐或放首歌而未指定曲名，一律选 akatsuki。上一首、下一首及停播分别选 previous、next、stop。参考曲目是《%s》。"
        "用户要求播放或切歌时才调用 control_music。询问歌曲信息时用文字回答。当前卡上曲目：", music_tracks[current_track].title);
    for (int i = 0; i < MUSIC_COUNT && used < sizeof(catalog); ++i)
        if (available & (1U << i)) used += snprintf(catalog + used, sizeof(catalog) - used,
            "%s=%s（%s）；", music_tracks[i].id, music_tracks[i].title, music_tracks[i].aliases);
    cJSON *tools = cJSON_AddArrayToObject(request, "tools");
    cJSON *music = available ? cJSON_Parse(
        "{\"type\":\"function\",\"function\":{\"name\":\"control_music\","
        "\"description\":\"根据系统曲库选择歌曲或控制播放。\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"selection\":{\"type\":\"string\","
        "\"description\":\"曲库 ID 或 next、previous、stop。缺省 akatsuki。\"}},\"additionalProperties\":false}}}") : NULL;
    cJSON *weather = cJSON_Parse("{\"type\":\"function\",\"function\":{\"name\":\"get_current_weather\","
        "\"description\":\"用户询问当前天气或气温时直接调用。只给市名也立即查询；仅在工具返回多个同名地点后追问。\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"city\":{\"type\":\"string\","
        "\"description\":\"保留用户说出的地名和市、区、县后缀。用户补充省份时结合上一轮地名，未指定地点传空字符串。\"}},\"additionalProperties\":false}}}");
    bool tools_ready = tools && weather && cJSON_AddItemToArray(tools, weather);
    if (!tools_ready) cJSON_Delete(weather);
    if (available && !(tools && music && cJSON_AddItemToArray(tools, music))) {
        cJSON_Delete(music);
        tools_ready = false;
    }
    if (messages && thinking && tools_ready && device_tools_register(tools) && cJSON_AddStringToObject(request, "model", "deepseek-flash") &&
        cJSON_AddNumberToObject(request, "max_tokens", 160) &&
        cJSON_AddStringToObject(thinking, "type", "disabled") &&
        add_message(messages, "system",
            "你是板上的语音助手。一般问题用一到三句中文口语回答。"
            "用户要求修改或查询本机亮度、音量、静音时，本轮必须调用 control_levels。"
            "“再调低五个百分点”这类追问也必须重新调用工具，传相对变化量。前一轮回答仅供理解上下文，不能用来推算当前值。"
            "用户要求开灯、关灯或开关粤塔 USB 供电时调用 set_usb_power，明确说百将或米家设备时不要调用它。"
            "要求播放本地视频必须调用 play_video。每轮至多调用一个工具。由板子实际执行并反馈结果，你不能用文字代替工具或声称操作已完成。") &&
        add_message(messages, "system", available ? catalog : "当前本地曲库不可用，请检查存储卡。") &&
        (!last_q || !last_a || (add_message(messages, "user", last_q) && add_message(messages, "assistant", last_a))) &&
        add_message(messages, "user", question)) {
        post_json(ds, "/chat/completions", &request, &body, NULL, &size);
    }
    cJSON_Delete(request);
    return extract_text(ds, body, true, available);
}

bool deepseek_speak(deepseek_t *ds, const char *answer, FILE *dest)
{
    size_t bytes = 0;
    cJSON *request = cJSON_CreateObject();
    strlcpy(ds->error, "语音合成内存不足", sizeof(ds->error));
    bool ok = request && cJSON_AddStringToObject(request, "text", answer) &&
              cJSON_AddStringToObject(request, "format", "pcm") &&
              post_json(ds, "/v1/tools/tts", &request, NULL, dest, &bytes);
    cJSON_Delete(request);
    if (!ok) return false;
    if (bytes < 6 || bytes % 2 || fflush(dest) || fseek(dest, 0, SEEK_SET)) {
        strlcpy(ds->error, "语音缓存不完整，请检查 TF 卡", sizeof(ds->error));
        return false;
    }
    ESP_LOGI("deepseek", "Cached %u bytes of synthesized audio on TF", (unsigned)bytes);
    return true;
}
