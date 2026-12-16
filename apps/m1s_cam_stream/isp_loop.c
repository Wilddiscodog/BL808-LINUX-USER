/*
 * DSP2 closed-loop ISP: AE / AWB / WDR / BNR / 2DNR / EE / static tables.
 */
#define _GNU_SOURCE
#include "isp_loop.h"
#include "bflb_cam.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>

#define DSP2_BASE		0x30011000UL
#define DSP2_MAP_SIZE		0x2000UL
#define OV2685_ADDR		0x3C

#define REG_AWB_RGR		0x290
#define REG_AWB_BGB		0x294
#define REG_AWB_SETTING		0x270
#define REG_LSC_SETTING		0x224
#define REG_CLAMP_RGR		0x114
#define REG_CLAMP_BGB		0x118
#define REG_BNR_CFG0		0x600
#define REG_DNR_A		0x354
#define REG_BLEE_0		0x360
#define REG_CS2			0x3B4
#define REG_GAMMA_A		0x328
#define REG_WDR_0		0x900
#define REG_WDR_CURVE		0xC00
#define REG_WDR_CURVE_33	0xC80
#define REG_WDR_ENH_1		0xC84
#define REG_WDR_ENH_2		0xC88
#define REG_BNR_CFG1		0x604
#define REG_BNR_CFG2		0x608
#define REG_GAMMA_1		0x700
#define REG_CC_OFFSET_0		0xF00
#define REG_CC_MATRIX_0		0xF0C
#define REG_CC_MATRIX_1		0xF10
#define REG_CC_MATRIX_2		0xF14
#define REG_CC_MATRIX_3		0xF18
#define REG_CC_CE_MATRIX	0xF1C

#define AWB_UNITY		4096U
#define AE_EXP_MIN		0x0400
#define AE_EXP_MAX		0x3A00
#define AE_GAIN_MIN		0x10
#define AE_GAIN_MAX		0xF0

struct isp_enables {
	int ae, awb, wdr, bnr, nr2d, nr3d, ee, cs;
	int blc, dpc, lsc, ccm, gamma;
	int ae_target;		/* Y mean target */
	int wdr_strength;	/* 0..100 */
};

static pthread_t g_thr;
static volatile int g_run;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct isp_loop_frame_stats g_stats;
static int g_stats_ok;
static struct isp_enables g_en = {
	.ae = 1, .awb = 1, .wdr = 1, .bnr = 1, .nr2d = 1, .nr3d = 0, .ee = 1, .cs = 1,
	/* LSC/CCM/Gamma need real tables — leave off until Phase4 cal is loaded. */
	.blc = 1, .dpc = 1, .lsc = 0, .ccm = 0, .gamma = 0,
	.ae_target = 120, .wdr_strength = 40,
};

static volatile uint32_t *g_dsp2;
static int g_memfd = -1;
static unsigned g_exp = 0x2C00;
static unsigned g_gain = 0x28;
static unsigned g_awb_r = AWB_UNITY;
static unsigned g_awb_b = AWB_UNITY;
static unsigned g_awb_g = AWB_UNITY;
static int g_nr3d_axi_ok;
static int g_static_done;

static uint32_t dsp2_rd(unsigned off)
{
	return g_dsp2 ? g_dsp2[off / 4] : 0;
}

static void dsp2_wr(unsigned off, uint32_t v)
{
	if (g_dsp2)
		g_dsp2[off / 4] = v;
}

static int sccb_wr(int fd, uint16_t reg, uint8_t val)
{
	uint8_t buf[3] = { (uint8_t)(reg >> 8), (uint8_t)reg, val };
	struct i2c_msg msg = { .addr = OV2685_ADDR, .flags = 0, .len = 3, .buf = buf };
	struct i2c_rdwr_ioctl_data rdwr = { .msgs = &msg, .nmsgs = 1 };
	return ioctl(fd, I2C_RDWR, &rdwr) < 0 ? -1 : 0;
}

