// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bouffalo Lab BL808 pinctrl + GPIO + external IRQ driver
 *
 * Adapted for Linux 5.10.4 from openbouffalo pinctrl-bflb.c, routing
 * MCU-domain GPIO_INT0 (m0ic IRQ 44) directly to C906 via m0ic.
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/gpio/driver.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#include <linux/pinctrl/consumer.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>

#include "pinctrl-utils.h"
#include "core.h"
#include "pinmux.h"

/* Register indexing from GLB_GPIO_CFG0 (0x200008C4) */
#define REG_GPIO(x)			(4 * (x))

/* GLB_GPIO_CFGx bit definitions (BL808) */
#define REG_GPIOx_MODE			GENMASK(31, 30)
#define REG_GPIOx_I			BIT(28)
#define REG_GPIOx_CLR			BIT(26)
#define REG_GPIOx_SET			BIT(25)
#define REG_GPIOx_O			BIT(24)
#define REG_GPIOx_INT_MASK		BIT(22)
#define REG_GPIOx_INT_STAT		BIT(21)
#define REG_GPIOx_INT_CLR		BIT(20)
#define REG_GPIOx_INT_MODE_SET		GENMASK(19, 16)
#define REG_GPIOx_FUNC_SEL		GENMASK(12, 8)
#define REG_GPIOx_OE			BIT(6)
#define REG_GPIOx_PD			BIT(5)
#define REG_GPIOx_PU			BIT(4)
#define REG_GPIOx_DRV			GENMASK(3, 2)
#define REG_GPIOx_SMT			BIT(1)
#define REG_GPIOx_IE			BIT(0)

/* Interrupt trigger modes */
#define BFLB_IRQ_MODE_SYNC_EDGE_FALLING	0
#define BFLB_IRQ_MODE_SYNC_EDGE_RISING	1
#define BFLB_IRQ_MODE_SYNC_LEVEL_LOW	2
#define BFLB_IRQ_MODE_SYNC_LEVEL_HIGH	3
#define BFLB_IRQ_MODE_SYNC_EDGE_BOTH	4
#define BFLB_IRQ_MODE_INVALID		0xFF

struct bflb_gpio_pinctrl {
	struct device *dev;
	struct pinctrl_dev *pctldev;

	void __iomem *base;
	raw_spinlock_t lock;

	struct pinctrl_desc pinctrl_desc;
	struct gpio_chip gpio_chip;

	unsigned long *irqsunmasked;
};

static const char * const pinmux_functions[] = {
	[0]	= "sdh",
	[1]	= "spi0",
	[2]	= "flash",
	[3]	= "i2s",
	[4]	= "pdm",
	[5]	= "i2c0",
	[6]	= "i2c1",
	[7]	= "uart",
	[8]	= "emac",
	[9]	= "cam",
	[10]	= "analog",
	[11]	= "gpio",
	[16]	= "pwm0",
	[17]	= "pwm1",
	[18]	= "spi1",
	[19]	= "i2c2",
	[20]	= "i2c3",
	[21]	= "mm_uart",
	[22]	= "dbi_b",
	[23]	= "dbi_c",
	[24]	= "dpi",
	[25]	= "jtag_lp",
	[26]	= "jtag_m0",
	[27]	= "jtag_d0",
	[31]	= "clock",
};

static void bflb_gpio_update_bits(struct bflb_gpio_pinctrl *pctl,
				  unsigned int pin, u32 mask, u32 value)
{
	unsigned long flags;
	u32 reg;

	raw_spin_lock_irqsave(&pctl->lock, flags);
	reg = readl_relaxed(pctl->base + REG_GPIO(pin));
	reg = (reg & ~mask) | (value & mask);
	writel_relaxed(reg, pctl->base + REG_GPIO(pin));
	raw_spin_unlock_irqrestore(&pctl->lock, flags);
}

static u32 bflb_gpio_read_reg(struct bflb_gpio_pinctrl *pctl, unsigned int pin)
{
	return readl_relaxed(pctl->base + REG_GPIO(pin));
}

/* Pin controller functions */

