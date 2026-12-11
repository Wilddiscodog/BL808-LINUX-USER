#include "hal_linux.h"
#include "wifi_mgr.h"
#include "ui_app.h"
#include "lvgl.h"

#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

static volatile int g_running = 1;

static lv_obj_t *g_pages[5];
static app_page_t g_cur_page = APP_PAGE_HOME;

static lv_obj_t *g_btn_home = NULL;
static lv_obj_t *g_lbl_title = NULL;
static lv_obj_t *g_lbl_wifi = NULL;
static lv_obj_t *g_lbl_time = NULL;

static void sig_handler(int sig)
{
    (void)sig;
    g_running = 0;
}

static void home_btn_cb(lv_event_t *e)
{
    (void)e;
    app_navigate(APP_PAGE_HOME);
}

void app_navigate(app_page_t page)
{
    static const char *titles[] = {
        "M1s Home",
        "Settings",
        "System Info",
        "Storage",
        "Touch Test",
    };

    g_cur_page = page;
    for (int i = 0; i < 5; i++) {
        if (!g_pages[i]) continue;
        if (i == (int)page) lv_obj_clear_flag(g_pages[i], LV_OBJ_FLAG_HIDDEN);
        else                lv_obj_add_flag(g_pages[i], LV_OBJ_FLAG_HIDDEN);
    }

    if (g_btn_home) {
        if (page == APP_PAGE_HOME) lv_obj_add_flag(g_btn_home, LV_OBJ_FLAG_HIDDEN);
        else                       lv_obj_clear_flag(g_btn_home, LV_OBJ_FLAG_HIDDEN);
    }
    if (g_lbl_title) {
        lv_label_set_text(g_lbl_title, titles[page]);
    }
    if (page == APP_PAGE_SYSINFO) {
        ui_sysinfo_refresh();
    }
}

static void status_timer_cb(lv_timer_t *t)
{
    (void)t;

    /* Sync Wi-Fi status bar & settings page */
    wifi_status_t wst;
    wifi_mgr_get_status(&wst);
    if (g_lbl_wifi) {
        if (wst.state == WIFI_STATE_CONNECTED) {
            lv_label_set_text_fmt(g_lbl_wifi, LV_SYMBOL_WIFI " %s",
                                  wst.ip_addr[0] ? wst.ip_addr : wst.connected_ssid);
            lv_obj_set_style_text_color(g_lbl_wifi, lv_color_hex(0x4ADE80), 0);
        } else if (wst.state == WIFI_STATE_SCANNING || wst.state == WIFI_STATE_CONNECTING) {
            lv_label_set_text(g_lbl_wifi, LV_SYMBOL_WIFI " ...");
            lv_obj_set_style_text_color(g_lbl_wifi, lv_color_hex(0xFACC15), 0);
        } else {
            lv_label_set_text(g_lbl_wifi, LV_SYMBOL_WIFI " Off");
            lv_obj_set_style_text_color(g_lbl_wifi, lv_color_hex(0x94A3B8), 0);
        }
    }

    ui_settings_sync_wifi();

    if (g_cur_page == APP_PAGE_SYSINFO) {
        ui_sysinfo_refresh();
    }

    /* Update uptime/clock in status bar */
    if (g_lbl_time) {
        time_t now = time(NULL);
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        lv_label_set_text_fmt(g_lbl_time, "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    }
}

static void create_status_bar(lv_obj_t *scr)
{
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, SCREEN_WIDTH, STATUS_BAR_H);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x020617), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_pad_hor(bar, 12, 0);

    g_btn_home = lv_btn_create(bar);
    lv_obj_set_size(g_btn_home, 86, 32);
    lv_obj_align(g_btn_home, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_color(g_btn_home, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_radius(g_btn_home, 8, 0);
    lv_obj_add_event_cb(g_btn_home, home_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(g_btn_home, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *lh = lv_label_create(g_btn_home);
    lv_label_set_text(lh, LV_SYMBOL_LEFT " Home");
    lv_obj_set_style_text_font(lh, &lv_font_montserrat_14, 0);
    lv_obj_center(lh);

    g_lbl_title = lv_label_create(bar);
    lv_label_set_text(g_lbl_title, "M1s Home");
    lv_obj_set_style_text_font(g_lbl_title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(g_lbl_title, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(g_lbl_title, LV_ALIGN_CENTER, 0, 0);

    g_lbl_time = lv_label_create(bar);
    lv_label_set_text(g_lbl_time, "00:00");
    lv_obj_set_style_text_font(g_lbl_time, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_lbl_time, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(g_lbl_time, LV_ALIGN_RIGHT_MID, 0, 0);

    g_lbl_wifi = lv_label_create(bar);
    lv_label_set_text(g_lbl_wifi, LV_SYMBOL_WIFI " Off");
    lv_obj_set_style_text_font(g_lbl_wifi, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_lbl_wifi, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(g_lbl_wifi, LV_ALIGN_RIGHT_MID, -64, 0);
}

int main(void)
{
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    if (hal_linux_init() != 0) {
        return 1;
    }

    wifi_mgr_init();

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0F172A), 0);

    create_status_bar(scr);

    lv_obj_t *body = lv_obj_create(scr);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 0, STATUS_BAR_H);
    lv_obj_set_size(body, SCREEN_WIDTH, SCREEN_HEIGHT - STATUS_BAR_H);

    g_pages[APP_PAGE_HOME]      = ui_home_create(body);
    g_pages[APP_PAGE_SETTINGS]  = ui_settings_create(body);
    g_pages[APP_PAGE_SYSINFO]   = ui_sysinfo_create(body);
    g_pages[APP_PAGE_STORAGE]   = ui_storage_create(body);
    g_pages[APP_PAGE_TOUCHTEST] = ui_touchtest_create(body);

    app_navigate(APP_PAGE_HOME);

    lv_timer_create(status_timer_cb, 300, NULL);

    while (g_running) {
        lv_timer_handler();
        usleep(5000);
    }

    hal_linux_deinit();
    return 0;
}
