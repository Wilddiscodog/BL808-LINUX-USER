#ifndef UI_ISP_H
#define UI_ISP_H

#include "lvgl.h"

/* Build ISP picture-control panel into Settings (parent = content area). */
lv_obj_t *ui_isp_create_panel(lv_obj_t *parent);

/* Refresh labels / hardware state when tab becomes visible. */
void ui_isp_refresh(void);

#endif
