// SPDX-License-Identifier: GPL-2.0
/*
 * Bouffalo Lab BL808 hardware MJPEG encoder driver (SW frame mode)
 *
 * Exposes /dev/bflb_mjpeg. Userspace writes one YUYV (YUV422 interleaved)
 * frame into the input region of the mmap'ed buffer, then calls
 * BFLB_MJPEG_IOC_ENCODE. The hardware encodes it into a JPEG stored in the
 * output region. Register sequence follows the BL808 E907 SDK
 * (bl808_mjpeg.c / bl_cam.c / jpeg_head.c), ported to Linux.
 *
 * Buffer layout (one dma_alloc_coherent region, mmap'ed at offset 0):
 *   [0x000000, 0x100000)  input  YUYV frame (max 800x480x2)
 *   [0x100000, 0x180000)  output JPEG bitstream
 *
 * The buffer is allocated on the first open() and freed on the last close(),
 * so the 1.5 MB is only held while a user is encoding.
 */

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <uapi/linux/bflb_mjpeg.h>

/* ---- MJPEG register map (mjpeg_reg.h / mjpeg_q_reg.h) ---- */
#define MJPEG_CONTROL_1         0x00
#define MJPEG_CONTROL_2         0x04
#define MJPEG_YY_FRAME_ADDR     0x08
#define MJPEG_UV_FRAME_ADDR     0x0c
#define MJPEG_YUV_MEM           0x10
#define MJPEG_JPEG_FRAME_ADDR   0x14
#define MJPEG_JPEG_STORE_MEMORY 0x18
#define MJPEG_CONTROL_3         0x1c
#define MJPEG_FRAME_FIFO_POP    0x20
#define MJPEG_FRAME_SIZE        0x24
#define MJPEG_HEADER_BYTE       0x28
#define MJPEG_START_ADDR0       0x80
#define MJPEG_BIT_CNT0          0x84
#define MJPEG_Q_ENC             0x100
#define MJPEG_Q_PARAM_00        0x400
#define MJPEG_Q_PARAM_40        0x480
#define MJPEG_JPEG_HEADER_SRAM  0x800   /* 0x30021800 */

#define CTL1_ENABLE             BIT(0)
#define CTL1_BIT_ORDER          BIT(1)
#define CTL1_ORDER_U_EVEN       BIT(2)
#define CTL1_READ_FWRAP         BIT(7)
#define CTL1_BURST_SHIFT        8        /* W_XLEN, 3 bits */
#define CTL1_YUV_MODE_SHIFT     12       /* 2 bits */
#define CTL1_HW_FRAME_SHIFT     24       /* 6 bits */

#define CTL2_SW_FRAME_SHIFT     0        /* 5 bits */
#define CTL2_SW_KICK            BIT(6)
#define CTL2_SW_KICK_MODE       BIT(7)
#define CTL2_SW_MODE            BIT(8)
#define CTL2_SW_RUN             BIT(9)
#define CTL2_WAIT_SHIFT         16       /* 16 bits */

#define CTL3_VALID_SHIFT        24       /* 5 bits */
#define CTL3_VALID_MASK         GENMASK(28, 24)

#define HDR_HEAD_MASK           GENMASK(11, 0)
#define HDR_TAIL_EXP            BIT(16)
#define HDR_Y0_SHIFT            24
#define HDR_U0_SHIFT            26
#define HDR_Y1_SHIFT            28
#define HDR_V0_SHIFT            30

#define YUV_MODE_INTERLEAVE     3        /* MJPEG_YUV422_INTERLEAVE */
#define BURST_INCR16            3

#define MJPEG_QUALITY           75
#define JPEG_HEAD_MAX           768

#define BFLB_MJPEG_WAIT_MS      500

struct bflb_mjpeg {
	struct device *dev;
	void __iomem *regs;
	void __iomem *hdr_sram;
	void *buf_cpu;
	dma_addr_t buf_dma;
	struct mutex lock;
	int users;		/* open file count, guarded by lock */
	struct miscdevice misc;
	bool ready;
};

static inline u32 mj_rd(struct bflb_mjpeg *m, u32 off)
{
	return readl(m->regs + off);
}

