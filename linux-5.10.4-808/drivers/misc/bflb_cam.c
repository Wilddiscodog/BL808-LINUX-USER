// SPDX-License-Identifier: GPL-2.0
/*
 * Bouffalo Lab BL808 MIPI CSI-2 camera capture (/dev/bflb_cam).
 *
 * Default (isp_mode=1): CSI RAW10 → DVP_TSRC0 → DSP2 ISP → Scaler A
 *   (input=DSP2_OUTPUT) → OSD A → YUV Adjust A → YUV420_0 → CAM0/CAM1 NV12.
 * Bypass (isp_mode=0): CSI YUV → DVP_TSRC0 → Scaler A (DSP2_INPUT) → OSD →
 *   Adjust → NV12 (no on-chip Bayer ISP).
 *
 * Hardware OSD (OSD_A blend layer0) draws datetime in the top-right corner.
 * Buffers are allocated on START and freed on STOP / close().
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/miscdevice.h>
#include <linux/of.h>
#include <linux/io.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/dma-mapping.h>
#include <linux/workqueue.h>
#include <linux/timekeeping.h>
#include <linux/ktime.h>
#include <uapi/linux/bflb_cam.h>

#define BFLB_MM_MISC_BASE	0x30000000UL
#define MM_MISC_VRAM_CTRL	0x50
#define BFLB_MM_GLB_BASE	0x30007000UL
#define BFLB_DSP2_BASE		0x30011000UL
#define BFLB_DSP2_MISC_BASE	0x30010000UL
#define BFLB_CAM0_BASE		0x30012000UL	/* DVP2AXI A: Y */
#define BFLB_CAM1_BASE		0x30012100UL	/* DVP2AXI B: UV */
#define BFLB_DVP_TSRC0_BASE	0x30012800UL
#define BFLB_AXI_CTRL_NR3D_BASE	0x30012a00UL	/* DSP2 3DNR AXI frame buf */
#define BFLB_OSD_A_BASE		0x30013000UL	/* OSD A (4 blend + draw) */
#define BFLB_CSI0_BASE		0x3001a000UL

/*
 * 3DNR ref frame lives in the OTA PSRAM staging window (mutually exclusive
 * with OTA). System RAM is too tight (~3–4MB avail while streaming) for
 * 1600×1200×2 ≈ 3.84MB dma_alloc. Layout: low_load OTA @ 0x53200000.
 */
#define NR3D_FB_PHYS		0x53200000UL
#define NR3D_FB_MAX		(4U * 1024U * 1024U)

#define BFLB_GLB_BASE		0x20000000UL
#define GLB_LDO15CIS		0x6c8
#define GLB_MIPI_PLL_CFG0	0x790
#define GLB_MIPI_PLL_CFG5	0x7a4
#define GLB_MIPI_PLL_CFG6	0x7a8

#define MM_GLB_DSP2_DP_CLK		0x08
#define MM_GLB_SW_RESET_DSP2_SUB	0x48
#define MM_GLB_SWRST_DSP2_MAIN		BIT(1)

/* DSP2_MISC */
#define DSP2_MISC_PIX_DATA_CTRL		0x04
#define DSP2_MISC_DVP2BUS_SRC_SEL_1	0x08	/* CAM0..3 */
#define DSP2_MISC_DVP_RESHAPE		0x2C
#define DSP2_MISC_SCALERA_I_SIZE	0x40
#define DSP2_MISC_SCALERA_O_SIZE	0x44
#define DSP2_MISC_OSDA_I_CTRL		0xA0
#define DSP2_MISC_ADJA_CTRL_0		0x100
#define DSP2_MISC_ADJA_CTRL_1		0x104
#define DSP2_MISC_ADJA_CTRL_2		0x108
#define DSP2_MISC_DUMMY			0xFC

/* DSP2 core (DSP2_BASE) — TG / Bayer / AWB / YUVC */
#define DSP2_TG_DVP_MODE		0x08
#define DSP2_TG_TOTAL_PIXELS		0x0C
#define DSP2_TG_ACT_PIXELS_1		0x10
#define DSP2_TG_ACT_PIXELS_2		0x14
#define DSP2_TG_FACT_PIXELS_1		0x18
#define DSP2_TG_FACT_PIXELS_2		0x1C
#define DSP2_TG_HVCOUNT_CTRL		0x34
#define DSP2_FRONT_PATTERN_MODE		0x110
#define DSP2_MIDDLE_AWB_SETTING		0x270
#define DSP2_MIDDLE_AWB_RGR_GAIN	0x290
#define DSP2_MIDDLE_AWB_BGB_GAIN	0x294
#define DSP2_MIDDLE_AE_COEFF		0x2CC
#define DSP2_BLBACK_YUVC_A		0x34C
#define DSP2_BLBACK_DNR_A		0x354
#define DSP2_BLBACK_DNR_B		0x358

/* AXI_CTRL_NR3D registers (relative to BFLB_AXI_CTRL_NR3D_BASE) */
#define AXI_NR_CONTROL			0x00
#define AXI_NR_HADDR_START		0x04
#define AXI_NR_MEMORY_BURST_COUNT	0x08
#define AXI_NR_HSYNC_CONTROL		0x0C
#define AXI_NR_VSYNC_CONTROL		0x10
#define AXI_NR_STATUS			0x14
#define AXI_NR_EN			BIT(0)
#define AXI_NR_DRAIN_CLR		BIT(1)
#define AXI_NR_OVERFLOW_CLR		BIT(2)
#define AXI_NR_XLEN_SHIFT		4
/* Matches DSP2_3DNR_BURST_TYPE_INCR64 (enum gap: INCR32=5, INCR64=6) */
#define AXI_NR_BURST_INCR64		6U
#define AXI_NR_INCR64_UNIT		512U

#define MM_GLB_SWRST_NR3D_CTRL		BIT(4)

#define DSP2_SYNC_MODE_VBLANK_NO_TOGGLE	3U
/* Upstream B0+/NEW_ARCH 10-bit: DVP[0:9], not A0's 0xFFC */
#define DSP2_PIX_DATA_CTRL_10BIT	0x3FFU
#define DSP2_PIX_DATA_SHT_BIT		2U
#define DSP2_MISC_RSHP_TGL_COUNT	2U
#define DSP2_MISC_RSHP_VSYNC_INV	BIT(6)
#define DSP2_MISC_RSHP_CLR		BIT(7)
#define DSP2_MISC_RSHP_EN		BIT(8)
#define DSP2_TG_CTRL_START		BIT(3)
#define DSP2_TG_CTRL_OSTART		BIT(7)

/* Scaler / OSD / Adjust / CAM mux (upstream bl808_dsp2_misc.h) */
#define DSP2_SCALER_INPUT_DSP2_OUTPUT	0
#define DSP2_SCALER_INPUT_DSP2_INPUT	1
#define DSP2_OSD_INPUT_SCALER_0		2	/* OSD ← Scaler A */
#define DSP2_YUV_ADJUST_INPUT_OSD_0	2	/* Adjust ← OSD A */
#define DSP2_YUV_ADJUST_INPUT_SCALER_A	6
#define DSP2_MISC_CAM_YUV420_0_OUTPUT	0x19	/* 25 decimal */

/* OV2685 RAW10 1600x1200 TG totals (sensor 0x380c..0x380f); scaler → 1280x720 */
#define ISP_TG_ACT_W			1600U
#define ISP_TG_ACT_H			1200U
#define ISP_TG_TOTAL_W			1700U	/* 0x6a4 */
#define ISP_TG_TOTAL_H			1294U	/* 0x50e */
#define ISP_PIX_CLK_HZ			66000000U	/* Bouffalo HAL PIX_USE_CLK */
#define ISP_AWB_GAIN_UNITY		4096U
#define ISP_YUVC_CONTRAST_UNITY		128U

/* OSD_A blend layer 0 registers (relative to OSD_A_BASE) */
#define OSD_BLEND0_OFF			0x000
#define OSD_OBND_XCONFIG		0x00
#define OSD_OBND_YCONFIG		0x04
#define OSD_OBND_MEM_CONFIG0		0x08
#define OSD_OBND_MEM_CONFIG1		0x0C
#define OSD_OBND_MEM_CONFIG2		0x10
#define OSD_OBND_LAYER_CONFIG0		0x14
#define OSD_OBND_LAYER_CONFIG1		0x18
#define OSD_OBND_LAYER_CONFIG6		0x2C
#define OSD_OBND_LAYER_CONFIG7		0x30
#define OSD_OBND_SH			0x44
#define OSD_OBND_LAYER_EN		BIT(15)
#define OSD_OBND_UPDATE_TRIGGER	BIT(5)

