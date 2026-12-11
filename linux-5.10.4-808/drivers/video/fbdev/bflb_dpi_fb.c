// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bouffalo Lab BL808 MIPI-DPI (Standard RGB565) Framebuffer Driver
 *
 * Ported from M1s_BL808_SDK standard_dpi.c (LCD_DPI_STANDARD, RGB565)
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fb.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>

/* GLB register offsets (relative to GLB base 0x20000000) */
#define GLB_MIPI_PLL_CFG1_OFFSET	0x794
#define GLB_MIPIPLL_EVEN_DIV_RATIO_MSK	GENMASK(6, 0)
#define GLB_MIPIPLL_EVEN_DIV_EN		BIT(7)

#define GLB_GPIO_CFG0_OFFSET		0x8C4
#define GLB_GPIO_SMT			BIT(1)
#define GLB_GPIO_DRV_SHIFT		2
#define GLB_GPIO_DRV_MSK		GENMASK(3, 2)
#define GLB_GPIO_PU			BIT(4)
#define GLB_GPIO_PD			BIT(5)
#define GLB_GPIO_OE			BIT(6)
#define GLB_GPIO_FUNC_SEL_SHIFT		8
#define GLB_GPIO_FUNC_SEL_MSK		GENMASK(12, 8)
#define GLB_GPIO_O			BIT(24)
#define GLB_GPIO_MODE_MSK		GENMASK(31, 30)

#define BL808_GPIO_FUN_GPIO		11
#define BL808_GPIO_FUN_DPI		24
#define BL808_GPIO_MAX_PIN		45

/* DVP_TSRC1 register offsets (base 0x30012900) */
#define DTSRC_CONFIG_OFFSET		0x00
#define DTSRC_CR_ENABLE			BIT(0)
#define DTSRC_CR_AXI_EN			BIT(1)
#define DTSRC_CR_MODE_CEA_861		BIT(2)
#define DTSRC_CR_SNSR_EN		BIT(3)
#define DTSRC_CR_SNSR_HSYNC_INV		BIT(4)
#define DTSRC_CR_SNSR_VSYNC_INV		BIT(5)
#define DTSRC_CR_AXI_SWAP_MODE		BIT(7)
#define DTSRC_CR_AXI_SWAP_IDX_SEL_SHIFT	8
#define DTSRC_CR_AXI_SWAP_IDX_SEL_MSK	GENMASK(10, 8)
#define DTSRC_CR_AXI_SWAP_IDX_SWM	BIT(12)
#define DTSRC_CR_AXI_SWAP_IDX_SWV	BIT(13)
#define DTSRC_CR_AXI_DVP_DATA_MODE_SHIFT 16
#define DTSRC_CR_AXI_DVP_DATA_MODE_MSK	GENMASK(18, 16)
#define DTSRC_CR_AXI_B0_SEL_SHIFT	20
#define DTSRC_CR_AXI_B0_SEL_MSK		GENMASK(21, 20)
#define DTSRC_CR_AXI_B1_SEL_SHIFT	22
#define DTSRC_CR_AXI_B1_SEL_MSK		GENMASK(23, 22)
#define DTSRC_CR_AXI_B2_SEL_SHIFT	24
#define DTSRC_CR_AXI_B2_SEL_MSK		GENMASK(25, 24)

#define DTSRC_PIXEL_RGB565_16TO24BIT	2

#define DTSRC_FRAME_SIZE_H_OFFSET	0x04
#define DTSRC_FRAME_SIZE_V_OFFSET	0x08
#define DTSRC_AXI2DVP_SETTING_OFFSET	0x20
#define DTSRC_CR_AXI_XLEN_MSK		GENMASK(2, 0)
#define DTSRC_CR_AXI_420_MODE		BIT(8)
#define DTSRC_CR_AXI_420_UD_SEL		BIT(9)
#define DTSRC_BURST_INCR16		3

#define DTSRC_AXI2DVP_START_ADDR_BY	0x24
#define DTSRC_AXI2DVP_BURST_CNT		0x28
#define DTSRC_AXI2DVP_SWAP_ADDR_BY	0x30
#define DTSRC_AXI2DVP_PREFETCH		0x34
#define DTSRC_SNSR2DVP_WAIT_POS		0x38
#define DTSRC_AXI2DVP_START_ADDR_UV	0x40
#define DTSRC_AXI2DVP_SWAP_ADDR_UV	0x44