static const struct pinctrl_ops bflb_gpio_pinctrl_ops = {
	.get_groups_count = pinctrl_generic_get_group_count,
	.get_group_name   = pinctrl_generic_get_group_name,
	.get_group_pins   = pinctrl_generic_get_group_pins,
	.dt_node_to_map   = pinconf_generic_dt_node_to_map_group,
	.dt_free_map      = pinconf_generic_dt_free_map,
};

static int bflb_gpio_pinmux_set(struct pinctrl_dev *pctldev, unsigned int func,
				unsigned int group)
{
	struct bflb_gpio_pinctrl *pctl = pinctrl_dev_get_drvdata(pctldev);

	bflb_gpio_update_bits(pctl, group, REG_GPIOx_FUNC_SEL,
			      FIELD_PREP(REG_GPIOx_FUNC_SEL, func));

	return 0;
}

static const struct pinmux_ops bflb_gpio_pinmux_ops = {
	.get_functions_count = pinmux_generic_get_function_count,
	.get_function_name   = pinmux_generic_get_function_name,
	.get_function_groups = pinmux_generic_get_function_groups,
	.set_mux             = bflb_gpio_pinmux_set,
	.strict              = true,
};

/* GPIO chip functions */

static int bflb_gpio_get_direction(struct gpio_chip *chip, unsigned int offset)
{
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(chip);
	u32 reg = bflb_gpio_read_reg(pctl, offset);

	if (reg & REG_GPIOx_OE)
		return GPIO_LINE_DIRECTION_OUT;

	return GPIO_LINE_DIRECTION_IN;
}

static int bflb_gpio_get(struct gpio_chip *chip, unsigned int offset)
{
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(chip);
	u32 reg = bflb_gpio_read_reg(pctl, offset);

	if (reg & REG_GPIOx_IE)
		return !!(reg & REG_GPIOx_I);
	if (reg & REG_GPIOx_OE)
		return !!(reg & REG_GPIOx_O);

	return 0;
}

static void bflb_gpio_set(struct gpio_chip *chip, unsigned int offset, int value)
{
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(chip);

	bflb_gpio_update_bits(pctl, offset, REG_GPIOx_O,
			      value ? REG_GPIOx_O : 0);
}

static int bflb_gpio_direction_input(struct gpio_chip *chip, unsigned int offset)
{
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(chip);

	bflb_gpio_update_bits(pctl, offset,
			      REG_GPIOx_OE | REG_GPIOx_IE | REG_GPIOx_SMT |
			      REG_GPIOx_MODE | REG_GPIOx_FUNC_SEL,
			      REG_GPIOx_IE | REG_GPIOx_SMT |
			      FIELD_PREP(REG_GPIOx_FUNC_SEL, 11));

	return 0;
}

static int bflb_gpio_direction_output(struct gpio_chip *chip,
				      unsigned int offset, int value)
{
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(chip);

	bflb_gpio_update_bits(pctl, offset,
			      REG_GPIOx_OE | REG_GPIOx_IE | REG_GPIOx_SMT |
			      REG_GPIOx_MODE | REG_GPIOx_FUNC_SEL | REG_GPIOx_O,
			      REG_GPIOx_OE | REG_GPIOx_SMT |
			      FIELD_PREP(REG_GPIOx_FUNC_SEL, 11) |
			      (value ? REG_GPIOx_O : 0));

	return 0;
}

static int bflb_gpio_set_config(struct gpio_chip *chip, unsigned int offset,
				unsigned long config)
{
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(chip);
	enum pin_config_param param = pinconf_to_config_param(config);
	unsigned int arg = pinconf_to_config_argument(config);

	switch (param) {
	case PIN_CONFIG_BIAS_DISABLE:
		bflb_gpio_update_bits(pctl, offset, REG_GPIOx_PD | REG_GPIOx_PU, 0);
		break;
	case PIN_CONFIG_BIAS_PULL_DOWN:
		if (arg)
			bflb_gpio_update_bits(pctl, offset, REG_GPIOx_PD | REG_GPIOx_PU,
					      REG_GPIOx_PD);
		break;
	case PIN_CONFIG_BIAS_PULL_UP:
		if (arg)
			bflb_gpio_update_bits(pctl, offset, REG_GPIOx_PD | REG_GPIOx_PU,
					      REG_GPIOx_PU);
		break;
	case PIN_CONFIG_BIAS_HIGH_IMPEDANCE:
		bflb_gpio_update_bits(pctl, offset,
				      REG_GPIOx_PD | REG_GPIOx_PU |
				      REG_GPIOx_IE | REG_GPIOx_OE, 0);
		break;
	case PIN_CONFIG_INPUT_ENABLE:
		bflb_gpio_update_bits(pctl, offset, REG_GPIOx_IE,
				      arg ? REG_GPIOx_IE : 0);
		break;
	case PIN_CONFIG_INPUT_SCHMITT_ENABLE:
		bflb_gpio_update_bits(pctl, offset, REG_GPIOx_SMT,
				      arg ? REG_GPIOx_SMT : 0);
		break;
	default:
		return -ENOTSUPP;
	}

	return 0;
}