/*
 * Follow Bouffalo bl-api-osd / bl-osd-app systime path:
 *   BPP8ARGB, order A=0 R=3 G=2 B=1, RGBA2ATTR | alpha,
 *   palette[0]=bg, palette[1..255]=fg, mem_dw unit = 8 bytes.
 */
#define OSD_FMT_BPP8ARGB		0x10
#define OSD_RGBA2ATTR(r, g, b)		(((u32)(r) << 24) | ((u32)(g) << 16) | \
					 ((u32)(b) << 8))
#define OSD_RGB_WHITE			OSD_RGBA2ATTR(255, 255, 255)
#define OSD_RGB_BLACK			OSD_RGBA2ATTR(0, 0, 0)
#define OSD_DWORD_LEN			8
#define OSD_CAL_EVEN(a)			((a) & ~1U)
#define OSD_CAL_ODD(a)			((a) | 1U)

#define OSD_MARGIN_PX			12
#define OSD_FONT_W			8
#define OSD_FONT_H			8
#define OSD_SCALE			2
#define OSD_CHAR_W			(OSD_FONT_W * OSD_SCALE)	/* 16, like OEM cell w */
#define OSD_CHAR_H			(OSD_FONT_H * OSD_SCALE)	/* 16 */
#define OSD_TEXT_CHARS			19	/* YYYY-MM-DD HH:MM:SS */
#define OSD_BOX_W			(OSD_TEXT_CHARS * OSD_CHAR_W) /* 304 */
#define OSD_BOX_H			OSD_CHAR_H		   /* 16 */
#define OSD_BMP_BYTES			(OSD_BOX_W * OSD_BOX_H)	   /* 1B/pix BPP8 */
#define OSD_BMP_DWORDS			(OSD_BMP_BYTES / OSD_DWORD_LEN)
#define OSD_CST_OFFSET_SEC		(8 * 3600)	/* display as CST-8 */

/* YUV Adjust OEM stock (bl808_dsp2_misc.c) — scaled by ISP contrast/sat % */
#define ADJ_Y_MUL0_OEM	896
#define ADJ_Y_MUL1_OEM	862
#define ADJ_UV_MUL0_OEM	896
#define ADJ_UV_MUL1_OEM	903
#define ADJ_Y_MIN	16
#define ADJ_Y_MAX	235
#define ADJ_UV_MIN	16
#define ADJ_UV_MAX	240
/* Tuned defaults for OV2685 YUV path (slightly brighter / punchier). */
#define ISP_BRIGHTNESS_DEF	18
#define ISP_CONTRAST_DEF	120
#define ISP_SATURATION_DEF	125

#define DTSRC_CONFIG			0x00
#define DTSRC_SNSR2DVP_WAIT_POS		0x38

#define CSI_MIPI_CONFIG			0x00
#define CSI_INT_STATUS			0x10
#define CSI_INT_MASK			0x14
#define CSI_INT_CLEAR			0x18
#define CSI_DPHY_CONFIG_0		0x80
#define CSI_DPHY_CONFIG_1		0x84
#define CSI_DPHY_CONFIG_2		0x88

#define CAM_DVP2AXI_CONFIGUE		0x00
#define CAM_DVP2AXI_ADDR_START		0x04
#define CAM_DVP2AXI_MEM_BCNT		0x08
#define CAM_DVP_STATUS_AND_ERROR	0x0c
#define CAM_DVP2AXI_FRAME_BCNT		0x10
#define CAM_DVP_FRAME_FIFO_POP		0x14
#define CAM_FRAME_START_ADDR0		0x40

/* CONFIGUE bitfields — matches CAM_PIX_DATA_BIT_* in bl808_cam.h */
#define CAM_DATA_MODE_16BIT		0
#define CAM_DATA_MODE_8BIT		4	/* NOT 0: 0 is 16-bit YUYV packing */
#define CAM_DATA_BSEL_POS		19
#define CAM_V_SUBSAMPLE_EN_POS		22

struct bflb_cam_dev {
	struct device *dev;
	struct miscdevice miscdev;
	struct mutex lock;

	void __iomem *glb;
	void __iomem *mm_misc;
	void __iomem *mm_glb;
	void __iomem *dsp2;	/* DSP2 ISP core */
	void __iomem *dsp2_misc;
	void __iomem *cam_y;	/* CAM0 */
	void __iomem *cam_uv;	/* CAM1 */
	void __iomem *dtsrc0;
	void __iomem *axi_nr3d;	/* AXI_CTRL_NR3D @ 0x30012a00 */
	void __iomem *osd_a;	/* OSD A blend/draw */
	void __iomem *csi0;
	bool isp_on;		/* RAW10 + DSP2 ISP active this session */

	/* Two DMA rings so each alloc is smaller (~1.8MB + ~0.9MB vs one 2.8MB). */
	void *y_vaddr;
	dma_addr_t y_paddr;
	size_t y_ring_size;
	void *uv_vaddr;
	dma_addr_t uv_paddr;
	size_t uv_ring_size;
	size_t buf_size;	/* y_ring + uv_ring (mmap size) */
	u32 y_ring_off;		/* 0 */
	u32 uv_ring_off;	/* == y_ring_size (PAGE aligned) */
	u32 frame_size;
	u32 y_size;
	u32 uv_size;
	u32 nbuf;
	u32 out_w;
	u32 out_h;
	bool running;
	unsigned int open_count;

	/* DSP2 3DNR reference frame (YUV422 W*H*2) */
	void __iomem *nr3d_vaddr;
	dma_addr_t nr3d_paddr;
	size_t nr3d_size;
	u32 nr3d_w;
	u32 nr3d_h;
	bool nr3d_on;
	bool nr3d_psram;	/* true: ioremap OTA PSRAM; false: dma_alloc */

	/* Hardware OSD blend layer0 — OEM BPP8ARGB text path */
	void *osd_vaddr;
	dma_addr_t osd_paddr;
	size_t osd_buf_size;
	u32 osd_x0, osd_y0, osd_x1, osd_y1;
	char osd_last[24];
	struct delayed_work osd_work;
	bool osd_active;
	bool osd_fmt_ready;	/* palette/format programmed once */

	/* YUV Adjust A picture control (BFLB_CAM_IOC_*_ISP) */
	s32 isp_brightness;
	u32 isp_contrast;
	u32 isp_saturation;
};

/*
 * isp_mode=1 (default): CSI RAW10 → DSP2 ISP → Scaler(DSP2_OUTPUT).
 * isp_mode=0: YUV bypass Scaler(DSP2_INPUT). Also auto-on for 1280x720 src.
 */
static int isp_mode = 1;
module_param(isp_mode, int, 0644);
MODULE_PARM_DESC(isp_mode, "1=RAW+DSP2 ISP (default), 0=YUV bypass");

/* 8x8 glyphs used by hardware OSD bitmap (MSB = left). */
static const u8 osd_font[128][8] = {
	['0'] = { 0x3C, 0x66, 0x6E, 0x76, 0x66, 0x66, 0x3C, 0x00 },
	['1'] = { 0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00 },
	['2'] = { 0x3C, 0x66, 0x06, 0x0C, 0x18, 0x30, 0x7E, 0x00 },
	['3'] = { 0x3C, 0x66, 0x06, 0x1C, 0x06, 0x66, 0x3C, 0x00 },
	['4'] = { 0x0C, 0x1C, 0x3C, 0x6C, 0x7E, 0x0C, 0x0C, 0x00 },
	['5'] = { 0x7E, 0x60, 0x7C, 0x06, 0x06, 0x66, 0x3C, 0x00 },
	['6'] = { 0x1C, 0x30, 0x60, 0x7C, 0x66, 0x66, 0x3C, 0x00 },
	['7'] = { 0x7E, 0x06, 0x0C, 0x18, 0x30, 0x30, 0x30, 0x00 },
	['8'] = { 0x3C, 0x66, 0x66, 0x3C, 0x66, 0x66, 0x3C, 0x00 },
	['9'] = { 0x3C, 0x66, 0x66, 0x3E, 0x06, 0x0C, 0x38, 0x00 },
	['-'] = { 0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x00 },
	[':'] = { 0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00 },
	[' '] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
};

static void __iomem *osd_blend0(struct bflb_cam_dev *c)
{
	return c->osd_a + OSD_BLEND0_OFF;
}

