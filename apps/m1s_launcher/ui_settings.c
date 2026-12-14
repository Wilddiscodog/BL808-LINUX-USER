#include "ui_app.h"
#include "ui_isp.h"
#include "wifi_mgr.h"
#include "hal_linux.h"
#include "m1s_xram_ctl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>

#define OTA_STATUS_FILE "/tmp/m1s_ota.status"

static lv_obj_t *g_wifi_status_lbl = NULL;
static lv_obj_t *g_wifi_saved_lbl = NULL;
static lv_obj_t *g_wifi_list = NULL;
static lv_obj_t *g_scan_btn = NULL;
static lv_obj_t *g_disc_btn = NULL;
static lv_obj_t *g_forget_btn = NULL;
static lv_obj_t *g_spinner = NULL;

static lv_obj_t *g_panel_wifi = NULL;
static lv_obj_t *g_panel_disp = NULL;
static lv_obj_t *g_panel_ota = NULL;
static lv_obj_t *g_panel_stream = NULL;
static lv_obj_t *g_panel_isp = NULL;
static lv_obj_t *g_panel_about = NULL;

static lv_obj_t *g_nav_wifi_btn = NULL;
static lv_obj_t *g_nav_disp_btn = NULL;
static lv_obj_t *g_nav_ota_btn = NULL;
static lv_obj_t *g_nav_stream_btn = NULL;
static lv_obj_t *g_nav_isp_btn = NULL;
static lv_obj_t *g_nav_about_btn = NULL;

/* Stream panel widgets */
static lv_obj_t *g_stream_status_lbl = NULL;
static lv_obj_t *g_stream_url_lbl = NULL;

/* Display live tuner widgets */
static lv_obj_t *g_disp_info_lbl = NULL;
static lv_obj_t *g_disp_timing_lbl = NULL;
static lv_obj_t *g_disp_inv_sw = NULL;
static lv_obj_t *g_disp_val_lbls[6] = { NULL }; /* HSW, HBP, HFP, VSW, VBP, VFP */

static uint32_t g_dpi_timing[6] = { 4, 8, 4, 4, 16, 12 }; /* HSW, HBP, HFP, VSW, VBP, VFP */

/* OTA panel widgets */
static lv_obj_t *g_ota_ver_lbl = NULL;
static lv_obj_t *g_ota_ip_lbl = NULL;
static lv_obj_t *g_ota_direct_btn = NULL;
static lv_obj_t *g_ota_direct_btn_lbl = NULL;
static bool      g_ota_direct_running = false;
static lv_obj_t *g_ota_bar = NULL;
static lv_obj_t *g_ota_status_lbl = NULL;

static pid_t g_ota_pid = -1;
static char  g_last_ota_line[256] = "";
static char  g_e907_ver[32] = "";
static char  g_c906_ver[32] = "";

/* Password modal */
static lv_obj_t *g_pwd_modal = NULL;
static lv_obj_t *g_pwd_ta = NULL;
static lv_obj_t *g_pwd_kb = NULL;
static char g_selected_ssid[65] = "";

static unsigned int g_last_wifi_ver = 0;

/* ----------------- Password Modal ----------------- */

static void close_pwd_modal(void)
{
    if (g_pwd_modal) {
        lv_obj_del(g_pwd_modal);
        g_pwd_modal = NULL;
        g_pwd_ta = NULL;
        g_pwd_kb = NULL;
    }
}

static void pwd_cancel_cb(lv_event_t *e)
{
    (void)e;
    close_pwd_modal();
}

static void pwd_connect_cb(lv_event_t *e)
{
    (void)e;
    if (!g_pwd_ta) return;
    const char *pwd = lv_textarea_get_text(g_pwd_ta);
    char ssid_copy[65];
    char pwd_copy[65];
    strncpy(ssid_copy, g_selected_ssid, sizeof(ssid_copy) - 1);
    ssid_copy[sizeof(ssid_copy) - 1] = '\0';
    strncpy(pwd_copy, pwd ? pwd : "", sizeof(pwd_copy) - 1);
    pwd_copy[sizeof(pwd_copy) - 1] = '\0';

    close_pwd_modal();
    wifi_mgr_connect(ssid_copy, pwd_copy);
}

static void pwd_show_cb(lv_event_t *e)
{
    lv_obj_t *cb = lv_event_get_target(e);
    if (g_pwd_ta) {
        lv_textarea_set_password_mode(g_pwd_ta, !lv_obj_has_state(cb, LV_STATE_CHECKED));
    }
}

static void kb_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        pwd_connect_cb(e);
    } else if (code == LV_EVENT_CANCEL) {
        close_pwd_modal();
    }
}