static int bflb_gpio_request(struct gpio_chip *chip, unsigned int offset)
{
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(chip);
	int ret;

	ret = pinctrl_gpio_request(chip->base + offset);
	if (ret)
		return ret;

	bflb_gpio_update_bits(pctl, offset, REG_GPIOx_FUNC_SEL,
			      FIELD_PREP(REG_GPIOx_FUNC_SEL, 11));

	return 0;
}

/* IRQ chip functions */

static unsigned int bflb_gpio_irq_type(unsigned int type)
{
	switch (type & IRQ_TYPE_SENSE_MASK) {
	case IRQ_TYPE_EDGE_RISING:
		return BFLB_IRQ_MODE_SYNC_EDGE_RISING;
	case IRQ_TYPE_EDGE_FALLING:
		return BFLB_IRQ_MODE_SYNC_EDGE_FALLING;
	case IRQ_TYPE_EDGE_BOTH:
		return BFLB_IRQ_MODE_SYNC_EDGE_BOTH;
	case IRQ_TYPE_LEVEL_HIGH:
		return BFLB_IRQ_MODE_SYNC_LEVEL_HIGH;
	case IRQ_TYPE_LEVEL_LOW:
		return BFLB_IRQ_MODE_SYNC_LEVEL_LOW;
	default:
		return BFLB_IRQ_MODE_INVALID;
	}
}

static void bflb_gpio_irq_ack(struct irq_data *data)
{
	struct bflb_gpio_pinctrl *pctl =
		gpiochip_get_data(irq_data_get_irq_chip_data(data));

	bflb_gpio_update_bits(pctl, data->hwirq, REG_GPIOx_INT_CLR,
			      REG_GPIOx_INT_CLR);
	bflb_gpio_update_bits(pctl, data->hwirq, REG_GPIOx_INT_CLR, 0);
}

static void bflb_gpio_irq_mask(struct irq_data *data)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(data);
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(gc);

	bflb_gpio_update_bits(pctl, data->hwirq, REG_GPIOx_INT_MASK,
			      REG_GPIOx_INT_MASK);
	clear_bit(data->hwirq, pctl->irqsunmasked);
}

static void bflb_gpio_irq_unmask(struct irq_data *data)
{
	struct gpio_chip *gc = irq_data_get_irq_chip_data(data);
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(gc);
	unsigned int irqtype = bflb_gpio_irq_type(irqd_get_trigger_type(data));

	if (irqtype == BFLB_IRQ_MODE_INVALID)
		irqtype = BFLB_IRQ_MODE_SYNC_EDGE_FALLING;

	set_bit(data->hwirq, pctl->irqsunmasked);
	bflb_gpio_update_bits(pctl, data->hwirq,
			      REG_GPIOx_INT_MASK | REG_GPIOx_INT_MODE_SET,
			      FIELD_PREP(REG_GPIOx_INT_MODE_SET, irqtype));
}

static unsigned int bflb_gpio_irq_startup(struct irq_data *data)
{
	bflb_gpio_irq_ack(data);
	bflb_gpio_irq_unmask(data);

	return 0;
}

