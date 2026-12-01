#include "network_ui.h"
#include "tdq5/tdq5.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "esp_wifi_types.h"
#include "lvgl.h"

static lv_obj_t *page, *status, *list, *action_button, *action_label, *services_button;
static lv_obj_t *dialog, *password, *hint;
static lv_timer_t *timer;
static radio_t radio;
static net_peer_t selected;
static net_view_t view;
static unsigned rendered;

// Include the full set of printable ASCII punctuation for Wi-Fi passphrases.
static const char *const symbols[] = {
    "1","2","3","4","5","6","7","8","9","0", LV_SYMBOL_BACKSPACE, "\n",
    "!","@","#","$","%","^","&","*","(",")","_", "\n",
    "-","+","=","[","]","{","}","|","\\","/","~", "\n",
    "`",";",":","'","\"","<",">",",",".","?","\n",
    "abc", LV_SYMBOL_LEFT, " ", LV_SYMBOL_RIGHT, LV_SYMBOL_OK, ""
};
static lv_buttonmatrix_ctrl_t symbol_ctrl[sizeof(symbols) / sizeof(symbols[0])];

static lv_obj_t *panel(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(obj, lv_color_hex(0xf7f8fa), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(obj, false);
    return obj;
}

static lv_obj_t *label_at(lv_obj_t *parent, const char *text, int x, int y, int width)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_width(label, width);
    lv_obj_set_pos(label, x, y);
    return label;
}

static lv_obj_t *button_at(lv_obj_t *parent, const char *text, int x, int y, int width, lv_event_cb_t cb)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_pos(button, x, y);
    lv_obj_set_size(button, width, 43);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
    return button;
}

static void dismiss_password(void)
{
    lv_textarea_set_text(password, "");
    lv_obj_set_hidden(dialog, true);
    lv_obj_delete_async(dialog);
    dialog = NULL;
    password = NULL;
    rendered = UINT_MAX;
}

static void cancel_password(lv_event_t *event)
{
    if (dialog) dismiss_password();
}

static void submit_password(lv_event_t *event)
{
    if (!dialog) return;
    const char *value = lv_textarea_get_text(password);
    size_t n = strlen(value);
    bool hex_psk = n == 64 && selected.type != WIFI_AUTH_WPA3_PSK;
    for (size_t i = 0; hex_psk && i < n; ++i) {
        if (!isxdigit((unsigned char)value[i])) hex_psk = false;
    }
    if (n < 8 || (n > 63 && !hex_psk)) {
        lv_label_set_text(hint, "Enter 8-63 characters, or a valid WPA2 hex key.");
        return;
    }
    net_connect(RADIO_WIFI, &selected, value);
    dismiss_password();
}