/* DSP2_MISC register offsets (base 0x30010000) */
#define DSP2_MISC_INT_CLR_OFFSET	0x20
#define DSP2_MISC_RG_DP_SEOF0_INT_CLR	BIT(13)

#define DSP2_MISC_INT_CTRL_OFFSET	0x24
#define DSP2_MISC_INT_ALL_MASK		0x1131111FU
#define DSP2_MISC_RG_DP_SEOF0_INT_SRC	BIT(22)
#define DSP2_MISC_RG_DP_SEOF0_INT_EDGE	BIT(23)
#define DSP2_MISC_RG_DP_SEOF0_INT_MASK	BIT(24)

#define DSP2_MISC_DISP_CONFIG_OFFSET	0x60
#define DSP2_MISC_RG_DISP_BT1120_EN	BIT(5)
#define DSP2_MISC_RG_DISP_DPI_EN	BIT(6)
#define DSP2_MISC_RG_DISP_HDMI_EN	BIT(7)
#define DSP2_MISC_RG_DISP_MUX_SEL_SHIFT	8
#define DSP2_MISC_RG_DISP_MUX_SEL_MSK	GENMASK(9, 8)
#define DSP2_MISC_RG_OSDDP_SEL_SHIFT	12
#define DSP2_MISC_RG_OSDDP_SEL_MSK	GENMASK(13, 12)

#define DSP2_MISC_DISP_TSRC_RGB_OUT	2
#define DSP2_MISC_DISP_OSD_RGB2YUV422	1

#define DSP2_MISC_DISP_DPI_CONFIG_OFFSET 0x64
#define DSP2_MISC_RG_DISP_CLKO_INV	BIT(31)	/* DCLK output inversion */

/* Default LCD_DPI_STANDARD (800x480 RGB565) parameters */
#define DEFAULT_WIDTH			800
#define DEFAULT_HEIGHT			480
#define DEFAULT_H_TOTAL			816
#define DEFAULT_H_BLANK			16	/* hsync 4 + hbp 8 + hfp 4 */
#define DEFAULT_V_TOTAL			512
#define DEFAULT_V_BLANK			32	/* vsync 4 + vbp 16 + vfp 12 */
#define DEFAULT_HSYNC_WIDTH		4
#define DEFAULT_HFP_WIDTH		4
#define DEFAULT_VSYNC_WIDTH		4
#define DEFAULT_VFP_WIDTH		12
#define DEFAULT_CLK_DIV			60	/* 1500MHz / 60 = 25MHz */

struct bflb_dpi_fb {
	struct device *dev;
	struct fb_info *info;
	void __iomem *tsrc_base;
	void __iomem *misc_base;
	void __iomem *glb_base;
	int irq;

	void *fb_virt;
	dma_addr_t fb_phys;
	size_t fb_size;
	bool use_reserved_mem;

	u32 width;
	u32 height;
	u32 h_total;
	u32 h_blank;
	u32 v_total;
	u32 v_blank;
	u32 hsync_w;
	u32 hfp_w;
	u32 vsync_w;
	u32 vfp_w;
	u32 clk_div;
	bool double_buffer;
	bool clko_inv;

	struct completion vsync_comp;
	u32 pseudo_palette[16];
};

static void bflb_dpi_gpio_set_func(struct bflb_dpi_fb *par, u32 pin, u32 func)
{
	void __iomem *reg;
	u32 val;

	if (!par->glb_base || pin > BL808_GPIO_MAX_PIN)
		return;

	reg = par->glb_base + GLB_GPIO_CFG0_OFFSET + (pin << 2);
	val = readl(reg);
	val &= ~(GLB_GPIO_PU | GLB_GPIO_PD | GLB_GPIO_OE | GLB_GPIO_DRV_MSK |
		 GLB_GPIO_FUNC_SEL_MSK | GLB_GPIO_MODE_MSK | BIT(0));
	val |= GLB_GPIO_SMT | (3U << GLB_GPIO_DRV_SHIFT) |
	       ((func << GLB_GPIO_FUNC_SEL_SHIFT) & GLB_GPIO_FUNC_SEL_MSK);
	writel(val, reg);
}