/* Mirror osd_blend_enable_layer() */
static void osd_blend_ctrl(void __iomem *b, bool enable)
{
	u32 v = readl(b + OSD_OBND_MEM_CONFIG0);

	if (enable)
		v |= OSD_OBND_LAYER_EN;
	else
		v &= ~OSD_OBND_LAYER_EN;
	writel(v, b + OSD_OBND_MEM_CONFIG0);
}

/* Mirror osd_blend_palette_update() + 1us settle */
static void osd_blend_palette_update(void __iomem *b, u8 index, u32 color)
{
	u32 v;

	writel(color, b + OSD_OBND_LAYER_CONFIG7);
	v = readl(b + OSD_OBND_LAYER_CONFIG6);
	v &= ~(((u32)0xff) << 8);
	v |= ((u32)index) << 8;
	v |= OSD_OBND_UPDATE_TRIGGER;
	writel(v, b + OSD_OBND_LAYER_CONFIG6);
	udelay(1);
}

/* Mirror bl_osd_blend_set_fmt(): A=0, R/V=3, G/Y=2, B/U=1 */
static void osd_blend_set_fmt(void __iomem *b)
{
	u32 cfg0 = OSD_FMT_BPP8ARGB |
		   (0U << 8) | (3U << 10) | (2U << 12) | (1U << 14);

	writel(cfg0, b + OSD_OBND_LAYER_CONFIG0);
}

/*
 * Mirror bl_osd_blend_set_palette(BPP8, palette=NULL):
 *   index0 = bg|bg_alpha, index1..255 = fg|fg_alpha
 * OEM systime: bg=white alpha0 (transparent), fg=white alpha 0xFE.
 * Use black FG so digits stay readable on bright scenes (same as OEM AI text).
 */
static void osd_blend_set_palette(void __iomem *b)
{
	int i;

	osd_blend_palette_update(b, 0, OSD_RGB_WHITE | 0x00);
	for (i = 1; i < 256; i++)
		osd_blend_palette_update(b, i, OSD_RGB_BLACK | 0xFE);
}

/* BPP8 draw_bitmap style: out_buf[y * width + x] |= gray */
static void osd_bmp_draw_char(u8 *bmp, int x0, int y0, unsigned char ch,
			      int w, int h)
{
	const u8 *g = osd_font[ch < 128 ? ch : ' '];
	int row, col, sy, sx, x, y;

	for (row = 0; row < OSD_FONT_H; row++) {
		u8 bits = g[row];

		for (col = 0; col < OSD_FONT_W; col++) {
			if (!(bits & (0x80 >> col)))
				continue;
			for (sy = 0; sy < OSD_SCALE; sy++) {
				for (sx = 0; sx < OSD_SCALE; sx++) {
					x = x0 + col * OSD_SCALE + sx;
					y = y0 + row * OSD_SCALE + sy;
					if (x < 0 || y < 0 || x >= w || y >= h)
						continue;
					bmp[y * w + x] = 0xFF;
				}
			}
		}
	}
}

static void osd_render_text(struct bflb_cam_dev *c, const char *text)
{
	u8 *bmp = c->osd_vaddr;
	int i, n = (int)strlen(text);

	if (!bmp || n <= 0)
		return;
	if (n > OSD_TEXT_CHARS)
		n = OSD_TEXT_CHARS;
	memset(bmp, 0, OSD_BMP_BYTES);
	for (i = 0; i < n; i++)
		osd_bmp_draw_char(bmp, i * OSD_CHAR_W, 0,
				  (unsigned char)text[i],
				  OSD_BOX_W, OSD_BOX_H);
}

/*
 * First open: fmt + palette + data + mem_req (bl_osd_user_text).
 * Later: axis + data only (bl_osd_update_text).
 */
static void osd_hw_commit(struct bflb_cam_dev *c, bool full_setup)
{
	void __iomem *b = osd_blend0(c);
	u32 xcfg, ycfg;

	if (!c->osd_vaddr || !c->osd_a)
		return;

	osd_blend_ctrl(b, false);

	xcfg = (c->osd_x0 & 0x7ffU) | ((c->osd_x1 & 0x7ffU) << 16);
	ycfg = (c->osd_y0 & 0x7ffU) | ((c->osd_y1 & 0x7ffU) << 16);
	writel(xcfg, b + OSD_OBND_XCONFIG);
	writel(ycfg, b + OSD_OBND_YCONFIG);

	if (full_setup || !c->osd_fmt_ready) {
		osd_blend_set_fmt(b);
		osd_blend_set_palette(b);
		writel(0, b + OSD_OBND_SH); /* osd_blend_mem_req_line(0) */
		c->osd_fmt_ready = true;
	}

	writel((u32)c->osd_paddr, b + OSD_OBND_MEM_CONFIG1);
	writel(OSD_BMP_DWORDS, b + OSD_OBND_MEM_CONFIG2);

	osd_blend_ctrl(b, true);
}

static void osd_update_datetime(struct bflb_cam_dev *c)
{
	time64_t now = ktime_get_real_seconds();
	struct tm tm;
	char text[24];
	bool first = !c->osd_fmt_ready;

	time64_to_tm(now, OSD_CST_OFFSET_SEC, &tm);
	snprintf(text, sizeof(text), "%04ld-%02d-%02d %02d:%02d:%02d",
		 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		 tm.tm_hour, tm.tm_min, tm.tm_sec);

	if (!first && !strncmp(text, c->osd_last, sizeof(c->osd_last)))
		return;

	osd_render_text(c, text);
	wmb();
	osd_hw_commit(c, first);
	strscpy(c->osd_last, text, sizeof(c->osd_last));
}

static void osd_work_fn(struct work_struct *work)
{
	struct bflb_cam_dev *c = container_of(to_delayed_work(work),
					      struct bflb_cam_dev, osd_work);

	/* No cam mutex here: STOP uses cancel_delayed_work_sync under lock. */
	if (READ_ONCE(c->osd_active) && READ_ONCE(c->running))
		osd_update_datetime(c);

	if (READ_ONCE(c->osd_active))
		schedule_delayed_work(&c->osd_work, HZ);
}

static int osd_init_buf(struct bflb_cam_dev *c, u32 out_w, u32 out_h)
{
	size_t need = PAGE_ALIGN(OSD_BMP_BYTES);
	u32 x_end, x_start, y_start, y_end;

	if (c->osd_vaddr && c->osd_buf_size >= need)
		goto place;

	if (c->osd_vaddr) {
		dma_free_coherent(c->dev, c->osd_buf_size, c->osd_vaddr, c->osd_paddr);
		c->osd_vaddr = NULL;
	}
	c->osd_vaddr = dma_alloc_coherent(c->dev, need, &c->osd_paddr, GFP_KERNEL);
	if (!c->osd_vaddr)
		return -ENOMEM;
	c->osd_buf_size = need;
	memset(c->osd_vaddr, 0, need);
	c->osd_fmt_ready = false;

place:
	/* OEM: x/y start EVEN, end ODD; bbox = font_w*len × font_h */
	x_end = out_w > OSD_MARGIN_PX + 1 ? out_w - OSD_MARGIN_PX - 1 : out_w - 1;
	x_end = OSD_CAL_ODD(x_end);
	x_start = (x_end + 1 > OSD_BOX_W) ? (x_end + 1 - OSD_BOX_W) : 0;
	x_start = OSD_CAL_EVEN(x_start);
	y_start = OSD_CAL_EVEN(OSD_MARGIN_PX);
	y_end = OSD_CAL_ODD(y_start + OSD_BOX_H - 1);
	if (y_end >= out_h)
		y_end = OSD_CAL_ODD(out_h - 1);

	c->osd_x0 = x_start;
	c->osd_x1 = x_end;
	c->osd_y0 = y_start;
	c->osd_y1 = y_end;
	c->osd_last[0] = '\0';
	return 0;
}

static void osd_free_buf(struct bflb_cam_dev *c)
{
	c->osd_active = false;
	c->osd_fmt_ready = false;
	cancel_delayed_work_sync(&c->osd_work);
	if (c->osd_a)
		osd_blend_ctrl(osd_blend0(c), false);
	if (c->osd_vaddr) {
		dma_free_coherent(c->dev, c->osd_buf_size, c->osd_vaddr, c->osd_paddr);
		c->osd_vaddr = NULL;
		c->osd_paddr = 0;
		c->osd_buf_size = 0;
	}
}

static u32 isp_scale_mul(u32 oem, u32 percent)
{
	u32 v;

	if (percent < 50)
		percent = 50;
	if (percent > 200)
		percent = 200;
	v = (oem * percent) / 100;
	if (v > 0x7ff)
		v = 0x7ff;
	return v;
}