static void ask_password(void)
{
    dialog = panel(page);
    button_at(dialog, "Back", 10, 10, 68, cancel_password);
    button_at(dialog, "Join", 386, 10, 84, submit_password);
    lv_obj_t *name = label_at(dialog, selected.name, 88, 18, 286);
    lv_obj_set_height(name, 22);
    lv_obj_set_style_text_font(name, &lv_font_source_han_sans_sc_14_cjk, 0);
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
    hint = label_at(dialog, "Wi-Fi password", 12, 58, 456);
    password = lv_textarea_create(dialog);
    lv_textarea_set_one_line(password, true);
    lv_textarea_set_password_mode(password, true);
    lv_textarea_set_password_show_time(password, 0);
    lv_textarea_set_max_length(password, 64);
    lv_obj_set_size(password, 456, 41);
    lv_obj_set_pos(password, 12, 80);
    lv_obj_t *kb = lv_keyboard_create(dialog);
    for (size_t i = 0; i < sizeof(symbol_ctrl) / sizeof(symbol_ctrl[0]); ++i) {
        symbol_ctrl[i] = LV_BUTTONMATRIX_CTRL_NO_REPEAT | 1;
    }
    lv_keyboard_set_map(kb, LV_KEYBOARD_MODE_SPECIAL, symbols, symbol_ctrl);
    lv_obj_set_size(kb, lv_pct(100), 194);
    lv_obj_align(kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(kb, password);
    lv_obj_add_event_cb(password, submit_password, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(password, cancel_password, LV_EVENT_CANCEL, NULL);
}

static void choose(lv_event_t *event)
{
    int i = (intptr_t)lv_event_get_user_data(event);
    if (dialog || view.phase != NET_IDLE || i >= view.count) return;
    selected = view.peers[i];
    if (radio == RADIO_WIFI && wifi_personal(&selected)) ask_password();
    else net_connect(radio, &selected, "");
}

static void add_peer(int i)
{
    net_peer_t *peer = &view.peers[i];
    bool wifi = radio == RADIO_WIFI;
    bool supported = wifi ? (peer->type == WIFI_AUTH_OPEN || wifi_personal(peer)) : peer->connectable;
    const uint8_t *a = peer->addr;
    char addr[18], details[72];
    snprintf(addr, sizeof(addr), "%02X:%02X:%02X:%02X:%02X:%02X",
             a[wifi ? 0 : 5], a[wifi ? 1 : 4], a[wifi ? 2 : 3],
             a[wifi ? 3 : 2], a[wifi ? 4 : 1], a[wifi ? 5 : 0]);
    const char *mode = !wifi ? (peer->connectable ? "BLE" : "Broadcast only") : !supported ? "Unsupported" :
                       peer->type == WIFI_AUTH_OPEN ? "Open" : "Password";
    snprintf(details, sizeof(details), "%s   %d dBm   %s", mode, peer->rssi, addr);
    lv_obj_t *row = lv_button_create(list);
    lv_obj_set_size(row, lv_pct(100), 62);
    lv_obj_set_style_bg_color(row, lv_color_white(), 0);
    lv_obj_set_style_text_color(row, lv_color_hex(0x152939), 0);
    lv_obj_set_style_pad_all(row, 6, 0);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_t *name = label_at(row, peer->name[0] ? peer->name : "Unnamed device", 2, 1, 434);
    lv_obj_set_height(name, 20);
    lv_obj_set_style_text_font(name, &lv_font_source_han_sans_sc_14_cjk, 0);
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
    label_at(row, details, 2, 26, 434);
    if (supported) lv_obj_add_event_cb(row, choose, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    else lv_obj_add_state(row, LV_STATE_DISABLED);
}

static void plug_action(lv_event_t *event)
{
    net_plug_control((intptr_t)lv_event_get_user_data(event));
}

static void refresh(lv_timer_t *unused)
{
    if (dialog) return;
    net_snapshot(radio, &view);
    if (rendered == view.revision) return;
    rendered = view.revision;
    lv_obj_set_hidden(services_button, radio != RADIO_BLE || view.phase != NET_UP || view.plug_session);
    lv_label_set_text(status, view.status);
    lv_obj_clean(list);
    lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
    const char *action = "Scan";
    if (view.phase == NET_UP) action = "Disconnect";
    if (view.phase == NET_JOIN) action = "Cancel";
    lv_label_set_text(action_label, action);
    if (view.phase == NET_IDLE || view.phase == NET_JOIN || view.phase == NET_UP) {
        lv_obj_remove_state(action_button, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(action_button, LV_STATE_DISABLED);
    }
    if (view.phase == NET_IDLE) {
        for (int i = 0; i < view.count; ++i) add_peer(i);
    } else if (radio == RADIO_BLE && view.phase == NET_UP && view.plug_session) {
        static const char *const titles[] = {"Read", "USB OFF", "USB ON"};
        for (int i = TDQ5_READ; i <= TDQ5_ON; ++i) {
            lv_obj_t *b = lv_button_create(list);
            lv_obj_set_size(b, lv_pct(100), 48);
            lv_obj_t *text = lv_label_create(b);
            lv_label_set_text(text, titles[i]);
            lv_obj_center(text);
            lv_obj_add_event_cb(b, plug_action, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            if (!view.plug_controls) lv_obj_add_state(b, LV_STATE_DISABLED);
        }
    }
}

static void do_action(lv_event_t *event)
{
    if (view.phase == NET_IDLE) net_scan(radio);
    else net_disconnect(radio);
}

static void inspect_services(lv_event_t *event)
{
    net_inspect_ble_services();
}

static void back(lv_event_t *event)
{
    lv_timer_delete(timer);
    lv_obj_set_hidden(page, true);
    lv_obj_delete_async(page);
    page = NULL;
}

void network_page_open(radio_t kind)
{
    if (page) return;
    radio = kind;
    rendered = UINT_MAX;
    page = panel(lv_screen_active());
    button_at(page, "Back", 8, 8, 68, back);
    label_at(page, kind == RADIO_WIFI ? "Wi-Fi" : "Bluetooth LE", 87, 22, 110);
    services_button = button_at(page, "Services", 239, 8, 110, inspect_services);
    action_button = button_at(page, "Scan", 360, 8, 112, do_action);
    action_label = lv_obj_get_child(action_button, 0);
    status = label_at(page, "", 12, 58, 456);
    lv_obj_set_style_text_font(status, &lv_font_source_han_sans_sc_14_cjk, 0);
    list = lv_obj_create(page);
    lv_obj_set_pos(list, 6, 98);
    lv_obj_set_size(list, 468, 216);
    lv_obj_set_style_pad_all(list, 3, 0);
    lv_obj_set_style_pad_row(list, 4, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    net_snapshot(kind, &view);
    if (view.phase == NET_IDLE && !view.count) net_scan(kind);
    refresh(NULL);
    timer = lv_timer_create(refresh, 200, NULL);
}

