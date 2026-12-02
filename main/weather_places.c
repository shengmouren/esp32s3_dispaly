#include "weather_places.h"
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static const weather_place_t places[] = {
#include "weather_places.inc"
};

void weather_place_label(const weather_place_t *p, char *out, size_t size)
{
    if (!strcmp(p->province, p->prefecture)) {
        if (!strncmp(p->full, p->province, strlen(p->province))) snprintf(out, size, "%s", p->full);
        else snprintf(out, size, "%s %s", p->province, p->full);
    } else snprintf(out, size, "%s %s %s", p->province, p->prefecture, p->full);
}

static bool take(const char **p, const char *word)
{
    size_t n = strlen(word);
    if (strncmp(*p, word, n)) return false;
    *p += n;
    return true;
}

static bool qualifier(const weather_place_t *p, const char *q)
{
    if (!*q) return true;
    if (take(&q, p->province) || take(&q, p->province_py)) {
        const char *suffix[] = {"维吾尔自治区","壮族自治区","回族自治区","自治区","特别行政区","省","市"};
        for (size_t i = 0; i < sizeof(suffix)/sizeof(*suffix); i++) if (take(&q, suffix[i])) break;
        if (!*q) return true;
    }
    if (!take(&q, p->prefecture) && !take(&q, p->prefecture_py)) return false;
    return !*q || !strcmp(q, "市");
}

static bool match(const weather_place_t *p, const char *name, size_t n, const char *region)
{
    char full_py[96] = "";
    size_t short_len = strlen(p->short_name);
    if (n && (unsigned char)name[n-1] < 128 && !strncmp(p->full,p->short_name,short_len)) {
        const char *tail=p->full+short_len;
        const char *suffix=!strcmp(tail,"区") ? "qu" : !strcmp(tail,"县") ? "xian" :
                           !strcmp(tail,"市") ? "shi" : !strcmp(tail,"旗") ? "qi" : NULL;
        if (suffix) snprintf(full_py,sizeof(full_py),"%s%s",p->pinyin,suffix);
    }
    const char *forms[] = {p->full, p->short_name, p->pinyin, full_py};
    for (size_t i = 0; i < sizeof(forms)/sizeof(*forms); i++) {
        size_t k = strlen(forms[i]);
        if (!k || k > n || strcmp(name + n-k, forms[i])) continue;
        if (region) return n == k && qualifier(p, region);
        if (n == k) return true;
        char prefix[96];
        memcpy(prefix, name, n-k);
        prefix[n-k] = 0;
        if (qualifier(p, prefix)) return true;
    }
    return false;
}

place_match_t weather_find_place(const char *query, const weather_place_t **result, char *hint, size_t size)
{
    char name[96];
    size_t n = 0;
    *result = NULL;
    for (const unsigned char *s=(const unsigned char *)query; *s;) {
        if (n+1 >= sizeof(name)) return PLACE_UNKNOWN;
        if (!strncmp((const char *)s,"，",3)) { name[n++]=','; s+=3; continue; }
        unsigned char c = *s++;
        if (c < 128 && (isspace(c) || c == '\'' || c == '-')) continue;
        name[n++] = c < 128 ? (char)tolower(c) : (char)c;
    }
    name[n] = 0;
    char *region = strchr(name, ',');
    if (region) { *region++ = 0; n = strlen(name); }
    if (!n) return PLACE_UNKNOWN;
    // Prefer a city over a subordinate district with the same unqualified short name.
    int best = 3, count = 0;
    char choices[230] = "";
    for (size_t i=0; i<sizeof(places)/sizeof(*places); ++i) {
        const weather_place_t *p = &places[i];
        if (p->level > best || !match(p, name, n, region)) continue;
        if (p->level < best) { best = p->level; count = 0; choices[0] = 0; }
        if (++count == 1) *result = p;
        if (count <= 3) {
            char label[90];
            weather_place_label(p, label, sizeof(label));
            size_t used = strlen(choices);
            snprintf(choices+used, sizeof(choices)-used, "%s%s", used ? "、" : "", label);
        }
    }
    if (count <= 1) return count ? PLACE_FOUND : PLACE_UNKNOWN;
    *result = NULL;
    if (hint && size) snprintf(hint, size, "有多个同名地点：%s%s。请补充省份或所在城市。", choices, count>3 ? "等" : "");
    return PLACE_AMBIGUOUS;
}
