#include "ui_app.h"
#include "wifi_mgr.h"
#include "m1s_xram_ctl.h"
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <sys/sysinfo.h>

static lv_obj_t *g_info_lbl = NULL;
static char g_sys_c906_ver[32] = "";
static char g_sys_e907_ver[32] = "";

void ui_sysinfo_refresh(void)
{
    if (!g_info_lbl) return;

    if (g_sys_c906_ver[0] == '\0') {
        m1s_get_c906_version(g_sys_c906_ver, sizeof(g_sys_c906_ver));
    }
    if (g_sys_e907_ver[0] == '\0') {
        m1s_get_e907_version_cached(g_sys_e907_ver, sizeof(g_sys_e907_ver));
    }

    struct utsname u;
    memset(&u, 0, sizeof(u));
    uname(&u);

    struct sysinfo si;
    memset(&si, 0, sizeof(si));
    sysinfo(&si);

    wifi_status_t wst;
    wifi_mgr_get_status(&wst);

    unsigned long total_kb = (si.totalram * si.mem_unit) / 1024;
    unsigned long free_kb  = (si.freeram  * si.mem_unit) / 1024;
    unsigned long used_kb  = total_kb > free_kb ? (total_kb - free_kb) : 0;

    char wifi_line[96];
    if (wst.state == WIFI_STATE_CONNECTED || wst.ip_addr[0] != '\0') {
        if (wst.connected_ssid[0])
            snprintf(wifi_line, sizeof(wifi_line), "%s", wst.connected_ssid);
        else
            snprintf(wifi_line, sizeof(wifi_line), "Connected");
    } else {
        snprintf(wifi_line, sizeof(wifi_line), "Not connected");
    }

    char buf[512];
    snprintf(buf, sizeof(buf),
             "C906 FW:  v%s\n"
             "E907 FW:  %s%s\n"
             "Kernel:   %s %s (%s)\n"
             "Uptime:   %ld min %ld sec\n"
             "Memory:   %lu KB used / %lu KB total (%lu KB free)\n"
             "Wi-Fi:    %s\n"
             "IP Addr:  %s",
             g_sys_c906_ver[0] ? g_sys_c906_ver : M1S_C906_FW_VERSION,
             g_sys_e907_ver[0] ? "v" : "",
             g_sys_e907_ver[0] ? g_sys_e907_ver : "...",
             u.sysname, u.release, u.machine,
             si.uptime / 60, si.uptime % 60,
             used_kb, total_kb, free_kb,
             wifi_line,
             wst.ip_addr[0] ? wst.ip_addr : "N/A");

    lv_label_set_text(g_info_lbl, buf);
}

lv_obj_t *ui_sysinfo_create(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(page, 24, 0);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, LV_SYMBOL_LIST "  System Information");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xF8FAFC), 0);

    lv_obj_t *card = lv_obj_create(page);
    lv_obj_set_size(card, LV_PCT(100), 300);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 50);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_pad_all(card, 20, 0);

    g_info_lbl = lv_label_create(card);
    lv_obj_set_style_text_font(g_info_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(g_info_lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_set_style_text_line_space(g_info_lbl, 14, 0);

    ui_sysinfo_refresh();
    return page;
}