static inline void mj_wr(struct bflb_mjpeg *m, u32 off, u32 val)
{
	writel(val, m->regs + off);
}

/* ---- Quantization (integer port of MJPEG_Calculate_Quantize_Table) ---- */

static const u16 q_table_50_y[64] = {
	16, 11, 10, 16, 24, 40, 51, 61,
	12, 12, 14, 19, 26, 58, 60, 55,
	14, 13, 16, 24, 40, 57, 69, 56,
	14, 17, 22, 29, 51, 87, 80, 62,
	18, 22, 37, 56, 68, 109, 103, 77,
	24, 35, 55, 64, 81, 104, 113, 92,
	49, 64, 78, 87, 103, 121, 120, 101,
	72, 92, 95, 98, 112, 100, 103, 99,
};

static const u16 q_table_50_uv[64] = {
	17, 18, 24, 47, 99, 99, 99, 99,
	18, 21, 26, 66, 99, 99, 99, 99,
	24, 26, 56, 99, 99, 99, 99, 99,
	47, 66, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
};

static void mjpeg_calc_qtable(const u16 *in, u16 *out, u8 quality)
{
	u32 scale, i;

	if (quality == 0)
		quality = 1;
	else if (quality > 100)
		quality = 100;

	if (quality < 50)
		scale = 5000000 / quality;
	else
		scale = 200000 - quality * 2000;

	for (i = 0; i < 64; i++) {
		u32 v = (in[i] * scale + 50000) / 100000;

		if (v == 0)
			v = 1;
		else if (v > 0xff)
			v = 0xff;
		out[i] = v;
	}
}

static void mjpeg_set_qtable_y(struct bflb_mjpeg *m, const u16 *q)
{
	u32 i, j;

	for (i = 0; i < 8; i++) {
		for (j = 0; j < 4; j++) {
			u32 v1 = 2048 / q[16 * j + i];
			u32 v2 = 2048 / q[16 * j + i + 8];

			if ((20480 / q[16 * j + i]) % 10 > 4)
				v1++;
			if ((20480 / q[16 * j + i + 8]) % 10 > 4)
				v2++;
			mj_wr(m, MJPEG_Q_PARAM_00 + (i * 4 + j) * 4, v1 | (v2 << 16));
		}
	}
}

static void mjpeg_set_qtable_uv(struct bflb_mjpeg *m, const u16 *q)
{
	u32 i, j;

	for (i = 0; i < 8; i++) {
		for (j = 0; j < 4; j++) {
			u32 v1 = 2048 / q[16 * j + i];
			u32 v2 = 2048 / q[16 * j + i + 8];

			if ((20480 / q[16 * j + i]) % 10 > 4)
				v1++;
			if ((20480 / q[16 * j + i + 8]) % 10 > 4)
				v2++;
			mj_wr(m, MJPEG_Q_PARAM_40 + (i * 4 + j) * 4, v1 | (v2 << 16));
		}
	}
}

/* ---- JPEG header (integer port of jpeg_head.c JpegHeadCreate) ---- */

static const uint8_t tableQy[] = {
	16, 11, 12, 14, 12, 10, 16, 14,
	13, 14, 18, 17, 16, 19, 24, 40,
	26, 24, 22, 22, 24, 49, 35, 37,
	29, 40, 58, 51, 61, 60, 57, 51,
	56, 55, 64, 72, 92, 78, 64, 68,
	87, 69, 55, 56, 80, 109, 81, 87,
	95, 98, 103, 104, 103, 62, 77, 113,
	121, 112, 100, 120, 92, 101, 103, 99
};

static const uint8_t tableQuv[] = {
	17, 18, 18, 24, 21, 24, 47, 26,
	26, 47, 99, 66, 56, 66, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99
};