static int bflb_gpio_irq_set_type(struct irq_data *data, unsigned int type)
{
	struct bflb_gpio_pinctrl *pctl =
		gpiochip_get_data(irq_data_get_irq_chip_data(data));
	unsigned int irqtype = bflb_gpio_irq_type(type);

	if (irqtype == BFLB_IRQ_MODE_INVALID)
		return -EINVAL;

	bflb_gpio_update_bits(pctl, data->hwirq, REG_GPIOx_INT_MODE_SET,
			      FIELD_PREP(REG_GPIOx_INT_MODE_SET, irqtype));

	if (type & IRQ_TYPE_LEVEL_MASK)
		irq_set_handler_locked(data, handle_level_irq);
	else
		irq_set_handler_locked(data, handle_edge_irq);

	return 0;
}

static void bflb_gpio_irq_handler(struct irq_desc *desc)
{
	struct gpio_chip *gc = irq_desc_get_handler_data(desc);
	struct bflb_gpio_pinctrl *pctl = gpiochip_get_data(gc);
	struct irq_chip *chip = irq_desc_get_chip(desc);
	unsigned int pinh;

	chained_irq_enter(chip, desc);

	for_each_set_bit(pinh, pctl->irqsunmasked, gc->ngpio) {
		u32 reg = readl_relaxed(pctl->base + REG_GPIO(pinh));

		if (reg & REG_GPIOx_INT_STAT) {
			unsigned int virq = irq_find_mapping(gc->irq.domain, pinh);

			if (virq)
				generic_handle_irq(virq);
		}
	}

	chained_irq_exit(chip, desc);
}

static struct irq_chip bflb_gpio_irqchip = {
	.name		= "bflb-gpio",
	.irq_startup	= bflb_gpio_irq_startup,
	.irq_ack	= bflb_gpio_irq_ack,
	.irq_mask	= bflb_gpio_irq_mask,
	.irq_unmask	= bflb_gpio_irq_unmask,
	.irq_set_type	= bflb_gpio_irq_set_type,
};

static int bflb_gpio_register(struct bflb_gpio_pinctrl *pctl, unsigned int nirqs)
{
	struct gpio_irq_chip *girq = &pctl->gpio_chip.irq;
	unsigned int i;

	pctl->gpio_chip.label = dev_name(pctl->dev);
	pctl->gpio_chip.request = bflb_gpio_request;
	pctl->gpio_chip.free = gpiochip_generic_free;
	pctl->gpio_chip.get_direction = bflb_gpio_get_direction;
	pctl->gpio_chip.direction_input = bflb_gpio_direction_input;
	pctl->gpio_chip.direction_output = bflb_gpio_direction_output;
	pctl->gpio_chip.get = bflb_gpio_get;
	pctl->gpio_chip.set = bflb_gpio_set;
	pctl->gpio_chip.set_config = bflb_gpio_set_config;
	pctl->gpio_chip.base = -1;
	pctl->gpio_chip.ngpio = pctl->pinctrl_desc.npins;
	pctl->gpio_chip.parent = pctl->dev;
	pctl->gpio_chip.of_node = pctl->dev->of_node;

	/* Mask and clear all GPIO interrupts before registering irqchip */
	for (i = 0; i < pctl->gpio_chip.ngpio; i++) {
		bflb_gpio_update_bits(pctl, i, REG_GPIOx_INT_MASK | REG_GPIOx_INT_CLR,
				      REG_GPIOx_INT_MASK | REG_GPIOx_INT_CLR);
		bflb_gpio_update_bits(pctl, i, REG_GPIOx_INT_CLR, 0);
	}

	if (nirqs > 0) {
		girq->chip = &bflb_gpio_irqchip;
		girq->parent_handler = bflb_gpio_irq_handler;
		girq->num_parents = nirqs;
		girq->parents = devm_kcalloc(pctl->dev, nirqs,
					     sizeof(*girq->parents), GFP_KERNEL);
		if (!girq->parents)
			return -ENOMEM;

		for (i = 0; i < nirqs; i++) {
			int irq = platform_get_irq(to_platform_device(pctl->dev), i);

			if (irq < 0)
				return irq;
			girq->parents[i] = irq;
		}

		girq->default_type = IRQ_TYPE_NONE;
		girq->handler = handle_level_irq;
	}

	{
		int ret = devm_gpiochip_add_data(pctl->dev, &pctl->gpio_chip, pctl);
		if (ret)
			return ret;
	}

	return gpiochip_add_pin_range(&pctl->gpio_chip, dev_name(pctl->dev),
				      0, 0, pctl->gpio_chip.ngpio);
}