static void open_pwd_modal(const char *ssid)
{
    close_pwd_modal();
    strncpy(g_selected_ssid, ssid, sizeof(g_selected_ssid) - 1);
    g_selected_ssid[sizeof(g_selected_ssid) - 1] = '\0';

    g_pwd_modal = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_pwd_modal);
    lv_obj_set_size(g_pwd_modal, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(g_pwd_modal, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(g_pwd_modal, LV_OPA_70, 0);

    lv_obj_t *box = lv_obj_create(g_pwd_modal);
    lv_obj_set_size(box, 540, 200);
    lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(box, lv_color_hex(0x475569), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_radius(box, 14, 0);
    lv_obj_set_style_pad_all(box, 16, 0);

    lv_obj_t *title = lv_label_create(box);
    lv_label_set_text_fmt(title, LV_SYMBOL_WIFI "  Connect to: %s", ssid);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    g_pwd_ta = lv_textarea_create(box);
    lv_obj_set_size(g_pwd_ta, 504, 44);
    lv_obj_align(g_pwd_ta, LV_ALIGN_TOP_MID, 0, 34);
    lv_textarea_set_one_line(g_pwd_ta, true);
    lv_textarea_set_password_mode(g_pwd_ta, true);
    lv_textarea_set_placeholder_text(g_pwd_ta, "Enter Wi-Fi password...");
    lv_obj_set_style_bg_color(g_pwd_ta, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_text_color(g_pwd_ta, lv_color_hex(0xF8FAFC), 0);

    char saved_ssid[65], saved_pwd[65];
    if (wifi_mgr_get_saved(saved_ssid, sizeof(saved_ssid), saved_pwd, sizeof(saved_pwd)) &&
        strcmp(saved_ssid, ssid) == 0 && saved_pwd[0] != '\0') {
        lv_textarea_set_text(g_pwd_ta, saved_pwd);
    }

    lv_obj_t *cb_show = lv_checkbox_create(box);
    lv_checkbox_set_text(cb_show, "Show password");
    lv_obj_set_style_text_font(cb_show, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(cb_show, lv_color_hex(0xCBD5E1), 0);
    lv_obj_align(cb_show, LV_ALIGN_BOTTOM_LEFT, 0, -8);
    lv_obj_add_event_cb(cb_show, pwd_show_cb, LV_EVENT_VALUE_CHANGED, NULL);

    lv_obj_t *btn_cancel = lv_btn_create(box);
    lv_obj_set_size(btn_cancel, 110, 40);
    lv_obj_align(btn_cancel, LV_ALIGN_BOTTOM_RIGHT, -124, 0);
    lv_obj_set_style_bg_color(btn_cancel, lv_color_hex(0x475569), 0);
    lv_obj_add_event_cb(btn_cancel, pwd_cancel_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lc = lv_label_create(btn_cancel);
    lv_label_set_text(lc, "Cancel");
    lv_obj_center(lc);

    lv_obj_t *btn_conn = lv_btn_create(box);
    lv_obj_set_size(btn_conn, 114, 40);
    lv_obj_align(btn_conn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(btn_conn, lv_color_hex(0x2563EB), 0);
    lv_obj_add_event_cb(btn_conn, pwd_connect_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lo = lv_label_create(btn_conn);
    lv_label_set_text(lo, "Connect");
    lv_obj_center(lo);

    g_pwd_kb = lv_keyboard_create(g_pwd_modal);
    lv_obj_set_size(g_pwd_kb, 800, 236);
    lv_obj_align(g_pwd_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(g_pwd_kb, g_pwd_ta);
    lv_obj_add_event_cb(g_pwd_kb, kb_event_cb, LV_EVENT_ALL, NULL);
}

/* ----------------- OTA Helpers ----------------- */

static void refresh_ota_versions(void)
{
    if (g_c906_ver[0] == '\0') {
        m1s_get_c906_version(g_c906_ver, sizeof(g_c906_ver));
    }
    if (g_e907_ver[0] == '\0') {
        m1s_get_e907_version_cached(g_e907_ver, sizeof(g_e907_ver));
    }
    if (g_ota_ver_lbl) {
        lv_label_set_text_fmt(g_ota_ver_lbl,
            "C906 (Linux):  v%s     |     E907 (RTOS):  %s%s\n"
            "Upgrade & downgrade supported (no version restriction).",
            g_c906_ver[0] ? g_c906_ver : M1S_C906_FW_VERSION,
            g_e907_ver[0] ? "v" : "",
            g_e907_ver[0] ? g_e907_ver : "...");
    }
}

static void stop_ota_process(void)
{
    if (g_ota_pid > 0) {
        kill(g_ota_pid, SIGTERM);
        waitpid(g_ota_pid, NULL, WNOHANG);
        g_ota_pid = -1;
    }
    g_ota_direct_running = false;
    if (g_ota_direct_btn_lbl) lv_label_set_text(g_ota_direct_btn_lbl, LV_SYMBOL_UPLOAD "  Enter Upgrade Mode");
    if (g_ota_direct_btn) lv_obj_set_style_bg_color(g_ota_direct_btn, lv_color_hex(0x2563EB), 0);
}

static void spawn_ota_direct(void)
{
    stop_ota_process();
    unlink(OTA_STATUS_FILE);
    g_last_ota_line[0] = '\0';

    pid_t pid = fork();
    if (pid == 0) {
        execlp("m1s_ota", "m1s_ota", "direct", "--status-file", OTA_STATUS_FILE, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        g_ota_pid = pid;
        g_ota_direct_running = true;
        if (g_ota_direct_btn_lbl) lv_label_set_text(g_ota_direct_btn_lbl, LV_SYMBOL_STOP "  Exit Upgrade Mode");
        if (g_ota_direct_btn) lv_obj_set_style_bg_color(g_ota_direct_btn, lv_color_hex(0xDC2626), 0);
    }
}

static void ota_direct_btn_cb(lv_event_t *e)
{
    (void)e;
    if (g_ota_direct_running) {
        /* SIGTERM makes m1s_ota restore Linux Wi-Fi forwarding before exiting */
        stop_ota_process();
        if (g_ota_status_lbl) lv_label_set_text(g_ota_status_lbl, "Upgrade mode exited. Linux networking restored.");
        if (g_ota_bar) lv_bar_set_value(g_ota_bar, 0, LV_ANIM_OFF);
    } else {
        spawn_ota_direct();
    }
}

static void sync_ota_status(const wifi_status_t *wst)
{
    if (g_e907_ver[0] == '\0') {
        refresh_ota_versions();
    }

    if (g_ota_pid > 0) {
        int st = 0;
        pid_t r = waitpid(g_ota_pid, &st, WNOHANG);
        if (r == g_ota_pid) {
            g_ota_pid = -1;
            if (g_ota_direct_running) {
                g_ota_direct_running = false;
                if (g_ota_direct_btn_lbl) lv_label_set_text(g_ota_direct_btn_lbl, LV_SYMBOL_UPLOAD "  Enter Upgrade Mode");
                if (g_ota_direct_btn) lv_obj_set_style_bg_color(g_ota_direct_btn, lv_color_hex(0x2563EB), 0);
            }
        }
    }

    if (g_ota_ip_lbl && wst) {
        if (g_ota_direct_running) {
            lv_label_set_text(g_ota_ip_lbl,
                "E907 Upgrade Mode ACTIVE (Linux network paused; XRAM status alive).\n"
                "Check status below for E907 web URL, then upload whole_img_d0.bin.");
        } else if (wst->ip_addr[0] != '\0') {
            lv_label_set_text(g_ota_ip_lbl,
                "Wi-Fi connected. Tap 'Enter Upgrade Mode' below to let E907 host\n"
                "the wireless upgrade web page (port 8080) directly.");
        } else {
            lv_label_set_text(g_ota_ip_lbl,
                "Wi-Fi not connected.\n"
                "Please connect to Wi-Fi first before entering Upgrade Mode.");
        }
    }

    FILE *fp = fopen(OTA_STATUS_FILE, "r");
    if (!fp) return;
    char line[256];
    if (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (strcmp(line, g_last_ota_line) != 0) {
            snprintf(g_last_ota_line, sizeof(g_last_ota_line), "%s", line);
            char *p1 = strchr(line, '|');
            char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
            if (p1 && p2) {
                *p1 = '\0';
                *p2 = '\0';
                int pct = atoi(p1 + 1);
                const char *msg = p2 + 1;
                if (g_ota_bar) lv_bar_set_value(g_ota_bar, pct, LV_ANIM_ON);
                if (g_ota_status_lbl) {
                    lv_label_set_text_fmt(g_ota_status_lbl, "[%s] %d%%  %s", line, pct, msg);
                }
            }
        }
    }
    fclose(fp);
}

/* ----------------- Display Live Hardware Tuner (/dev/mem) ----------------- */

static const int g_dpi_pins[] = {
    12, 13, 16, 17, 18, 19, 20, 21, 22, 23,
    24, 25, 26, 27, 28, 29, 30, 31, 32, 33
};

static bool phys_reg_rw(uint32_t phys_addr, bool write, uint32_t *val)
{
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) return false;
    uint32_t page_base = phys_addr & ~0xFFFU;
    uint32_t page_off  = phys_addr & 0xFFFU;
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)page_base);
    if (map == MAP_FAILED) {
        close(fd);
        return false;
    }
    volatile uint32_t *reg = (volatile uint32_t *)((uint8_t *)map + page_off);
    if (write) {
        *reg = *val;
        __sync_synchronize();
    } else {
        *val = *reg;
    }
    munmap(map, 4096);
    close(fd);
    return true;
}

static void disp_read_hw_timing(void)
{
    uint32_t h_reg = 0, v_reg = 0, dpi_cfg = 0;
    if (!phys_reg_rw(0x30012904U, false, &h_reg) ||
        !phys_reg_rw(0x30012908U, false, &v_reg) ||
        !phys_reg_rw(0x30010064U, false, &dpi_cfg)) {
        return;
    }
    uint32_t h_blank = ((h_reg >> 16) & 0xFFFU) + 1U;
    uint32_t v_blank = ((v_reg >> 16) & 0xFFFU) + 1U;
    uint32_t hsw = (dpi_cfg & 0xFFU) + 1U;
    uint32_t hfp = ((dpi_cfg >> 8) & 0xFFU) + 1U;
    uint32_t vsw = ((dpi_cfg >> 16) & 0xFFU) + 1U;
    uint32_t vfp = ((dpi_cfg >> 24) & 0xFFU) + 1U;
    uint32_t hbp = (h_blank > hsw + hfp) ? (h_blank - hsw - hfp) : 1U;
    uint32_t vbp = (v_blank > vsw + vfp) ? (v_blank - vsw - vfp) : 1U;

    g_dpi_timing[0] = hsw;
    g_dpi_timing[1] = hbp;
    g_dpi_timing[2] = hfp;
    g_dpi_timing[3] = vsw;
    g_dpi_timing[4] = vbp;
    g_dpi_timing[5] = vfp;
}

static void disp_apply_hw_timing(void)
{
    uint32_t hsw = g_dpi_timing[0];
    uint32_t hbp = g_dpi_timing[1];
    uint32_t hfp = g_dpi_timing[2];
    uint32_t vsw = g_dpi_timing[3];
    uint32_t vbp = g_dpi_timing[4];
    uint32_t vfp = g_dpi_timing[5];

    uint32_t h_blank = hsw + hbp + hfp;
    uint32_t v_blank = vsw + vbp + vfp;
    uint32_t h_total = 800U + h_blank;
    uint32_t v_total = 480U + v_blank;

    uint32_t tsrc_cfg = 0;
    if (!phys_reg_rw(0x30012900U, false, &tsrc_cfg)) return;

    /* Pause DVP_TSRC1 briefly while updating frame timing registers */
    uint32_t dis = tsrc_cfg & ~1U;
    phys_reg_rw(0x30012900U, true, &dis);

    uint32_t h_reg = ((h_total - 1U) & 0xFFFU) | (((h_blank - 1U) & 0xFFFU) << 16);
    uint32_t v_reg = ((v_total - 1U) & 0xFFFU) | (((v_blank - 1U) & 0xFFFU) << 16);
    uint32_t dpi_cfg = ((hsw - 1U) & 0xFFU) |
                       (((hfp - 1U) & 0xFFU) << 8) |
                       (((vsw - 1U) & 0xFFU) << 16) |
                       (((vfp - 1U) & 0xFFU) << 24);

    phys_reg_rw(0x30012904U, true, &h_reg);
    phys_reg_rw(0x30012908U, true, &v_reg);
    phys_reg_rw(0x30010064U, true, &dpi_cfg);

    uint32_t en = tsrc_cfg | 1U;
    phys_reg_rw(0x30012900U, true, &en);
}

/* ----------------- DPI Data-Line Bit Test (full-screen overlay) ----------------- */
/* Solid patches + 256-step R/G/B ramps. A stuck/open data line shows up as
 * a wrong tint on the solid patches, or as repeating / missing steps in the
 * ramp of the affected channel. Tap the screen to exit. */

static lv_obj_t *disp_bp_box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    return o;
}

static void disp_bitpat_close_cb(lv_event_t *e)
{
    lv_obj_t *ov = lv_event_get_target(e);
    lv_obj_del(ov);
}

static void disp_bitpat_open_cb(lv_event_t *e)
{
    (void)e;
    lv_obj_t *ov = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ov);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_set_size(ov, SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_obj_set_style_bg_color(ov, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(ov, disp_bitpat_close_cb, LV_EVENT_CLICKED, NULL);

    /* Row 0: solid patches */
    static const uint32_t solid[6] = {
        0x000000, 0xFFFFFF, 0xFF0000, 0x00FF00, 0x0000FF, 0x808080
    };
    for (int i = 0; i < 6; i++) {
        int x0 = i * SCREEN_WIDTH / 6;
        int x1 = (i + 1) * SCREEN_WIDTH / 6;
        disp_bp_box(ov, x0, 0, x1 - x0, 56, solid[i]);
    }

    /* Rows 1..3: 256-step ramps for R, G, B (each channel alone) */
    static const char *ramp_name[3] = { "R ramp 0..255", "G ramp 0..255", "B ramp 0..255" };
    for (int c = 0; c < 3; c++) {
        int y = 66 + c * 96;
        for (int i = 0; i < 256; i++) {
            int x0 = i * SCREEN_WIDTH / 256;
            int x1 = (i + 1) * SCREEN_WIDTH / 256;
            uint32_t v = (uint32_t)i;
            uint32_t col = (c == 0) ? (v << 16) : (c == 1) ? (v << 8) : v;
            disp_bp_box(ov, x0, y, x1 - x0, 64, col);
        }
        lv_obj_t *lb = lv_label_create(ov);
        lv_label_set_text(lb, ramp_name[c]);
        lv_obj_set_style_text_font(lb, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lb, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_pos(lb, 4, y + 68);
    }

    lv_obj_t *hint = lv_label_create(ov);
    lv_label_set_text(hint, "Wrong tint on solid patches or repeating steps in a ramp = bad line. Tap to exit.");
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0xFACC15), 0);
    lv_obj_set_pos(hint, 4, 440);
}

static void disp_refresh_info(void)
{
    if (!g_disp_info_lbl) return;
    uint32_t disp_cfg = 0, mipi_cfg = 0, gpio16 = 0;
    bool ok1 = phys_reg_rw(0x30010060U, false, &disp_cfg);
    bool ok2 = phys_reg_rw(0x20000794U, false, &mipi_cfg);
    bool ok3 = phys_reg_rw(0x200008C4U + 16U * 4U, false, &gpio16);
    if (!ok1 || !ok2 || !ok3) {
        lv_label_set_text(g_disp_info_lbl, "Cannot access /dev/mem");
        return;
    }
    int inv = (disp_cfg >> 31) & 1;
    int div = mipi_cfg & 0x7F;
    int drv = (gpio16 >> 2) & 0x3;
    float pclk = div > 0 ? (1500.0f / (float)div) : 0.0f;

    disp_read_hw_timing();
    uint32_t ht = 800U + g_dpi_timing[0] + g_dpi_timing[1] + g_dpi_timing[2];
    uint32_t vt = 480U + g_dpi_timing[3] + g_dpi_timing[4] + g_dpi_timing[5];
    float fps = (ht > 0 && vt > 0 && pclk > 0.0f) ? ((pclk * 1000000.0f) / (float)(ht * vt)) : 0.0f;

    lv_label_set_text_fmt(g_disp_info_lbl,
        "CLKO_INV:%d (%s) | DRV:%d/3 | DIV:%d (%.1fMHz, %.1fHz)",
        inv, inv ? "Inv" : "Norm", drv, div, pclk, fps);

    if (g_disp_timing_lbl) {
        lv_label_set_text_fmt(g_disp_timing_lbl,
            "H: total=%u (HSW=%u HBP=%u HFP=%u)  |  V: total=%u (VSW=%u VBP=%u VFP=%u)",
            (unsigned)ht, (unsigned)g_dpi_timing[0], (unsigned)g_dpi_timing[1], (unsigned)g_dpi_timing[2],
            (unsigned)vt, (unsigned)g_dpi_timing[3], (unsigned)g_dpi_timing[4], (unsigned)g_dpi_timing[5]);
    }

    for (int i = 0; i < 6; i++) {
        if (g_disp_val_lbls[i]) {
            lv_label_set_text_fmt(g_disp_val_lbls[i], "%u", (unsigned)g_dpi_timing[i]);
        }
    }

    if (g_disp_inv_sw) {
        if (inv) lv_obj_add_state(g_disp_inv_sw, LV_STATE_CHECKED);
        else     lv_obj_clear_state(g_disp_inv_sw, LV_STATE_CHECKED);
    }
}

static void disp_timing_step_cb(lv_event_t *e)
{
    intptr_t packed = (intptr_t)lv_event_get_user_data(e);
    int idx   = (int)(packed & 0xFF);
    int delta = (int)(packed >> 8);
    if (idx < 0 || idx >= 6) return;

    int next = (int)g_dpi_timing[idx] + delta;
    if (next < 1) next = 1;
    if (next > 250) next = 250;
    g_dpi_timing[idx] = (uint32_t)next;
    disp_apply_hw_timing();
    disp_refresh_info();
}

static void disp_preset_cb(lv_event_t *e)
{
    int preset = (int)(intptr_t)lv_event_get_user_data(e);
    if (preset == 0) {
        /* Current DTS: 816x512 */
        uint32_t p[6] = { 4, 8, 4, 4, 16, 12 };
        memcpy(g_dpi_timing, p, sizeof(p));
    } else if (preset == 1) {
        /* Official Sipeed standard_dpi.c: 900x530 */
        uint32_t p[6] = { 4, 82, 14, 5, 6, 39 };
        memcpy(g_dpi_timing, p, sizeof(p));
    } else {
        /* Generic 800x480 RGB panel (AT070TN92): 1056x525 */
        uint32_t p[6] = { 48, 40, 168, 3, 29, 13 };
        memcpy(g_dpi_timing, p, sizeof(p));
    }
    disp_apply_hw_timing();
    disp_refresh_info();
}

static void disp_inv_sw_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool inv = lv_obj_has_state(sw, LV_STATE_CHECKED);
    uint32_t val = 0;
    if (phys_reg_rw(0x30010060U, false, &val)) {
        if (inv) val |= (1U << 31);
        else     val &= ~(1U << 31);
        phys_reg_rw(0x30010060U, true, &val);
    }
    disp_refresh_info();
}

static void disp_drv_btn_cb(lv_event_t *e)
{
    uint32_t drv = (uint32_t)(uintptr_t)lv_event_get_user_data(e) & 0x3U;
    for (size_t i = 0; i < sizeof(g_dpi_pins) / sizeof(g_dpi_pins[0]); i++) {
        uint32_t addr = 0x200008C4U + (uint32_t)g_dpi_pins[i] * 4U;
        uint32_t val = 0;
        if (phys_reg_rw(addr, false, &val)) {
            val = (val & ~(0x3U << 2)) | (drv << 2);
            phys_reg_rw(addr, true, &val);
        }
    }
    disp_refresh_info();
}

static void disp_div_btn_cb(lv_event_t *e)
{
    uint32_t div = (uint32_t)(uintptr_t)lv_event_get_user_data(e) & 0x7EU;
    uint32_t val = 0;
    if (phys_reg_rw(0x20000794U, false, &val)) {
        val = (val & ~0x7FU) | (1U << 7) | div;
        phys_reg_rw(0x20000794U, true, &val);
    }
    disp_refresh_info();
}

/* ----------------- Navigation & Wi-Fi Callbacks ----------------- */

static void ap_item_click_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    wifi_status_t st;
    wifi_mgr_get_status(&st);
    if (idx < 0 || idx >= st.ap_count) return;

    if (st.aps[idx].is_open) {
        wifi_mgr_connect(st.aps[idx].ssid, "");
    } else {
        open_pwd_modal(st.aps[idx].ssid);
    }
}

static void scan_btn_cb(lv_event_t *e)
{
    (void)e;
    wifi_mgr_start_scan();
}

static void disc_btn_cb(lv_event_t *e)
{
    (void)e;
    wifi_mgr_disconnect();
}

static void forget_btn_cb(lv_event_t *e)
{
    (void)e;
    wifi_mgr_forget();
}

#define STREAM_MJPEG_PID   "/tmp/m1s_mjpeg.pid"
#define STREAM_PENDING_MS  4000

/* One switchable stream service = one m1s_screen_stream process */
typedef struct {
    const char *args;           /* m1s_screen_stream options for this service */
    const char *pidfile;       /* the process writes its PID here */
    lv_obj_t   *sw;            /* switch widget */
    bool        want;          /* state requested by the user */
    uint32_t    pending_until; /* lv_tick: follow `want` until then */
} stream_svc_t;

static stream_svc_t g_svc_mjpeg = { "-h 8081 -r 0",  STREAM_MJPEG_PID, NULL, false, 0 };
/* Desktop RTSP removed: camera RTSP is m1s_cam_stream; screen keeps HTTP MJPEG only. */

static pid_t stream_read_pid(const char *path)
{
    FILE *f = fopen(path, "r");
    long pid = 0;

    if (!f)
        return 0;
    if (fscanf(f, "%ld", &pid) != 1)
        pid = 0;
    fclose(f);
    return (pid_t)pid;
}

static bool stream_is_running(const char *pidfile)
{
    pid_t pid = stream_read_pid(pidfile);

    if (pid <= 0)
        return false;
    if (kill(pid, 0) == 0)
        return true;
    unlink(pidfile);    /* stale: process has exited */
    return false;
}

static void stream_start(const stream_svc_t *svc)
{
    char cmd[256];

    if (stream_is_running(svc->pidfile))
        return;
    snprintf(cmd, sizeof(cmd), "/usr/bin/m1s_screen_stream %s -p %s >/dev/null 2>&1 &",
             svc->args, svc->pidfile);
    system(cmd);
}

static void stream_stop(const stream_svc_t *svc)
{
    pid_t pid = stream_read_pid(svc->pidfile);

    if (pid > 0)
        kill(pid, SIGTERM);
}

static void stream_sync_switch(stream_svc_t *svc, bool running)
{
    if (!svc->sw)
        return;
    /* Right after a toggle keep the switch where the user put it until the process catches up */
    if (svc->pending_until && lv_tick_get() < svc->pending_until && running != svc->want)
        return;
    svc->pending_until = 0;
    if (running)
        lv_obj_add_state(svc->sw, LV_STATE_CHECKED);
    else
        lv_obj_clear_state(svc->sw, LV_STATE_CHECKED);
}

static void sync_stream_status(const wifi_status_t *wst)
{
    if (!g_stream_status_lbl)
        return;

    bool m = stream_is_running(STREAM_MJPEG_PID);

    stream_sync_switch(&g_svc_mjpeg, m);

    lv_label_set_text_fmt(g_stream_status_lbl, "MJPEG: %s",
                          m ? "RUNNING" : "STOPPED");
    lv_obj_set_style_text_color(g_stream_status_lbl,
                                m ? lv_color_hex(0x22C55E) : lv_color_hex(0x94A3B8), 0);

    if (g_stream_url_lbl && wst) {
        const char *ip = (wst->state == WIFI_STATE_CONNECTED && wst->ip_addr[0])
                             ? wst->ip_addr : "<device-ip>";
        lv_label_set_text_fmt(g_stream_url_lbl,
                              "HTTP / MJPEG:  http://%s:8081/stream", ip);
    }
}

static void stream_switch_cb(lv_event_t *e)
{
    stream_svc_t *svc = (stream_svc_t *)lv_event_get_user_data(e);
    wifi_status_t st;

    svc->want = lv_obj_has_state(svc->sw, LV_STATE_CHECKED);
    svc->pending_until = lv_tick_get() + STREAM_PENDING_MS;
    if (svc->want)
        stream_start(svc);
    else
        stream_stop(svc);

    wifi_mgr_get_status(&st);
    sync_stream_status(&st);
}

static void select_tab(int tab)
{
    lv_obj_add_flag(g_panel_wifi, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_panel_disp, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_panel_ota, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_panel_stream, LV_OBJ_FLAG_HIDDEN);
    if (g_panel_isp)
        lv_obj_add_flag(g_panel_isp, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(g_panel_about, LV_OBJ_FLAG_HIDDEN);

    lv_obj_set_style_bg_color(g_nav_wifi_btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_bg_color(g_nav_disp_btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_bg_color(g_nav_ota_btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_bg_color(g_nav_stream_btn, lv_color_hex(0x334155), 0);
    if (g_nav_isp_btn)
        lv_obj_set_style_bg_color(g_nav_isp_btn, lv_color_hex(0x334155), 0);
    lv_obj_set_style_bg_color(g_nav_about_btn, lv_color_hex(0x334155), 0);

    if (tab == 0) {
        lv_obj_clear_flag(g_panel_wifi, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(g_nav_wifi_btn, lv_color_hex(0x2563EB), 0);
    } else if (tab == 1) {
        lv_obj_clear_flag(g_panel_disp, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(g_nav_disp_btn, lv_color_hex(0x2563EB), 0);
        disp_refresh_info();
    } else if (tab == 2) {
        lv_obj_clear_flag(g_panel_ota, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(g_nav_ota_btn, lv_color_hex(0x2563EB), 0);
    } else if (tab == 3) {
        lv_obj_clear_flag(g_panel_stream, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(g_nav_stream_btn, lv_color_hex(0x2563EB), 0);
        wifi_status_t st;
        wifi_mgr_get_status(&st);
        sync_stream_status(&st);
    } else if (tab == 4) {
        if (g_panel_isp)
            lv_obj_clear_flag(g_panel_isp, LV_OBJ_FLAG_HIDDEN);
        if (g_nav_isp_btn)
            lv_obj_set_style_bg_color(g_nav_isp_btn, lv_color_hex(0x2563EB), 0);
        ui_isp_refresh();
    } else {
        lv_obj_clear_flag(g_panel_about, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(g_nav_about_btn, lv_color_hex(0x2563EB), 0);
    }
}

static void nav_wifi_cb(lv_event_t *e)   { (void)e; select_tab(0); }
static void nav_disp_cb(lv_event_t *e)   { (void)e; select_tab(1); }
static void nav_ota_cb(lv_event_t *e)    { (void)e; select_tab(2); }
static void nav_stream_cb(lv_event_t *e) { (void)e; select_tab(3); }
static void nav_isp_cb(lv_event_t *e)    { (void)e; select_tab(4); }
static void nav_about_cb(lv_event_t *e)  { (void)e; select_tab(5); }

void ui_settings_sync_wifi(void)
{
    if (!g_wifi_status_lbl || !g_wifi_list) return;

    wifi_status_t st;
    wifi_mgr_get_status(&st);

    /* Always poll OTA status file even if Wi-Fi version didn't change */
    sync_ota_status(&st);
    if (g_panel_stream && !lv_obj_has_flag(g_panel_stream, LV_OBJ_FLAG_HIDDEN)) {
        sync_stream_status(&st);
    }

    if (st.version == g_last_wifi_ver) return;
    g_last_wifi_ver = st.version;

    lv_label_set_text(g_wifi_status_lbl, st.status_msg);

    char saved_ssid[65] = "";
    bool has_saved = wifi_mgr_get_saved(saved_ssid, sizeof(saved_ssid), NULL, 0);
    if (g_wifi_saved_lbl) {
        if (has_saved) {
            lv_label_set_text_fmt(g_wifi_saved_lbl, "Saved in Flash (auto-connect): %s", saved_ssid);
        } else {
            lv_label_set_text(g_wifi_saved_lbl, "Saved in Flash: (none)");
        }
    }
    if (g_forget_btn) {
        if (has_saved) lv_obj_clear_flag(g_forget_btn, LV_OBJ_FLAG_HIDDEN);
        else           lv_obj_add_flag(g_forget_btn, LV_OBJ_FLAG_HIDDEN);
    }

    bool busy = (st.state == WIFI_STATE_SCANNING || st.state == WIFI_STATE_CONNECTING);
    if (g_spinner) {
        if (busy) lv_obj_clear_flag(g_spinner, LV_OBJ_FLAG_HIDDEN);
        else      lv_obj_add_flag(g_spinner, LV_OBJ_FLAG_HIDDEN);
    }
    if (g_scan_btn) {
        if (busy) lv_obj_add_state(g_scan_btn, LV_STATE_DISABLED);
        else      lv_obj_clear_state(g_scan_btn, LV_STATE_DISABLED);
    }
    if (g_disc_btn) {
        if (st.state == WIFI_STATE_CONNECTED) lv_obj_clear_flag(g_disc_btn, LV_OBJ_FLAG_HIDDEN);
        else                                  lv_obj_add_flag(g_disc_btn, LV_OBJ_FLAG_HIDDEN);
    }

    /* Rebuild AP list */
    lv_obj_clean(g_wifi_list);
    if (st.ap_count == 0) {
        lv_obj_t *empty = lv_label_create(g_wifi_list);
        lv_label_set_text(empty, busy ? "Searching nearby access points..." : "No Wi-Fi networks listed. Tap 'Scan' above.");
        lv_obj_set_style_text_color(empty, lv_color_hex(0x94A3B8), 0);
        lv_obj_set_style_pad_all(empty, 16, 0);
        return;
    }

    for (int i = 0; i < st.ap_count; i++) {
        const wifi_ap_t *ap = &st.aps[i];
        bool is_conn = (st.state == WIFI_STATE_CONNECTED && strcmp(st.connected_ssid, ap->ssid) == 0);
        bool is_saved = (has_saved && strcmp(saved_ssid, ap->ssid) == 0);

        lv_obj_t *row = lv_btn_create(g_wifi_list);
        lv_obj_set_size(row, LV_PCT(100), 50);
        lv_obj_set_style_bg_color(row, is_conn ? lv_color_hex(0x1E3A8A) : lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x334155), LV_STATE_PRESSED);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_add_event_cb(row, ap_item_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *lbl_ssid = lv_label_create(row);
        lv_label_set_text_fmt(lbl_ssid, "%s  %s%s%s",
                              LV_SYMBOL_WIFI, ap->ssid,
                              is_conn ? "  (Connected)" : (is_saved ? "  (Saved)" : ""),
                              ap->is_open ? "" : "  *");
        lv_obj_set_style_text_font(lbl_ssid, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(lbl_ssid, lv_color_hex(0xF8FAFC), 0);
        lv_obj_align(lbl_ssid, LV_ALIGN_LEFT_MID, 0, 0);
    }
}

lv_obj_t *ui_settings_create(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);

    /* Left sidebar */
    lv_obj_t *sidebar = lv_obj_create(page);
    lv_obj_remove_style_all(sidebar);
    lv_obj_set_size(sidebar, 180, LV_PCT(100));
    lv_obj_set_style_bg_color(sidebar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_opa(sidebar, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(sidebar, 12, 0);
    lv_obj_set_flex_flow(sidebar, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(sidebar, 10, 0);

    lv_obj_t *s_title = lv_label_create(sidebar);
    lv_label_set_text(s_title, LV_SYMBOL_SETTINGS " Settings");
    lv_obj_set_style_text_font(s_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_title, lv_color_hex(0xF8FAFC), 0);
    lv_obj_set_style_pad_bottom(s_title, 8, 0);

    g_nav_wifi_btn = lv_btn_create(sidebar);
    lv_obj_set_size(g_nav_wifi_btn, LV_PCT(100), 46);
    lv_obj_set_style_bg_color(g_nav_wifi_btn, lv_color_hex(0x2563EB), 0);
    lv_obj_add_event_cb(g_nav_wifi_btn, nav_wifi_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lw = lv_label_create(g_nav_wifi_btn);
    lv_label_set_text(lw, LV_SYMBOL_WIFI "  Wi-Fi");
    lv_obj_align(lw, LV_ALIGN_LEFT_MID, 6, 0);

    g_nav_disp_btn = lv_btn_create(sidebar);
    lv_obj_set_size(g_nav_disp_btn, LV_PCT(100), 46);
    lv_obj_set_style_bg_color(g_nav_disp_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(g_nav_disp_btn, nav_disp_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ldisp = lv_label_create(g_nav_disp_btn);
    lv_label_set_text(ldisp, LV_SYMBOL_EYE_OPEN "  Display");
    lv_obj_align(ldisp, LV_ALIGN_LEFT_MID, 6, 0);

    g_nav_ota_btn = lv_btn_create(sidebar);
    lv_obj_set_size(g_nav_ota_btn, LV_PCT(100), 46);
    lv_obj_set_style_bg_color(g_nav_ota_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(g_nav_ota_btn, nav_ota_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lo = lv_label_create(g_nav_ota_btn);
    lv_label_set_text(lo, LV_SYMBOL_DOWNLOAD "  Update");
    lv_obj_align(lo, LV_ALIGN_LEFT_MID, 6, 0);

    g_nav_stream_btn = lv_btn_create(sidebar);
    lv_obj_set_size(g_nav_stream_btn, LV_PCT(100), 46);
    lv_obj_set_style_bg_color(g_nav_stream_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(g_nav_stream_btn, nav_stream_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lstream = lv_label_create(g_nav_stream_btn);
    lv_label_set_text(lstream, LV_SYMBOL_VIDEO "  Stream");
    lv_obj_align(lstream, LV_ALIGN_LEFT_MID, 6, 0);

    g_nav_isp_btn = lv_btn_create(sidebar);
    lv_obj_set_size(g_nav_isp_btn, LV_PCT(100), 46);
    lv_obj_set_style_bg_color(g_nav_isp_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(g_nav_isp_btn, nav_isp_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lisp = lv_label_create(g_nav_isp_btn);
    lv_label_set_text(lisp, LV_SYMBOL_IMAGE "  ISP");
    lv_obj_align(lisp, LV_ALIGN_LEFT_MID, 6, 0);

    g_nav_about_btn = lv_btn_create(sidebar);
    lv_obj_set_size(g_nav_about_btn, LV_PCT(100), 46);
    lv_obj_set_style_bg_color(g_nav_about_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(g_nav_about_btn, nav_about_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *la = lv_label_create(g_nav_about_btn);
    lv_label_set_text(la, LV_SYMBOL_HOME "  About");
    lv_obj_align(la, LV_ALIGN_LEFT_MID, 6, 0);

    /* ================= Panel 1: Wi-Fi ================= */
    g_panel_wifi = lv_obj_create(page);
    lv_obj_remove_style_all(g_panel_wifi);
    lv_obj_set_pos(g_panel_wifi, 180, 0);
    lv_obj_set_size(g_panel_wifi, 620, LV_PCT(100));
    lv_obj_set_style_pad_all(g_panel_wifi, 14, 0);

    /* Top action bar */
    lv_obj_t *bar = lv_obj_create(g_panel_wifi);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, LV_PCT(100), 44);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);

    g_scan_btn = lv_btn_create(bar);
    lv_obj_set_size(g_scan_btn, 108, 40);
    lv_obj_align(g_scan_btn, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_color(g_scan_btn, lv_color_hex(0x2563EB), 0);
    lv_obj_add_event_cb(g_scan_btn, scan_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ls = lv_label_create(g_scan_btn);
    lv_label_set_text(ls, LV_SYMBOL_REFRESH " Scan");
    lv_obj_center(ls);

    g_disc_btn = lv_btn_create(bar);
    lv_obj_set_size(g_disc_btn, 110, 40);
    lv_obj_align(g_disc_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(g_disc_btn, lv_color_hex(0xDC2626), 0);
    lv_obj_add_event_cb(g_disc_btn, disc_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(g_disc_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *ld = lv_label_create(g_disc_btn);
    lv_label_set_text(ld, "Disconnect");
    lv_obj_center(ld);

    g_spinner = lv_spinner_create(bar, 1000, 60);
    lv_obj_set_size(g_spinner, 26, 26);
    lv_obj_align(g_spinner, LV_ALIGN_LEFT_MID, 118, 0);
    lv_obj_add_flag(g_spinner, LV_OBJ_FLAG_HIDDEN);

    g_wifi_status_lbl = lv_label_create(bar);
    lv_label_set_text(g_wifi_status_lbl, "Tap Scan to search Wi-Fi");
    lv_obj_set_style_text_font(g_wifi_status_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_wifi_status_lbl, lv_color_hex(0xCBD5E1), 0);
    lv_obj_align(g_wifi_status_lbl, LV_ALIGN_LEFT_MID, 152, 0);

    /* Saved Flash para info strip + Forget button */
    lv_obj_t *saved_bar = lv_obj_create(g_panel_wifi);
    lv_obj_remove_style_all(saved_bar);
    lv_obj_set_size(saved_bar, LV_PCT(100), 38);
    lv_obj_align(saved_bar, LV_ALIGN_TOP_MID, 0, 50);
    lv_obj_set_style_bg_color(saved_bar, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_opa(saved_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(saved_bar, 8, 0);
    lv_obj_set_style_pad_hor(saved_bar, 12, 0);

    g_wifi_saved_lbl = lv_label_create(saved_bar);
    lv_label_set_text(g_wifi_saved_lbl, "Saved in Flash: (checking...)");
    lv_obj_set_style_text_font(g_wifi_saved_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_wifi_saved_lbl, lv_color_hex(0x93C5FD), 0);
    lv_obj_align(g_wifi_saved_lbl, LV_ALIGN_LEFT_MID, 0, 0);

    g_forget_btn = lv_btn_create(saved_bar);
    lv_obj_set_size(g_forget_btn, 88, 30);
    lv_obj_align(g_forget_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(g_forget_btn, lv_color_hex(0x991B1B), 0);
    lv_obj_add_event_cb(g_forget_btn, forget_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(g_forget_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *lf = lv_label_create(g_forget_btn);
    lv_label_set_text(lf, "Forget");
    lv_obj_set_style_text_font(lf, &lv_font_montserrat_14, 0);
    lv_obj_center(lf);

    /* Scrollable AP list */
    g_wifi_list = lv_obj_create(g_panel_wifi);
    lv_obj_remove_style_all(g_wifi_list);
    lv_obj_set_size(g_wifi_list, LV_PCT(100), 302);
    lv_obj_align(g_wifi_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_flex_flow(g_wifi_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(g_wifi_list, 8, 0);
    lv_obj_set_scroll_dir(g_wifi_list, LV_DIR_VER);

    /* ================= Panel 1.5: Display Live Tuner ================= */
    g_panel_disp = lv_obj_create(page);
    lv_obj_remove_style_all(g_panel_disp);
    lv_obj_set_pos(g_panel_disp, 180, 0);
    lv_obj_set_size(g_panel_disp, 620, LV_PCT(100));
    lv_obj_set_style_pad_all(g_panel_disp, 12, 0);
    lv_obj_set_flex_flow(g_panel_disp, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(g_panel_disp, 8, 0);
    lv_obj_set_scroll_dir(g_panel_disp, LV_DIR_VER);
    lv_obj_add_flag(g_panel_disp, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *d_title = lv_label_create(g_panel_disp);
    lv_label_set_text(d_title, LV_SYMBOL_EYE_OPEN "  DPI Display Live Tuner");
    lv_obj_set_style_text_font(d_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(d_title, lv_color_hex(0xFFFFFF), 0);

    g_disp_info_lbl = lv_label_create(g_panel_disp);
    lv_label_set_text(g_disp_info_lbl, "Reading hardware registers...");
    lv_obj_set_style_text_font(g_disp_info_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_disp_info_lbl, lv_color_hex(0x93C5FD), 0);

    g_disp_timing_lbl = lv_label_create(g_panel_disp);
    lv_label_set_text(g_disp_timing_lbl, "H/V timing...");
    lv_obj_set_style_text_font(g_disp_timing_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_disp_timing_lbl, lv_color_hex(0x86EFAC), 0);

    /* Row 1: PCLK Polarity (CLKO_INV) */
    lv_obj_t *r_inv = lv_obj_create(g_panel_disp);
    lv_obj_set_size(r_inv, LV_PCT(100), 48);
    lv_obj_set_style_bg_color(r_inv, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(r_inv, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(r_inv, 8, 0);
    lv_obj_set_style_pad_hor(r_inv, 12, 0);

    lv_obj_t *l_inv = lv_label_create(r_inv);
    lv_label_set_text(l_inv, "PCLK Invert (CLKO_INV, 0x30010060[31])");
    lv_obj_set_style_text_font(l_inv, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l_inv, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(l_inv, LV_ALIGN_LEFT_MID, 0, 0);

    g_disp_inv_sw = lv_switch_create(r_inv);
    lv_obj_align(g_disp_inv_sw, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(g_disp_inv_sw, disp_inv_sw_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* Row 2: GPIO Drive Strength (0..3) */
    lv_obj_t *r_drv = lv_obj_create(g_panel_disp);
    lv_obj_set_size(r_drv, LV_PCT(100), 50);
    lv_obj_set_style_bg_color(r_drv, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(r_drv, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(r_drv, 8, 0);
    lv_obj_set_style_pad_hor(r_drv, 12, 0);

    lv_obj_t *l_drv = lv_label_create(r_drv);
    lv_label_set_text(l_drv, "GPIO Drive:");
    lv_obj_set_style_text_font(l_drv, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l_drv, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(l_drv, LV_ALIGN_LEFT_MID, 0, 0);

    for (int d = 0; d < 4; d++) {
        lv_obj_t *b = lv_btn_create(r_drv);
        lv_obj_set_size(b, 86, 34);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, -(3 - d) * 94, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(d == 3 ? 0x2563EB : 0x475569), 0);
        lv_obj_add_event_cb(b, disp_drv_btn_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)d);
        lv_obj_t *lb = lv_label_create(b);
        lv_label_set_text_fmt(lb, "DRV %d", d);
        lv_obj_center(lb);
    }

    /* Row 3: Pixel Clock Divider */
    lv_obj_t *r_div = lv_obj_create(g_panel_disp);
    lv_obj_set_size(r_div, LV_PCT(100), 50);
    lv_obj_set_style_bg_color(r_div, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(r_div, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(r_div, 8, 0);
    lv_obj_set_style_pad_hor(r_div, 12, 0);

    lv_obj_t *l_div = lv_label_create(r_div);
    lv_label_set_text(l_div, "PCLK Div:");
    lv_obj_set_style_text_font(l_div, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l_div, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(l_div, LV_ALIGN_LEFT_MID, 0, 0);

    static const uint32_t k_divs[4] = { 46, 60, 76, 96 };
    static const char *k_div_lbls[4] = { "32M", "25M", "20M", "16M" };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_btn_create(r_div);
        lv_obj_set_size(b, 92, 34);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, -(3 - i) * 100, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(i == 1 ? 0x0F766E : 0x475569), 0);
        lv_obj_add_event_cb(b, disp_div_btn_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)k_divs[i]);
        lv_obj_t *lb = lv_label_create(b);
        lv_label_set_text(lb, k_div_lbls[i]);
        lv_obj_center(lb);
    }

    /* Row 4: Timing Presets (DTS / SDK / STD) */
    lv_obj_t *r_pre = lv_obj_create(g_panel_disp);
    lv_obj_set_size(r_pre, LV_PCT(100), 50);
    lv_obj_set_style_bg_color(r_pre, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(r_pre, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(r_pre, 8, 0);
    lv_obj_set_style_pad_hor(r_pre, 12, 0);

    lv_obj_t *l_pre = lv_label_create(r_pre);
    lv_label_set_text(l_pre, "Presets:");
    lv_obj_set_style_text_font(l_pre, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l_pre, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(l_pre, LV_ALIGN_LEFT_MID, 0, 0);

    static const char *k_pre_lbls[3] = { "DTS 816x512", "SDK 900x530", "STD 1056x525" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *b = lv_btn_create(r_pre);
        lv_obj_set_size(b, 144, 34);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, -(2 - i) * 152, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(i == 1 ? 0x7C3AED : 0x475569), 0);
        lv_obj_add_event_cb(b, disp_preset_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lb = lv_label_create(b);
        lv_label_set_text(lb, k_pre_lbls[i]);
        lv_obj_set_style_text_font(lb, &lv_font_montserrat_14, 0);
        lv_obj_center(lb);
    }

    /* Row 5: Fine-tune HSW / HBP / HFP / VSW / VBP / VFP */
    lv_obj_t *r_tim = lv_obj_create(g_panel_disp);
    lv_obj_set_size(r_tim, LV_PCT(100), 146);
    lv_obj_set_style_bg_color(r_tim, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(r_tim, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(r_tim, 8, 0);
    lv_obj_set_style_pad_all(r_tim, 8, 0);
    lv_obj_set_flex_flow(r_tim, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_row(r_tim, 6, 0);
    lv_obj_set_style_pad_column(r_tim, 8, 0);

    static const char *k_tnames[6] = { "HSW", "HBP", "HFP", "VSW", "VBP", "VFP" };
    static const int k_tstep[6] = { 2, 4, 4, 1, 2, 2 };
    for (int i = 0; i < 6; i++) {
        lv_obj_t *cell = lv_obj_create(r_tim);
        lv_obj_remove_style_all(cell);
        lv_obj_set_size(cell, 182, 58);
        lv_obj_set_style_bg_color(cell, lv_color_hex(0x0F172A), 0);
        lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(cell, 6, 0);
        lv_obj_set_style_pad_hor(cell, 6, 0);

        lv_obj_t *ln = lv_label_create(cell);
        lv_label_set_text(ln, k_tnames[i]);
        lv_obj_set_style_text_font(ln, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(ln, lv_color_hex(0x94A3B8), 0);
        lv_obj_align(ln, LV_ALIGN_TOP_MID, 0, 2);

        lv_obj_t *bm = lv_btn_create(cell);
        lv_obj_set_size(bm, 44, 30);
        lv_obj_align(bm, LV_ALIGN_BOTTOM_LEFT, 0, -4);
        lv_obj_set_style_bg_color(bm, lv_color_hex(0x334155), 0);
        lv_obj_add_event_cb(bm, disp_timing_step_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)((-k_tstep[i] << 8) | i));
        lv_obj_t *lm = lv_label_create(bm);
        lv_label_set_text_fmt(lm, "-%d", k_tstep[i]);
        lv_obj_set_style_text_font(lm, &lv_font_montserrat_14, 0);
        lv_obj_center(lm);

        g_disp_val_lbls[i] = lv_label_create(cell);
        lv_label_set_text_fmt(g_disp_val_lbls[i], "%u", (unsigned)g_dpi_timing[i]);
        lv_obj_set_style_text_font(g_disp_val_lbls[i], &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(g_disp_val_lbls[i], lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(g_disp_val_lbls[i], LV_ALIGN_BOTTOM_MID, 0, -8);

        lv_obj_t *bp = lv_btn_create(cell);
        lv_obj_set_size(bp, 44, 30);
        lv_obj_align(bp, LV_ALIGN_BOTTOM_RIGHT, 0, -4);
        lv_obj_set_style_bg_color(bp, lv_color_hex(0x2563EB), 0);
        lv_obj_add_event_cb(bp, disp_timing_step_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)((k_tstep[i] << 8) | i));
        lv_obj_t *lp = lv_label_create(bp);
        lv_label_set_text_fmt(lp, "+%d", k_tstep[i]);
        lv_obj_set_style_text_font(lp, &lv_font_montserrat_14, 0);
        lv_obj_center(lp);
    }

    /* Row 6: Sharpness & thin-stroke test chart */
    lv_obj_t *r_test = lv_obj_create(g_panel_disp);
    lv_obj_set_size(r_test, LV_PCT(100), 118);
    lv_obj_set_style_bg_color(r_test, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_color(r_test, lv_color_hex(0x475569), 0);
    lv_obj_set_style_radius(r_test, 8, 0);
    lv_obj_set_style_pad_all(r_test, 10, 0);

    lv_obj_t *t1 = lv_label_create(r_test);
    lv_label_set_text(t1, "14px: IIII llll 1111 HHHH EEEE MMMM WWWW 0123456789");
    lv_obj_set_style_text_font(t1, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(t1, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(t1, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *t2 = lv_label_create(r_test);
    lv_label_set_text(t2, "16px: The quick brown fox jumps over 1234567890 ||||");
    lv_obj_set_style_text_font(t2, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(t2, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(t2, LV_ALIGN_TOP_LEFT, 0, 26);

    lv_obj_t *t3 = lv_label_create(r_test);
    lv_label_set_text(t3, "20px: BL808 DPI Sharpness Test - H1lI|0O8B");
    lv_obj_set_style_text_font(t3, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(t3, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(t3, LV_ALIGN_TOP_LEFT, 0, 54);

    lv_obj_t *t4 = lv_label_create(r_test);
    lv_label_set_text(t4, "Scroll up/down to tune CLKO_INV, DRV, PCLK, HSW/HBP/HFP, VSW/VBP/VFP");
    lv_obj_set_style_text_font(t4, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(t4, lv_color_hex(0x38BDF8), 0);
    lv_obj_align(t4, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    lv_obj_t *bt_bp = lv_btn_create(r_test);
    lv_obj_set_size(bt_bp, 140, 36);
    lv_obj_align(bt_bp, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_add_event_cb(bt_bp, disp_bitpat_open_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lb_bp = lv_label_create(bt_bp);
    lv_label_set_text(lb_bp, "Bit Test");
    lv_obj_center(lb_bp);

    /* ================= Panel 2: System Upgrade (OTA) ================= */
    g_panel_ota = lv_obj_create(page);
    lv_obj_remove_style_all(g_panel_ota);
    lv_obj_set_pos(g_panel_ota, 180, 0);
    lv_obj_set_size(g_panel_ota, 620, LV_PCT(100));
    lv_obj_set_style_pad_all(g_panel_ota, 18, 0);
    lv_obj_add_flag(g_panel_ota, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *ota_title = lv_label_create(g_panel_ota);
    lv_label_set_text(ota_title, LV_SYMBOL_DOWNLOAD "  System Upgrade");
    lv_obj_set_style_text_font(ota_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(ota_title, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(ota_title, LV_ALIGN_TOP_LEFT, 0, 0);

    /* Card 1: Current Firmware Versions (C906 + E907) */
    lv_obj_t *card_ver = lv_obj_create(g_panel_ota);
    lv_obj_set_size(card_ver, LV_PCT(100), 82);
    lv_obj_align(card_ver, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_set_style_bg_color(card_ver, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(card_ver, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(card_ver, 10, 0);
    lv_obj_set_style_pad_all(card_ver, 12, 0);

    g_ota_ver_lbl = lv_label_create(card_ver);
    lv_obj_set_style_text_font(g_ota_ver_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_ota_ver_lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_set_style_text_line_space(g_ota_ver_lbl, 6, 0);
    lv_obj_align(g_ota_ver_lbl, LV_ALIGN_LEFT_MID, 0, 0);
    refresh_ota_versions();

    /* Card 2: E907 Direct Wireless Upgrade */
    lv_obj_t *card_lan = lv_obj_create(g_panel_ota);
    lv_obj_set_size(card_lan, LV_PCT(100), 132);
    lv_obj_align(card_lan, LV_ALIGN_TOP_MID, 0, 130);
    lv_obj_set_style_bg_color(card_lan, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(card_lan, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(card_lan, 10, 0);
    lv_obj_set_style_pad_all(card_lan, 14, 0);

    g_ota_ip_lbl = lv_label_create(card_lan);
    lv_label_set_text(g_ota_ip_lbl, "Checking Wi-Fi status...");
    lv_obj_set_style_text_font(g_ota_ip_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_ota_ip_lbl, lv_color_hex(0x93C5FD), 0);
    lv_obj_set_style_text_line_space(g_ota_ip_lbl, 6, 0);
    lv_obj_align(g_ota_ip_lbl, LV_ALIGN_TOP_LEFT, 0, 0);

    g_ota_direct_btn = lv_btn_create(card_lan);
    lv_obj_set_size(g_ota_direct_btn, 250, 44);
    lv_obj_align(g_ota_direct_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(g_ota_direct_btn, lv_color_hex(0x2563EB), 0);
    lv_obj_add_event_cb(g_ota_direct_btn, ota_direct_btn_cb, LV_EVENT_CLICKED, NULL);
    g_ota_direct_btn_lbl = lv_label_create(g_ota_direct_btn);
    lv_label_set_text(g_ota_direct_btn_lbl, LV_SYMBOL_UPLOAD "  Enter Upgrade Mode");
    lv_obj_center(g_ota_direct_btn_lbl);

    /* Progress & status footer */
    g_ota_bar = lv_bar_create(g_panel_ota);
    lv_obj_set_size(g_ota_bar, LV_PCT(100), 22);
    lv_obj_align(g_ota_bar, LV_ALIGN_TOP_MID, 0, 280);
    lv_bar_set_range(g_ota_bar, 0, 100);
    lv_bar_set_value(g_ota_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(g_ota_bar, lv_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_bg_color(g_ota_bar, lv_color_hex(0x22C55E), LV_PART_INDICATOR);

    g_ota_status_lbl = lv_label_create(g_panel_ota);
    lv_obj_set_width(g_ota_status_lbl, LV_PCT(100));
    lv_label_set_long_mode(g_ota_status_lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(g_ota_status_lbl, "Ready. Target: Flash 0x230000 (12 MB PSRAM staging @ 0x53200000).");
    lv_obj_set_style_text_font(g_ota_status_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_ota_status_lbl, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(g_ota_status_lbl, LV_ALIGN_TOP_LEFT, 0, 314);

    /* ================= Panel 3: About ================= */
    /* ================= Panel 4: Screen Stream (MJPEG + RTSP) ================= */
    g_panel_stream = lv_obj_create(page);
    lv_obj_remove_style_all(g_panel_stream);
    lv_obj_set_pos(g_panel_stream, 180, 0);
    lv_obj_set_size(g_panel_stream, 620, LV_PCT(100));
    lv_obj_set_style_pad_all(g_panel_stream, 18, 0);
    lv_obj_add_flag(g_panel_stream, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *st_title = lv_label_create(g_panel_stream);
    lv_label_set_text(st_title, LV_SYMBOL_VIDEO "  LAN Screen Stream (MJPEG + RTSP)");
    lv_obj_set_style_text_font(st_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(st_title, lv_color_hex(0xF8FAFC), 0);
    lv_obj_align(st_title, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *card_st = lv_obj_create(g_panel_stream);
    lv_obj_set_size(card_st, LV_PCT(100), 180);
    lv_obj_align(card_st, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_set_style_bg_color(card_st, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_width(card_st, 0, 0);
    lv_obj_set_style_radius(card_st, 10, 0);
    lv_obj_set_style_pad_all(card_st, 16, 0);

    g_stream_status_lbl = lv_label_create(card_st);
    lv_label_set_text(g_stream_status_lbl, "MJPEG: STOPPED");
    lv_obj_set_style_text_font(g_stream_status_lbl, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(g_stream_status_lbl, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(g_stream_status_lbl, LV_ALIGN_TOP_LEFT, 0, 0);

    g_stream_url_lbl = lv_label_create(card_st);
    lv_label_set_text(g_stream_url_lbl,
                      "HTTP / MJPEG:  http://<device-ip>:8081/stream");
    lv_obj_set_style_text_font(g_stream_url_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_stream_url_lbl, lv_color_hex(0x93C5FD), 0);
    lv_obj_set_style_text_line_space(g_stream_url_lbl, 6, 0);
    lv_obj_align(g_stream_url_lbl, LV_ALIGN_TOP_LEFT, 0, 34);

    /* Row 1: MJPEG switch */
    lv_obj_t *lbl_mj = lv_label_create(card_st);
    lv_label_set_text(lbl_mj, "MJPEG  (browser / snapshot)");
    lv_obj_set_style_text_font(lbl_mj, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(lbl_mj, lv_color_hex(0xE2E8F0), 0);
    lv_obj_align(lbl_mj, LV_ALIGN_TOP_LEFT, 0, 100);

    g_svc_mjpeg.sw = lv_switch_create(card_st);
    lv_obj_align(g_svc_mjpeg.sw, LV_ALIGN_TOP_RIGHT, 0, 94);
    lv_obj_set_style_bg_color(g_svc_mjpeg.sw, lv_color_hex(0x2563EB), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(g_svc_mjpeg.sw, stream_switch_cb, LV_EVENT_VALUE_CHANGED, &g_svc_mjpeg);

    /* Desktop RTSP removed — use m1s_cam_stream for camera H.264 RTSP. */
    lv_obj_t *hint_cam = lv_label_create(card_st);
    lv_label_set_text(hint_cam, "Camera RTSP: m1s_cam_stream  (rtsp://ip:8554/cam)");
    lv_obj_set_style_text_font(hint_cam, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(hint_cam, lv_color_hex(0x64748B), 0);
    lv_obj_align(hint_cam, LV_ALIGN_TOP_LEFT, 0, 148);

    /* ================= Panel 5: ISP / Picture ================= */
    g_panel_isp = ui_isp_create_panel(page);

    /* ================= Panel 6: About ================= */
    g_panel_about = lv_obj_create(page);
    lv_obj_remove_style_all(g_panel_about);
    lv_obj_set_pos(g_panel_about, 180, 0);
    lv_obj_set_size(g_panel_about, 620, LV_PCT(100));
    lv_obj_set_style_pad_all(g_panel_about, 24, 0);
    lv_obj_add_flag(g_panel_about, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *ab_title = lv_label_create(g_panel_about);
    lv_label_set_text(ab_title, "About This Device");
    lv_obj_set_style_text_font(ab_title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(ab_title, lv_color_hex(0xF8FAFC), 0);

    lv_obj_t *ab_body = lv_label_create(g_panel_about);
    lv_label_set_text(ab_body,
        "Board: Sipeed M1s (BL808)\n"
        "CPU: T-Head C906 @ 480MHz (RV64) + E907 (M0 Wi-Fi/OTA)\n"
        "Memory: 49MB Linux + 1MB OpenSBI + 12MB OTA + 2MB E907\n"
        "Flash: 16MB (FW 0x10000/1MB A/B, media 0x230000, para 0xFF0000)\n"
        "Display: 800x480 RGB565 DPI (/dev/fb0) + GT911 Touch\n"
        "Wi-Fi: E907 auto-connect (para) + blwnet_xram (bleth0)\n"
        "OTA: PSRAM 12MB staging + E907 Flasher + Power-loss Rescue");
    lv_obj_set_style_text_font(ab_body, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(ab_body, lv_color_hex(0xCBD5E1), 0);
    lv_obj_set_style_text_line_space(ab_body, 10, 0);
    lv_obj_align(ab_body, LV_ALIGN_TOP_LEFT, 0, 44);

    g_last_wifi_ver = 0;
    ui_settings_sync_wifi();
    return page;
}