static const uint8_t tableHuffman[] = {
	0xFF, 0xC4, 0x00, 0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 
	0x0B, 

	0xFF, 0xC4, 0x00, 0xB5, 0x10, 0x00,	0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 
	0x04, 0x00, 0x00, 0x01, 0x7D, 0x01,	0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 
	0x06, 0x13, 0x51, 0x61, 0x07, 0x22,	0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 
	0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24,	0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 
	0x1A, 0x25, 0x26, 0x27, 0x28, 0x29,	0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 
	0x45, 0x46, 0x47, 0x48, 0x49, 0x4A,	0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 
	0x65, 0x66, 0x67, 0x68, 0x69, 0x6A,	0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 
	0x85, 0x86, 0x87, 0x88, 0x89, 0x8A,	0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 
	0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8,	0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 
	0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6,	0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 
	0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3,	0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 
	0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9,	0xFA, 

	0xFF, 0xC4, 0x00, 0x1F, 0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 
	0x0B, 

	0xFF, 0xC4, 0x00, 0xB5, 0x11, 0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07,	0x05, 0x04, 
	0x04, 0x00, 0x01, 0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31,	0x06, 0x12, 
	0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1,	0xB1, 0xC1, 
	0x09, 0x23, 0x33, 0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1,	0x25, 0xF1, 
	0x17, 0x18, 0x19, 0x1A, 0x26, 0x27, 0x28, 0x29, 0X2A, 0x35, 0x36, 0x37, 0x38, 0x39,	0x3A, 0x43, 
	0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,	0x5A, 0x63, 
	0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,	0x7A, 0x82, 
	0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,	0x98, 0x99, 
	0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5,	0xB6, 0xB7, 
	0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3,	0xD4, 0xD5, 
	0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA,	0xF2, 0xF3, 
	0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA
};

static void qcalc_int(const u8 *in, u8 *out, u8 q)
{
	int i;

	for (i = 0; i < 64; i++) {
		u32 v;

		if (q < 50)
			v = (in[i] * 5000U / q + 50) / 100;	/* in*5000/q/100 */
		else if (q <= 100)
			v = (in[i] * (200U - 2U * q) + 50) / 100;
		else
			v = 0;

		if (v > 255)
			v = 255;
		else if (v < 1)
			v = 1;
		out[i] = (u8)v;
	}
}

/* Returns header length; out must hold JPEG_HEAD_MAX bytes */
static u32 jpeg_head_create(u8 q, int width, int height, u8 *out)
{
	u32 index = 0;
	u32 i;

	out[index++] = 0xFF;
	out[index++] = 0xD8;

	out[index++] = 0xFF;
	out[index++] = 0xDB;
	out[index++] = 0x00;
	out[index++] = 0x43;
	out[index++] = 0x00;
	qcalc_int(tableQy, out + index, q);
	index += 64;

	out[index++] = 0xFF;
	out[index++] = 0xDB;
	out[index++] = 0x00;
	out[index++] = 0x43;
	out[index++] = 0x01;
	qcalc_int(tableQuv, out + index, q);
	index += 64;

	out[index++] = 0xFF;
	out[index++] = 0xC0;
	out[index++] = 0x00;
	out[index++] = 0x11;
	out[index++] = 0x08;
	out[index++] = (u8)((height >> 8) & 0xFF);
	out[index++] = (u8)(height & 0xFF);
	out[index++] = (u8)((width >> 8) & 0xFF);
	out[index++] = (u8)(width & 0xFF);
	out[index++] = 0x03;
	out[index++] = 0x01;
	out[index++] = 0x21;	/* YUV422: Y sampling 2x1 */
	out[index++] = 0x00;
	out[index++] = 0x02;
	out[index++] = 0x11;
	out[index++] = 0x01;
	out[index++] = 0x03;
	out[index++] = 0x11;
	out[index++] = 0x01;

	for (i = 0; i < sizeof(tableHuffman); i++)
		out[index++] = tableHuffman[i];

	out[index++] = 0xFF;
	out[index++] = 0xDA;
	out[index++] = 0x00;
	out[index++] = 0x0C;
	out[index++] = 0x03;
	out[index++] = 0x01;
	out[index++] = 0x00;
	out[index++] = 0x02;
	out[index++] = 0x11;
	out[index++] = 0x03;
	out[index++] = 0x11;
	out[index++] = 0x00;
	out[index++] = 0x3F;
	out[index++] = 0x00;

	return index;
}

/* ---- Encode ---- */

