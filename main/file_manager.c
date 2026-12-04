#include "file_manager.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "idle_movie.h"
#include "talk.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "ff.h"
#include "storage.h"
#include "ui_style.h"

enum { PER_PAGE = 8 };
typedef struct {
    lv_obj_t *page, *path_label, *summary, *list, *prev, *next, *number;
    lv_obj_t *dialog, *input, *note;
    lv_timer_t *reader;
    FF_DIR dir;
    FILINFO entries[PER_PAGE + 1];
    char *path;
    unsigned offset, skip, count, selected;
    bool opened, videos;
} browser_t;
static browser_t *fs;

static void show_page(unsigned offset, bool forward);
static void choose(lv_event_t *e);

static bool video_file(const FILINFO *f)
{
    const char *ext = strrchr(f->fname, '.');
    return !(f->fattrib & AM_DIR) && ext &&
        (!strcasecmp(ext, ".mp4") || !strcasecmp(ext, ".mjp") || !strcasecmp(ext, ".mjpg") || !strcasecmp(ext, ".mjpeg"));
}

char *video_find(const char *title, int index, char *message, size_t size)
{
    const char *root = storage_root();
    char folder[20];
    FF_DIR dir;
    if (!root) { snprintf(message, size, "TF 卡未挂载"); return NULL; }
    snprintf(folder, sizeof(folder), "%svideo", root);
    FRESULT err = f_opendir(&dir, folder);
    if (err != FR_OK) { snprintf(message, size, "无法打开 TF 卡的 video 目录"); return NULL; }
    FILINFO file;
    char selected[sizeof(file.fname)] = "";
    int best = 0, rank_matches = 0, number = 0;
    size_t len = strlen(title);
    while ((err = f_readdir(&dir, &file)) == FR_OK && file.fname[0]) {
        if (!video_file(&file)) continue;
        ++number;
        if (!len) {
            if (number != index) continue;
            strlcpy(selected, file.fname, sizeof(selected));
            break;
        }
        if (!strcasecmp(file.fname, title)) {
            strlcpy(selected, file.fname, sizeof(selected));
            rank_matches = 1;
            break;
        }
        const char *ext = strrchr(file.fname, '.');
        int rank = 0;
        if ((size_t)(ext - file.fname) == len && !strncasecmp(file.fname, title, len)) rank = 2;
        else for (const char *p = file.fname; p < ext; ++p) {
            if ((size_t)(ext - p) < len) break;
            if (!strncasecmp(p, title, len)) { rank = 1; break; }
        }
        if (rank && rank >= best) {
            if (rank > best) rank_matches = 0;
            ++rank_matches;
            best = rank;
            strlcpy(selected, file.fname, sizeof(selected));
        }
    }
    f_closedir(&dir);
    char *path = NULL;
    if (err != FR_OK) snprintf(message, size, "视频目录读取失败");
    else if (!number) snprintf(message, size, "TF 卡的 video 目录没有可播放的视频");
    else if (rank_matches > 1) snprintf(message, size, "有多个视频符合，请说更完整的片名或序号");
    else if (!*selected) snprintf(message, size, "没有找到这个视频，卡上有 %d 个视频", number);
    else if (asprintf(&path, "/sdcard/video/%s", selected) < 0) { path = NULL; snprintf(message, size, "视频路径内存不足"); }
    else snprintf(message, size, "已选中 %s", selected);
    return path;
}

static void video_status(const char *message)
{
    if (fs && fs->videos) lv_label_set_text(fs->path_label, message);
}

static char *entry_path(const char *name)
{
    char *result = NULL;
    const char *separator = fs->path[strlen(fs->path)-1] == '/' ? "" : "/";
    if (asprintf(&result, "%s%s%s", fs->path, separator, name) < 0) return NULL;
    return result;
}

static void format_size(char *out, size_t n, uint64_t size)
{
    const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    uint64_t unit = 1;
    unsigned i = 0;
    while (i < 4 && size / unit >= 1024) { unit *= 1024; ++i; }
    if (!i) snprintf(out, n, "%llu B", (unsigned long long)size);
    else snprintf(out, n, "%llu.%u %s", (unsigned long long)(size / unit),
                  (unsigned)((size % unit) * 10 / unit), units[i]);
}

