// SPDX-License-Identifier: GPL-2.0
/*
 * Bouffalo Lab BL808 hardware H.264 encoder driver (VIDEO block @0x30022000)
 *
 * /dev/bflb_h264 — configurable resolution (max 1280×720 NV12).
 * Register sequence follows mm_drv/bl808_h264.c and mm_hal/bl_venc.c.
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
#define CLKRST_CODEC_CLK	0x0C
#define CLKRST_SW_RST_CODEC	0x4C
#define CLKRST_H264_SRC_SEL	2
#define SWRST_H264_BIT		BIT(2)

#define H264_FRM_TIMEOUT_MS	3000
#define H264_GOP_SIZE		30
#define H264_VUI_NUM_UNITS	1000
#define H264_PROFILE_BASELINE	0
#define H264_IP_RATIO		8
#define H264_BITRATE		1500000	/* ~1.5 Mbps CBR for 720p@10fps */
#define H264_FPS_NUM		10
#define H264_FPS_DEN		1

#define CODEC_SW_MODE_MANUAL	2
#define VDO_INT_FRM_DONE	BIT(0)

struct h264_size_cfg {
	u32 width;
	u32 height;
	u32 y_bytes;
	u32 c_bytes;
	u32 lsize;
	u32 uvsize;
	u32 luvsize;
	u32 xsize32;
	u32 uvxsize32;
	u32 mb_lines;
	u32 ref_y;
	u32 ref_uv;
	u32 num_imb_bits;
	u32 num_pmb_bits;
	u32 tgt_i_qp;
	u32 tgt_p_qp;
	u32 vui_time_scale;
};

