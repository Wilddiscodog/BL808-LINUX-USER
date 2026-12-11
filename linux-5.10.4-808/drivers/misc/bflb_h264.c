// SPDX-License-Identifier: GPL-2.0
/*
 * Bouffalo Lab BL808 hardware H.264 encoder driver (VIDEO block @0x30022000)
 *
 * Exposes /dev/bflb_h264. Userspace writes one NV12 frame (800x480) into the
 * mmap'ed input region, then calls BFLB_H264_IOC_ENCODE. The hardware encodes
 * one access unit (Annex-B NAL bytes, SPS/PPS/IDR on I frames) into the
 * bitstream region and the ioctl returns its offset and length.
 *
 * Register sequence follows the BL808 SDK reference
 * (mm_drv/bl808_h264.c and mm_hal/bl_venc.c), restricted to:
 *   - stream 0 only, SW (manual) frame mode, baseline profile
 *   - 800x480, CBR 1 Mbps, 10 fps, GOP 30
 *   - rate-control values precomputed from H264 bitrate generator
 * Completion is polled (VDO_INT FRM_DONE), no IRQ is requested.
 *
 * DMA buffers are allocated on the first open() (and the encoder configured
 * against them) and released on the last close(), so the memory is only held
 * while a user is encoding.
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/bits.h>
#include <linux/bitops.h>
#include <linux/types.h>
#include <uapi/linux/bflb_h264.h>

#include "bflb_h264_regs.h"

#define H264_REG_BASE_PHYS	0x30022000U
#define CLKRST_BASE_PHYS	0x30007000U
#define CLKRST_CODEC_CLK	0x0C	/* reg_h264_clk_sel [10:9], div [14:12] */
#define CLKRST_SW_RST_CODEC	0x4C	/* swrst_h264 bit 2 */
#define CLKRST_H264_SRC_SEL	2	/* 320 MHz class, as in bl_venc_init() */
#define SWRST_H264_BIT		BIT(2)

#define H264_NUM_BS_BYTES_MAX	BFLB_H264_BS_SIZE
#define H264_FRM_TIMEOUT_MS	3000

/* Fixed encoder configuration, derived from bl_venc.c for 800x480 CBR 1 Mbps */
#define H264_LSIZE		375	/* 25 * 15 32x32 blocks, luma */
#define H264_UVSIZE		104	/* 13 * 8 32x32 blocks, per chroma plane */
#define H264_LUVSIZE		583	/* lsize + 2 * uvsize */
#define H264_XSIZE32		25
#define H264_UVXSIZE32		13
#define H264_MB_LINES		29	/* 480/16 - 1 */
#define H264_Y_FRM_BYTES	(BFLB_H264_WIDTH * BFLB_H264_HEIGHT)
#define H264_C_FRM_BYTES	(H264_Y_FRM_BYTES / 2)
#define H264_REF_Y_SIZE	(H264_LSIZE << 10)	/* 384000 */
#define H264_REF_UV_SIZE	(H264_UVSIZE << 10)	/* 106496 */
#define H264_TGT_I_QP		25
#define H264_TGT_P_QP		25
#define H264_NUM_IMB_BITS	432
#define H264_NUM_PMB_BITS	54
#define H264_IFRAME_MIN_QP	19
#define H264_IFRAME_MAX_QP	51
#define H264_GOP_SIZE		30
#define H264_VUI_TIME_SCALE	20000	/* 2 * 10 fps * 1000 / 1 */
#define H264_VUI_NUM_UNITS	1000
#define H264_PROFILE_BASELINE	0

#define CODEC_SW_MODE_MANUAL	2	/* VDO_CFG_CTRL_MODE: H264_CTRL_MODE_MANUAL */
#define VDO_INT_FRM_DONE	BIT(0)	/* VDO_FRM_DONE_INT, pos 0 */

struct bflb_h264 {
	struct device *dev;
	struct miscdevice misc;
	void __iomem *regs;
	void __iomem *clkrst;
	void *buf_cpu;
	dma_addr_t buf_dma;
	struct mutex lock;
	int users;		/* open file count, guarded by lock */
	bool ready;
};

static inline void hw_set(struct bflb_h264 *h, struct bflb_h264_field f, u32 val)
{
	void __iomem *r = h->regs + f.off;
	u32 mask = ((1U << f.len) - 1U) << f.pos;
	u32 v = readl(r);

	v = (v & ~mask) | ((val << f.pos) & mask);
	writel(v, r);
}