static void capacity(void)
{
    uint64_t total, free_bytes;
    if (!storage_capacity(&total, &free_bytes)) { lv_label_set_text(fs->summary, "TF 卡不可用"); return; }
    char a[25], b[25];
    format_size(a, sizeof(a), free_bytes); format_size(b, sizeof(b), total);
    lv_label_set_text_fmt(fs->summary, "可用 %s / 共 %s", a, b);
}

static void stop_reader(void)
{
    if (fs->reader) { lv_timer_delete(fs->reader); fs->reader = NULL; }
}

static void close_dir(void)
{
    stop_reader();
    if (fs->opened) { f_closedir(&fs->dir); fs->opened = false; }
}

static void render(void)
{
    lv_obj_clean(fs->list);
    lv_obj_set_state(fs->prev, LV_STATE_DISABLED, fs->offset == 0);
    lv_obj_set_state(fs->next, LV_STATE_DISABLED, fs->count <= PER_PAGE);
    lv_label_set_text_fmt(fs->number, "第 %u 页", fs->offset / PER_PAGE + 1);
    if (!fs->count) ui_label_at(fs->list, fs->videos ?
        "没有可播放的视频。将 MP4 或 MJPEG 复制到 /video，再点刷新。" : "目录为空", 0, 0, 410);
    for (unsigned i = 0; i < fs->count && i < PER_PAGE; ++i) {
        const FILINFO *info = &fs->entries[i];
        lv_obj_t *row = ui_button_at(fs->list, info->fname, 0, 0, 437, 45, false, choose, (void *)(uintptr_t)i);
        lv_obj_t *name = lv_obj_get_child(row, 0);
        lv_obj_set_width(name, 300);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(name, LV_ALIGN_LEFT_MID, 11, 0);
        char size[28] = "文件夹  >";
        if (!(info->fattrib & AM_DIR)) format_size(size, sizeof(size), info->fsize);
        lv_obj_t *detail = lv_label_create(row);
        lv_label_set_text(detail, size);
        lv_obj_set_style_text_color(detail, lv_color_hex(UI_MUTED), 0);
        lv_obj_align(detail, LV_ALIGN_RIGHT_MID, -10, 0);
    }
    lv_obj_scroll_to_y(fs->list, 0, LV_ANIM_OFF);
}

static void read_batch(lv_timer_t *timer)
{
    // Yield during backwards navigation in very large directories.
    bool ended = false;
    for (unsigned i = 0; i < 32 && fs->count <= PER_PAGE; ++i) {
        FILINFO *f = &fs->entries[fs->count];
        FRESULT res = f_readdir(&fs->dir, f);
        if (res != FR_OK) {
            close_dir();
            lv_label_set_text_fmt(fs->summary, "读取失败 (%d)，可点刷新重试", res);
            return;
        }
        if (!f->fname[0]) {
            if (fs->offset && !fs->count) { show_page(fs->offset - PER_PAGE, false); return; }
            ended = true;
            break;
        }
        if (!strcmp(f->fname, ".") || !strcmp(f->fname, "..")) continue;
        if (fs->videos && !video_file(f)) continue;
        if (fs->skip) { --fs->skip; continue; }
        ++fs->count;
    }
    if (!ended && fs->count <= PER_PAGE) return;
    stop_reader();
    render();
}

static void show_page(unsigned offset, bool forward)
{
    stop_reader();
    forward = forward && fs->opened;
    fs->offset = offset;
    fs->count = 0;
    fs->skip = forward ? 0 : offset;
    lv_obj_clean(fs->list);
    lv_obj_add_state(fs->prev, LV_STATE_DISABLED);
    lv_obj_add_state(fs->next, LV_STATE_DISABLED);
    if (!fs->path) { lv_label_set_text(fs->summary, "TF 卡未挂载"); return; }
    lv_label_set_text(fs->path_label, fs->videos ? "/video   点文件播放，轻点画面退出" : strchr(fs->path, ':') + 1);
    if (forward) {
        fs->entries[0] = fs->entries[PER_PAGE];
        fs->count = 1;
    } else {
        close_dir();
        if (f_opendir(&fs->dir, fs->path) != FR_OK) {
            lv_label_set_text(fs->summary, "目录打开失败，请检查 TF 卡");
            return;
        }
        fs->opened = true;
    }
    fs->reader = lv_timer_create(read_batch, 10, NULL);
}