static void bflb_dpi_gpio_set_output(struct bflb_dpi_fb *par, u32 pin, bool high)
{
	void __iomem *reg;
	u32 val;

	if (!par->glb_base || pin > BL808_GPIO_MAX_PIN)
		return;

	reg = par->glb_base + GLB_GPIO_CFG0_OFFSET + (pin << 2);
	val = readl(reg);
	val &= ~(GLB_GPIO_PU | GLB_GPIO_PD | GLB_GPIO_DRV_MSK |
		 GLB_GPIO_FUNC_SEL_MSK | GLB_GPIO_MODE_MSK | GLB_GPIO_O | BIT(0));
	val |= GLB_GPIO_SMT | GLB_GPIO_OE | (1U << GLB_GPIO_DRV_SHIFT) |
	       (BL808_GPIO_FUN_GPIO << GLB_GPIO_FUNC_SEL_SHIFT);
	if (high)
		val |= GLB_GPIO_O;
	writel(val, reg);
}

static void bflb_dpi_configure_pins(struct bflb_dpi_fb *par)
{
	struct device_node *np = par->dev->of_node;
	int count, i;
	u32 pin;

	if (!par->glb_base || !np)
		return;

	count = of_property_count_u32_elems(np, "bflb,dpi-pins");
	if (count > 0) {
		for (i = 0; i < count; i++) {
			if (of_property_read_u32_index(np, "bflb,dpi-pins", i, &pin) == 0)
				bflb_dpi_gpio_set_func(par, pin, BL808_GPIO_FUN_DPI);
		}
		dev_info(par->dev, "configured %d DPI GPIO pins (func=%d)\n",
			 count, BL808_GPIO_FUN_DPI);
	}

	if (of_property_read_u32(np, "bflb,rst-pin", &pin) == 0) {
		bflb_dpi_gpio_set_output(par, pin, false);
		msleep(20);
		bflb_dpi_gpio_set_output(par, pin, true);
		msleep(20);
		dev_info(par->dev, "toggled LCD reset GPIO%u\n", pin);
	}

	if (of_property_read_u32(np, "bflb,bl-pin", &pin) == 0) {
		bflb_dpi_gpio_set_output(par, pin, true);
		dev_info(par->dev, "enabled LCD backlight GPIO%u\n", pin);
	}
}

static void bflb_dpi_set_display_clk(struct bflb_dpi_fb *par)
{
	u32 val, even_num;

	if (!par->glb_base)
		return;

	/* Follow GLB_Set_Display_CLK(ENABLE, GLB_DISP_CLK_MIPIPLL_1500M, evenDiv) */
	val = readl(par->glb_base + GLB_MIPI_PLL_CFG1_OFFSET);
	val &= ~GLB_MIPIPLL_EVEN_DIV_EN;
	writel(val, par->glb_base + GLB_MIPI_PLL_CFG1_OFFSET);

	even_num = par->clk_div & 0x7F;
	if (even_num >= 8 && even_num <= 126)
		even_num &= ~1U;

	val = readl(par->glb_base + GLB_MIPI_PLL_CFG1_OFFSET);
	val &= ~GLB_MIPIPLL_EVEN_DIV_RATIO_MSK;
	val |= GLB_MIPIPLL_EVEN_DIV_EN | (even_num & GLB_MIPIPLL_EVEN_DIV_RATIO_MSK);
	writel(val, par->glb_base + GLB_MIPI_PLL_CFG1_OFFSET);
}