static int bflb_mjpeg_encode(struct bflb_mjpeg *m, struct bflb_mjpeg_encode *req)
{
	u32 w = req->width, h = req->height;
	u32 in_bytes, out_off, head_len, ctl, valid, timeout_us, jpeg_bytes;
	u8 *head;
	u32 i;
	int ret = 0;

	if (!w || !h || (w & 15) || (h & 7) || w > BFLB_MJPEG_MAX_W || h > BFLB_MJPEG_MAX_H)
		return -EINVAL;

	in_bytes = w * h * 2;
	if (in_bytes > BFLB_MJPEG_IN_SIZE)
		return -EINVAL;

	head = kmalloc(JPEG_HEAD_MAX, GFP_KERNEL);
	if (!head)
		return -ENOMEM;

	mutex_lock(&m->lock);
	if (!m->users) {
		ret = -ENODEV;
		goto out_unlock;
	}

	/* Drop any stale frames left from a previous run */
	for (i = 0; i < 32; i++) {
		if (!((mj_rd(m, MJPEG_CONTROL_3) & CTL3_VALID_MASK) >> CTL3_VALID_SHIFT))
			break;
		mj_wr(m, MJPEG_FRAME_FIFO_POP, 1);
	}

	/* JPEG header -> hardware header SRAM, header length + auto EOI in HEADER_BYTE */
	head_len = jpeg_head_create(MJPEG_QUALITY, w, h, head);
	if (head_len > JPEG_HEAD_MAX) {
		ret = -EINVAL;
		goto out_unlock;
	}
	memcpy_toio(m->hdr_sram, head, head_len);
	mj_wr(m, MJPEG_HEADER_BYTE,
	      (0U << HDR_Y0_SHIFT) | (1U << HDR_U0_SHIFT) |
	      (2U << HDR_Y1_SHIFT) | (3U << HDR_V0_SHIFT) |
	      BIT(16) | (head_len & 0xFFFU));

	/* Ensure module is disabled (IDLE) before reconfiguring */
	ctl = mj_rd(m, MJPEG_CONTROL_1);
	ctl &= ~CTL1_ENABLE;
	mj_wr(m, MJPEG_CONTROL_1, ctl);

	/* Frame geometry: YUV422 interleave, 16x8 blocks */
	{
		u32 wblk = (w + 15) >> 4;
		u32 hblk = (h + 7) >> 3;

		mj_wr(m, MJPEG_FRAME_SIZE, (hblk << 16) | wblk);

		/* Input YUV (SW frame mode reads the whole frame from YY address) */
		mj_wr(m, MJPEG_YY_FRAME_ADDR, (u32)m->buf_dma & ~0xFU);
		mj_wr(m, MJPEG_UV_FRAME_ADDR, 0);
		mj_wr(m, MJPEG_YUV_MEM, (0U << 16) | hblk);
	}

	/* Output JPEG bitstream */
	out_off = BFLB_MJPEG_IN_SIZE;
	mj_wr(m, MJPEG_JPEG_FRAME_ADDR, ((u32)m->buf_dma + out_off) & ~0xFU);
	mj_wr(m, MJPEG_JPEG_STORE_MEMORY, BFLB_MJPEG_OUT_SIZE / 128);

	/* Clear sticky interrupt/status bits */
	mj_wr(m, MJPEG_FRAME_FIFO_POP, 0x3F00);

	/* Make sure the input frame is visible to the DMA engine */
	dma_sync_single_for_device(m->dev, m->buf_dma, in_bytes, DMA_TO_DEVICE);

	/* SW mode enable (mirror MJPEG_SW_Enable), then enable module, then SW_Run */
	ctl = mj_rd(m, MJPEG_CONTROL_2);
	ctl &= ~(GENMASK(4, 0) | CTL2_SW_KICK_MODE | CTL2_SW_MODE | CTL2_SW_RUN);
	ctl |= (1U << CTL2_SW_FRAME_SHIFT);
	mj_wr(m, MJPEG_CONTROL_2, ctl);
	mj_wr(m, MJPEG_CONTROL_2, ctl | CTL2_SW_MODE);
	mj_wr(m, MJPEG_CONTROL_2, ctl);

	mj_wr(m, MJPEG_CONTROL_1, mj_rd(m, MJPEG_CONTROL_1) | CTL1_ENABLE);

	mj_wr(m, MJPEG_CONTROL_2, ctl | CTL2_SW_RUN);
	mj_wr(m, MJPEG_CONTROL_2, ctl);

	/* Wait for one valid JPEG frame */
	timeout_us = BFLB_MJPEG_WAIT_MS * 1000U;
	valid = 0;
	while (timeout_us) {
		valid = (mj_rd(m, MJPEG_CONTROL_3) & CTL3_VALID_MASK) >> CTL3_VALID_SHIFT;
		if (valid)
			break;
		usleep_range(200, 400);
		timeout_us -= min(timeout_us, 300U);
	}
	if (!valid) {
		dev_err(m->dev, "encode timeout (ctl3=0x%08x)\n", mj_rd(m, MJPEG_CONTROL_3));
		ret = -ETIMEDOUT;
		goto out_unlock;
	}

	{
		u32 start = mj_rd(m, MJPEG_START_ADDR0);
		u32 bits = mj_rd(m, MJPEG_BIT_CNT0);

		jpeg_bytes = (bits + 7) >> 3;
		if (start < (u32)m->buf_dma + out_off ||
		    start >= (u32)m->buf_dma + BFLB_MJPEG_BUF_SIZE ||
		    jpeg_bytes == 0 || jpeg_bytes > BFLB_MJPEG_OUT_SIZE) {
			dev_err(m->dev, "bad frame: start=0x%08x bytes=%u\n", start, jpeg_bytes);
			ret = -EIO;
		} else {
			req->jpeg_offset = start - (u32)m->buf_dma;
			req->jpeg_len = jpeg_bytes;
		}
	}

	/* Release frame from the hardware FIFO */
	mj_wr(m, MJPEG_FRAME_FIFO_POP, 1);

	dma_sync_single_for_cpu(m->dev, m->buf_dma + out_off, BFLB_MJPEG_OUT_SIZE, DMA_FROM_DEVICE);

out_unlock:
	mj_wr(m, MJPEG_CONTROL_1, mj_rd(m, MJPEG_CONTROL_1) & ~CTL1_ENABLE);
	mutex_unlock(&m->lock);
	kfree(head);
	return ret;
}