static void cam_isp_yuvc_apply(struct bflb_cam_dev *c)
{
	u32 v, con, sat;
	s32 bri;

	if (!c->dsp2 || !c->isp_on)
		return;

	bri = c->isp_brightness;
	if (bri < -128)
		bri = -128;
	if (bri > 127)
		bri = 127;

	/* Map 50..200% → YUVC contrast/sat around unity (128). */
	con = (c->isp_contrast * ISP_YUVC_CONTRAST_UNITY) / 100U;
	if (con > 255)
		con = 255;
	sat = (c->isp_saturation * ISP_YUVC_CONTRAST_UNITY) / 100U;
	if (sat > 255)
		sat = 255;

	v = ((u32)bri & 0xffU) |
	    ((con & 0xffU) << 8) |
	    ((sat & 0xffU) << 16) |
	    ((sat & 0xffU) << 24);
	writel(v, c->dsp2 + DSP2_BLBACK_YUVC_A);
}

static void cam_isp_apply(struct bflb_cam_dev *c)
{
	s32 luma = c->isp_brightness;
	u32 y0, y1, u0, u1, v;

	if (!c->dsp2_misc)
		return;
	if (luma < -128)
		luma = -128;
	if (luma > 127)
		luma = 127;

	y0 = isp_scale_mul(ADJ_Y_MUL0_OEM, c->isp_contrast);
	y1 = isp_scale_mul(ADJ_Y_MUL1_OEM, c->isp_contrast);
	u0 = isp_scale_mul(ADJ_UV_MUL0_OEM, c->isp_saturation);
	u1 = isp_scale_mul(ADJ_UV_MUL1_OEM, c->isp_saturation);

	v = BIT(0) |
	    ((((u32)luma) & 0x1ffU) << 1) |
	    ((y0 & 0x7ffU) << 10) |
	    ((y1 & 0x7ffU) << 21);
	writel(v, c->dsp2_misc + DSP2_MISC_ADJA_CTRL_0);
	v = (ADJ_Y_MIN) | (ADJ_Y_MAX << 8) | (ADJ_UV_MIN << 16) | (ADJ_UV_MAX << 24);
	writel(v, c->dsp2_misc + DSP2_MISC_ADJA_CTRL_1);
	v = (DSP2_YUV_ADJUST_INPUT_OSD_0 & 0xfU) |
	    ((u0 & 0x7ffU) << 10) |
	    ((u1 & 0x7ffU) << 21);
	writel(v, c->dsp2_misc + DSP2_MISC_ADJA_CTRL_2);

	/* Also poke on-chip DSP2 YUVC when RAW+ISP path is active. */
	cam_isp_yuvc_apply(c);
}

/*
 * Minimal DSP2 ISP bring-up for OV2685 RAW10 1280x720 (Bayer BG).
 * Mirrors upstream DSP2_Enable / DSP2_Enable_BL_DSP2_Back / DSP2_Init /
 * DSP2_Set_TG_Cfg(VBLANK_NO_TOGGLE) / DSP2_Set_Bayer_Pattern(BG) /
 * AWB unity gains + YUVC defaults + 10-bit PIX_DATA_CTRL.
 */
static void cam_isp_hw_init(struct bflb_cam_dev *c, u32 act_w, u32 act_h)
{
	u32 v;

	if (!c->dsp2 || !c->dsp2_misc || !c->mm_glb)
		return;

	/* DSP2_Enable: release SWRST_DSP2_MAIN (clear bit1 @ MM_GLB+0x48) */
	v = readl(c->mm_glb + MM_GLB_SW_RESET_DSP2_SUB);
	v &= ~MM_GLB_SWRST_DSP2_MAIN;
	writel(v, c->mm_glb + MM_GLB_SW_RESET_DSP2_SUB);
	udelay(10);

	/* DSP2_Enable_BL_DSP2_Back */
	writel(1, c->dsp2_misc + DSP2_MISC_DUMMY);

	/* DSP2_Init: AE coeffs + 16-bit YUV out + YUYV + AWB/digital gain sel */
	writel(77U | (150U << 8) | (29U << 16), c->dsp2 + DSP2_MIDDLE_AE_COEFF);
	v = readl(c->dsp2 + DSP2_BLBACK_DNR_B);
	v &= ~((0x3U << 9) | BIT(8));
	v |= (1U << 9) | BIT(8);	/* OUT_FORMAT=1 (16bit), CBCR_SELECT=1 */
	writel(v, c->dsp2 + DSP2_BLBACK_DNR_B);
	v = readl(c->dsp2 + DSP2_MIDDLE_AWB_SETTING);
	v |= BIT(2) | BIT(3);		/* BL_AWB_GAIN_SEL | BL_DIGITAL_GAIN_SEL */
	writel(v, c->dsp2 + DSP2_MIDDLE_AWB_SETTING);

	/*
	 * TG: VBLANK_NO_TOGGLE. Prefer Bouffalo commented formula:
	 *   tot_w = (sns_hts * DSP2_clk / pix_clk + 48) & ~1
	 * fps-only Calc_Total_Width(~4168 @15fps) starves CAM (valid=0 on board).
	 */
	{
		u32 dsp2_clk = 80000000U;
		/* No +48: board CB optimum is ≈2060 (=HTS*DSP2/66M), not 2108 */
		u32 tot_w = (u32)((u64)ISP_TG_TOTAL_W * dsp2_clk / ISP_PIX_CLK_HZ) & ~1U;

		if (tot_w < act_w + 64U)
			tot_w = (act_w + 64U) & ~1U;
		if (tot_w > 4000U)
			tot_w = 2060U;

		v = BIT(24) | /* act_vsync_rst_en */
		    (DSP2_SYNC_MODE_VBLANK_NO_TOGGLE << 20);
		/* hcnt/vcnt rst rising (=0), hsync/vsync inv=0, fhblk=0 */
		writel(v, c->dsp2 + DSP2_TG_DVP_MODE);
		writel((tot_w & 0xffffU) | ((ISP_TG_TOTAL_H & 0xffffU) << 16),
		       c->dsp2 + DSP2_TG_TOTAL_PIXELS);
		writel((0U) | ((act_w & 0xffffU) << 16), c->dsp2 + DSP2_TG_ACT_PIXELS_1);
		writel((0U) | ((act_h & 0xffffU) << 16), c->dsp2 + DSP2_TG_ACT_PIXELS_2);
		writel((0U) | ((act_w & 0xffffU) << 16), c->dsp2 + DSP2_TG_FACT_PIXELS_1);
		writel((0U) | ((act_h & 0xffffU) << 16), c->dsp2 + DSP2_TG_FACT_PIXELS_2);
		dev_info(c->dev, "DSP2 TG tot_w=%u (HTS=%u pix_clk=%u)\n",
			 tot_w, ISP_TG_TOTAL_W, ISP_PIX_CLK_HZ);
	}

	/* Bayer BG + ACT_HSIZE in [31:16]; pid_inv=1, lid_inv=1, lpid_sel=1 */
	v = ((act_w & 0xffffU) << 16) | BIT(8) | BIT(9) | BIT(10);
	writel(v, c->dsp2 + DSP2_FRONT_PATTERN_MODE);

	/* AWB gains ~4096 (unity 4.12 fixed-point) */
	writel(ISP_AWB_GAIN_UNITY | (ISP_AWB_GAIN_UNITY << 16),
	       c->dsp2 + DSP2_MIDDLE_AWB_RGR_GAIN);
	writel(ISP_AWB_GAIN_UNITY | (ISP_AWB_GAIN_UNITY << 16),
	       c->dsp2 + DSP2_MIDDLE_AWB_BGB_GAIN);

	/* YUVC brightness/contrast/sat defaults (also refreshed by cam_isp_apply) */
	c->isp_on = true;
	cam_isp_yuvc_apply(c);

	/*
	 * Upstream DSP2_Misc_Config (BL80X_HW_B0_NEW_ARCH): 10-bit on DVP[0:9]
	 * → mask 0x3FF, SHT_BIT=2, DIR=0. BIT(31)=CSI/DTSRC source.
	 * A0 used 0xFFC/<<6 — wrong wiring on this silicon.
	 */
	v = readl(c->dsp2_misc + DSP2_MISC_PIX_DATA_CTRL);
	v &= ~(0xfffU | (0xfU << 16) | BIT(20));
	v |= DSP2_PIX_DATA_CTRL_10BIT | (DSP2_PIX_DATA_SHT_BIT << 16) | BIT(31);
	writel(v, c->dsp2_misc + DSP2_MISC_PIX_DATA_CTRL);

	/*
	 * ENABLE_DVP_RESHAPE (upstream bl_dsp2_misc_init + Set_TG_Reshape_Cfg).
	 * Paired with DVP_TSRC snsr_vsync_inv=0 (see bflb_cam_hw_start).
	 */
	v = readl(c->dsp2_misc + DSP2_MISC_DVP_RESHAPE);
	writel(v | DSP2_MISC_RSHP_CLR, c->dsp2_misc + DSP2_MISC_DVP_RESHAPE);
	writel(DSP2_MISC_RSHP_TGL_COUNT | DSP2_MISC_RSHP_VSYNC_INV | DSP2_MISC_RSHP_EN,
	       c->dsp2_misc + DSP2_MISC_DVP_RESHAPE);
	writel(DSP2_TG_CTRL_START | DSP2_TG_CTRL_OSTART, c->dsp2 + DSP2_TG_HVCOUNT_CTRL);

	dev_info(c->dev,
		 "DSP2 ISP on: RAW10 %ux%u Bayer=BG PIX=0x3FF<<2 reshape=on\n",
		 act_w, act_h);
}

