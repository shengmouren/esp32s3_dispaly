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

static uint8_t *post(deepseek_t *ds, const char *path, const char *type,
                     const part_t *parts, size_t n, bool audio, size_t *received)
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
    if (!client) return NULL;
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
            if (len > 4096) len = 4096;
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
    body = heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) {
        strlcpy(ds->error, "音频内存不足", sizeof(ds->error));
        goto out;
    }
    for (;;) {
        size_t room = cap + 1 - used;
        int got = esp_http_client_read(client, (char *)body + used, room > 4096 ? 4096 : room);
        if (got < 0) goto out;
        if (!got) break;
        used += got;
        if (used > cap) {
            strlcpy(ds->error, "回复过长，请尝试更短的问题", sizeof(ds->error));
            goto out;
        }
    }
    if (!used || !esp_http_client_is_complete_data_received(client)) goto out;
    body[used] = 0;
    *received = used;
    success = true;
out:
    esp_http_client_cleanup(client);
    if (!success) { free(body); body = NULL; }
    return body;
}

static char *extract_text(deepseek_t *ds, uint8_t *body, bool chat, bool allow_song)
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
        if (has_call && allow_song && cJSON_GetArraySize(calls) == 1) {
            cJSON *fn = cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(calls, 0), "function");
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "name"));
            const char *args = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(fn, "arguments"));
            cJSON *parsed = args ? cJSON_ParseWithOpts(args, NULL, true) : NULL;
            ds->play_song = name && !strcmp(name, "play_akatsuki_no_kuruma") &&
                            cJSON_IsObject(parsed) && !parsed->child;
            cJSON_Delete(parsed);
        }
    }
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, chat ? "content" : "text"));
    char *copy = has_call ? (ds->play_song ? strdup("播放本地歌曲《晓之车》") : NULL) :
                 value && *value ? strdup(value) : NULL;
    if (!copy) strlcpy(ds->error, chat ? "没有收到文字回答" : "没有识别到说话，请再试一次", sizeof(ds->error));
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
    return extract_text(ds, post(ds, "/v1/tools/asr", type, parts, 4, false, &size), false, false);
}

static bool add_message(cJSON *array, const char *role, const char *text)
{
    cJSON *message = cJSON_CreateObject();
    if (!message || !cJSON_AddItemToArray(array, message)) { cJSON_Delete(message); return false; }
    return cJSON_AddStringToObject(message, "role", role) && cJSON_AddStringToObject(message, "content", text);
}

static uint8_t *post_json(deepseek_t *ds, const char *path, cJSON *json, bool audio, size_t *size)
{
    char *encoded = cJSON_PrintUnformatted(json);
    if (!encoded) return NULL;
    part_t part = {encoded, strlen(encoded)};
    uint8_t *body = post(ds, path, "application/json", &part, 1, audio, size);
    cJSON_free(encoded);
    return body;
}

char *deepseek_answer(deepseek_t *ds, const char *question, const char *last_q, const char *last_a, bool song_available)
{
    ds->play_song = false;
    cJSON *request = cJSON_CreateObject();
    cJSON *messages = cJSON_AddArrayToObject(request, "messages");
    cJSON *thinking = cJSON_AddObjectToObject(request, "thinking");
    uint8_t *body = NULL;
    size_t size;
    strlcpy(ds->error, "对话内存不足", sizeof(ds->error));
    cJSON *tools = song_available ? cJSON_Parse(
        "[{\"type\":\"function\",\"function\":{\"name\":\"play_akatsuki_no_kuruma\","
        "\"description\":\"播放 TF 卡里 FictionJunction YUUKA 的高达 SEED 插曲《暁の車》（晓之车、晓之车轮、Akatsuki no Kuruma）。仅在用户请求播放这首歌或播放本地音乐时调用。介绍歌曲或询问如何播放时用文字回答。\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}}}]") : NULL;
    bool tools_ready = !song_available || (tools && cJSON_AddItemToObject(request, "tools", tools));
    if (!tools_ready) cJSON_Delete(tools);
    if (messages && thinking && tools_ready && cJSON_AddStringToObject(request, "model", "deepseek-flash") &&
        cJSON_AddNumberToObject(request, "max_tokens", 160) &&
        cJSON_AddStringToObject(thinking, "type", "disabled") &&
        add_message(messages, "system", "你是语音助手。用简短自然的中文口语回答，通常一到三句话，适合直接朗读。") &&
        add_message(messages, "system", song_available ? "用户要求点播本地歌曲时调用播放工具。其他歌曲请说明曲库中仅有《晓之车》。" :
                    "当前本地曲库不可用，用户要求点歌时请提示检查存储卡。") &&
        (!last_q || !last_a || (add_message(messages, "user", last_q) && add_message(messages, "assistant", last_a))) &&
        add_message(messages, "user", question)) {
        body = post_json(ds, "/chat/completions", request, false, &size);
    }
    cJSON_Delete(request);
    return extract_text(ds, body, true, song_available);
}

int16_t *deepseek_speak(deepseek_t *ds, const char *answer, size_t *count)
{
    *count = 0;
    size_t bytes = 0;
    cJSON *request = cJSON_CreateObject();
    int16_t *pcm = NULL;
    strlcpy(ds->error, "语音合成内存不足", sizeof(ds->error));
    if (request && cJSON_AddStringToObject(request, "text", answer) && cJSON_AddStringToObject(request, "format", "pcm")) {
        pcm = (int16_t *)post_json(ds, "/v1/tools/tts", request, true, &bytes);
    }
    cJSON_Delete(request);
    if (!pcm) return NULL;
    if (bytes < 6 || bytes % 2) {
        free(pcm);
        strlcpy(ds->error, "语音数据不完整", sizeof(ds->error));
        return NULL;
    }
    // Integrate each 1.5-sample window when converting mono S16LE from 24 to 16 kHz.
    for (size_t i = 0; i + 2 < bytes / 2; i += 3) {
        int a = pcm[i], b = pcm[i+1], c = pcm[i+2];
        pcm[(*count)++] = (2*a + b) / 3;
        pcm[(*count)++] = (b + 2*c) / 3;
    }
    return pcm;
}
