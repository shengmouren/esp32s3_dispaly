#include "device_tools.h"
#include <limits.h>
#include <string.h>

static const char level_schema[] =
    "{\"type\":\"function\",\"function\":{\"name\":\"control_levels\","
    "\"description\":\"设置或查询本机屏幕亮度和扬声器音量，可同时设置两项。绝对值用 brightness、volume；相对增减用带符号的 delta，一点默认5个百分点。静音用 volume=0。查询传空对象。\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{"
    "\"brightness\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
    "\"volume\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
    "\"brightness_delta\":{\"type\":\"integer\",\"minimum\":-100,\"maximum\":100},"
    "\"volume_delta\":{\"type\":\"integer\",\"minimum\":-100,\"maximum\":100}},\"additionalProperties\":false}}}";
static const char video_schema[] =
    "{\"type\":\"function\",\"function\":{\"name\":\"play_video\","
    "\"description\":\"播放TF卡上的本地视频。未指定视频传空对象。用户给出序号用index（从1起），给出片名用title（只传用户说的文件名或其片段），二选一。仅在用户要求播放视频时调用。\","
    "\"parameters\":{\"type\":\"object\",\"properties\":{\"index\":{\"type\":\"integer\",\"minimum\":1},"
    "\"title\":{\"type\":\"string\"}},\"additionalProperties\":false}}}";

bool device_tools_register(cJSON *tools)
{
    static const char power_schema[] =
        "{\"type\":\"function\",\"function\":{\"name\":\"set_usb_power\","
        "\"description\":\"按用户明确要求打开或关闭粤塔 USB 开关供电，或开关接在它上面的灯。\","
        "\"parameters\":{\"type\":\"object\",\"properties\":{\"on\":{\"type\":\"boolean\"}},"
        "\"required\":[\"on\"],\"additionalProperties\":false}}}";
    const char *schemas[] = {level_schema, video_schema, power_schema};
    for (unsigned i = 0; i < sizeof(schemas)/sizeof(schemas[0]); i++) {
        cJSON *tool = cJSON_Parse(schemas[i]);
        if (!tool || !cJSON_AddItemToArray(tools, tool)) { cJSON_Delete(tool); return false; }
    }
    return true;
}

static bool integer_in(const cJSON *item, int low, int high)
{
    return cJSON_IsNumber(item) && item->valuedouble == item->valueint &&
           item->valueint >= low && item->valueint <= high;
}

bool device_tool_parse(device_tools_t *command, const char *name, const cJSON *args)
{
    if (!name || !cJSON_IsObject(args)) return false;
    device_tools_t parsed = {0};
    if (!strcmp(name, "control_levels")) {
        for (const cJSON *p = args->child; p; p = p->next) {
            device_level_t target;
            bool delta;
            if (!strcmp(p->string, "brightness")) { target = LIGHT; delta = false; }
            else if (!strcmp(p->string, "volume")) { target = SOUND; delta = false; }
            else if (!strcmp(p->string, "brightness_delta")) { target = LIGHT; delta = true; }
            else if (!strcmp(p->string, "volume_delta")) { target = SOUND; delta = true; }
            else return false;
            if (parsed.levels[target].present || !integer_in(p, delta ? -100 : 0, 100)) return false;
            parsed.levels[target] = (level_change_t){.present = true, .relative = delta, .amount = p->valueint};
        }
        parsed.levels_requested = true;
    } else if (!strcmp(name, "set_usb_power")) {
        const cJSON *p = args->child;
        if (!p || p->next || strcmp(p->string, "on") || !cJSON_IsBool(p)) return false;
        parsed.power_requested = true;
        parsed.power_on = cJSON_IsTrue(p);
    } else if (!strcmp(name, "play_video")) {
        const cJSON *p = args->child;
        parsed.video_index = 1;
        if (p) {
            if (p->next) return false;
            if (!strcmp(p->string, "index") && integer_in(p, 1, INT_MAX)) parsed.video_index = p->valueint;
            else if (!strcmp(p->string, "title") && cJSON_IsString(p) && *p->valuestring &&
                     strlen(p->valuestring) < sizeof(parsed.video_title) && !strpbrk(p->valuestring, "/\\"))
                strlcpy(parsed.video_title, p->valuestring, sizeof(parsed.video_title));
            else return false;
        }
        parsed.video_requested = true;
    } else return false;
    *command = parsed;
    return true;
}