static void bflb_dpi_hw_init(struct bflb_dpi_fb *par)
{
	u32 val;
	u32 frame_bytes = par->width * par->height * 2; /* RGB565 */

	/* 1. Configure display pixel clock from MIPIPLL (1500MHz) */
	bflb_dpi_set_display_clk(par);

	/* 2. Disable DVP_TSRC1 before reconfiguring */
	val = readl(par->tsrc_base + DTSRC_CONFIG_OFFSET);
	val &= ~DTSRC_CR_ENABLE;
	writel(val, par->tsrc_base + DTSRC_CONFIG_OFFSET);

	/* 3. Configure DVP_TSRC1 (matches standard_dpi.c RGB565 settings) */
	val = readl(par->tsrc_base + DTSRC_CONFIG_OFFSET);
	val &= ~(DTSRC_CR_MODE_CEA_861 | DTSRC_CR_SNSR_EN |
		 DTSRC_CR_SNSR_HSYNC_INV | DTSRC_CR_SNSR_VSYNC_INV |
		 DTSRC_CR_AXI_SWAP_IDX_SEL_MSK | DTSRC_CR_AXI_DVP_DATA_MODE_MSK |
		 DTSRC_CR_AXI_B0_SEL_MSK | DTSRC_CR_AXI_B1_SEL_MSK |
		 DTSRC_CR_AXI_B2_SEL_MSK);
	val |= DTSRC_CR_AXI_EN |
	       DTSRC_CR_AXI_SWAP_MODE |
	       DTSRC_CR_AXI_SWAP_IDX_SWM |
	       DTSRC_CR_AXI_SWAP_IDX_SWV |
	       (DTSRC_PIXEL_RGB565_16TO24BIT << DTSRC_CR_AXI_DVP_DATA_MODE_SHIFT) |
	       (0U << DTSRC_CR_AXI_B0_SEL_SHIFT) |
	       (2U << DTSRC_CR_AXI_B1_SEL_SHIFT) |
	       (1U << DTSRC_CR_AXI_B2_SEL_SHIFT);
	writel(val, par->tsrc_base + DTSRC_CONFIG_OFFSET);

	/* AXI burst INCR16, non-YUV420 */
	val = readl(par->tsrc_base + DTSRC_AXI2DVP_SETTING_OFFSET);
	val &= ~(DTSRC_CR_AXI_XLEN_MSK | DTSRC_CR_AXI_420_MODE | DTSRC_CR_AXI_420_UD_SEL);
	val |= DTSRC_BURST_INCR16;
	writel(val, par->tsrc_base + DTSRC_AXI2DVP_SETTING_OFFSET);

	/* Horizontal & vertical frame size */
	val = ((par->h_total - 1) & 0xFFF) | (((par->h_blank - 1) & 0xFFF) << 16);
	writel(val, par->tsrc_base + DTSRC_FRAME_SIZE_H_OFFSET);

	val = ((par->v_total - 1) & 0xFFF) | (((par->v_blank - 1) & 0xFFF) << 16);
	writel(val, par->tsrc_base + DTSRC_FRAME_SIZE_V_OFFSET);

	/* Prefetch and line FIFO threshold */
	writel(0, par->tsrc_base + DTSRC_AXI2DVP_PREFETCH);
	writel(par->width & 0xFFF, par->tsrc_base + DTSRC_SNSR2DVP_WAIT_POS);

	/* Framebuffer DMA address and burst count (INCR16 = 128 bytes/burst) */
	writel((u32)par->fb_phys, par->tsrc_base + DTSRC_AXI2DVP_START_ADDR_BY);
	writel(frame_bytes / 128, par->tsrc_base + DTSRC_AXI2DVP_BURST_CNT);
	writel(0, par->tsrc_base + DTSRC_AXI2DVP_SWAP_ADDR_BY);
	writel(0, par->tsrc_base + DTSRC_AXI2DVP_START_ADDR_UV);
	writel(0, par->tsrc_base + DTSRC_AXI2DVP_SWAP_ADDR_UV);

	/* 4. Configure DSP2_MISC Display module */
	val = readl(par->misc_base + DSP2_MISC_DISP_CONFIG_OFFSET);
	val &= ~(DSP2_MISC_RG_DISP_HDMI_EN | DSP2_MISC_RG_DISP_BT1120_EN |
		 DSP2_MISC_RG_DISP_DPI_EN | DSP2_MISC_RG_DISP_MUX_SEL_MSK |
		 DSP2_MISC_RG_OSDDP_SEL_MSK);
	val |= (DSP2_MISC_DISP_TSRC_RGB_OUT << DSP2_MISC_RG_DISP_MUX_SEL_SHIFT) |
	       (DSP2_MISC_DISP_OSD_RGB2YUV422 << DSP2_MISC_RG_OSDDP_SEL_SHIFT);
	writel(val, par->misc_base + DSP2_MISC_DISP_CONFIG_OFFSET);

	val &= ~DSP2_MISC_RG_DISP_CLKO_INV;
	if (par->clko_inv)
		val |= DSP2_MISC_RG_DISP_CLKO_INV;
	val |= DSP2_MISC_RG_DISP_DPI_EN;
	writel(val, par->misc_base + DSP2_MISC_DISP_CONFIG_OFFSET);

	val = ((par->hsync_w - 1) & 0xFF) |
	      (((par->hfp_w - 1) & 0xFF) << 8) |
	      (((par->vsync_w - 1) & 0xFF) << 16) |
	      (((par->vfp_w - 1) & 0xFF) << 24);
	writel(val, par->misc_base + DSP2_MISC_DISP_DPI_CONFIG_OFFSET);

	/* 5. Configure DSP2_MISC display VSYNC interrupt */
	val = readl(par->misc_base + DSP2_MISC_INT_CTRL_OFFSET);
	val |= DSP2_MISC_INT_ALL_MASK;
	val |= DSP2_MISC_RG_DP_SEOF0_INT_SRC;	/* DSP2_MISC_SEOF_DISPLAY_OUTPUT */
	val &= ~DSP2_MISC_RG_DP_SEOF0_INT_EDGE;	/* DSP2_MISC_SEOF_VSYNC_NEGEDGE */
	if (par->irq > 0)
		val &= ~DSP2_MISC_RG_DP_SEOF0_INT_MASK;
	writel(val, par->misc_base + DSP2_MISC_INT_CTRL_OFFSET);

	/* 6. Enable DVP_TSRC1 to start DPI output */
	val = readl(par->tsrc_base + DTSRC_CONFIG_OFFSET);
	val |= DTSRC_CR_ENABLE;
	writel(val, par->tsrc_base + DTSRC_CONFIG_OFFSET);
}