static void page_nav(lv_event_t *e)
{
    int direction = (int)(intptr_t)lv_event_get_user_data(e);
    if (direction == 0) capacity();
    show_page(direction < 0 ? fs->offset - PER_PAGE : direction > 0 ? fs->offset + PER_PAGE : 0, direction > 0);
}

static void back(lv_event_t *e)
{
    char *slash = fs->path ? strrchr(fs->path, '/') : NULL;
    const char *root = storage_root();
    if (!fs->videos && slash && root && strcmp(fs->path, root)) {
        if (slash == strchr(fs->path, '/')) slash[1] = 0; else *slash = 0;
        show_page(0, false);
        return;
    }
    close_dir();
    lv_obj_set_hidden(fs->page, true);
    lv_obj_delete_async(fs->page);
    free(fs->path); free(fs); fs = NULL;
}

static void dismiss(lv_event_t *e)
{
    lv_obj_set_hidden(fs->dialog, true);
    lv_obj_delete_async(fs->dialog);
    fs->dialog = fs->input = fs->note = NULL;
}

static void dialog(const char *title)
{
    if (fs->dialog) dismiss(NULL);
    fs->dialog = ui_page(fs->page);
    ui_button_at(fs->dialog, "返回", 12, 6, 68, 44, false, dismiss, NULL);
    ui_label_at(fs->dialog, title, 96, 18, 211);
}

static void show_filename(const char *text)
{
    lv_obj_t *box = lv_obj_create(fs->dialog);
    ui_surface(box, true);
    lv_obj_set_pos(box, 12, 63);
    lv_obj_set_size(box, 456, 108);
    lv_obj_set_scroll_dir(box, LV_DIR_VER);
    lv_obj_set_style_pad_all(box, 9, 0);
    lv_obj_t *name = lv_label_create(box);
    lv_obj_set_width(name, lv_pct(100));
    lv_label_set_text(name, text);
}

static void change(lv_event_t *e)
{
    bool rename_file = fs->input != NULL;
    FILINFO *entry = &fs->entries[fs->selected];
    const char *new_name = rename_file ? lv_textarea_get_text(fs->input) : NULL;
    if (rename_file) {
        size_t n = strlen(new_name);
        if (!n || strpbrk(new_name, "/\\:\"*?<>|") || new_name[n-1] == '.' || new_name[n-1] == ' ' ||
            strcspn(new_name, "\r\n\t") != n || new_name[0] == ' ') {
            lv_label_set_text(fs->note, "文件名无效，请换一个名称"); return;
        }
        if (!strcmp(new_name, entry->fname)) { dismiss(NULL); return; }
    }
    char *path = entry_path(entry->fname);
    char *dest = rename_file ? entry_path(new_name) : NULL;
    close_dir();
    FILINFO info;
    FRESULT res = path && (!rename_file || dest) ? f_stat(path, &info) : FR_NOT_ENOUGH_CORE;
    if (res == FR_OK && (info.fattrib & AM_DIR)) res = FR_DENIED;
    if (res == FR_OK) res = rename_file ? f_rename(path, dest) : f_unlink(path);
    free(path); free(dest);
    if (res != FR_OK) {
        ESP_LOGW("files", "%s returned FatFs error %d", rename_file ? "Rename" : "Delete", res);
        lv_label_set_text_fmt(fs->note, res == FR_EXIST ? "已有同名文件 (%d)" : "操作失败 (%d)", res);
        return;
    }
    dismiss(NULL);
    storage_changed();
    capacity();
    show_page(fs->offset, false);
}

