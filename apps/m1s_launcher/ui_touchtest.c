#include "ui_app.h"
#include <stdio.h>

static lv_obj_t *g_coord_lbl = NULL;
static lv_obj_t *g_dot = NULL;
static lv_obj_t *g_pad = NULL;

static void pad_touch_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_get_act();
    if (!indev || !g_pad || !g_dot || !g_coord_lbl) return;

    lv_point_t p;
    lv_indev_get_point(indev, &p);

    lv_area_t a;
    lv_obj_get_coords(g_pad, &a);
    lv_coord_t rx = p.x - a.x1;
    lv_coord_t ry = p.y - a.y1;

    lv_obj_set_pos(g_dot, rx - 14, ry - 14);
    lv_obj_clear_flag(g_dot, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text_fmt(g_coord_lbl, "Touch Screen: X = %d, Y = %d", (int)p.x, (int)p.y);
}

lv_obj_t *ui_touchtest_create(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(page, 20, 0);

    g_coord_lbl = lv_label_create(page);
    lv_label_set_text(g_coord_lbl, "Touch anywhere inside the box below (GT911)");
    lv_obj_set_style_text_font(g_coord_lbl, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(g_coord_lbl, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(g_coord_lbl, LV_ALIGN_TOP_MID, 0, 0);

    g_pad = lv_obj_create(page);
    lv_obj_set_size(g_pad, 750, 340);
    lv_obj_align(g_pad, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(g_pad, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(g_pad, lv_color_hex(0x7C3AED), 0);
    lv_obj_set_style_border_width(g_pad, 2, 0);
    lv_obj_set_style_radius(g_pad, 14, 0);
    lv_obj_clear_flag(g_pad, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(g_pad, pad_touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(g_pad, pad_touch_cb, LV_EVENT_PRESSED, NULL);

    g_dot = lv_obj_create(g_pad);
    lv_obj_remove_style_all(g_dot);
    lv_obj_set_size(g_dot, 28, 28);
    lv_obj_set_style_bg_color(g_dot, lv_color_hex(0x38BDF8), 0);
    lv_obj_set_style_bg_opa(g_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_flag(g_dot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(g_dot, LV_OBJ_FLAG_CLICKABLE);

    return page;
}