static int bflb_gpio_pinctrl_probe(struct platform_device *pdev)
{
	struct bflb_gpio_pinctrl *pctl;
	struct pinctrl_pin_desc *pins;
	const char **pin_names;
	unsigned int *pin_nums;
	unsigned int npins, i, nirqs = 0;
	int res;

	if (of_property_read_bool(pdev->dev.of_node, "interrupt-controller")) {
		res = platform_irq_count(pdev);
		if (res > 0)
			nirqs = res;
	}

	pctl = devm_kzalloc(&pdev->dev, sizeof(*pctl), GFP_KERNEL);
	if (!pctl)
		return -ENOMEM;

	pctl->dev = &pdev->dev;
	raw_spin_lock_init(&pctl->lock);
	dev_set_drvdata(&pdev->dev, pctl);

	if (of_property_read_u32(pdev->dev.of_node, "bflb,npins", &npins))
		npins = 46;

	pctl->irqsunmasked = devm_kcalloc(&pdev->dev, BITS_TO_LONGS(npins),
					  sizeof(unsigned long), GFP_KERNEL);
	pins = devm_kcalloc(&pdev->dev, npins, sizeof(pins[0]), GFP_KERNEL);
	pin_names = devm_kcalloc(&pdev->dev, npins, sizeof(pin_names[0]), GFP_KERNEL);
	pin_nums = devm_kcalloc(&pdev->dev, npins, sizeof(pin_nums[0]), GFP_KERNEL);
	if (!pctl->irqsunmasked || !pins || !pin_names || !pin_nums)
		return -ENOMEM;

	pctl->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pctl->base))
		return PTR_ERR(pctl->base);

	for (i = 0; i < npins; i++) {
		pins[i].number = i;
		pins[i].name = devm_kasprintf(&pdev->dev, GFP_KERNEL, "GPIO%u", i);
		pins[i].drv_data = pctl;
		pin_names[i] = pins[i].name;
		pin_nums[i] = i;
	}

	pctl->pinctrl_desc.name = dev_name(pctl->dev);
	pctl->pinctrl_desc.pins = pins;
	pctl->pinctrl_desc.npins = npins;
	pctl->pinctrl_desc.pctlops = &bflb_gpio_pinctrl_ops;
	pctl->pinctrl_desc.pmxops = &bflb_gpio_pinmux_ops;

	pctl->pctldev = devm_pinctrl_register(&pdev->dev, &pctl->pinctrl_desc, pctl);
	if (IS_ERR(pctl->pctldev))
		return PTR_ERR(pctl->pctldev);

	for (i = 0; i < npins; i++) {
		res = pinctrl_generic_add_group(pctl->pctldev,
						pins[i].name, pin_nums + i, 1, pctl);
		if (res < 0)
			return res;
	}

	for (i = 0; i < ARRAY_SIZE(pinmux_functions); ++i) {
		if (pinmux_functions[i]) {
			res = pinmux_generic_add_function(pctl->pctldev,
							  pinmux_functions[i],
							  pin_names, npins, pctl);
			if (res < 0)
				return res;
		}
	}

	res = bflb_gpio_register(pctl, nirqs);
	if (res)
		return res;

	dev_info(&pdev->dev, "BL808 pinctrl+GPIO+IRQ registered (%u pins, %u parent IRQs)\n",
		 npins, nirqs);

	return 0;
}

static const struct of_device_id bflb_gpio_pinctrl_of_match[] = {
	{ .compatible = "bflb,pinctrl" },
	{ }
};
MODULE_DEVICE_TABLE(of, bflb_gpio_pinctrl_of_match);

static struct platform_driver bflb_gpio_pinctrl_driver = {
	.driver = {
		.name = "bflb-gpio-pinctrl",
		.of_match_table = bflb_gpio_pinctrl_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = bflb_gpio_pinctrl_probe,
};

static int __init bflb_gpio_pinctrl_init(void)
{
	return platform_driver_register(&bflb_gpio_pinctrl_driver);
}
arch_initcall(bflb_gpio_pinctrl_init);

MODULE_DESCRIPTION("Bouffalo Lab BL808 pinctrl/GPIO/IRQ driver");
MODULE_LICENSE("GPL v2");