static void cam_isp_init_defaults(struct bflb_cam_dev *c)
{
	c->isp_brightness = ISP_BRIGHTNESS_DEF;
	c->isp_contrast = ISP_CONTRAST_DEF;
	c->isp_saturation = ISP_SATURATION_DEF;
}

static void cam_disable(void __iomem *cam)
{
	u32 v = readl(cam + CAM_DVP2AXI_CONFIGUE);

	writel(v & ~BIT(0), cam + CAM_DVP2AXI_CONFIGUE);
}

static void cam_nr3d_hw_disable(struct bflb_cam_dev *c)
{
	u32 v;

	if (!c->axi_nr3d)
		return;
	v = readl(c->axi_nr3d + AXI_NR_CONTROL);
	writel(v & ~AXI_NR_EN, c->axi_nr3d + AXI_NR_CONTROL);
	c->nr3d_on = false;
}

static void cam_nr3d_free(struct bflb_cam_dev *c)
{
	cam_nr3d_hw_disable(c);
	if (!c->nr3d_vaddr)
		return;
	if (c->nr3d_psram)
		iounmap(c->nr3d_vaddr);
	else
		dma_free_coherent(c->dev, c->nr3d_size,
				  (void *)c->nr3d_vaddr, c->nr3d_paddr);
	c->nr3d_vaddr = NULL;
	c->nr3d_paddr = 0;
	c->nr3d_size = 0;
	c->nr3d_w = 0;
	c->nr3d_h = 0;
	c->nr3d_psram = false;
}

/*
 * Program AXI_CTRL_NR3D + DNR NR_HSIZE (upstream bl_dsp2_enable_3dnr).
 * Buffer: YUV422 packed, W*H*2, INCR64 burst.
 */
static int cam_nr3d_enable(struct bflb_cam_dev *c, u32 width, u32 height)
{
	size_t need;
	u32 v, burst_cnt;
	void *cpu;

	if (!c->axi_nr3d || !c->dsp2 || !c->mm_glb)
		return -ENODEV;
	if (width < 16 || height < 16 || width > 4096 || height > 4096)
		return -EINVAL;

	need = (size_t)width * height * 2U;
	if (need > NR3D_FB_MAX || (need % AXI_NR_INCR64_UNIT))
		return -EINVAL;

	cam_nr3d_hw_disable(c);

	/* Reuse existing buffer if size matches. */
	if (c->nr3d_vaddr && c->nr3d_size < need)
		cam_nr3d_free(c);

	if (!c->nr3d_vaddr) {
		/* Prefer OTA PSRAM carve-out — System RAM is usually too tight. */
		c->nr3d_vaddr = ioremap_wc(NR3D_FB_PHYS, need);
		if (c->nr3d_vaddr) {
			c->nr3d_paddr = NR3D_FB_PHYS;
			c->nr3d_size = need;
			c->nr3d_psram = true;
		} else {
			cpu = dma_alloc_coherent(c->dev, need, &c->nr3d_paddr, GFP_KERNEL);
			if (!cpu) {
				dev_err(c->dev, "3DNR alloc %zu failed (psram+dma)\n", need);
				return -ENOMEM;
			}
			c->nr3d_vaddr = (void __iomem *)cpu;
			c->nr3d_size = need;
			c->nr3d_psram = false;
		}
	}

	c->nr3d_w = width;
	c->nr3d_h = height;

	/* Release SWRST_NR3D_CTRL if held. */
	v = readl(c->mm_glb + MM_GLB_SW_RESET_DSP2_SUB);
	if (v & MM_GLB_SWRST_NR3D_CTRL) {
		writel(v & ~MM_GLB_SWRST_NR3D_CTRL, c->mm_glb + MM_GLB_SW_RESET_DSP2_SUB);
		udelay(10);
	}

	/* DNR NR_HSIZE_PRE [23:8] = active width */
	v = readl(c->dsp2 + DSP2_BLBACK_DNR_A);
	v &= ~(0xffffU << 8);
	v |= (width & 0xffffU) << 8;
	writel(v, c->dsp2 + DSP2_BLBACK_DNR_A);

	burst_cnt = (u32)(need / AXI_NR_INCR64_UNIT);
	v = readl(c->axi_nr3d + AXI_NR_CONTROL);
	v &= ~AXI_NR_EN;
	v &= ~(0x7U << AXI_NR_XLEN_SHIFT);
	v |= (AXI_NR_BURST_INCR64 << AXI_NR_XLEN_SHIFT);
	v |= AXI_NR_DRAIN_CLR | AXI_NR_OVERFLOW_CLR;
	writel(v, c->axi_nr3d + AXI_NR_CONTROL);

	writel((u32)c->nr3d_paddr, c->axi_nr3d + AXI_NR_HADDR_START);
	writel(burst_cnt, c->axi_nr3d + AXI_NR_MEMORY_BURST_COUNT);
	/* hsync/vsync: start<<16 | end — upstream uses 0 .. width/height */
	writel((0U << 16) | (width & 0xffffU), c->axi_nr3d + AXI_NR_HSYNC_CONTROL);
	writel((0U << 16) | (height & 0xffffU), c->axi_nr3d + AXI_NR_VSYNC_CONTROL);

	v = readl(c->axi_nr3d + AXI_NR_CONTROL);
	writel(v | AXI_NR_EN, c->axi_nr3d + AXI_NR_CONTROL);
	c->nr3d_on = true;

	dev_info(c->dev, "3DNR AXI fb %ux%u phys=0x%08x size=%zu (%s)\n",
		 width, height, (u32)c->nr3d_paddr, need,
		 c->nr3d_psram ? "psram" : "dma");
	return 0;
}

static void bflb_cam_hw_stop(struct bflb_cam_dev *c)
{
	u32 v;

	WRITE_ONCE(c->osd_active, false);
	/* Caller must not hold a lock that osd_work needs; work takes none. */
	cancel_delayed_work_sync(&c->osd_work);
	if (c->osd_a)
		osd_blend_ctrl(osd_blend0(c), false);

	cam_nr3d_hw_disable(c);

	cam_disable(c->cam_y);
	cam_disable(c->cam_uv);

	v = readl(c->dtsrc0 + DTSRC_CONFIG);
	writel(v & ~BIT(0), c->dtsrc0 + DTSRC_CONFIG);

	v = readl(c->csi0 + CSI_MIPI_CONFIG);
	writel(v & ~BIT(0), c->csi0 + CSI_MIPI_CONFIG);

	v = readl(c->csi0 + CSI_DPHY_CONFIG_0);
	v &= ~(BIT(0) | BIT(1) | BIT(2) | BIT(12) | BIT(13));
	writel(v, c->csi0 + CSI_DPHY_CONFIG_0);

	/*
	 * Pulse DVP2BUS A/B reset — CAM can stick in st_bus_flsh (0x18000800)
	 * after live 16-bit/mux pokes; without this, next start gets valid=0.
	 */
	if (c->mm_glb) {
		v = readl(c->mm_glb + MM_GLB_SW_RESET_DSP2_SUB);
		v |= BIT(5) | BIT(6);	/* SWRST_DVP2BUSA | SWRST_DVP2BUSB */
		writel(v, c->mm_glb + MM_GLB_SW_RESET_DSP2_SUB);
		udelay(50);
		v &= ~(BIT(5) | BIT(6));
		writel(v, c->mm_glb + MM_GLB_SW_RESET_DSP2_SUB);
	}

	c->running = false;
	c->isp_on = false;
}