static inline u32 hw_get(struct bflb_h264 *h, struct bflb_h264_field f)
{
	return (readl(h->regs + f.off) >> f.pos) & ((1U << f.len) - 1U);
}

static inline void hw_wr(struct bflb_h264 *h, u32 off, u32 val)
{
	writel(val, h->regs + off);
}

static inline u32 hw_rd(struct bflb_h264 *h, u32 off)
{
	return readl(h->regs + off);
}

/* Set sequence/picture level config common to all frames. */
static void h264_hw_config(struct bflb_h264 *h)
{
	u32 src_y = (u32)h->buf_dma + BFLB_H264_IN_Y_OFFSET;
	u32 src_uv = (u32)h->buf_dma + BFLB_H264_IN_UV_OFFSET;
	u32 ref0 = (u32)h->buf_dma + BFLB_H264_REF0_OFFSET;
	u32 ref1 = (u32)h->buf_dma + BFLB_H264_REF1_OFFSET;
	u32 ext = (u32)h->buf_dma + BFLB_H264_EXT_OFFSET;
	u32 bs = (u32)h->buf_dma + BFLB_H264_BS_OFFSET;

	/* H264_Init(): clocks on, MBY index, auto mode, duo bitstream */
	hw_set(h, F_CFG_CORE_CLK_EN, 1);
	hw_set(h, F_CFG_MEM_CLK_EN, 1);
	hw_set(h, F_CFG_ENC_CTRL_MBY_IDX, 1);
	hw_set(h, F_CFG_CTRL_MODE, 0);
	hw_set(h, F_CFG_FRAME_START, 0);
	hw_set(h, F_CFG_ENC_SEQ_EN, 0);
	hw_set(h, F_CFG_DUO_BS_EN, 1);
	hw_set(h, F_CFG_CREF_EN, 0);

	/* H264_SetDefaultCoreCfg() */
	hw_set(h, F_ENC_EN, 0);
	hw_set(h, F_VUI_ASPECT_INFO, 0);
	hw_set(h, F_VUI_FIXED_F_RATE, 0);
	hw_set(h, F_VUI_TIMING_INFO, 1);
	hw_set(h, F_IDR_ENABLE, 0);
	hw_set(h, F_CQP_OFFSET, 0);
	hw_set(h, F_NUM_SLICES, 0);
	hw_set(h, F_ALPHA_OFF, 0);
	hw_set(h, F_BETA_OFF, 0);
	hw_set(h, F_LEVEL_IDC, 41);
	hw_set(h, F_LUMA8X8_COST, 4);
	hw_set(h, F_LUMA16X16_COST, 5);
	hw_set(h, F_CHROMA8X8_COST, 3);
	hw_set(h, F_FRAME0, 0);
	hw_set(h, F_NAL_ALIGN, 0);
	hw_set(h, F_CONS_IPRED, 0);
	hw_set(h, F_INTERLACE_MODE, 0);
	hw_set(h, F_PFRAME_MAX_QP, 51);
	hw_set(h, F_RESET_I_STATE, 1);
	hw_set(h, F_IFRAME_MAX_QP, 51);
	hw_set(h, F_VUI_ASPECT_IDC, 255);
	hw_set(h, F_VUI_ASPECT_WIDTH, 8);
	hw_set(h, F_VUI_ASPECT_HEIGHT, 9);

	/* H264_EnableSPSOnEachGOP(ENABLE) */
	hw_set(h, F_IDR_ENABLE, 1);

	/* H264_SetResolution(800, 480): 480 is multiple of 16, no padding */
	hw_set(h, F_CFG_FRAME_WIDTH, BFLB_H264_WIDTH);
	hw_set(h, F_CFG_FRAME_HEIGHT, BFLB_H264_HEIGHT);
	hw_set(h, F_Y_LINE_PAD, 0);

	/* H264_SetRateCtrlCfg() */
	hw_set(h, F_TARGET_I_QP, H264_TGT_I_QP);
	hw_set(h, F_TARGET_P_QP, H264_TGT_P_QP);
	hw_set(h, F_NUM_IMB_BITS, H264_NUM_IMB_BITS);
	hw_set(h, F_NUM_PMB_BITS, H264_NUM_PMB_BITS);
	hw_set(h, F_IFRAME_MIN_QP, H264_IFRAME_MIN_QP);
	hw_set(h, F_IFRAME_MAX_QP, H264_IFRAME_MAX_QP);

	/* H264_SetCoreSizeCfg() */
	hw_set(h, F_IMG_WIDTH, BFLB_H264_WIDTH);
	hw_set(h, F_IMG_HEIGHT, BFLB_H264_HEIGHT);
	hw_set(h, F_MB_LINES, H264_MB_LINES);
	hw_set(h, F_FRAME1, H264_LUVSIZE);
	hw_set(h, F_EXT_DATA, H264_LUVSIZE * 2);
	hw_set(h, F_EXT_MEM_CONFIG0, H264_XSIZE32);
	hw_set(h, F_EXT_MEM_CONFIG1, H264_UVXSIZE32);
	hw_set(h, F_EXT_MEM_CONFIG2, H264_LSIZE);
	hw_set(h, F_EXT_MEM_CONFIG3, H264_UVSIZE);

	/* H264_SetGOPSize(), H264_EnableDeblock(ENABLE) */
	hw_set(h, F_NUM_PFRAMES, H264_GOP_SIZE - 1);
	hw_set(h, F_DIS_FILTER, 0);

	/* do_set_vui_timing_info() */
	hw_set(h, F_VUI_TIME_SCALE_L, H264_VUI_TIME_SCALE & 0xffff);
	hw_set(h, F_VUI_TIME_SCALE_H, (H264_VUI_TIME_SCALE >> 16) & 0xffff);
	hw_set(h, F_VUI_NUM_U_TICK_L, H264_VUI_NUM_UNITS & 0xffff);
	hw_set(h, F_VUI_NUM_U_TICK_H, (H264_VUI_NUM_UNITS >> 16) & 0xffff);

	/* H264_SetProfile(BASELINE) */
	hw_set(h, F_PROFILE_IDC, H264_PROFILE_BASELINE);
	hw_set(h, F_CFG_NAL_MP_MODE, H264_PROFILE_BASELINE);

	/* Prefetch off (no prefetch buffer allocated) */
	hw_set(h, F_CFG_PFCH_EN, 0);

	/* bl_venc_set_h264_input_buffer(): NV12 source, 480 rows */
	hw_wr(h, R_H264_FRAME_BASE_ADDR_Y, src_y);
	hw_wr(h, R_H264_FRAME_BASE_ADDR_UV, src_uv);
	hw_set(h, F_CFG_Y_SRC_BF_HEIGHT, BFLB_H264_HEIGHT);
	hw_set(h, F_CFG_C_SRC_BF_HEIGHT, BFLB_H264_HEIGHT >> 1);
	hw_wr(h, R_H264_Y_SRCBF_SIZE, 0);
	hw_wr(h, R_H264_UV_SRCBF_SIZE, 0);
	hw_wr(h, R_SRC_CTRL, 0);
	hw_wr(h, R_H264_Y_FRAME_MEM_SIZE, H264_Y_FRM_BYTES);
	hw_wr(h, R_H264_UV_FRAME_MEM_SIZE, H264_C_FRM_BYTES);

	/* bl_venc_set_h264_internal_buffer(): two reference frames + EXT_DATA */
	hw_wr(h, R_H264_REFY0_BASE_ADDR, ref0);
	hw_wr(h, R_H264_REFU0_BASE_ADDR, ref0 + H264_REF_Y_SIZE);
	hw_wr(h, R_H264_REFV0_BASE_ADDR, ref0 + H264_REF_Y_SIZE + H264_REF_UV_SIZE);
	hw_wr(h, R_H264_REFY1_BASE_ADDR, ref1);
	hw_wr(h, R_H264_REFU1_BASE_ADDR, ref1 + H264_REF_Y_SIZE);
	hw_wr(h, R_H264_REFV1_BASE_ADDR, ref1 + H264_REF_Y_SIZE + H264_REF_UV_SIZE);
	hw_wr(h, R_H264_EXT_BASE_ADDR, ext);

	/* Bitstream buffer; threshold ratio 0 as in bl_venc.c */
	hw_wr(h, R_H264_BS_BASE_ADDR, bs);
	hw_wr(h, R_H264_BS_SIZE, BFLB_H264_BS_SIZE);
	hw_wr(h, R_H264_BS_FULL_THR, 0);
}

