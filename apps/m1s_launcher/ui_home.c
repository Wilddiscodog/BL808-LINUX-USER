#include "ui_app.h"
#include <stdio.h>

typedef struct {
    const char *icon;
    const char *title;
    const char *subtitle;
    uint32_t    color_hex;
    app_page_t  target_page;
} home_tile_t;

static const home_tile_t g_tiles[] = {
    { LV_SYMBOL_SETTINGS, "Settings",    "Wi-Fi, Display, About",  0x2563EB, APP_PAGE_SETTINGS  },
    { LV_SYMBOL_LIST,     "System Info", "CPU, RAM, Network",      0x059669, APP_PAGE_SYSINFO   },
    { LV_SYMBOL_SD_CARD,  "Storage",     "SD Card & Files",        0xD97706, APP_PAGE_STORAGE   },
    { LV_SYMBOL_EDIT,     "Touch Test",  "GT911 & Display Test",   0x7C3AED, APP_PAGE_TOUCHTEST },
};

static void tile_click_cb(lv_event_t *e)
{
    app_page_t page = (app_page_t)(intptr_t)lv_event_get_user_data(e);
    app_navigate(page);
}

lv_obj_t *ui_home_create(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(page, 24, 0);

    /* Header greeting */
    lv_obj_t *lbl_title = lv_label_create(page);
    lv_label_set_text(lbl_title, "Sipeed M1s  |  BL808 Linux");
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl_title, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(lbl_title, LV_ALIGN_TOP_LEFT, 4, 4);

    lv_obj_t *lbl_sub = lv_label_create(page);
    lv_label_set_text(lbl_sub, "Select a module to launch");
    lv_obj_set_style_text_font(lbl_sub, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl_sub, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(lbl_sub, LV_ALIGN_TOP_LEFT, 4, 36);

    /* 2x2 App Grid */
    lv_obj_t *grid = lv_obj_create(page);
    lv_obj_remove_style_all(grid);
    lv_obj_set_size(grid, LV_PCT(100), 320);
    lv_obj_align(grid, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_SPACE_BETWEEN);
    lv_obj_set_style_pad_row(grid, 18, 0);
    lv_obj_set_style_pad_column(grid, 18, 0);

    for (size_t i = 0; i < sizeof(g_tiles) / sizeof(g_tiles[0]); i++) {
        const home_tile_t *t = &g_tiles[i];

        lv_obj_t *card = lv_btn_create(grid);
        lv_obj_set_size(card, 365, 148);
        lv_obj_set_style_bg_color(card, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(0x334155), LV_STATE_PRESSED);
        lv_obj_set_style_border_color(card, lv_color_hex(0x334155), 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_radius(card, 16, 0);
        lv_obj_set_style_pad_all(card, 20, 0);
        lv_obj_set_style_shadow_width(card, 12, 0);
        lv_obj_set_style_shadow_opa(card, LV_OPA_30, 0);
        lv_obj_add_event_cb(card, tile_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)t->target_page);

        /* Colored icon badge */
        lv_obj_t *badge = lv_obj_create(card);
        lv_obj_remove_style_all(badge);
        lv_obj_set_size(badge, 64, 64);
        lv_obj_set_style_bg_color(badge, lv_color_hex(t->color_hex), 0);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(badge, 16, 0);
        lv_obj_align(badge, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_clear_flag(badge, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *ico = lv_label_create(badge);
        lv_label_set_text(ico, t->icon);
        lv_obj_set_style_text_font(ico, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(ico, lv_color_hex(0xFFFFFF), 0);
        lv_obj_center(ico);

        lv_obj_t *title = lv_label_create(card);
        lv_label_set_text(title, t->title);
        lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0xF8FAFC), 0);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 84, -14);

        lv_obj_t *sub = lv_label_create(card);
        lv_label_set_text(sub, t->subtitle);
        lv_obj_set_style_text_font(sub, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(sub, lv_color_hex(0x94A3B8), 0);
        lv_obj_align(sub, LV_ALIGN_LEFT_MID, 84, 14);
    }

    return page;
}