struct bflb_h264 {
	struct device *dev;
	struct miscdevice misc;
	void __iomem *regs;
	void __iomem *clkrst;
	/* Userspace-visible: NV12 input + bitstream */
	void *usr_cpu;
	dma_addr_t usr_dma;
	/* Kernel-private reference frames + EXT */
	void *ref0_cpu;
	dma_addr_t ref0_dma;
	void *ref1_cpu;
	dma_addr_t ref1_dma;
	void *ext_cpu;
	dma_addr_t ext_dma;
	size_t ref_slot_size;
	size_t ext_size;
	struct mutex lock;
	int users;
	bool ready;
	struct h264_size_cfg cfg;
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

static int h264_calc_size(struct h264_size_cfg *c, u32 width, u32 height)
{
	u32 xsize, ysize, xsize32, ysize32, uvx, uvy;
	u32 num_mbs, num_pframes;
	u32 vui_scale;
	u32 denom, mum_bits;

	if (width < 16 || height < 16 ||
	    width > BFLB_H264_MAX_WIDTH || height > BFLB_H264_MAX_HEIGHT ||
	    (width & 15) || (height & 15))
		return -EINVAL;

	xsize = width;
	ysize = height;

	xsize32 = (xsize >> 5) + ((xsize & 0x1f) ? 1 : 0);
	ysize32 = (ysize >> 5) + ((ysize & 0x1f) ? 1 : 0);
	c->lsize = xsize32 * ysize32;
	c->xsize32 = xsize32;

	uvx = xsize >> 1;
	uvy = ysize >> 1;
	c->uvxsize32 = (uvx >> 5) + ((uvx & 0x1f) ? 1 : 0);
	uvy = (uvy >> 5) + ((uvy & 0x1f) ? 1 : 0);
	c->uvsize = c->uvxsize32 * uvy;
	c->luvsize = c->lsize + 2 * c->uvsize;

	c->width = width;
	c->height = height;
	c->y_bytes = width * height;
	c->c_bytes = c->y_bytes / 2;
	c->mb_lines = (height / 16) - 1;
	c->ref_y = c->lsize << 10;
	c->ref_uv = c->uvsize << 10;

	/*
	 * Integer CBR (bl_venc generate_h264_bitrate_cfg), no soft-float:
	 * mum = bitrate / (mbs * (ip_ratio*iframe_rate + pframe_rate))
	 * with iframe_rate = fps/gop, pframe_rate = (gop-1)*fps/gop
	 * => denom = mbs * fps * (ip_ratio + gop - 1) / gop
	 */
	num_mbs = (width / 16) * (height / 16);
	num_pframes = H264_GOP_SIZE - 1;
	denom = num_mbs * H264_FPS_NUM * (H264_IP_RATIO + num_pframes);
	denom = (denom + H264_GOP_SIZE / 2) / H264_GOP_SIZE;
	if (!denom)
		denom = 1;
	mum_bits = (H264_BITRATE + denom / 2) / denom;
	if (mum_bits < 1)
		mum_bits = 1;
	c->num_pmb_bits = mum_bits;
	c->num_imb_bits = mum_bits * H264_IP_RATIO;
	c->tgt_i_qp = 25;
	c->tgt_p_qp = 25;

	vui_scale = 2U * H264_FPS_NUM * H264_VUI_NUM_UNITS / H264_FPS_DEN;
	c->vui_time_scale = vui_scale;
	return 0;
}

static void h264_free_bufs(struct bflb_h264 *h)
{
	if (h->usr_cpu) {
		dma_free_coherent(h->dev, BFLB_H264_BUF_SIZE, h->usr_cpu, h->usr_dma);
		h->usr_cpu = NULL;
	}
	if (h->ref0_cpu) {
		dma_free_coherent(h->dev, h->ref_slot_size, h->ref0_cpu, h->ref0_dma);
		h->ref0_cpu = NULL;
	}
	if (h->ref1_cpu) {
		dma_free_coherent(h->dev, h->ref_slot_size, h->ref1_cpu, h->ref1_dma);
		h->ref1_cpu = NULL;
	}
	if (h->ext_cpu) {
		dma_free_coherent(h->dev, h->ext_size, h->ext_cpu, h->ext_dma);
		h->ext_cpu = NULL;
	}
	h->ref_slot_size = 0;
	h->ext_size = 0;
}

static int h264_alloc_refs(struct bflb_h264 *h)
{
	struct h264_size_cfg maxcfg;
	size_t ref_sz, ext_sz;

	if (h->ref0_cpu)
		return 0;

	if (h264_calc_size(&maxcfg, BFLB_H264_MAX_WIDTH, BFLB_H264_MAX_HEIGHT))
		return -EINVAL;
	ref_sz = PAGE_ALIGN((size_t)maxcfg.luvsize << 10);
	ext_sz = PAGE_ALIGN((size_t)(BFLB_H264_MAX_WIDTH >> 4) << 6);
	if (ext_sz < PAGE_SIZE)
		ext_sz = PAGE_SIZE;

	h->ref0_cpu = dma_alloc_coherent(h->dev, ref_sz, &h->ref0_dma, GFP_KERNEL);
	if (!h->ref0_cpu) {
		dev_err(h->dev, "ref0 dma_alloc(%zu) failed\n", ref_sz);
		return -ENOMEM;
	}
	h->ref1_cpu = dma_alloc_coherent(h->dev, ref_sz, &h->ref1_dma, GFP_KERNEL);
	if (!h->ref1_cpu) {
		dev_err(h->dev, "ref1 dma_alloc(%zu) failed\n", ref_sz);
		dma_free_coherent(h->dev, ref_sz, h->ref0_cpu, h->ref0_dma);
		h->ref0_cpu = NULL;
		return -ENOMEM;
	}
	h->ext_cpu = dma_alloc_coherent(h->dev, ext_sz, &h->ext_dma, GFP_KERNEL);
	if (!h->ext_cpu) {
		dev_err(h->dev, "ext dma_alloc(%zu) failed\n", ext_sz);
		dma_free_coherent(h->dev, ref_sz, h->ref1_cpu, h->ref1_dma);
		dma_free_coherent(h->dev, ref_sz, h->ref0_cpu, h->ref0_dma);
		h->ref0_cpu = h->ref1_cpu = NULL;
		return -ENOMEM;
	}
	h->ref_slot_size = ref_sz;
	h->ext_size = ext_sz;
	dev_info(h->dev, "h264 refs ready: slot=%zuKB x2 + ext=%zuKB\n",
		 ref_sz / 1024, ext_sz / 1024);
	return 0;
}

static int h264_alloc_usr(struct bflb_h264 *h)
{
	if (h->usr_cpu)
		return 0;
	h->usr_cpu = dma_alloc_coherent(h->dev, BFLB_H264_BUF_SIZE, &h->usr_dma, GFP_KERNEL);
	if (!h->usr_cpu) {
		dev_err(h->dev, "usr dma_alloc(%u) failed\n", BFLB_H264_BUF_SIZE);
		return -ENOMEM;
	}
	memset(h->usr_cpu, 0, BFLB_H264_BUF_SIZE);
	return 0;
}

static void h264_hw_config(struct bflb_h264 *h)
{
	struct h264_size_cfg *c = &h->cfg;
	u32 src_y = (u32)h->usr_dma + BFLB_H264_IN_Y_OFFSET;
	u32 src_uv = (u32)h->usr_dma + c->y_bytes;
	u32 ref0 = (u32)h->ref0_dma;
	u32 ref1 = (u32)h->ref1_dma;
	u32 ext = (u32)h->ext_dma;
	u32 bs = (u32)h->usr_dma + BFLB_H264_BS_OFFSET;

	hw_set(h, F_CFG_CORE_CLK_EN, 1);
	hw_set(h, F_CFG_MEM_CLK_EN, 1);
	hw_set(h, F_CFG_ENC_CTRL_MBY_IDX, 1);
	hw_set(h, F_CFG_CTRL_MODE, 0);
	hw_set(h, F_CFG_FRAME_START, 0);
	hw_set(h, F_CFG_ENC_SEQ_EN, 0);
	hw_set(h, F_CFG_DUO_BS_EN, 1);
	hw_set(h, F_CFG_CREF_EN, 0);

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

	hw_set(h, F_IDR_ENABLE, 1);

	hw_set(h, F_CFG_FRAME_WIDTH, c->width);
	hw_set(h, F_CFG_FRAME_HEIGHT, c->height);
	hw_set(h, F_Y_LINE_PAD, 0);

	hw_set(h, F_TARGET_I_QP, c->tgt_i_qp);
	hw_set(h, F_TARGET_P_QP, c->tgt_p_qp);
	hw_set(h, F_NUM_IMB_BITS, c->num_imb_bits);
	hw_set(h, F_NUM_PMB_BITS, c->num_pmb_bits);
	hw_set(h, F_IFRAME_MIN_QP, 19);
	hw_set(h, F_IFRAME_MAX_QP, 51);

	hw_set(h, F_IMG_WIDTH, c->width);
	hw_set(h, F_IMG_HEIGHT, c->height);
	hw_set(h, F_MB_LINES, c->mb_lines);
	hw_set(h, F_FRAME1, c->luvsize);
	hw_set(h, F_EXT_DATA, c->luvsize * 2);
	hw_set(h, F_EXT_MEM_CONFIG0, c->xsize32);
	hw_set(h, F_EXT_MEM_CONFIG1, c->uvxsize32);
	hw_set(h, F_EXT_MEM_CONFIG2, c->lsize);
	hw_set(h, F_EXT_MEM_CONFIG3, c->uvsize);

	hw_set(h, F_NUM_PFRAMES, H264_GOP_SIZE - 1);
	hw_set(h, F_DIS_FILTER, 0);

	hw_set(h, F_VUI_TIME_SCALE_L, c->vui_time_scale & 0xffff);
	hw_set(h, F_VUI_TIME_SCALE_H, (c->vui_time_scale >> 16) & 0xffff);
	hw_set(h, F_VUI_NUM_U_TICK_L, H264_VUI_NUM_UNITS & 0xffff);
	hw_set(h, F_VUI_NUM_U_TICK_H, (H264_VUI_NUM_UNITS >> 16) & 0xffff);

	hw_set(h, F_PROFILE_IDC, H264_PROFILE_BASELINE);
	hw_set(h, F_CFG_NAL_MP_MODE, H264_PROFILE_BASELINE);
	hw_set(h, F_CFG_PFCH_EN, 0);

	hw_wr(h, R_H264_FRAME_BASE_ADDR_Y, src_y);
	hw_wr(h, R_H264_FRAME_BASE_ADDR_UV, src_uv);
	hw_set(h, F_CFG_Y_SRC_BF_HEIGHT, c->height);
	hw_set(h, F_CFG_C_SRC_BF_HEIGHT, c->height >> 1);
	hw_wr(h, R_H264_Y_SRCBF_SIZE, 0);
	hw_wr(h, R_H264_UV_SRCBF_SIZE, 0);
	hw_wr(h, R_SRC_CTRL, 0);
	hw_wr(h, R_H264_Y_FRAME_MEM_SIZE, c->y_bytes);
	hw_wr(h, R_H264_UV_FRAME_MEM_SIZE, c->c_bytes);

	hw_wr(h, R_H264_REFY0_BASE_ADDR, ref0);
	hw_wr(h, R_H264_REFU0_BASE_ADDR, ref0 + c->ref_y);
	hw_wr(h, R_H264_REFV0_BASE_ADDR, ref0 + c->ref_y + c->ref_uv);
	hw_wr(h, R_H264_REFY1_BASE_ADDR, ref1);
	hw_wr(h, R_H264_REFU1_BASE_ADDR, ref1 + c->ref_y);
	hw_wr(h, R_H264_REFV1_BASE_ADDR, ref1 + c->ref_y + c->ref_uv);
	hw_wr(h, R_H264_EXT_BASE_ADDR, ext);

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

static int h264_encode_one(struct bflb_h264 *h, struct bflb_h264_encode *req)
{
	u32 int_st = 0;
	u32 byte_cnt;
	int ret;

	if (req->width != h->cfg.width || req->height != h->cfg.height) {
		ret = h264_calc_size(&h->cfg, req->width, req->height);
		if (ret)
			return ret;
		h264_hw_config(h);
		dev_info(h->dev, "reconfigured %ux%u (lsize=%u uvsize=%u imb=%u pmb=%u)\n",
			 h->cfg.width, h->cfg.height, h->cfg.lsize, h->cfg.uvsize,
			 h->cfg.num_imb_bits, h->cfg.num_pmb_bits);
	}

	hw_wr(h, R_INT_CLR, 0xffffffffU);

	hw_set(h, F_CFG_CTRL_MODE, CODEC_SW_MODE_MANUAL);
	hw_set(h, F_CFG_BS_STATUS_INIT, 1);
	hw_set(h, F_CFG_SRC_LINE_CLR, 1);

	if (req->flags & BFLB_H264_FLAG_FORCE_IDR)
		hw_set(h, F_FRAME0, 0);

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
	if (!byte_cnt || byte_cnt > BFLB_H264_BS_SIZE) {
		dev_err(h->dev, "bad frame size %u\n", byte_cnt);
		return -EIO;
	}

	req->frame_type = hw_get(h, F_PFRAME) ? BFLB_H264_FRAME_P : BFLB_H264_FRAME_I;
	req->bs_offset = BFLB_H264_BS_OFFSET;
	req->bs_len = byte_cnt;

	dma_sync_single_for_cpu(h->dev, h->usr_dma + BFLB_H264_BS_OFFSET,
				byte_cnt, DMA_FROM_DEVICE);
	return 0;
}

static int bflb_h264_open(struct inode *inode, struct file *file)
{
	struct bflb_h264 *h = container_of(file->private_data, struct bflb_h264, misc);
	int ret = 0;

	mutex_lock(&h->lock);
	if (!h->users) {
		ret = h264_calc_size(&h->cfg, BFLB_H264_WIDTH, BFLB_H264_HEIGHT);
		if (ret)
			goto out;
		/* Refs are preferably allocated at probe; fall back here. */
		ret = h264_alloc_refs(h);
		if (ret)
			goto out;
		ret = h264_alloc_usr(h);
		if (ret)
			goto out;
		dev_dbg(h->dev, "h264 usr=%uKB@0x%08x (%ux%u)\n",
			 BFLB_H264_BUF_SIZE / 1024, (u32)h->usr_dma,
			 h->cfg.width, h->cfg.height);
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
	if (h->users)
		h->users--;
	/* Keep usr + refs for the lifetime of the driver (probe-owned).
	 * Freeing 1.6MB coherent on close then reallocating on next open
	 * fails under buddy fragmentation on this 35MB DMA32 heap. */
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
	if (!h->usr_cpu)
		return -ENODEV;
	return dma_mmap_coherent(h->dev, vma, h->usr_cpu, h->usr_dma, size);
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

	v = readl(h->clkrst + CLKRST_CODEC_CLK);
	dev_info(dev, "codec_clk before=0x%08x\n", v);
	v &= ~(GENMASK(10, 9) | GENMASK(14, 12));
	v |= (CLKRST_H264_SRC_SEL << 9);
	writel(v, h->clkrst + CLKRST_CODEC_CLK);
	dev_info(dev, "codec_clk after=0x%08x\n", readl(h->clkrst + CLKRST_CODEC_CLK));

	v = readl(h->clkrst + CLKRST_SW_RST_CODEC);
	writel(v | SWRST_H264_BIT, h->clkrst + CLKRST_SW_RST_CODEC);
	udelay(1000);
	writel(v & ~SWRST_H264_BIT, h->clkrst + CLKRST_SW_RST_CODEC);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	h->misc.minor = MISC_DYNAMIC_MINOR;
	h->misc.name = "bflb_h264";
	h->misc.fops = &bflb_h264_fops;
	h->misc.parent = dev;
	ret = misc_register(&h->misc);
	if (ret)
		return ret;

	h->ready = true;
	platform_set_drvdata(pdev, h);

	/* Grab ref/EXT + usr IN/BS DMA early, before userspace fragments buddy. */
	if (h264_alloc_refs(h))
		dev_warn(dev, "early ref alloc failed; will retry on open\n");
	if (h264_alloc_usr(h))
		dev_warn(dev, "early usr alloc(%u) failed; will retry on open\n",
			 BFLB_H264_BUF_SIZE);
	else
		dev_info(dev, "h264 usr buffer %uKB reserved at probe\n",
			 BFLB_H264_BUF_SIZE / 1024);

	dev_info(dev, "BL808 H.264 encoder ready (/dev/bflb_h264, max %ux%u)\n",
		 BFLB_H264_MAX_WIDTH, BFLB_H264_MAX_HEIGHT);
	return 0;
}

static int bflb_h264_remove(struct platform_device *pdev)
{
	struct bflb_h264 *h = platform_get_drvdata(pdev);

	misc_deregister(&h->misc);
	h264_free_bufs(h);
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