static long bflb_mjpeg_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct bflb_mjpeg *m = container_of(file->private_data, struct bflb_mjpeg, misc);
	struct bflb_mjpeg_encode req;

	switch (cmd) {
	case BFLB_MJPEG_IOC_ENCODE:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		{
			int ret = bflb_mjpeg_encode(m, &req);

			if (ret)
				return ret;
		}
		if (copy_to_user((void __user *)arg, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	default:
		return -ENOTTY;
	}
}

static int bflb_mjpeg_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct bflb_mjpeg *m = container_of(file->private_data, struct bflb_mjpeg, misc);
	size_t size = vma->vm_end - vma->vm_start;

	if (size > BFLB_MJPEG_BUF_SIZE)
		return -EINVAL;
	if (!m->buf_cpu)
		return -ENODEV;

	return dma_mmap_coherent(m->dev, vma, m->buf_cpu, m->buf_dma, size);
}

static int bflb_mjpeg_open(struct inode *inode, struct file *file)
{
	struct bflb_mjpeg *m = container_of(file->private_data, struct bflb_mjpeg, misc);
	int ret = 0;

	mutex_lock(&m->lock);
	if (!m->users) {
		m->buf_cpu = dma_alloc_coherent(m->dev, BFLB_MJPEG_BUF_SIZE,
						&m->buf_dma, GFP_KERNEL);
		if (!m->buf_cpu) {
			ret = -ENOMEM;
			goto out;
		}
		dev_dbg(m->dev, "mjpeg buffer %u KB @0x%08x\n",
			BFLB_MJPEG_BUF_SIZE / 1024, (u32)m->buf_dma);
	}
	m->users++;
out:
	mutex_unlock(&m->lock);
	return ret;
}

static int bflb_mjpeg_release(struct inode *inode, struct file *file)
{
	struct bflb_mjpeg *m = container_of(file->private_data, struct bflb_mjpeg, misc);

	mutex_lock(&m->lock);
	if (m->users && --m->users == 0) {
		dma_free_coherent(m->dev, BFLB_MJPEG_BUF_SIZE, m->buf_cpu, m->buf_dma);
		m->buf_cpu = NULL;
	}
	mutex_unlock(&m->lock);
	return 0;
}

