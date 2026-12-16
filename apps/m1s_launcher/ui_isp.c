#include "ui_isp.h"
#include "bflb_cam.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>

#define ISP_CONF_PATH		"/etc/m1s_isp.conf"
#define ISP_CAM_DEV		"/dev/bflb_cam"
#define ISP_I2C_DEV		"/dev/i2c-0"
#define OV2685_ADDR		0x3c
#define OV2685_REG_AWB_R	0x5186
#define OV2685_REG_AWB_B	0x5187

#define ISP_BRI_DEF		18
#define ISP_CON_DEF		120
#define ISP_SAT_DEF		125
#define ISP_WBR_DEF		0x98
#define ISP_WBB_DEF		0x90

static lv_obj_t *g_panel;
static lv_obj_t *g_status_lbl;
static lv_obj_t *g_bri_lbl;
static lv_obj_t *g_con_lbl;
static lv_obj_t *g_sat_lbl;
static lv_obj_t *g_wbr_lbl;
static lv_obj_t *g_wbb_lbl;

static int g_bri = ISP_BRI_DEF;
static int g_con = ISP_CON_DEF;
static int g_sat = ISP_SAT_DEF;
static int g_wbr = ISP_WBR_DEF;
static int g_wbb = ISP_WBB_DEF;

static int cam_isp_ioctl(int set)
{
	struct bflb_cam_isp isp;
	int fd, ret;

	fd = open(ISP_CAM_DEV, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	if (set) {
		memset(&isp, 0, sizeof(isp));
		isp.brightness = g_bri;
		isp.contrast = (unsigned)g_con;
		isp.saturation = (unsigned)g_sat;
		ret = ioctl(fd, BFLB_CAM_IOC_SET_ISP, &isp);
	} else {
		ret = ioctl(fd, BFLB_CAM_IOC_GET_ISP, &isp);
		if (ret == 0) {
			g_bri = isp.brightness;
			g_con = (int)isp.contrast;
			g_sat = (int)isp.saturation;
		}
	}
	close(fd);
	return ret < 0 ? -errno : 0;
}

static int ov2685_write_u8(uint16_t reg, uint8_t val)
{
	int fd, ret;
	uint8_t buf[3];
	struct i2c_msg msg;
	struct i2c_rdwr_ioctl_data pkt;

	fd = open(ISP_I2C_DEV, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	buf[0] = (uint8_t)(reg >> 8);
	buf[1] = (uint8_t)(reg & 0xff);
	buf[2] = val;
	msg.addr = OV2685_ADDR;
	msg.flags = 0;
	msg.len = 3;
	msg.buf = buf;
	pkt.msgs = &msg;
	pkt.nmsgs = 1;
	ret = ioctl(fd, I2C_RDWR, &pkt);
	close(fd);
	return ret < 0 ? -errno : 0;
}

static void isp_save_conf(void)
{
	FILE *fp = fopen(ISP_CONF_PATH, "w");

	if (!fp)
		return;
	fprintf(fp,
		"# M1s camera picture controls (YUV Adjust + OV2685 AWB gains)\n"
		"brightness=%d\n"
		"contrast=%d\n"
		"saturation=%d\n"
		"wb_r=%d\n"
		"wb_b=%d\n",
		g_bri, g_con, g_sat, g_wbr, g_wbb);
	fclose(fp);
}

static void isp_load_conf(void)
{
	FILE *fp = fopen(ISP_CONF_PATH, "r");
	char line[128];
	int v;

	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "brightness=%d", &v) == 1)
			g_bri = v;
		else if (sscanf(line, "contrast=%d", &v) == 1)
			g_con = v;
		else if (sscanf(line, "saturation=%d", &v) == 1)
			g_sat = v;
		else if (sscanf(line, "wb_r=%d", &v) == 1)
			g_wbr = v;
		else if (sscanf(line, "wb_b=%d", &v) == 1)
			g_wbb = v;
	}
	fclose(fp);
}