static int h264_wait_frame_done(struct bflb_h264 *h, u32 *int_status)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(H264_FRM_TIMEOUT_MS);
	u32 st;

	do {
		st = hw_rd(h, R_INT);
		if (st & VDO_INT_FRM_DONE)
			break;
		usleep_range(200, 400);
	} while (time_before(jiffies, timeout));

	*int_status = st;
	return (st & VDO_INT_FRM_DONE) ? 0 : -ETIMEDOUT;
}

/* Encode one frame from the NV12 input region. Returns 0 on success. */
static int h264_encode_one(struct bflb_h264 *h, struct bflb_h264_encode *req)
{
	u32 int_st = 0;
	u32 byte_cnt;
	int ret;

	if (req->width != BFLB_H264_WIDTH || req->height != BFLB_H264_HEIGHT)
		return -EINVAL;

	/* Stop any stale encode and clear pending status */
	hw_wr(h, R_INT_CLR, 0xffffffffU);

	/* Manual (SW) frame mode, new bitstream session, src line reset */
	hw_set(h, F_CFG_CTRL_MODE, CODEC_SW_MODE_MANUAL);
	hw_set(h, F_CFG_BS_STATUS_INIT, 1);
	hw_set(h, F_CFG_SRC_LINE_CLR, 1);

	/*
	 * Force an I frame: restart the GOP position counter (CORE_REG16.FRAME0)
	 * so this frame is coded as IDR. The caller checks frame_type in the reply.
	 */
	if (req->flags & BFLB_H264_FLAG_FORCE_IDR)
		hw_set(h, F_FRAME0, 0);

	/* CORE_REG0.ENC_EN=1 and FRAME_START pulse (H264_StartEnc, SW mode) */
	hw_set(h, F_ENC_EN, 1);
	hw_set(h, F_CFG_FRAME_START, 0);
	hw_set(h, F_CFG_FRAME_START, 1);

	ret = h264_wait_frame_done(h, &int_st);

	hw_set(h, F_CFG_BS_STATUS_INIT, 0);
	hw_set(h, F_CFG_SRC_LINE_CLR, 0);
	hw_set(h, F_CFG_FRAME_START, 0);
	hw_wr(h, R_INT_CLR, int_st);

	if (ret) {
		dev_err(h->dev, "frame done timeout (int=0x%08x, ctrl=0x%08x)\n",
			int_st, hw_rd(h, R_H264_ENCODER_CTRL));
		return ret;
	}

	byte_cnt = hw_rd(h, R_FRAME_BYTECOUNT);
	if (!byte_cnt || byte_cnt > H264_NUM_BS_BYTES_MAX) {
		dev_err(h->dev, "bad frame size %u\n", byte_cnt);
		return -EIO;
	}

	req->frame_type = hw_get(h, F_PFRAME) ? BFLB_H264_FRAME_P : BFLB_H264_FRAME_I;
	req->bs_offset = BFLB_H264_BS_OFFSET;
	req->bs_len = byte_cnt;

	dma_sync_single_for_cpu(h->dev, h->buf_dma + BFLB_H264_BS_OFFSET,
				byte_cnt, DMA_FROM_DEVICE);
	return 0;
}

