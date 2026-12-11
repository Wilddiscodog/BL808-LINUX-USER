#ifndef UI_APP_H
#define UI_APP_H

#include "lvgl.h"

#define STATUS_BAR_H 44

typedef enum {
    APP_PAGE_HOME = 0,
    APP_PAGE_SETTINGS,
    APP_PAGE_SYSINFO,
    APP_PAGE_STORAGE,
    APP_PAGE_TOUCHTEST,
} app_page_t;

void app_navigate(app_page_t page);

lv_obj_t *ui_home_create(lv_obj_t *parent);
lv_obj_t *ui_settings_create(lv_obj_t *parent);
void ui_settings_sync_wifi(void);

lv_obj_t *ui_sysinfo_create(lv_obj_t *parent);
void ui_sysinfo_refresh(void);

lv_obj_t *ui_storage_create(lv_obj_t *parent);
lv_obj_t *ui_touchtest_create(lv_obj_t *parent);

#endif /* UI_APP_H */