static void bflb_dpi_hw_disable(struct bflb_dpi_fb *par)
{
	u32 val;

	val = readl(par->misc_base + DSP2_MISC_INT_CTRL_OFFSET);
	val |= DSP2_MISC_RG_DP_SEOF0_INT_MASK;
	writel(val, par->misc_base + DSP2_MISC_INT_CTRL_OFFSET);

	val = readl(par->tsrc_base + DTSRC_CONFIG_OFFSET);
	val &= ~DTSRC_CR_ENABLE;
	writel(val, par->tsrc_base + DTSRC_CONFIG_OFFSET);

	val = readl(par->misc_base + DSP2_MISC_DISP_CONFIG_OFFSET);
	val &= ~DSP2_MISC_RG_DISP_DPI_EN;
	writel(val, par->misc_base + DSP2_MISC_DISP_CONFIG_OFFSET);
}

static irqreturn_t bflb_dpi_irq_handler(int irq, void *dev_id)
{
	struct bflb_dpi_fb *par = dev_id;

	writel(DSP2_MISC_RG_DP_SEOF0_INT_CLR,
	       par->misc_base + DSP2_MISC_INT_CLR_OFFSET);
	complete_all(&par->vsync_comp);

	return IRQ_HANDLED;
}

static int bflb_dpi_setcolreg(unsigned int regno, unsigned int red,
			      unsigned int green, unsigned int blue,
			      unsigned int transp, struct fb_info *info)
{
	u32 *pal = info->pseudo_palette;

	if (regno >= 16)
		return -EINVAL;

	/* RGB565: 5-6-5 */
	pal[regno] = ((red & 0xF800)) |
		     ((green & 0xFC00) >> 5) |
		     ((blue & 0xF800) >> 11);

	return 0;
}

static int bflb_dpi_pan_display(struct fb_var_screeninfo *var,
				struct fb_info *info)
{
	struct bflb_dpi_fb *par = info->par;
	u32 offset;

	if (var->xoffset != 0)
		return -EINVAL;
	if (var->yoffset + var->yres > var->yres_virtual)
		return -EINVAL;

	offset = var->yoffset * info->fix.line_length;
	writel((u32)(par->fb_phys + offset),
	       par->tsrc_base + DTSRC_AXI2DVP_START_ADDR_BY);

	return 0;
}

static int bflb_dpi_ioctl(struct fb_info *info, unsigned int cmd,
			  unsigned long arg)
{
	struct bflb_dpi_fb *par = info->par;

	if (cmd == FBIO_WAITFORVSYNC) {
		if (par->irq <= 0)
			return -ENODEV;
		reinit_completion(&par->vsync_comp);
		if (!wait_for_completion_interruptible_timeout(&par->vsync_comp,
							       msecs_to_jiffies(100)))
			return -ETIMEDOUT;
		return 0;
	}

	return -ENOTTY;
}

static int bflb_dpi_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	struct bflb_dpi_fb *par = info->par;

	return dma_mmap_coherent(par->dev, vma, par->fb_virt,
				 par->fb_phys, par->fb_size);
}