static int sccb_rd(int fd, uint16_t reg, uint8_t *val)
{
	uint8_t addr[2] = { (uint8_t)(reg >> 8), (uint8_t)reg };
	struct i2c_msg msgs[2] = {
		{ .addr = OV2685_ADDR, .flags = 0, .len = 2, .buf = addr },
		{ .addr = OV2685_ADDR, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	struct i2c_rdwr_ioctl_data rdwr = { .msgs = msgs, .nmsgs = 2 };
	return ioctl(fd, I2C_RDWR, &rdwr) < 0 ? -1 : 0;
}

static int map_dsp2(void)
{
	if (g_dsp2)
		return 0;
	g_memfd = open("/dev/mem", O_RDWR | O_SYNC);
	if (g_memfd < 0)
		return -1;
	g_dsp2 = mmap(NULL, DSP2_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
		      g_memfd, DSP2_BASE);
	if (g_dsp2 == MAP_FAILED) {
		g_dsp2 = NULL;
		close(g_memfd);
		g_memfd = -1;
		return -1;
	}
	return 0;
}

static unsigned pack_awb(unsigned chroma, unsigned green)
{
	/* Empirically: [15:0]=G, [31:16]=R/B */
	return (green & 0xffffU) | ((chroma & 0xffffU) << 16);
}

static void apply_awb_gains(void)
{
	dsp2_wr(REG_AWB_RGR, pack_awb(g_awb_r, g_awb_g));
	dsp2_wr(REG_AWB_BGB, pack_awb(g_awb_b, g_awb_g));
}

static void apply_sensor_ae(int i2c)
{
	/* Manual AEC/AGC once; then only poke exposure/gain. */
	static int manual_set;
	if (!manual_set) {
		sccb_wr(i2c, 0x3503, 0x27); /* manual AE bits as in OV2685 RAW tables */
		manual_set = 1;
	}
	sccb_wr(i2c, 0x3501, (uint8_t)((g_exp >> 8) & 0xff));
	sccb_wr(i2c, 0x3502, (uint8_t)(g_exp & 0xff));
	sccb_wr(i2c, 0x350b, (uint8_t)(g_gain & 0xff));
}

static void sync_ae_from_sensor(int i2c)
{
	uint8_t hi = 0, lo = 0, g = 0;
	if (sccb_rd(i2c, 0x3501, &hi) == 0 && sccb_rd(i2c, 0x3502, &lo) == 0)
		g_exp = ((unsigned)hi << 8) | lo;
	if (sccb_rd(i2c, 0x350b, &g) == 0)
		g_gain = g;
}

/* ---- Static module bring-up (Phase 4) ---- */

static unsigned g_blc = 16;

static void enable_blc(void)
{
	/* Keep OEM clamp unless cal explicitly sets a small offset. */
	if (g_blc == 0)
		return;
	uint32_t c = (g_blc & 0xffff) | ((g_blc & 0xffff) << 16);
	dsp2_wr(REG_CLAMP_RGR, c);
	dsp2_wr(REG_CLAMP_BGB, c);
}

/* Optional calibration overrides from /etc/m1s_isp_cal.conf */
static void load_cal_conf(void)
{
	FILE *fp = fopen("/etc/m1s_isp_cal.conf", "r");
	char line[160];
	if (!fp) {
		printf("[isp-cal] no /etc/m1s_isp_cal.conf — using built-in defaults\n");
		fflush(stdout);
		return;
	}
	while (fgets(line, sizeof(line), fp)) {
		unsigned v;
		if (sscanf(line, "blc=%u", &v) == 1 && v < 256)
			g_blc = v;
	}
	fclose(fp);
	printf("[isp-cal] loaded blc=%u (CCM/Gamma/LSC from built-in + conf enables)\n", g_blc);
	fflush(stdout);
}

static void enable_dpc(void)
{
	/* Defect correction enhance group lives near front; poke safe enable via pattern stay.
	 * Use BLEE path adjacent DPC if present — strength via DNR noise floor. */
	uint32_t v = dsp2_rd(REG_DNR_A);
	v = (v & ~0xFFU) | 8U; /* noise_level */
	dsp2_wr(REG_DNR_A, v);
}

static void enable_lsc(void)
{
	/* Without a calibrated mesh, enabling LSC can black the frame — skip. */
	printf("[isp-cal] LSC enable requested but no mesh — leaving LSC off\n");
	fflush(stdout);
	(void)REG_LSC_SETTING;
}

static void enable_ccm_identity(void)
{
	/* Q11 identity (~1024) with slight sat boost on diagonal. */
	const unsigned d = 1100U;
	dsp2_wr(REG_CC_MATRIX_0, (d & 0xfff) | ((0U & 0xfff) << 16));		/* 00,01 */
	dsp2_wr(REG_CC_MATRIX_1, (0U & 0xfff) | ((0U & 0xfff) << 16));		/* 10,02 */
	dsp2_wr(REG_CC_MATRIX_2, (d & 0xfff) | ((0U & 0xfff) << 16));		/* 11,12 */
	dsp2_wr(REG_CC_MATRIX_3, (0U & 0xfff) | ((0U & 0xfff) << 16));		/* 20,21 */
	{
		uint32_t ce = dsp2_rd(REG_CC_CE_MATRIX);
		ce = (ce & ~0xfffU) | (d & 0xfff);
		dsp2_wr(REG_CC_CE_MATRIX, ce);
	}
	{
		uint32_t v = dsp2_rd(REG_CC_OFFSET_0);
		v |= (1U << 31); /* CC_ENABLE */
		dsp2_wr(REG_CC_OFFSET_0, v);
	}
}

static void enable_gamma_mild(void)
{
	/* Write a gentle lift-dark gamma into first curve bank (byte packed). */
	unsigned i;
	for (i = 0; i < 64; i++) {
		unsigned x = (i * 255) / 63;
		unsigned y = (x * 180 + 75 * 255) / 255;
		if (y > 255)
			y = 255;
		uint32_t cur = dsp2_rd(REG_GAMMA_1 + (i / 4) * 4);
		unsigned sh = (i % 4) * 8;
		cur = (cur & ~(0xffU << sh)) | ((y & 0xffU) << sh);
		dsp2_wr(REG_GAMMA_1 + (i / 4) * 4, cur);
	}
	{
		uint32_t v = dsp2_rd(REG_GAMMA_A);
		v |= (1U << 0) | (1U << 1); /* GAMMA_ON | GAMMA_EB */
		dsp2_wr(REG_GAMMA_A, v);
	}
}

static void enable_chroma_suppress(int on, unsigned gain)
{
	uint32_t v = dsp2_rd(REG_CS2);
	/* grey_th[3:0], enable[4], weight[12:8], gain[24:16] */
	v &= ~0x1fU;
	v |= 4U; /* grey_th */
	if (on)
		v |= (1U << 4);
	else
		v &= ~(1U << 4);
	v &= ~(0x1fU << 8);
	v |= (12U << 8); /* weight */
	v &= ~(0x1ffU << 16);
	if (gain > 0x1ff)
		gain = 0x1ff;
	v |= (gain & 0x1ff) << 16;
	dsp2_wr(REG_CS2, v);
}

static void enable_bnr(int weight)
{
	/* BNR_EN blacks this 1-lane RAW path even with mild thresholds.
	 * Keep disabled; use DNR 2D/3D strength instead. */
	uint32_t v = dsp2_rd(REG_BNR_CFG0);
	(void)weight;
	v &= ~(1U << 7);
	dsp2_wr(REG_BNR_CFG0, v);
	printf("[isp] BNR_EN skipped (unsafe without calibrated th); using 2DNR\n");
	fflush(stdout);
}

static void set_nr_strength(int nr2d, int nr3d, int noise_lvl)
{
	uint32_t v = dsp2_rd(REG_DNR_A);
	v &= ~0xFFU;
	v |= (unsigned)(noise_lvl & 0xff);
	v &= ~(0xFU << 24);
	v |= ((unsigned)(nr2d & 0xf) << 24);
	v &= ~(0xFU << 28);
	v |= ((unsigned)(nr3d & 0xf) << 28);
	dsp2_wr(REG_DNR_A, v);
}

static void enable_ee(int on)
{
	uint32_t v = dsp2_rd(REG_BLEE_0);
	if (on)
		v |= 1U; /* EE_EB_PRE typically bit0 */
	else
		v &= ~1U;
	dsp2_wr(REG_BLEE_0, v);
}

static void enable_wdr(int on, int strength)
{
	/*
	 * Full WDR_EN needs AXI hist/fb and blacks the pipeline without it.
	 * Use post-enhance (shadow lift / highlight tame) driven by strength.
	 */
	int s = on ? strength : 0;
	unsigned y_gain, c_gain, y_off, weight;
	uint32_t v;

	if (s < 0)
		s = 0;
	if (s > 100)
		s = 100;

	/* Keep WDR_EN off — safe on this memory budget. */
	v = dsp2_rd(REG_WDR_0);
	v &= ~1U;
	dsp2_wr(REG_WDR_0, v);
	{
		uint32_t c = dsp2_rd(REG_WDR_CURVE_33);
		c &= ~1U;
		dsp2_wr(REG_WDR_CURVE_33, c);
	}

	/* Unity gain ~256 in Q8-ish; boost shadows with strength. */
	y_gain = 256U + (unsigned)(s * 2);
	c_gain = 256U + (unsigned)(s / 2);
	y_off = (unsigned)(s / 4); /* small pedestal */
	weight = 4U + (unsigned)(s / 10);
	if (weight > 31)
		weight = 31;
	if (y_gain > 512)
		y_gain = 512;

	v = 0;
	if (on)
		v |= 1U; /* ENH_EN */
	v |= (weight & 0x1f) << 8;
	v |= (y_off & 0xfff) << 16;
	dsp2_wr(REG_WDR_ENH_1, v);
	dsp2_wr(REG_WDR_ENH_2, (c_gain & 0x7fff) | ((y_gain & 0x7fff) << 16));
}

void isp_loop_apply_static_modules(void)
{
	if (map_dsp2())
		return;
	/* Always clear sticky bits from prior runs before selective enable. */
	{
		uint32_t v = dsp2_rd(REG_LSC_SETTING);
		v &= ~(1U << 8);
		dsp2_wr(REG_LSC_SETTING, v);
	}
	{
		uint32_t v = dsp2_rd(REG_CC_OFFSET_0);
		v &= ~(1U << 31);
		dsp2_wr(REG_CC_OFFSET_0, v);
	}
	{
		uint32_t v = dsp2_rd(REG_GAMMA_A);
		v &= ~((1U << 0) | (1U << 1) | (1U << 4));
		dsp2_wr(REG_GAMMA_A, v);
	}
	/* Restore OEM-ish black level (do not leave a stale clamp of 16). */
	dsp2_wr(REG_CLAMP_RGR, 0);
	dsp2_wr(REG_CLAMP_BGB, 0);
	enable_wdr(0, 0);
	enable_chroma_suppress(0, 0);
	enable_ee(0);
	set_nr_strength(0, 0, 0);
	if (g_en.blc)
		enable_blc();
	if (g_en.dpc)
		enable_dpc();
	if (g_en.lsc)
		enable_lsc();
	if (g_en.ccm)
		enable_ccm_identity();
	if (g_en.gamma)
		enable_gamma_mild();
	if (g_en.bnr)
		enable_bnr(24);
	else {
		uint32_t v = dsp2_rd(REG_BNR_CFG0);
		v &= ~(1U << 7);
		dsp2_wr(REG_BNR_CFG0, v);
	}
	if (g_en.ee)
		enable_ee(1);
	if (g_en.cs)
		enable_chroma_suppress(1, 64);
	if (g_en.wdr)
		enable_wdr(1, g_en.wdr_strength);
	set_nr_strength(g_en.nr2d ? 6 : 0, g_en.nr3d ? 4 : 0, 10);
	/* Keep AWB gain select bits */
	{
		uint32_t a = dsp2_rd(REG_AWB_SETTING);
		a |= (1U << 2) | (1U << 3);
		dsp2_wr(REG_AWB_SETTING, a);
	}
	/* Seed AWB from whatever main/raw conf already programmed. */
	{
		uint32_t rgr = dsp2_rd(REG_AWB_RGR);
		uint32_t bgb = dsp2_rd(REG_AWB_BGB);
		g_awb_g = rgr & 0xffffU;
		g_awb_r = (rgr >> 16) & 0xffffU;
		g_awb_b = (bgb >> 16) & 0xffffU;
		if (g_awb_g < 2000)
			g_awb_g = AWB_UNITY;
		if (g_awb_r < 2000)
			g_awb_r = AWB_UNITY;
		if (g_awb_b < 2000)
			g_awb_b = AWB_UNITY;
	}
	g_static_done = 1;
	printf("[isp] static modules applied blc=%d dpc=%d lsc=%d ccm=%d gamma=%d bnr=%d ee=%d cs=%d wdr=%d awb_seed=R%uG%uB%u\n",
	       g_en.blc, g_en.dpc, g_en.lsc, g_en.ccm, g_en.gamma, g_en.bnr, g_en.ee, g_en.cs,
	       g_en.wdr, g_awb_r, g_awb_g, g_awb_b);
	fflush(stdout);
}

static int parse_bool_line(const char *line, const char *key, int *dst)
{
	int v;
	char fmt[64];
	snprintf(fmt, sizeof(fmt), "%s=%%d", key);
	if (sscanf(line, fmt, &v) == 1) {
		*dst = v ? 1 : 0;
		return 1;
	}
	return 0;
}

void isp_loop_reload_conf(void)
{
	FILE *fp = fopen("/etc/m1s_isp.conf", "r");
	char line[128];
	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		int v;
		parse_bool_line(line, "ae_enable", &g_en.ae);
		parse_bool_line(line, "awb_enable", &g_en.awb);
		parse_bool_line(line, "wdr_enable", &g_en.wdr);
		parse_bool_line(line, "bnr_enable", &g_en.bnr);
		parse_bool_line(line, "nr2d_enable", &g_en.nr2d);
		parse_bool_line(line, "nr3d_enable", &g_en.nr3d);
		parse_bool_line(line, "ee_enable", &g_en.ee);
		parse_bool_line(line, "cs_enable", &g_en.cs);
		parse_bool_line(line, "blc_enable", &g_en.blc);
		parse_bool_line(line, "dpc_enable", &g_en.dpc);
		parse_bool_line(line, "lsc_enable", &g_en.lsc);
		parse_bool_line(line, "ccm_enable", &g_en.ccm);
		parse_bool_line(line, "gamma_enable", &g_en.gamma);
		if (sscanf(line, "ae_target=%d", &v) == 1 && v > 40 && v < 200)
			g_en.ae_target = v;
		if (sscanf(line, "wdr_strength=%d", &v) == 1 && v >= 0 && v <= 100)
			g_en.wdr_strength = v;
	}
	fclose(fp);
	if (g_dsp2) {
		if (g_en.wdr)
			enable_wdr(1, g_en.wdr_strength);
		else
			enable_wdr(0, 0);
		enable_ee(g_en.ee);
		if (g_en.bnr)
			enable_bnr(24);
	}
	printf("[isp] conf ae=%d awb=%d wdr=%d/%d nr2d=%d nr3d=%d target=%d\n",
	       g_en.ae, g_en.awb, g_en.wdr, g_en.wdr_strength, g_en.nr2d, g_en.nr3d,
	       g_en.ae_target);
	fflush(stdout);
}

void isp_loop_publish_stats(const struct isp_loop_frame_stats *st)
{
	if (!st)
		return;
	pthread_mutex_lock(&g_mu);
	g_stats = *st;
	g_stats_ok = 1;
	pthread_mutex_unlock(&g_mu);
}

static void loop_ae(const struct isp_loop_frame_stats *st, int i2c)
{
	int target = g_en.ae_target;
	int err;
	int step;
	unsigned clip_hi_pct;
	int hot = 0; /* soft highlight: max near rail or mean blown */

	if (!g_en.ae)
		return;

	clip_hi_pct = st->samples ? (st->clip_hi * 1000U / st->samples) : 0; /* ‰ */
	/* "hot" = overall blown, not merely a lamp in-frame (max_y alone is normal for WDR). */
	if ((int)st->mean > target + 35 || clip_hi_pct > 30)
		hot = 1;

	if (hot) {
		target = (int)st->mean - 20;
		if (target < 75)
			target = 75;
	} else if (st->min_y < 20 && (int)st->mean < target - 15) {
		target += 8;
	}

	err = target - (int)st->mean;
	if (err > -6 && err < 6 && !hot)
		return;

	step = err / 4;
	if (step > 36)
		step = 36;
	if (step < -40)
		step = -40;
	if (step == 0)
		step = (err > 0) ? 3 : -4;

	if (clip_hi_pct > 40)
		step = step > 0 ? -20 : step - 10;

	if (step > 0) {
		/* Brighten midtones even if lamps clip — WDR/post-enhance handles them. */
		if (g_exp < AE_EXP_MAX) {
			unsigned ne = g_exp + (unsigned)step * 12;
			if (ne > AE_EXP_MAX)
				ne = AE_EXP_MAX;
			g_exp = ne;
		} else if (g_gain < AE_GAIN_MAX && clip_hi_pct < 25) {
			unsigned ng = g_gain + (unsigned)(step > 8 ? 3 : 1);
			if (ng > AE_GAIN_MAX)
				ng = AE_GAIN_MAX;
			g_gain = ng;
		}
	} else {
		/* Darken: cut exposure first when overall hot. */
		if (hot || clip_hi_pct > 20 || g_exp > AE_EXP_MIN + 0x200) {
			int ne = (int)g_exp + step * 20;
			if (ne < (int)AE_EXP_MIN)
				ne = (int)AE_EXP_MIN;
			g_exp = (unsigned)ne;
		} else if (g_gain > AE_GAIN_MIN) {
			int ng = (int)g_gain + step / 2;
			if (ng < (int)AE_GAIN_MIN)
				ng = (int)AE_GAIN_MIN;
			g_gain = (unsigned)ng;
		} else if (g_exp > AE_EXP_MIN) {
			int ne = (int)g_exp + step * 12;
			if (ne < (int)AE_EXP_MIN)
				ne = (int)AE_EXP_MIN;
			g_exp = (unsigned)ne;
		}
	}
	apply_sensor_ae(i2c);
	{
		static unsigned last_log;
		unsigned tag = g_exp | (g_gain << 16);
		if (tag != last_log) {
			printf("[isp-ae] mean=%u clip_hi=%u‰ min=%u max=%u -> exp=0x%x gain=0x%x (err=%d hot=%d)\n",
			       st->mean, clip_hi_pct, st->min_y, st->max_y, g_exp, g_gain, err, hot);
			fflush(stdout);
			last_log = tag;
		}
	}
}

static void loop_awb(const struct isp_loop_frame_stats *st)
{
	int du, dv;
	int magenta, green;
	if (!g_en.awb)
		return;
	du = 128 - (int)st->u_mean;
	dv = 128 - (int)st->v_mean;
	magenta = (int)st->u_mean + (int)st->v_mean - 256; /* >0 → magenta */
	green = 256 - (int)st->u_mean - (int)st->v_mean;   /* >0 → green */

	/* Grey-world: U high=blue → cut B; V high=red → cut R. */
	if (du > 2)
		g_awb_b += 48;
	else if (du < -2)
		g_awb_b = g_awb_b > 48 ? g_awb_b - 48 : 2048;
	if (dv > 2)
		g_awb_r += 48;
	else if (dv < -2)
		g_awb_r = g_awb_r > 48 ? g_awb_r - 48 : 2048;

	/* Magenta (U+V high): cut R&B, lift G. Green (U+V low): boost R&B. */
	if (magenta > 2) {
		g_awb_r = g_awb_r > 80 ? g_awb_r - 80 : 2048;
		g_awb_b = g_awb_b > 80 ? g_awb_b - 80 : 2048;
		if (g_awb_g < 4500)
			g_awb_g += 40;
	} else if (green > 6) {
		g_awb_r += 80;
		g_awb_b += 80;
		if (g_awb_g > 3200)
			g_awb_g -= 40;
	}

	if (g_awb_r > 7500)
		g_awb_r = 7500;
	if (g_awb_b > 7500)
		g_awb_b = 7500;
	if (g_awb_r < 2200)
		g_awb_r = 2200;
	if (g_awb_b < 2200)
		g_awb_b = 2200;
	if (g_awb_g < 2800)
		g_awb_g = 2800;
	if (g_awb_g > 4800)
		g_awb_g = 4800;

	apply_awb_gains();
	{
		static unsigned last_u, last_v;
		if (st->u_mean != last_u || st->v_mean != last_v) {
			printf("[isp-awb] U/V=%u/%u mag=%d -> R=%u G=%u B=%u\n",
			       st->u_mean, st->v_mean, magenta, g_awb_r, g_awb_g, g_awb_b);
			fflush(stdout);
			last_u = st->u_mean;
			last_v = st->v_mean;
		}
	}
}

static void loop_wdr(const struct isp_loop_frame_stats *st)
{
	int s = g_en.wdr_strength;
	if (!g_en.wdr)
		return;
	/* Adapt strength: more if dark floor low and highlights clip. */
	if (st->min_y < 30 && st->clip_hi * 1000 / (st->samples ? st->samples : 1) > 10)
		s = s + 15;
	else if (st->mean > 140)
		s = s - 10;
	if (s < 20)
		s = 20;
	if (s > 90)
		s = 90;
	enable_wdr(1, s);
	{
		static int last_s = -1;
		if (s != last_s) {
			printf("[isp-wdr] post-enhance strength=%d mean=%u min=%u max=%u\n",
			       s, st->mean, st->min_y, st->max_y);
			fflush(stdout);
			last_s = s;
		}
	}
}

static void loop_nr_ee(void)
{
	int nr2d = 0, nr3d = 0, noise = 8, ee = 0;
	if (g_gain < 0x20) {
		nr2d = g_en.nr2d ? 3 : 0;
		nr3d = 0;
		ee = g_en.ee ? 1 : 0;
	} else if (g_gain < 0x40) {
		nr2d = g_en.nr2d ? 6 : 0;
		nr3d = g_en.nr3d ? 3 : 0;
		ee = g_en.ee ? 1 : 0;
		noise = 12;
	} else {
		nr2d = g_en.nr2d ? 10 : 0;
		nr3d = g_en.nr3d ? 6 : 0;
		ee = 0; /* avoid sharpening noise */
		noise = 18;
	}
	if (!g_nr3d_axi_ok)
		nr3d = g_en.nr3d ? (nr3d > 2 ? 2 : nr3d) : 0; /* soft 3D only */
	set_nr_strength(nr2d, nr3d, noise);
	enable_ee(ee);
	if (g_en.bnr)
		enable_bnr(0); /* keeps EN clear */
	if (g_en.cs)
		enable_chroma_suppress(1, g_gain < 0x30 ? 48 : 96);
}

static long mem_available_kb(void)
{
	FILE *fp = fopen("/proc/meminfo", "r");
	char line[128];
	long avail = -1;
	if (!fp)
		return -1;
	while (fgets(line, sizeof(line), fp)) {
		long v;
		if (sscanf(line, "MemAvailable: %ld kB", &v) == 1) {
			avail = v;
			break;
		}
		if (avail < 0 && sscanf(line, "MemFree: %ld kB", &v) == 1)
			avail = v;
	}
	fclose(fp);
	return avail;
}

/*
 * Enable real 3DNR: driver allocates YUV422 ref (W*H*2) and programs
 * AXI_CTRL_NR3D @ 0x30012a00 (PSRAM carve-out when System RAM is tight).
 */
static void enable_3dnr_axi(void)
{
	int fd;
	struct bflb_cam_nr3d nr;
	long avail = mem_available_kb();

	g_nr3d_axi_ok = 0;
	if (!g_en.nr3d) {
		printf("[isp-3dnr] disabled in conf (mem_avail=%ld kB)\n", avail);
		fflush(stdout);
		return;
	}

	memset(&nr, 0, sizeof(nr));
	nr.enable = 1;
	nr.width = 1600;	/* ISP FACT / TG active */
	nr.height = 1200;

	fd = open("/dev/bflb_cam", O_RDWR);
	if (fd < 0) {
		printf("[isp-3dnr] open /dev/bflb_cam fail errno=%d — strength-only\n",
		       errno);
		fflush(stdout);
		return;
	}
	if (ioctl(fd, BFLB_CAM_IOC_NR3D, &nr) < 0 || nr.status) {
		printf("[isp-3dnr] AXI fb fail status=%d errno=%d mem_avail=%ld kB — strength-only\n",
		       nr.status, errno, avail);
	} else {
		g_nr3d_axi_ok = 1;
		printf("[isp-3dnr] AXI fb ok phys=0x%08x size=%u (%ux%u) mem_avail=%ld kB\n",
		       nr.phys, nr.size, nr.width, nr.height, avail);
	}
	close(fd);
	fflush(stdout);
}

static void *isp_thread(void *arg)
{
	int i2c;
	unsigned tick = 0;
	(void)arg;

	i2c = open("/dev/i2c-0", O_RDWR);
	if (i2c < 0)
		fprintf(stderr, "[isp] i2c open fail\n");

	if (map_dsp2())
		fprintf(stderr, "[isp] dsp2 map fail\n");

	isp_loop_reload_conf();
	load_cal_conf();
	enable_3dnr_axi();
	isp_loop_apply_static_modules();
	if (i2c >= 0)
		sync_ae_from_sensor(i2c);

	printf("[isp] closed-loop thread running\n");
	fflush(stdout);

	while (g_run) {
		struct isp_loop_frame_stats st;
		int ok = 0;

		usleep(150000);
		tick++;

		pthread_mutex_lock(&g_mu);
		if (g_stats_ok) {
			st = g_stats;
			ok = 1;
		}
		pthread_mutex_unlock(&g_mu);
		if (!ok)
			continue;

		if (i2c >= 0)
			loop_ae(&st, i2c);
		if ((tick % 2) == 0)
			loop_awb(&st);
		if ((tick % 4) == 0)
			loop_wdr(&st);
		if ((tick % 3) == 0)
			loop_nr_ee();
	}

	if (i2c >= 0)
		close(i2c);
	return NULL;
}

int isp_loop_start(void)
{
	if (g_run)
		return 0;
	g_run = 1;
	if (pthread_create(&g_thr, NULL, isp_thread, NULL) != 0) {
		g_run = 0;
		perror("isp_loop pthread");
		return -1;
	}
	return 0;
}

void isp_loop_stop(void)
{
	if (!g_run)
		return;
	g_run = 0;
	pthread_join(g_thr, NULL);
	if (g_dsp2) {
		munmap((void *)g_dsp2, DSP2_MAP_SIZE);
		g_dsp2 = NULL;
	}
	if (g_memfd >= 0) {
		close(g_memfd);
		g_memfd = -1;
	}
}
