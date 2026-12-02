#include "weather_cards.h"
#include <math.h>
#include "ui_style.h"

typedef struct { lv_layer_t *layer; int x, y; } drawing_t;

static void shape(drawing_t d, int x, int y, int w, int h, int radius, uint32_t rgb)
{
    lv_draw_rect_dsc_t style;
    lv_draw_rect_dsc_init(&style);
    style.bg_color = lv_color_hex(rgb);
    style.radius = radius;
    lv_area_t area = {d.x+x, d.y+y, d.x+x+w-1, d.y+y+h-1};
    lv_draw_rect(d.layer, &style, &area);
}

static void stroke(drawing_t d, int x, int y, int ex, int ey, int width, uint32_t rgb)
{
    lv_draw_line_dsc_t style;
    lv_draw_line_dsc_init(&style);
    style.p1 = (lv_point_precise_t){d.x+x,d.y+y};
    style.p2 = (lv_point_precise_t){d.x+ex,d.y+ey};
    style.color = lv_color_hex(rgb);
    style.width = width;
    style.round_start = style.round_end = 1;
    lv_draw_line(d.layer, &style);
}

static void sun(drawing_t d)
{
    static const int8_t rays[][4] = {{23,2,23,6},{23,31,23,35},{6,19,10,19},{36,19,40,19},
        {11,7,14,10},{32,28,35,31},{11,31,14,28},{32,10,35,7}};
    for (unsigned i=0; i<8; i++) stroke(d,rays[i][0],rays[i][1],rays[i][2],rays[i][3],3,0xF4AC32);
    shape(d,12,8,23,23,16,0xFFB840);
    shape(d,14,9,18,17,12,0xFFCC55);
}

static void icon(lv_event_t *event)
{
    const weather_card_t *card = lv_event_get_user_data(event);
    lv_area_t area;
    lv_obj_get_coords(card->icon,&area);
    drawing_t d = {lv_event_get_layer(event),area.x1,area.y1};
    sky_t s = card->sky;
    if (s == SKY_UNKNOWN) { stroke(d,19,21,29,21,2,0x79909D); return; }
    if (s == SKY_CLEAR || s == SKY_FAIR) sun(d);
    if (s == SKY_CLEAR) return;
    if (s == SKY_SNOW) {
        for (int i=-1;i<=1;i+=2) {
            stroke(d,23,20,23,20+i*15,3,0xFFFFFF);
            stroke(d,23,20+i*9,18,20+i*12,2,0xE9FAFF);
            stroke(d,23,20+i*9,28,20+i*12,2,0xE9FAFF);
            for(int j=-1;j<=1;j+=2) {
                stroke(d,23,20,23+j*14,20+i*8,3,0xFFFFFF);
                stroke(d,23+j*8,20+i*5,23+j*9,20+i*11,2,0xE9FAFF);
            }
        }
        return;
    }
    int y = s == SKY_FAIR ? 17 : 8;
    uint32_t cloud = s == SKY_STORM ? 0x77B2CF : 0xFAFDFF;
    shape(d,3,y+6,40,16,9,0x6599AC);
    shape(d,3,y+3,19,16,9,cloud);
    shape(d,12,y-4,22,22,12,cloud);
    shape(d,27,y+2,17,17,9,cloud);
    shape(d,10,y+10,26,9,5,cloud);
    if (s == SKY_RAIN || s == SKY_STORM) {
        for (int x=10; x<40; x+=11) stroke(d,x,30,x-3,36,3,0x71D7FF);
        if (s==SKY_STORM) { stroke(d,26,24,21,32,4,0xFFCA52); stroke(d,25,31,21,39,3,0xFFCA52); }
    } else if (s == SKY_FOG) {
        stroke(d,5,30,31,30,2,0xD9F2F5); stroke(d,13,35,39,35,2,0xE8F6F6);
    }
}