static const struct fb_ops bflb_dpi_fb_ops = {
	.owner		= THIS_MODULE,
	.fb_setcolreg	= bflb_dpi_setcolreg,
	.fb_pan_display	= bflb_dpi_pan_display,
	.fb_ioctl	= bflb_dpi_ioctl,
	.fb_mmap	= bflb_dpi_mmap,
	.fb_fillrect	= cfb_fillrect,
	.fb_copyarea	= cfb_copyarea,
	.fb_imageblit	= cfb_imageblit,
};

static void bflb_dpi_parse_dt(struct bflb_dpi_fb *par)
{
	struct device_node *np = par->dev->of_node;

	par->width = DEFAULT_WIDTH;
	par->height = DEFAULT_HEIGHT;
	par->h_total = DEFAULT_H_TOTAL;
	par->h_blank = DEFAULT_H_BLANK;
	par->v_total = DEFAULT_V_TOTAL;
	par->v_blank = DEFAULT_V_BLANK;
	par->hsync_w = DEFAULT_HSYNC_WIDTH;
	par->hfp_w = DEFAULT_HFP_WIDTH;
	par->vsync_w = DEFAULT_VSYNC_WIDTH;
	par->vfp_w = DEFAULT_VFP_WIDTH;
	par->clk_div = DEFAULT_CLK_DIV;
	par->double_buffer = false;

	if (!np)
		return;

	of_property_read_u32(np, "bflb,width", &par->width);
	of_property_read_u32(np, "bflb,height", &par->height);
	of_property_read_u32(np, "bflb,h-total", &par->h_total);
	of_property_read_u32(np, "bflb,h-blank", &par->h_blank);
	of_property_read_u32(np, "bflb,v-total", &par->v_total);
	of_property_read_u32(np, "bflb,v-blank", &par->v_blank);
	of_property_read_u32(np, "bflb,hsync-width", &par->hsync_w);
	of_property_read_u32(np, "bflb,hfp-width", &par->hfp_w);
	of_property_read_u32(np, "bflb,vsync-width", &par->vsync_w);
	of_property_read_u32(np, "bflb,vfp-width", &par->vfp_w);
	of_property_read_u32(np, "bflb,clk-div", &par->clk_div);
	par->double_buffer = of_property_read_bool(np, "bflb,double-buffer");
	par->clko_inv = of_property_read_bool(np, "bflb,clko-inv");
}