static void isp_update_labels(void)
{
	if (g_bri_lbl)
		lv_label_set_text_fmt(g_bri_lbl, "%d", g_bri);
	if (g_con_lbl)
		lv_label_set_text_fmt(g_con_lbl, "%d%%", g_con);
	if (g_sat_lbl)
		lv_label_set_text_fmt(g_sat_lbl, "%d%%", g_sat);
	if (g_wbr_lbl)
		lv_label_set_text_fmt(g_wbr_lbl, "%d", g_wbr);
	if (g_wbb_lbl)
		lv_label_set_text_fmt(g_wbb_lbl, "%d", g_wbb);
}

static void isp_apply_all(const char *note)
{
	int r1 = cam_isp_ioctl(1);
	int r2 = ov2685_write_u8(OV2685_REG_AWB_R, (uint8_t)g_wbr);
	int r3 = ov2685_write_u8(OV2685_REG_AWB_B, (uint8_t)g_wbb);

	isp_save_conf();
	isp_update_labels();
	if (!g_status_lbl)
		return;
	if (r1 == 0 && r2 == 0 && r3 == 0)
		lv_label_set_text_fmt(g_status_lbl, "Applied (%s). Saved %s",
				      note ? note : "ok", ISP_CONF_PATH);
	else
		lv_label_set_text_fmt(g_status_lbl,
				      "Partial apply: yuv=%d awb_r=%d awb_b=%d (need stream/I2C)",
				      r1, r2, r3);
}

static void clamp_bri(void)
{
	if (g_bri < -64)
		g_bri = -64;
	if (g_bri > 64)
		g_bri = 64;
}

static void clamp_pct(int *p)
{
	if (*p < 50)
		*p = 50;
	if (*p > 200)
		*p = 200;
}

static void clamp_wb(int *p)
{
	if (*p < 0)
		*p = 0;
	if (*p > 255)
		*p = 255;
}

static void step_cb(lv_event_t *e)
{
	intptr_t code = (intptr_t)lv_event_get_user_data(e);
	int which = (int)(code & 0xff);
	int delta = (int)(code >> 8);

	if (which == 0) {
		g_bri += delta;
		clamp_bri();
	} else if (which == 1) {
		g_con += delta;
		clamp_pct(&g_con);
	} else if (which == 2) {
		g_sat += delta;
		clamp_pct(&g_sat);
	} else if (which == 3) {
		g_wbr += delta;
		clamp_wb(&g_wbr);
	} else if (which == 4) {
		g_wbb += delta;
		clamp_wb(&g_wbb);
	}
	isp_apply_all("live");
}

static void reset_cb(lv_event_t *e)
{
	(void)e;
	g_bri = ISP_BRI_DEF;
	g_con = ISP_CON_DEF;
	g_sat = ISP_SAT_DEF;
	g_wbr = ISP_WBR_DEF;
	g_wbb = ISP_WBB_DEF;
	isp_apply_all("reset");
}

static lv_obj_t *make_step_row(lv_obj_t *parent, const char *name, lv_obj_t **val_lbl,
			       int which, int step)
{
	lv_obj_t *row = lv_obj_create(parent);
	lv_obj_set_size(row, LV_PCT(100), 56);
	lv_obj_set_style_bg_color(row, lv_color_hex(0x1E293B), 0);
	lv_obj_set_style_border_color(row, lv_color_hex(0x334155), 0);
	lv_obj_set_style_radius(row, 8, 0);
	lv_obj_set_style_pad_hor(row, 10, 0);

	lv_obj_t *ln = lv_label_create(row);
	lv_label_set_text(ln, name);
	lv_obj_set_style_text_font(ln, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ln, lv_color_hex(0xF8FAFC), 0);
	lv_obj_align(ln, LV_ALIGN_LEFT_MID, 0, 0);

	lv_obj_t *bm = lv_btn_create(row);
	lv_obj_set_size(bm, 48, 34);
	lv_obj_align(bm, LV_ALIGN_RIGHT_MID, -120, 0);
	lv_obj_set_style_bg_color(bm, lv_color_hex(0x334155), 0);
	lv_obj_add_event_cb(bm, step_cb, LV_EVENT_CLICKED,
			    (void *)(intptr_t)((-step << 8) | which));
	lv_obj_t *lm = lv_label_create(bm);
	lv_label_set_text_fmt(lm, "-%d", step);
	lv_obj_center(lm);

	*val_lbl = lv_label_create(row);
	lv_label_set_text(*val_lbl, "0");
	lv_obj_set_style_text_font(*val_lbl, &lv_font_montserrat_16, 0);
	lv_obj_set_style_text_color(*val_lbl, lv_color_hex(0xFFFFFF), 0);
	lv_obj_align(*val_lbl, LV_ALIGN_RIGHT_MID, -62, 0);

	lv_obj_t *bp = lv_btn_create(row);
	lv_obj_set_size(bp, 48, 34);
	lv_obj_align(bp, LV_ALIGN_RIGHT_MID, 0, 0);
	lv_obj_set_style_bg_color(bp, lv_color_hex(0x2563EB), 0);
	lv_obj_add_event_cb(bp, step_cb, LV_EVENT_CLICKED,
			    (void *)(intptr_t)((step << 8) | which));
	lv_obj_t *lp = lv_label_create(bp);
	lv_label_set_text_fmt(lp, "+%d", step);
	lv_obj_center(lp);

	return row;
}