static lv_obj_t *caption(lv_obj_t *box, int y, const lv_font_t *font)
{
    lv_obj_t *l = ui_label_at(box, "", 0,y,60);
    lv_obj_set_style_text_align(l,LV_TEXT_ALIGN_CENTER,0);
    if (font) lv_obj_set_style_text_font(l,font,0);
    return l;
}

void weather_card_create(weather_card_t *c, lv_obj_t *page, int col, lv_event_cb_t choose)
{
    c->box = lv_button_create(page);
    lv_obj_remove_style_all(c->box);
    lv_obj_set_pos(c->box,9+col*67,102);
    lv_obj_set_size(c->box,60,150);
    lv_obj_set_style_bg_opa(c->box,LV_OPA_COVER,0);
    lv_obj_set_style_radius(c->box,13,0);
    lv_obj_set_style_outline_color(c->box,lv_color_hex(0x246280),0);
    lv_obj_set_style_outline_pad(c->box,2,0);
    lv_obj_add_event_cb(c->box,choose,LV_EVENT_CLICKED,(void *)(intptr_t)col);
    c->title=caption(c->box,5,NULL);
    c->date=caption(c->box,25,&lv_font_montserrat_14);
    c->icon=lv_obj_create(c->box);
    lv_obj_remove_style_all(c->icon);
    lv_obj_set_clickable(c->icon,false);
    lv_obj_set_scrollable(c->icon,false);
    lv_obj_set_pos(c->icon,7,46);
    lv_obj_set_size(c->icon,46,42);
    lv_obj_add_event_cb(c->icon,icon,LV_EVENT_DRAW_MAIN,c);
    c->high=caption(c->box,91,&lv_font_montserrat_22);
    c->low=caption(c->box,122,&lv_font_montserrat_14);
}

const char *weather_sky_name(sky_t s)
{
    static const char *const names[]={"暂无","晴","晴间多云","阴","雨","雷暴","雪","雾"};
    return names[s <= SKY_FOG ? s : 0];
}

void weather_card_set(weather_card_t *c, const weather_day_t *day, bool selected)
{
    static const char *const weekdays[]={"周日","周一","周二","周三","周四","周五","周六"};
    static const uint32_t backgrounds[]={0xE3ECEF,0xFFF0BA,0xF9EABA,0xB7DFEC,0x548FAE,0x345D75,0xC6E5EF,0xC4DCDF};
    static const uint32_t base[]={0xD8E4E9,0xF4D27F,0xEFD48F,0x89C4D9,0x356E90,0x193F56,0x96C7DB,0xA1C3C8};
    c->sky=day->day && day->sky<=SKY_FOG ? day->sky : SKY_UNKNOWN;
    lv_obj_set_style_bg_color(c->box,lv_color_hex(backgrounds[c->sky]),0);
    lv_obj_set_style_bg_grad_color(c->box,lv_color_hex(base[c->sky]),0);
    lv_obj_set_style_bg_grad_dir(c->box,LV_GRAD_DIR_VER,0);
    lv_obj_set_style_text_color(c->box,lv_color_hex(c->sky==SKY_STORM || c->sky==SKY_RAIN ? 0xFFFFFF : 0x163F52),0);
    lv_obj_set_style_outline_width(c->box,selected ? 2 : 0,0);
    lv_obj_set_clickable(c->box,day->day != 0);
    lv_label_set_text(c->title,day->day && day->weekday<7 ? weekdays[day->weekday] : "—");
    if (day->day) {
        lv_label_set_text_fmt(c->date,"%02d/%02d",day->month,day->day);
        lv_label_set_text_fmt(c->high,"%d°",(int)lround(day->high10/10.0));
        lv_label_set_text_fmt(c->low,"%d°",(int)lround(day->low10/10.0));
    } else {
        lv_label_set_text(c->date,""); lv_label_set_text(c->high,"--"); lv_label_set_text(c->low,"");
    }
    lv_obj_invalidate(c->icon);
}
