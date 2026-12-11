// SPDX-License-Identifier: GPL-2.0
/*
 * Bouffalo Lab BL808 HBN RTC driver
 *
 * Uses the 40-bit 32.768 kHz HBN RTC counter at 0x2000F000.
 * Persists the Unix epoch offset in HBN_RSV2 (magic) / HBN_RSV3 (offset)
 * so the synced time survives soft reboots.
 */

#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>
#include <linux/spinlock.h>

#define HBN_CTL_OFFSET          0x00
#define HBN_RTC_EN_BIT          BIT(0)
#define HBN_RTC_TIME_L_OFFSET   0x0C
#define HBN_RTC_TIME_H_OFFSET   0x10
#define HBN_RTC_TIME_LATCH      BIT(31)

#define HBN_RSV2_OFFSET         0x108
#define HBN_RSV3_OFFSET         0x10C
#define BFLB_RTC_MAGIC          0x52544330U /* "RTC0" */

/* 32768 Hz = 2^15 ticks per second */
#define BFLB_RTC_FREQ_SHIFT     15

struct bflb_rtc {
	void __iomem *base;
	struct rtc_device *rtc;
	spinlock_t lock;
	s64 epoch_offset;
};

static u64 bflb_rtc_read_sec(struct bflb_rtc *priv)
{
	u32 val_l, val_h, ctrl;
	u64 ticks;

	ctrl = readl(priv->base + HBN_RTC_TIME_H_OFFSET);
	writel(ctrl | HBN_RTC_TIME_LATCH, priv->base + HBN_RTC_TIME_H_OFFSET);
	writel(ctrl & ~HBN_RTC_TIME_LATCH, priv->base + HBN_RTC_TIME_H_OFFSET);

	val_l = readl(priv->base + HBN_RTC_TIME_L_OFFSET);
	val_h = readl(priv->base + HBN_RTC_TIME_H_OFFSET) & 0xFFU;

	ticks = ((u64)val_h << 32) | (u64)val_l;
	return ticks >> BFLB_RTC_FREQ_SHIFT;
}

static int bflb_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct bflb_rtc *priv = dev_get_drvdata(dev);
	unsigned long flags;
	s64 sec;

	spin_lock_irqsave(&priv->lock, flags);
	sec = (s64)bflb_rtc_read_sec(priv) + priv->epoch_offset;
	spin_unlock_irqrestore(&priv->lock, flags);

	if (sec < 0)
		sec = 0;

	rtc_time64_to_tm((time64_t)sec, tm);
	return 0;
}

static int bflb_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct bflb_rtc *priv = dev_get_drvdata(dev);
	unsigned long flags;
	time64_t target;
	u64 cur_sec;

	target = rtc_tm_to_time64(tm);

	spin_lock_irqsave(&priv->lock, flags);
	cur_sec = bflb_rtc_read_sec(priv);
	priv->epoch_offset = (s64)target - (s64)cur_sec;
	writel(BFLB_RTC_MAGIC, priv->base + HBN_RSV2_OFFSET);
	writel((u32)priv->epoch_offset, priv->base + HBN_RSV3_OFFSET);
	spin_unlock_irqrestore(&priv->lock, flags);

	return 0;
}

static const struct rtc_class_ops bflb_rtc_ops = {
	.read_time = bflb_rtc_read_time,
	.set_time  = bflb_rtc_set_time,
};

static int bflb_rtc_probe(struct platform_device *pdev)
{
	struct bflb_rtc *priv;
	struct resource *res;
	u32 ctl;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	priv->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	spin_lock_init(&priv->lock);

	/* Ensure HBN 32.768 kHz RTC counter is running */
	ctl = readl(priv->base + HBN_CTL_OFFSET);
	if (!(ctl & HBN_RTC_EN_BIT))
		writel(ctl | HBN_RTC_EN_BIT, priv->base + HBN_CTL_OFFSET);

	/* Restore saved epoch offset if present across soft reboot */
	if (readl(priv->base + HBN_RSV2_OFFSET) == BFLB_RTC_MAGIC)
		priv->epoch_offset = (s64)(s32)readl(priv->base + HBN_RSV3_OFFSET);
	else
		priv->epoch_offset = 0;

	platform_set_drvdata(pdev, priv);

	priv->rtc = devm_rtc_allocate_device(&pdev->dev);
	if (IS_ERR(priv->rtc))
		return PTR_ERR(priv->rtc);

	priv->rtc->ops = &bflb_rtc_ops;
	priv->rtc->range_min = 0;
	priv->rtc->range_max = U32_MAX;

	dev_info(&pdev->dev, "Bouffalo Lab BL808 HBN RTC registered\n");
	return rtc_register_device(priv->rtc);
}

static const struct of_device_id bflb_rtc_of_match[] = {
	{ .compatible = "bflb,bl808-rtc" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, bflb_rtc_of_match);

static struct platform_driver bflb_rtc_driver = {
	.probe = bflb_rtc_probe,
	.driver = {
		.name = "bflb-rtc",
		.of_match_table = bflb_rtc_of_match,
	},
};
module_platform_driver(bflb_rtc_driver);

MODULE_DESCRIPTION("Bouffalo Lab BL808 HBN RTC driver");
MODULE_LICENSE("GPL v2");