static void bflb_cam_free_buf(struct bflb_cam_dev *c)
{
	if (c->y_vaddr) {
		dma_free_coherent(c->dev, c->y_ring_size, c->y_vaddr, c->y_paddr);
		c->y_vaddr = NULL;
		c->y_paddr = 0;
		c->y_ring_size = 0;
	}
	if (c->uv_vaddr) {
		dma_free_coherent(c->dev, c->uv_ring_size, c->uv_vaddr, c->uv_paddr);
		c->uv_vaddr = NULL;
		c->uv_paddr = 0;
		c->uv_ring_size = 0;
	}
	c->buf_size = 0;
	c->frame_size = 0;
	c->y_size = 0;
	c->uv_size = 0;
	c->uv_ring_off = 0;
	c->nbuf = 0;
}

static void cam_config_plane(void __iomem *cam, dma_addr_t addr, u32 frame_bytes,
			     u32 mem_bytes, bool uv_plane)
{
	u32 v;

	writel((u32)addr & ~0xfU, cam + CAM_DVP2AXI_ADDR_START);
	writel(mem_bytes / 128U, cam + CAM_DVP2AXI_MEM_BCNT); /* INCR16 */
	writel(frame_bytes, cam + CAM_DVP2AXI_FRAME_BCNT);

	writel(0xFFFF0U, cam + CAM_DVP_FRAME_FIFO_POP);

	/*
	 * SW manual mode, high polarity, INCR16, HW_MODE_FWRAP, 8-bit data,
	 * wait=0x40. UV: high byte select + vertical subsample.
	 */
	v = BIT(1) | BIT(2) | BIT(3) | (3U << 4) | BIT(11) |
	    ((u32)CAM_DATA_MODE_8BIT << 16) | (0x40U << 24);
	if (uv_plane) {
		v |= BIT(CAM_DATA_BSEL_POS);
		v |= BIT(CAM_V_SUBSAMPLE_EN_POS);
	}
	writel(v, cam + CAM_DVP2AXI_CONFIGUE);
}

static int bflb_cam_hw_start(struct bflb_cam_dev *c, struct bflb_cam_start *req)
{
	u32 v, fifo_th;
	u32 src_w = req->src_width ? req->src_width : 1600;
	u32 src_h = req->src_height ? req->src_height : 1200;
	u32 out_w = req->out_width ? req->out_width : 1280;
	u32 out_h = req->out_height ? req->out_height : 720;
	u32 nbuf  = (req->buf_count >= 1 && req->buf_count <= 4) ? req->buf_count : 2;
	u32 y_size = out_w * out_h;
	u32 uv_size = y_size / 2;
	u32 fsize = y_size + uv_size;
	size_t y_ring = PAGE_ALIGN((size_t)y_size * nbuf);
	size_t uv_ring = PAGE_ALIGN((size_t)uv_size * nbuf);
	u32 scaler_in;
	bool use_isp;

	if ((out_w & 1) || (out_h & 1) || out_w < 16 || out_h < 16)
		return -EINVAL;

	/* Prefer ISP when module_param isp_mode=1, or when src is RAW 1280x720. */
	use_isp = isp_mode || (src_w == ISP_TG_ACT_W && src_h == ISP_TG_ACT_H);

	if (c->running)
		bflb_cam_hw_stop(c);
	bflb_cam_free_buf(c);
	c->isp_on = false;

	c->y_vaddr = dma_alloc_coherent(c->dev, y_ring, &c->y_paddr, GFP_KERNEL);
	if (!c->y_vaddr) {
		dev_err(c->dev, "dma_alloc Y(%zu) failed\n", y_ring);
		return -ENOMEM;
	}
	c->uv_vaddr = dma_alloc_coherent(c->dev, uv_ring, &c->uv_paddr, GFP_KERNEL);
	if (!c->uv_vaddr) {
		dev_err(c->dev, "dma_alloc UV(%zu) failed\n", uv_ring);
		dma_free_coherent(c->dev, y_ring, c->y_vaddr, c->y_paddr);
		c->y_vaddr = NULL;
		return -ENOMEM;
	}
	memset(c->y_vaddr, 0, y_ring);
	memset(c->uv_vaddr, 0, uv_ring);
	c->y_ring_size = y_ring;
	c->uv_ring_size = uv_ring;
	c->y_ring_off = 0;
	c->uv_ring_off = (u32)y_ring;
	c->buf_size = y_ring + uv_ring;
	c->frame_size = fsize;
	c->y_size = y_size;
	c->uv_size = uv_size;
	c->nbuf = nbuf;
	c->out_w = out_w;
	c->out_h = out_h;

	/* Hand MM SRAM back to MM hardware */
	writel(0x0U, c->mm_misc + MM_MISC_VRAM_CTRL);
	writel(BIT(0), c->mm_misc + MM_MISC_VRAM_CTRL);

	/* Sensor/PHY power + MIPI PLL */
	v = readl(c->glb + GLB_LDO15CIS);
	v &= ~(0xfU << 20);
	v |= (4U << 20);
	writel(v, c->glb + GLB_LDO15CIS);

	v = readl(c->glb + GLB_MIPI_PLL_CFG5);
	v &= ~(0x7U << 7);
	v |= (2U << 7);
	writel(v, c->glb + GLB_MIPI_PLL_CFG5);

	v = readl(c->glb + GLB_MIPI_PLL_CFG6);
	v &= ~0x7ffffU;
	v |= 0x21000U;
	writel(v, c->glb + GLB_MIPI_PLL_CFG6);

	v = readl(c->glb + GLB_MIPI_PLL_CFG0);
	v |= BIT(9) | BIT(10);
	writel(v, c->glb + GLB_MIPI_PLL_CFG0);
	v |= BIT(2);
	writel(v, c->glb + GLB_MIPI_PLL_CFG0);
	udelay(2);
	v &= ~BIT(2);
	writel(v, c->glb + GLB_MIPI_PLL_CFG0);
	udelay(2);
	v |= BIT(2);
	writel(v, c->glb + GLB_MIPI_PLL_CFG0);
	msleep(1);

	/* DSP2 clock: 160M / 2 = 80 MHz */
	v = readl(c->mm_glb + MM_GLB_DSP2_DP_CLK);
	v &= ~((0x3U << 1) | (0xffU << 8));
	v |= (0U << 1) | (1U << 8) | BIT(0);
	writel(v, c->mm_glb + MM_GLB_DSP2_DP_CLK);

	/* DVP_TSRC0 */
	v = readl(c->dtsrc0 + DTSRC_CONFIG);
	v &= ~BIT(0);
	writel(v, c->dtsrc0 + DTSRC_CONFIG);

	/* Bouffalo: (DSP2-pix)/1k * width / (DSP2/1k) + 10 */
	fifo_th = (80000000U - ISP_PIX_CLK_HZ) / 1000U * src_w / (80000000U / 1000U) + 10U;
	if (fifo_th < 64U || fifo_th > 0x7ffU)
		fifo_th = 290U;
	v = readl(c->dtsrc0 + DTSRC_CONFIG);
	v |= BIT(3);
	v &= ~(BIT(4) | BIT(5));
	/* Clear leftover AXI data-mode / byte-sel from prior HDMI/AXI use */
	v &= ~((0x7U << 16) | (0x3fU << 20));
	writel(v, c->dtsrc0 + DTSRC_CONFIG);
	writel(fifo_th & 0x7ffU, c->dtsrc0 + DTSRC_SNSR2DVP_WAIT_POS);

	if (use_isp) {
		/* RAW10 + DSP2: PIX_DATA_CTRL (0x3FF | <<2 | BIT31) + reshape */
		cam_isp_hw_init(c, src_w, src_h);
	} else {
		/*
		 * YUV bypass: TSRC=CSI only. Clear any leftover RAW10 bit-mask /
		 * shift from a previous isp_mode=1 session or grey frames result.
		 */
		v = readl(c->dsp2_misc + DSP2_MISC_PIX_DATA_CTRL);
		v &= ~(0xfffU | (0xfU << 16) | BIT(20));
		v |= BIT(31);
		writel(v, c->dsp2_misc + DSP2_MISC_PIX_DATA_CTRL);
	}

	/* CSI0 + D-PHY */
	v = readl(c->csi0 + CSI_MIPI_CONFIG);
	writel(v & ~BIT(0), c->csi0 + CSI_MIPI_CONFIG);

	v = readl(c->csi0 + CSI_DPHY_CONFIG_0);
	v &= ~(BIT(0) | BIT(1) | BIT(2) | BIT(12) | BIT(13));
	writel(v, c->csi0 + CSI_DPHY_CONFIG_0);

	v &= ~BIT(31);
	writel(v, c->csi0 + CSI_DPHY_CONFIG_0);
	udelay(10);
	v |= BIT(31);
	writel(v, c->csi0 + CSI_DPHY_CONFIG_0);

	v = readl(c->csi0 + CSI_MIPI_CONFIG);
	v &= ~((0x3U << 1) | BIT(3) | BIT(4) | BIT(5) | BIT(6) | (0x3U << 12));
	v |= (1U << 1) | BIT(5) | BIT(6);
	writel(v, c->csi0 + CSI_MIPI_CONFIG);

	writel(0x3fU, c->csi0 + CSI_INT_MASK);
	writel(0x3fU, c->csi0 + CSI_INT_CLEAR);

	v = (6U << 0) | (0U << 8) | (31U << 16) | (10U << 24);
	writel(v, c->csi0 + CSI_DPHY_CONFIG_1);

	v = readl(c->csi0 + CSI_DPHY_CONFIG_2);
	v &= ~(0x1fU << 10);
	v |= (0x8U << 10);
	writel(v, c->csi0 + CSI_DPHY_CONFIG_2);

	v = readl(c->csi0 + CSI_MIPI_CONFIG);
	writel(v | BIT(0), c->csi0 + CSI_MIPI_CONFIG);

	v = readl(c->csi0 + CSI_DPHY_CONFIG_0);
	v |= BIT(0) | BIT(1) | BIT(2) | BIT(12) | BIT(13);
	writel(v, c->csi0 + CSI_DPHY_CONFIG_0);

	v = readl(c->dtsrc0 + DTSRC_CONFIG);
	writel(v | BIT(0), c->dtsrc0 + DTSRC_CONFIG);

	/*
	 * Scaler A: ISP path uses DSP2_OUTPUT (0); YUV bypass uses DSP2_INPUT (1).
	 * Pulse SW_SH (bit27) so size takes effect (Scaler_Sh_Enable).
	 */
	scaler_in = use_isp ? DSP2_SCALER_INPUT_DSP2_OUTPUT
			    : DSP2_SCALER_INPUT_DSP2_INPUT;
	v = (src_w & 0x7ffU) | ((src_h & 0x7ffU) << 16) |
	    (scaler_in << 29);
	writel(v, c->dsp2_misc + DSP2_MISC_SCALERA_I_SIZE);
	v = (out_w & 0x7ffU) | ((out_h & 0x7ffU) << 16);
	writel(v, c->dsp2_misc + DSP2_MISC_SCALERA_O_SIZE);
	v = readl(c->dsp2_misc + DSP2_MISC_SCALERA_I_SIZE);
	v &= ~BIT(28);
	v |= BIT(27);
	writel(v, c->dsp2_misc + DSP2_MISC_SCALERA_I_SIZE);

	/*
	 * Hardware OSD path: Scaler A → OSD A → Adjust A → YUV420 → CAM.
	 * OSD blend layer0: OEM BPP8ARGB datetime text (top-right).
	 */
	v = readl(c->dsp2_misc + DSP2_MISC_OSDA_I_CTRL);
	v &= ~(((u32)0x7) << 29);
	v |= ((u32)DSP2_OSD_INPUT_SCALER_0 & 0x7U) << 29;
	writel(v, c->dsp2_misc + DSP2_MISC_OSDA_I_CTRL);

	/* YUV Adjust A from ISP picture controls (live-tunable via ioctl) */
	cam_isp_apply(c);

	/* CAM0 + CAM1 ← YUV420_0 */
	v = readl(c->dsp2_misc + DSP2_MISC_DVP2BUS_SRC_SEL_1);
	v &= ~0xffffU;
	v |= (DSP2_MISC_CAM_YUV420_0_OUTPUT & 0x3fU);
	v |= ((DSP2_MISC_CAM_YUV420_0_OUTPUT & 0x3fU) << 8);
	writel(v, c->dsp2_misc + DSP2_MISC_DVP2BUS_SRC_SEL_1);

	cam_config_plane(c->cam_y, c->y_paddr, y_size, y_size * nbuf, false);
	cam_config_plane(c->cam_uv, c->uv_paddr, uv_size, uv_size * nbuf, true);

	if (osd_init_buf(c, out_w, out_h) == 0) {
		osd_update_datetime(c);
		c->osd_active = true;
		schedule_delayed_work(&c->osd_work, HZ);
	} else {
		dev_warn(c->dev, "OSD DMA alloc failed; streaming without OSD\n");
	}

	c->running = true;

	req->frame_size = fsize;
	req->buf_size = (u32)c->buf_size;
	req->y_size = y_size;
	req->uv_size = uv_size;
	dev_dbg(c->dev,
		 "started %ux%u -> %ux%u NV12, %u bufs, Y=%u@%pad UV=%u@%pad (mmap %zu B)\n",
		 src_w, src_h, out_w, out_h, nbuf, y_size, &c->y_paddr,
		 uv_size, &c->uv_paddr, c->buf_size);
	return 0;
}

