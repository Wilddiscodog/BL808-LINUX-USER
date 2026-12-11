#include "ui_app.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

static lv_obj_t *g_sd_status = NULL;
static lv_obj_t *g_file_list = NULL;

static void refresh_sd_files(void)
{
    if (!g_file_list || !g_sd_status) return;
    lv_obj_clean(g_file_list);

    if (access("/dev/mmcblk0p1", F_OK) != 0) {
        lv_label_set_text(g_sd_status, "SD Card: Not detected (/dev/mmcblk0p1 missing)");
        return;
    }

    mkdir("/mnt/sd", 0755);
    int rc = system("mountpoint -q /mnt/sd 2>/dev/null || mount /dev/mmcblk0p1 /mnt/sd >/dev/null 2>&1");
    (void)rc;

    DIR *dir = opendir("/mnt/sd");
    if (!dir) {
        lv_label_set_text(g_sd_status, "SD Card detected, failed to mount /mnt/sd");
        return;
    }

    lv_label_set_text(g_sd_status, "SD Card mounted at /mnt/sd");

    struct dirent *ent;
    int count = 0;
    while ((ent = readdir(dir)) != NULL && count < 40) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        lv_obj_t *item = lv_label_create(g_file_list);
        lv_label_set_text_fmt(item, "%s  %s",
                              ent->d_type == DT_DIR ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_FILE,
                              ent->d_name);
        lv_obj_set_style_text_font(item, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(item, lv_color_hex(0xE2E8F0), 0);
        lv_obj_set_style_pad_ver(item, 4, 0);
        count++;
    }
    closedir(dir);

    if (count == 0) {
        lv_obj_t *empty = lv_label_create(g_file_list);
        lv_label_set_text(empty, "(Directory is empty)");
        lv_obj_set_style_text_color(empty, lv_color_hex(0x94A3B8), 0);
    }
}

static void refresh_btn_cb(lv_event_t *e)
{
    (void)e;
    refresh_sd_files();
}

lv_obj_t *ui_storage_create(lv_obj_t *parent)
{
    lv_obj_t *page = lv_obj_create(parent);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(page, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(page, 24, 0);

    lv_obj_t *title = lv_label_create(page);
    lv_label_set_text(title, LV_SYMBOL_SD_CARD "  Storage (SD Card)");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xF8FAFC), 0);

    lv_obj_t *btn = lv_btn_create(page);
    lv_obj_set_size(btn, 140, 40);
    lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0xD97706), 0);
    lv_obj_add_event_cb(btn, refresh_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lb = lv_label_create(btn);
    lv_label_set_text(lb, LV_SYMBOL_REFRESH " Mount/Scan");
    lv_obj_center(lb);

    g_sd_status = lv_label_create(page);
    lv_label_set_text(g_sd_status, "Tap Mount/Scan to inspect /dev/mmcblk0p1");
    lv_obj_set_style_text_font(g_sd_status, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(g_sd_status, lv_color_hex(0x94A3B8), 0);
    lv_obj_align(g_sd_status, LV_ALIGN_TOP_LEFT, 0, 40);

    g_file_list = lv_obj_create(page);
    lv_obj_set_size(g_file_list, LV_PCT(100), 300);
    lv_obj_align(g_file_list, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(g_file_list, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_color(g_file_list, lv_color_hex(0x334155), 0);
    lv_obj_set_style_radius(g_file_list, 12, 0);
    lv_obj_set_style_pad_all(g_file_list, 14, 0);
    lv_obj_set_flex_flow(g_file_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(g_file_list, LV_DIR_VER);

    return page;
}