static int bflb_h264_open(struct inode *inode, struct file *file)
{
	struct bflb_h264 *h = container_of(file->private_data, struct bflb_h264, misc);
	int ret = 0;

	mutex_lock(&h->lock);
	if (!h->users) {
		h->buf_cpu = dma_alloc_coherent(h->dev, BFLB_H264_BUF_SIZE,
						&h->buf_dma, GFP_KERNEL);
		if (!h->buf_cpu) {
			ret = -ENOMEM;
			goto out;
		}
		dev_dbg(h->dev, "h264 buffers: %u KB @0x%08x\n",
			BFLB_H264_BUF_SIZE / 1024, (u32)h->buf_dma);
		h264_hw_config(h);
	}
	h->users++;
out:
	mutex_unlock(&h->lock);
	return ret;
}

static int bflb_h264_release(struct inode *inode, struct file *file)
{
	struct bflb_h264 *h = container_of(file->private_data, struct bflb_h264, misc);

	mutex_lock(&h->lock);
	if (h->users && --h->users == 0) {
		dma_free_coherent(h->dev, BFLB_H264_BUF_SIZE, h->buf_cpu, h->buf_dma);
		h->buf_cpu = NULL;
	}
	mutex_unlock(&h->lock);
	return 0;
}

static long bflb_h264_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct bflb_h264 *h = container_of(file->private_data, struct bflb_h264, misc);
	struct bflb_h264_encode req;
	int ret;

	if (cmd != BFLB_H264_IOC_ENCODE)
		return -ENOTTY;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	mutex_lock(&h->lock);
	if (!h->users)
		ret = -ENODEV;
	else
		ret = h264_encode_one(h, &req);
	mutex_unlock(&h->lock);
	if (ret)
		return ret;

	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