static long bflb_cam_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct bflb_cam_dev *c = container_of(file->private_data,
					      struct bflb_cam_dev, miscdev);
	int ret = 0;

	mutex_lock(&c->lock);
	switch (cmd) {
	case BFLB_CAM_IOC_START: {
		struct bflb_cam_start req;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req))) {
			ret = -EFAULT;
			break;
		}
		ret = bflb_cam_hw_start(c, &req);
		if (!ret && copy_to_user((void __user *)arg, &req, sizeof(req)))
			ret = -EFAULT;
		break;
	}
	case BFLB_CAM_IOC_STOP:
		bflb_cam_hw_stop(c);
		bflb_cam_free_buf(c);
		cam_nr3d_free(c);
		break;
	case BFLB_CAM_IOC_GET_FRAME: {
		struct bflb_cam_frame fr;
		unsigned long deadline;
		u32 st_y, st_uv, valid_y, valid_uv;

		if (!c->running) {
			ret = -ENODEV;
			break;
		}
		if (copy_from_user(&fr, (void __user *)arg, sizeof(fr))) {
			ret = -EFAULT;
			break;
		}
		deadline = jiffies + msecs_to_jiffies(fr.timeout_ms ? fr.timeout_ms : 1000);
		for (;;) {
			st_y = readl(c->cam_y + CAM_DVP_STATUS_AND_ERROR);
			st_uv = readl(c->cam_uv + CAM_DVP_STATUS_AND_ERROR);
			valid_y = (st_y >> 16) & 0x3fU;
			valid_uv = (st_uv >> 16) & 0x3fU;
			if (valid_y > 0 && valid_uv > 0)
				break;
			if (time_after(jiffies, deadline)) {
				fr.valid_frames = 0;
				fr.csi_status = readl(c->csi0 + CSI_INT_STATUS);
				fr.cam_status = st_y;
				if (copy_to_user((void __user *)arg, &fr, sizeof(fr)))
					ret = -EFAULT;
				else
					ret = -ETIMEDOUT;
				goto out_unlock;
			}
			usleep_range(1000, 2000);
		}
		{
			u32 y_addr = readl(c->cam_y + CAM_FRAME_START_ADDR0);
			u32 uv_addr = readl(c->cam_uv + CAM_FRAME_START_ADDR0);

			fr.offset = (y_addr >= (u32)c->y_paddr) ?
				    (y_addr - (u32)c->y_paddr) + c->y_ring_off : 0;
			fr.uv_offset = (uv_addr >= (u32)c->uv_paddr) ?
				       (uv_addr - (u32)c->uv_paddr) + c->uv_ring_off : 0;
			fr.size = c->frame_size;
			fr.valid_frames = min(valid_y, valid_uv);
			fr.csi_status = readl(c->csi0 + CSI_INT_STATUS);
			fr.cam_status = st_y;
		}
		if (copy_to_user((void __user *)arg, &fr, sizeof(fr)))
			ret = -EFAULT;
		break;
	}
	case BFLB_CAM_IOC_POP_FRAME:
		if (c->running) {
			writel(BIT(0), c->cam_y + CAM_DVP_FRAME_FIFO_POP);
			writel(BIT(0), c->cam_uv + CAM_DVP_FRAME_FIFO_POP);
		}
		break;
	case BFLB_CAM_IOC_GET_ISP: {
		struct bflb_cam_isp isp = {
			.brightness = c->isp_brightness,
			.contrast = c->isp_contrast,
			.saturation = c->isp_saturation,
		};

		if (copy_to_user((void __user *)arg, &isp, sizeof(isp)))
			ret = -EFAULT;
		break;
	}
	case BFLB_CAM_IOC_SET_ISP: {
		struct bflb_cam_isp isp;

		if (copy_from_user(&isp, (void __user *)arg, sizeof(isp))) {
			ret = -EFAULT;
			break;
		}
		if (isp.brightness < -128)
			isp.brightness = -128;
		if (isp.brightness > 127)
			isp.brightness = 127;
		if (isp.contrast < 50)
			isp.contrast = 50;
		if (isp.contrast > 200)
			isp.contrast = 200;
		if (isp.saturation < 50)
			isp.saturation = 50;
		if (isp.saturation > 200)
			isp.saturation = 200;
		c->isp_brightness = isp.brightness;
		c->isp_contrast = isp.contrast;
		c->isp_saturation = isp.saturation;
		cam_isp_apply(c);
		break;
	}
	case BFLB_CAM_IOC_ENABLE: {
		u32 v;

		if (!c->running) {
			ret = -ENODEV;
			break;
		}
		writel(0xFFFF0U, c->cam_y + CAM_DVP_FRAME_FIFO_POP);
		writel(0xFFFF0U, c->cam_uv + CAM_DVP_FRAME_FIFO_POP);
		v = readl(c->cam_y + CAM_DVP2AXI_CONFIGUE);
		writel(v | BIT(0), c->cam_y + CAM_DVP2AXI_CONFIGUE);
		v = readl(c->cam_uv + CAM_DVP2AXI_CONFIGUE);
		writel(v | BIT(0), c->cam_uv + CAM_DVP2AXI_CONFIGUE);
		break;
	}
	case BFLB_CAM_IOC_NR3D: {
		struct bflb_cam_nr3d nr;

		if (copy_from_user(&nr, (void __user *)arg, sizeof(nr))) {
			ret = -EFAULT;
			break;
		}
		if (nr.enable) {
			u32 w = nr.width ? nr.width : ISP_TG_ACT_W;
			u32 h = nr.height ? nr.height : ISP_TG_ACT_H;

			ret = cam_nr3d_enable(c, w, h);
			nr.status = ret;
			nr.width = w;
			nr.height = h;
			nr.phys = ret ? 0 : (u32)c->nr3d_paddr;
			nr.size = ret ? 0 : (u32)c->nr3d_size;
		} else {
			cam_nr3d_free(c);
			nr.status = 0;
			nr.phys = 0;
			nr.size = 0;
		}
		if (copy_to_user((void __user *)arg, &nr, sizeof(nr)))
			ret = -EFAULT;
		break;
	}
	default:
		ret = -ENOTTY;
		break;
	}