lv_obj_t *ui_isp_create_panel(lv_obj_t *parent)
{
	g_panel = lv_obj_create(parent);
	lv_obj_remove_style_all(g_panel);
	lv_obj_set_pos(g_panel, 180, 0);
	lv_obj_set_size(g_panel, 620, LV_PCT(100));
	lv_obj_set_style_pad_all(g_panel, 12, 0);
	lv_obj_set_flex_flow(g_panel, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_row(g_panel, 8, 0);
	lv_obj_set_scroll_dir(g_panel, LV_DIR_VER);
	lv_obj_add_flag(g_panel, LV_OBJ_FLAG_HIDDEN);

	lv_obj_t *title = lv_label_create(g_panel);
	lv_label_set_text(title, LV_SYMBOL_IMAGE "  Camera ISP / Picture");
	lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
	lv_obj_set_style_text_color(title, lv_color_hex(0xFFFFFF), 0);

	lv_obj_t *hint = lv_label_create(g_panel);
	lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(hint, LV_PCT(100));
	lv_label_set_text(hint,
			  "Path: OV2685 RAW10 1-lane → DSP2 ISP → 1280x720 RTSP. "
			  "Live: YUV Adjust (bri/con/sat) + sensor AWB gains. "
			  "Saved to /etc/m1s_isp.conf (also kill -HUP cam_stream).");
	lv_obj_set_style_text_font(hint, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(hint, lv_color_hex(0x94A3B8), 0);

	g_status_lbl = lv_label_create(g_panel);
	lv_label_set_long_mode(g_status_lbl, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(g_status_lbl, LV_PCT(100));
	lv_label_set_text(g_status_lbl, "Loading...");
	lv_obj_set_style_text_font(g_status_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(g_status_lbl, lv_color_hex(0x93C5FD), 0);

	make_step_row(g_panel, "Brightness (YUVC/Adj)", &g_bri_lbl, 0, 2);
	make_step_row(g_panel, "Contrast %", &g_con_lbl, 1, 2);
	make_step_row(g_panel, "Saturation %", &g_sat_lbl, 2, 2);
	make_step_row(g_panel, "WB Red gain (0x5186)", &g_wbr_lbl, 3, 2);
	make_step_row(g_panel, "WB Blue gain (0x5187)", &g_wbb_lbl, 4, 2);

	lv_obj_t *btn = lv_btn_create(g_panel);
	lv_obj_set_size(btn, LV_PCT(100), 44);
	lv_obj_set_style_bg_color(btn, lv_color_hex(0x0F766E), 0);
	lv_obj_add_event_cb(btn, reset_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *bl = lv_label_create(btn);
	lv_label_set_text(bl, LV_SYMBOL_REFRESH "  Reset to tuned defaults");
	lv_obj_center(bl);

	isp_load_conf();
	cam_isp_ioctl(0); /* prefer driver values if available */
	isp_update_labels();
	lv_label_set_text(g_status_lbl,
			  "Ready. RTSP m1s_cam_stream then fine-tune live.");

	return g_panel;
}

void ui_isp_refresh(void)
{
	isp_load_conf();
	if (cam_isp_ioctl(0) == 0)
		lv_label_set_text(g_status_lbl, "Synced from /dev/bflb_cam");
	else
		lv_label_set_text(g_status_lbl, "Driver idle — showing saved / defaults");
	isp_update_labels();
}