static int bflb_dpi_fb_probe(struct platform_device *pdev)
{
	struct fb_info *info;
	struct bflb_dpi_fb *par;
	struct resource *res;
	u32 yres_virtual;
	int ret;

	info = framebuffer_alloc(sizeof(*par), &pdev->dev);
	if (!info)
		return -ENOMEM;

	par = info->par;
	par->dev = &pdev->dev;
	par->info = info;
	init_completion(&par->vsync_comp);

	bflb_dpi_parse_dt(par);

	/* reg 0: DVP_TSRC1 (0x30012900) */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	par->tsrc_base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(par->tsrc_base)) {
		ret = PTR_ERR(par->tsrc_base);
		goto err_fb_release;
	}

	/* reg 1: DSP2_MISC (0x30010000) */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	par->misc_base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(par->misc_base)) {
		ret = PTR_ERR(par->misc_base);
		goto err_fb_release;
	}

	/* reg 2 (optional): GLB (0x20000000) for MIPI PLL div & GPIO pinmux */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 2);
	if (res) {
		par->glb_base = devm_ioremap(&pdev->dev, res->start,
					     resource_size(res));
		if (!par->glb_base) {
			ret = -ENOMEM;
			goto err_fb_release;
		}
	}

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		dev_warn(&pdev->dev, "failed to set 32-bit DMA mask (%d)\n", ret);

	if (of_reserved_mem_device_init(&pdev->dev) == 0)
		par->use_reserved_mem = true;

	yres_virtual = par->double_buffer ? (par->height * 2) : par->height;
	par->fb_size = PAGE_ALIGN(par->width * yres_virtual * 2);

	par->fb_virt = dma_alloc_coherent(&pdev->dev, par->fb_size,
					  &par->fb_phys, GFP_KERNEL);
	if (!par->fb_virt) {
		dev_err(&pdev->dev, "failed to allocate %zu bytes framebuffer\n",
			par->fb_size);
		ret = -ENOMEM;
		goto err_resmem;
	}

	memset(par->fb_virt, 0, par->fb_size);

	par->irq = platform_get_irq_optional(pdev, 0);
	if (par->irq > 0) {
		ret = devm_request_irq(&pdev->dev, par->irq, bflb_dpi_irq_handler,
				       0, dev_name(&pdev->dev), par);
		if (ret) {
			dev_warn(&pdev->dev, "failed to request IRQ %d (%d), polling only\n",
				 par->irq, ret);
			par->irq = -1;
		}
	}

	/* Fill fb_info fixed & variable parameters (RGB565) */
	strlcpy(info->fix.id, "bflb-dpi-fb", sizeof(info->fix.id));
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.visual = FB_VISUAL_TRUECOLOR;
	info->fix.accel = FB_ACCEL_NONE;
	info->fix.smem_start = par->fb_phys;
	info->fix.smem_len = par->fb_size;
	info->fix.line_length = par->width * 2;
	info->fix.ypanstep = par->double_buffer ? 1 : 0;

	info->var.xres = par->width;
	info->var.yres = par->height;
	info->var.xres_virtual = par->width;
	info->var.yres_virtual = yres_virtual;
	info->var.bits_per_pixel = 16;
	info->var.red.offset = 11;
	info->var.red.length = 5;
	info->var.green.offset = 5;
	info->var.green.length = 6;
	info->var.blue.offset = 0;
	info->var.blue.length = 5;
	info->var.transp.offset = 0;
	info->var.transp.length = 0;
	info->var.activate = FB_ACTIVATE_NOW;
	info->var.vmode = FB_VMODE_NONINTERLACED;
	info->var.pixclock = 40000; /* 25 MHz (1500MHz / 60) in ps */
	info->var.hsync_len = par->hsync_w;
	info->var.right_margin = par->hfp_w;
	info->var.left_margin = par->h_blank - par->hsync_w - par->hfp_w;
	info->var.vsync_len = par->vsync_w;
	info->var.lower_margin = par->vfp_w;
	info->var.upper_margin = par->v_blank - par->vsync_w - par->vfp_w;

	info->fbops = &bflb_dpi_fb_ops;
	info->flags = FBINFO_DEFAULT;
	info->screen_base = (char __iomem *)par->fb_virt;
	info->screen_size = par->fb_size;
	info->pseudo_palette = par->pseudo_palette;

	/* Configure pins (if specified in DT) and initialize DPI hardware */
	bflb_dpi_configure_pins(par);
	bflb_dpi_hw_init(par);

	ret = register_framebuffer(info);
	if (ret) {
		dev_err(&pdev->dev, "failed to register framebuffer (%d)\n", ret);
		goto err_hw_disable;
	}

	platform_set_drvdata(pdev, par);
	dev_info(&pdev->dev,
		 "BL808 DPI RGB565 framebuffer registered (%ux%u@16bpp, phys=0x%pad, size=%zu)\n",
		 par->width, par->height, &par->fb_phys, par->fb_size);

	return 0;

err_hw_disable:
	bflb_dpi_hw_disable(par);
	dma_free_coherent(&pdev->dev, par->fb_size, par->fb_virt, par->fb_phys);
err_resmem:
	if (par->use_reserved_mem)
		of_reserved_mem_device_release(&pdev->dev);
err_fb_release:
	framebuffer_release(info);
	return ret;
}

static int bflb_dpi_fb_remove(struct platform_device *pdev)
{
	struct bflb_dpi_fb *par = platform_get_drvdata(pdev);

	unregister_framebuffer(par->info);
	bflb_dpi_hw_disable(par);
	dma_free_coherent(&pdev->dev, par->fb_size, par->fb_virt, par->fb_phys);
	if (par->use_reserved_mem)
		of_reserved_mem_device_release(&pdev->dev);
	framebuffer_release(par->info);

	return 0;
}

static const struct of_device_id bflb_dpi_fb_of_match[] = {
	{ .compatible = "bflb,bl808-dpi-fb" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, bflb_dpi_fb_of_match);

static struct platform_driver bflb_dpi_fb_driver = {
	.probe	= bflb_dpi_fb_probe,
	.remove	= bflb_dpi_fb_remove,
	.driver	= {
		.name		= "bflb-dpi-fb",
		.of_match_table	= bflb_dpi_fb_of_match,
	},
};
module_platform_driver(bflb_dpi_fb_driver);

MODULE_DESCRIPTION("Bouffalo Lab BL808 Standard DPI RGB565 Framebuffer Driver");
MODULE_LICENSE("GPL v2");