static int bflb_h264_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct bflb_h264 *h = container_of(file->private_data, struct bflb_h264, misc);
	size_t size = vma->vm_end - vma->vm_start;

	if (size > BFLB_H264_BUF_SIZE)
		return -EINVAL;
	if (!h->buf_cpu)
		return -ENODEV;
	return dma_mmap_coherent(h->dev, vma, h->buf_cpu, h->buf_dma, size);
}

static const struct file_operations bflb_h264_fops = {
	.owner = THIS_MODULE,
	.open = bflb_h264_open,
	.release = bflb_h264_release,
	.unlocked_ioctl = bflb_h264_ioctl,
	.mmap = bflb_h264_mmap,
	.llseek = noop_llseek,
};

static int bflb_h264_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct bflb_h264 *h;
	struct resource *res;
	u32 v;
	int ret;

	h = devm_kzalloc(dev, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;

	h->dev = dev;
	mutex_init(&h->lock);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	h->regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(h->regs))
		return PTR_ERR(h->regs);

	h->clkrst = devm_ioremap(dev, CLKRST_BASE_PHYS, 0x100);
	if (!h->clkrst)
		return -ENOMEM;

	/* Select H.264 clock source (CLKRST codec_clk), keep divider enable */
	v = readl(h->clkrst + CLKRST_CODEC_CLK);
	dev_info(dev, "codec_clk before=0x%08x\n", v);
	v &= ~(GENMASK(10, 9) | GENMASK(14, 12));
	v |= (CLKRST_H264_SRC_SEL << 9);
	writel(v, h->clkrst + CLKRST_CODEC_CLK);
	dev_info(dev, "codec_clk after=0x%08x\n", readl(h->clkrst + CLKRST_CODEC_CLK));

	/* Pulse H.264 block reset */
	v = readl(h->clkrst + CLKRST_SW_RST_CODEC);
	writel(v | SWRST_H264_BIT, h->clkrst + CLKRST_SW_RST_CODEC);
	udelay(1000);
	writel(v & ~SWRST_H264_BIT, h->clkrst + CLKRST_SW_RST_CODEC);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/* DMA buffers and register config are done on first open() */

	h->misc.minor = MISC_DYNAMIC_MINOR;
	h->misc.name = "bflb_h264";
	h->misc.fops = &bflb_h264_fops;
	h->misc.parent = dev;
	ret = misc_register(&h->misc);
	if (ret)
		return ret;

	h->ready = true;
	platform_set_drvdata(pdev, h);
	dev_info(dev, "BL808 hardware H.264 encoder ready, /dev/bflb_h264 (buffers on open)\n");
	return 0;
}

static int bflb_h264_remove(struct platform_device *pdev)
{
	struct bflb_h264 *h = platform_get_drvdata(pdev);

	misc_deregister(&h->misc);
	if (h->buf_cpu)
		dma_free_coherent(h->dev, BFLB_H264_BUF_SIZE, h->buf_cpu, h->buf_dma);
	return 0;
}

static const struct of_device_id bflb_h264_of_match[] = {
	{ .compatible = "bflb,bl808-h264" },
	{ }
};
MODULE_DEVICE_TABLE(of, bflb_h264_of_match);

static struct platform_driver bflb_h264_driver = {
	.probe = bflb_h264_probe,
	.remove = bflb_h264_remove,
	.driver = {
		.name = "bflb-h264",
		.of_match_table = bflb_h264_of_match,
	},
};
module_platform_driver(bflb_h264_driver);

MODULE_DESCRIPTION("Bouffalo Lab BL808 hardware H.264 encoder");
MODULE_LICENSE("GPL");