static const struct file_operations bflb_mjpeg_fops = {
	.owner          = THIS_MODULE,
	.open           = bflb_mjpeg_open,
	.release        = bflb_mjpeg_release,
	.unlocked_ioctl = bflb_mjpeg_ioctl,
	.mmap           = bflb_mjpeg_mmap,
	.llseek         = noop_llseek,
};

/* ---- Probe / remove ---- */

static int bflb_mjpeg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bflb_mjpeg *m;
	struct resource *res;
	u32 cfg;
	int ret;

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	m->dev = dev;
	mutex_init(&m->lock);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	m->regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(m->regs))
		return PTR_ERR(m->regs);
	m->hdr_sram = m->regs + MJPEG_JPEG_HEADER_SRAM;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/* DMA buffer is allocated on first open(), see bflb_mjpeg_open() */

	/* Module config, mirrors MJPEG_Init() + bl_cam defaults */
	cfg = mj_rd(m, MJPEG_CONTROL_1);
	cfg &= ~CTL1_ENABLE;
	mj_wr(m, MJPEG_CONTROL_1, cfg);

	cfg = (BURST_INCR16 << CTL1_BURST_SHIFT) |
	      (YUV_MODE_INTERLEAVE << CTL1_YUV_MODE_SHIFT) |
	      CTL1_BIT_ORDER | CTL1_ORDER_U_EVEN | CTL1_READ_FWRAP;
	mj_wr(m, MJPEG_CONTROL_1, cfg);

	mj_wr(m, MJPEG_CONTROL_2, (0x100U << CTL2_WAIT_SHIFT));

	/* Byte order of YUYV input: Y0 U0 Y1 V0 */
	mj_wr(m, MJPEG_HEADER_BYTE,
	      (0U << HDR_Y0_SHIFT) | (1U << HDR_U0_SHIFT) |
	      (2U << HDR_Y1_SHIFT) | (3U << HDR_V0_SHIFT));

	/* Quantization tables (quality 75) and switch to them */
	{
		u16 qy[64], quv[64];

		mjpeg_calc_qtable(q_table_50_y, qy, MJPEG_QUALITY);
		mjpeg_calc_qtable(q_table_50_uv, quv, MJPEG_QUALITY);
		mjpeg_set_qtable_y(m, qy);
		mjpeg_set_qtable_uv(m, quv);
		mj_wr(m, MJPEG_Q_ENC, mj_rd(m, MJPEG_Q_ENC) | BIT(24));
	}

	/* Keep module disabled until an encode ioctl runs in SW mode */

	m->misc.minor = MISC_DYNAMIC_MINOR;
	m->misc.name = "bflb_mjpeg";
	m->misc.fops = &bflb_mjpeg_fops;
	m->misc.parent = dev;
	ret = misc_register(&m->misc);
	if (ret)
		return ret;

	m->ready = true;
	platform_set_drvdata(pdev, m);
	dev_info(dev, "BL808 hardware MJPEG encoder ready, /dev/bflb_mjpeg (buffer on open)\n");
	return 0;
}

static int bflb_mjpeg_remove(struct platform_device *pdev)
{
	struct bflb_mjpeg *m = platform_get_drvdata(pdev);

	misc_deregister(&m->misc);
	mj_wr(m, MJPEG_CONTROL_1, mj_rd(m, MJPEG_CONTROL_1) & ~CTL1_ENABLE);
	if (m->buf_cpu)
		dma_free_coherent(m->dev, BFLB_MJPEG_BUF_SIZE, m->buf_cpu, m->buf_dma);
	return 0;
}

static const struct of_device_id bflb_mjpeg_of_match[] = {
	{ .compatible = "bflb,bl808-mjpeg" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, bflb_mjpeg_of_match);

static struct platform_driver bflb_mjpeg_driver = {
	.probe  = bflb_mjpeg_probe,
	.remove = bflb_mjpeg_remove,
	.driver = {
		.name           = "bflb-mjpeg",
		.of_match_table = bflb_mjpeg_of_match,
	},
};
module_platform_driver(bflb_mjpeg_driver);

MODULE_DESCRIPTION("Bouffalo Lab BL808 hardware MJPEG encoder (SW frame mode)");
MODULE_LICENSE("GPL v2");