out_unlock:
	mutex_unlock(&c->lock);
	return ret;
}

static int bflb_cam_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct bflb_cam_dev *c = container_of(file->private_data,
					      struct bflb_cam_dev, miscdev);
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long uaddr;
	int ret;

	if (!c->y_vaddr || !c->uv_vaddr || size != c->buf_size || vma->vm_pgoff)
		return -EINVAL;

	/* WC mapping matches dma_mmap_coherent() on this platform. */
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	uaddr = vma->vm_start;
	ret = remap_pfn_range(vma, uaddr, PFN_DOWN(c->y_paddr),
			      c->y_ring_size, vma->vm_page_prot);
	if (ret)
		return ret;
	uaddr += c->y_ring_size;
	return remap_pfn_range(vma, uaddr, PFN_DOWN(c->uv_paddr),
			       c->uv_ring_size, vma->vm_page_prot);
}

static int bflb_cam_open(struct inode *inode, struct file *file)
{
	struct bflb_cam_dev *c = container_of(file->private_data,
					      struct bflb_cam_dev, miscdev);

	mutex_lock(&c->lock);
	c->open_count++;
	mutex_unlock(&c->lock);
	return 0;
}

static int bflb_cam_release(struct inode *inode, struct file *file)
{
	struct bflb_cam_dev *c = container_of(file->private_data,
					      struct bflb_cam_dev, miscdev);

	mutex_lock(&c->lock);
	if (c->open_count)
		c->open_count--;
	/*
	 * ISP UI (launcher) may open/close /dev/bflb_cam while cam_stream
	 * still holds the device. Only tear down on the last close.
	 */
	if (c->open_count == 0) {
		if (c->running)
			bflb_cam_hw_stop(c);
		bflb_cam_free_buf(c);
		cam_nr3d_free(c);
		osd_free_buf(c);
	}
	mutex_unlock(&c->lock);
	return 0;
}

static const struct file_operations bflb_cam_fops = {
	.owner          = THIS_MODULE,
	.open           = bflb_cam_open,
	.unlocked_ioctl = bflb_cam_ioctl,
	.mmap           = bflb_cam_mmap,
	.release        = bflb_cam_release,
};

static int bflb_cam_probe(struct platform_device *pdev)
{
	struct bflb_cam_dev *c;
	int ret;

	c = devm_kzalloc(&pdev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	c->dev = &pdev->dev;
	mutex_init(&c->lock);
	INIT_DELAYED_WORK(&c->osd_work, osd_work_fn);
	dma_set_mask_and_coherent(c->dev, DMA_BIT_MASK(32));

	c->glb       = devm_ioremap(&pdev->dev, BFLB_GLB_BASE, 0x1000);
	c->mm_misc   = devm_ioremap(&pdev->dev, BFLB_MM_MISC_BASE, 0x100);
	c->mm_glb    = devm_ioremap(&pdev->dev, BFLB_MM_GLB_BASE, 0x100);
	c->dsp2      = devm_ioremap(&pdev->dev, BFLB_DSP2_BASE, 0x1000);
	c->dsp2_misc = devm_ioremap(&pdev->dev, BFLB_DSP2_MISC_BASE, 0x200);
	c->cam_y     = devm_ioremap(&pdev->dev, BFLB_CAM0_BASE, 0x100);
	c->cam_uv    = devm_ioremap(&pdev->dev, BFLB_CAM1_BASE, 0x100);
	c->dtsrc0    = devm_ioremap(&pdev->dev, BFLB_DVP_TSRC0_BASE, 0x100);
	c->axi_nr3d  = devm_ioremap(&pdev->dev, BFLB_AXI_CTRL_NR3D_BASE, 0x100);
	c->osd_a     = devm_ioremap(&pdev->dev, BFLB_OSD_A_BASE, 0x1000);
	c->csi0      = devm_ioremap(&pdev->dev, BFLB_CSI0_BASE, 0x100);
	if (!c->glb || !c->mm_misc || !c->mm_glb || !c->dsp2 || !c->dsp2_misc ||
	    !c->cam_y || !c->cam_uv || !c->dtsrc0 || !c->axi_nr3d ||
	    !c->osd_a || !c->csi0)
		return -ENOMEM;

	cam_isp_init_defaults(c);

	c->miscdev.minor = MISC_DYNAMIC_MINOR;
	c->miscdev.name  = "bflb_cam";
	c->miscdev.fops  = &bflb_cam_fops;

	ret = misc_register(&c->miscdev);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, c);
	dev_info(&pdev->dev,
		 "BL808 MIPI CSI-2 NV12+OSD_A+DSP2 ISP camera ready (/dev/bflb_cam, isp_mode=%d)\n",
		 isp_mode);
	return 0;
}

static int bflb_cam_remove(struct platform_device *pdev)
{
	struct bflb_cam_dev *c = platform_get_drvdata(pdev);

	if (c->running)
		bflb_cam_hw_stop(c);
	bflb_cam_free_buf(c);
	cam_nr3d_free(c);
	osd_free_buf(c);
	misc_deregister(&c->miscdev);
	return 0;
}

static const struct of_device_id bflb_cam_of_match[] = {
	{ .compatible = "bflb,bl808-cam" },
	{ }
};
MODULE_DEVICE_TABLE(of, bflb_cam_of_match);

static struct platform_driver bflb_cam_driver = {
	.probe  = bflb_cam_probe,
	.remove = bflb_cam_remove,
	.driver = {
		.name           = "bflb-cam",
		.of_match_table = bflb_cam_of_match,
	},
};
module_platform_driver(bflb_cam_driver);

MODULE_DESCRIPTION("BL808 MIPI CSI-2 NV12 camera capture driver");
MODULE_LICENSE("GPL");