static void rename_dialog(lv_event_t *e)
{
    dialog("重命名文件");
    fs->input = lv_textarea_create(fs->dialog);
    lv_obj_set_pos(fs->input, 12, 55); lv_obj_set_size(fs->input, 456, 42);
    lv_textarea_set_one_line(fs->input, true);
    lv_textarea_set_max_length(fs->input, FF_MAX_LFN);
    lv_textarea_set_text(fs->input, fs->entries[fs->selected].fname);
    fs->note = ui_label_at(fs->dialog, "", 14, 101, 450);
    ui_button_at(fs->dialog, "保存", 373, 6, 95, 44, true, change, NULL);
    lv_obj_t *kb = lv_keyboard_create(fs->dialog);
    lv_obj_set_size(kb, 480, 191); lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_text_font(kb, LV_FONT_DEFAULT, LV_PART_ITEMS);
    lv_keyboard_set_textarea(kb, fs->input);
    lv_obj_add_event_cb(fs->input, change, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(fs->input, dismiss, LV_EVENT_CANCEL, NULL);
}

static void delete_dialog(lv_event_t *e)
{
    dialog("删除文件");
    show_filename(fs->entries[fs->selected].fname);
    fs->note = ui_label_at(fs->dialog, "删除后无法恢复。", 16, 183, 448);
    ui_button_at(fs->dialog, "取消", 12, 249, 208, 54, false, dismiss, NULL);
    ui_button_at(fs->dialog, "确认删除", 230, 249, 238, 54, true, change, NULL);
}

static void choose(lv_event_t *e)
{
    fs->selected = (unsigned)(uintptr_t)lv_event_get_user_data(e);
    FILINFO *f = &fs->entries[fs->selected];
    if (fs->videos) {
        char *path = NULL;
        if (talk_busy()) { video_status("语音任务进行中，请稍后播放"); return; }
        if (asprintf(&path, "/sdcard/video/%s", f->fname) < 0) { video_status("视频路径内存不足"); return; }
        if (!video_movie_open(lv_layer_top(), path, video_status))
            video_status("打开失败，请检查卡和视频格式");
        free(path);
        return;
    }
    if (f->fattrib & AM_DIR) {
        char *path = entry_path(f->fname);
        if (!path) { lv_label_set_text(fs->summary, "内存不足"); return; }
        free(fs->path); fs->path = path;
        show_page(0, false); return;
    }
    dialog("文件详情");
    show_filename(f->fname);
    char size[56];
    snprintf(size, sizeof(size), "大小  %llu B", (unsigned long long)f->fsize);
    ui_label_at(fs->dialog, size, 16, 182, 448);
    ui_button_at(fs->dialog, "重命名", 12, 249, 224, 54, false, rename_dialog, NULL);
    ui_button_at(fs->dialog, "删除文件", 246, 249, 222, 54, false, delete_dialog, NULL);
}

static void open_browser(bool videos)
{
    if (fs) return;
    fs = heap_caps_calloc(1, sizeof(*fs), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fs) return;
    fs->videos = videos;
    if (storage_root()) {
        if (videos) {
            char *dir;
            if (asprintf(&dir, "%svideo", storage_root()) >= 0) {
                fs->path = dir;
                if (f_mkdir(dir) == FR_OK) storage_changed();
            }
        } else fs->path = strdup(storage_root());
    }
    fs->page = ui_page(lv_screen_active());
    ui_button_at(fs->page, "返回", 12, 6, 66, 44, false, back, NULL);
    ui_label_at(fs->page, videos ? "视频播放" : "TF 卡管理", 91, 18, 110);
    fs->summary = ui_label_at(fs->page, "", 198, 18, 270);
    lv_obj_set_style_text_align(fs->summary, LV_TEXT_ALIGN_RIGHT, 0);
    fs->path_label = ui_label_at(fs->page, "/", 14, 55, 447);
    lv_label_set_long_mode(fs->path_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    fs->list = lv_obj_create(fs->page);
    ui_surface(fs->list, false);
    lv_obj_set_pos(fs->list, 8, 79); lv_obj_set_size(fs->list, 464, 181);
    lv_obj_set_style_pad_all(fs->list, 4, 0);
    lv_obj_set_style_pad_row(fs->list, 4, 0);
    lv_obj_set_flex_flow(fs->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(fs->list, LV_DIR_VER);
    fs->prev = ui_button_at(fs->page, "上页", 12, 265, 84, 45, false, page_nav, (void *)(intptr_t)-1);
    fs->number = ui_label_at(fs->page, "", 110, 279, 113);
    fs->next = ui_button_at(fs->page, "下页", 228, 265, 84, 45, false, page_nav, (void *)1);
    ui_button_at(fs->page, "刷新", 324, 265, 144, 45, false, page_nav, NULL);
    capacity();
    show_page(0, false);
}

void file_manager_open(lv_event_t *event) { open_browser(false); }
void video_library_open(lv_event_t *event) { open_browser(true); }
