// SPDX-License-Identifier: GPL-2.0
/*
 * k618_goodix_dt: adapt the Redmi K70 touchscreen node for 6.18.
 *
 * berlin=1 uses the ACK GT9916 SPI binding. The default prepares the node for
 * the 18 Pro Max's (madrid) goodix_core.ko.
 *
 * The K70 (vermeer) device tree names its SPI touch device "xiaomi,vermeer-spi" and describes it
 * with the 5.15 generation of Xiaomi's goodix binding: goodix,panel-max-x/y/w/p and
 * goodix,super-resolution-factor.  madrid's 6.18 build of the same THP driver renamed the
 * resolution properties (goodix,max-x/max-y/support-super-resolution) and added buffer sizes
 * (frame-data-buf-size, raw-data-buf-size, raw-data-page-size) plus a default THP config name;
 * its SPI of_match table matches "goodix,gt9615", not vermeer's node.  The device tree is
 * unflattened in memory before init runs and OF matching reads the node live, so extending the
 * node here -- in the first stage, before the batch loads goodix_core -- is enough.
 *
 * Values: max-x/max-y are the panel's pixel resolution, which is what the driver prints as
 * panel_max_x/y and matches panel-max-x/y divided by super-resolution-factor (143999/100,
 * 319999/100).  The buffer sizes are the constants both madrid goodix nodes carry (10 / 5 / 5);
 * the THP config name reuses vermeer's own cfg group so no madrid tuning is pulled in.
 *
 * On any other phone the node is absent and the module does nothing.  It never fails: a module in
 * the first-stage list that cannot load ends init's boot.
 */
#include <dt-bindings/gpio/gpio.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

#define K618_NODE_COMPAT	"xiaomi,vermeer-spi"

static bool berlin;
module_param(berlin, bool, 0400);

static const char *const k618_add_compat_list[] = {
	"goodix,gt9916",
	"goodix,gt9615",
	"xiaomi,touch-spi",
	NULL
};

static const struct {
	const char *name;
	u32 val;
} k618_add_u32_list[] = {
	{ "goodix,max-x", 1440 },
	{ "goodix,max-y", 3200 },
	{ "goodix,frame-data-buf-size", 10 },
	{ "goodix,raw-data-page-size", 5 },
	{ "goodix,raw-data-buf-size", 5 },
	{ "goodix,support-super-resolution", 100 },
};

/* append one more string to the node's compatible */
static int k618_add_compat(struct device_node *np, const char *s)
{
	struct property *prop;
	const char *old;
	size_t add = strlen(s) + 1;
	int oldlen, i;
	char *newv;

	prop = of_find_property(np, "compatible", NULL);
	if (!prop)
		return -EINVAL;
	old = prop->value;
	oldlen = prop->length;
	for (i = 0; i < oldlen; i += strlen(old + i) + 1)
		if (!strcmp(old + i, s))
			return 0;

	newv = kmalloc(oldlen + add, GFP_KERNEL);
	if (!newv)
		return -ENOMEM;
	memcpy(newv, old, oldlen);
	memcpy(newv + oldlen, s, add);
	prop->value = newv;
	prop->length = oldlen + add;
	return 0;
}

static int k618_add_property(struct device_node *np, const char *name,
			     const void *value, int len)
{
	struct property *p;
	int ret;

	if (of_find_property(np, name, NULL))
		return 0;
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->name = kstrdup(name, GFP_KERNEL);
	p->value = kmemdup(value, len, GFP_KERNEL);
	p->length = len;
	if (!p->name || !p->value)
		ret = -ENOMEM;
	else
		ret = of_add_property(np, p);
	if (ret) {
		kfree(p->name);
		kfree(p->value);
		kfree(p);
	}
	return ret;
}

static int k618_add_u32(struct device_node *np, const char *name, u32 val)
{
	__be32 value = cpu_to_be32(val);

	return k618_add_property(np, name, &value, sizeof(value));
}

static int k618_berlin_pinctrl(struct device_node *np)
{
	static const char states[] = "default\0sleep";
	struct property *prop;
	void *names;

	if (of_property_match_string(np, "pinctrl-names", "default") >= 0)
		return 0;

	prop = of_find_property(np, "pinctrl-names", NULL);
	if (!prop || of_property_count_strings(np, "pinctrl-names") != 2 ||
	    of_property_match_string(np, "pinctrl-names", "pmx_ts_active") != 0 ||
	    of_property_match_string(np, "pinctrl-names", "pmx_ts_suspend") != 1)
		return -EINVAL;

	/* Assign the standard names before the touch driver binds. */
	names = kmemdup(states, sizeof(states), GFP_KERNEL);
	if (!names)
		return -ENOMEM;
	prop->value = names;
	prop->length = sizeof(states);
	return 0;
}

static int k618_prepare_berlin(struct device_node *np)
{
	const __be32 *stock_reset;
	__be32 reset[3];
	u32 io_supply, x, y, scale;
	int len, ret;

	stock_reset = of_get_property(np, "goodix,reset-gpio", &len);
	if (!stock_reset || len != sizeof(reset) ||
	    of_property_read_u32(np, "vdd-supply", &io_supply) ||
	    of_property_read_u32(np, "goodix,panel-max-x", &x) ||
	    of_property_read_u32(np, "goodix,panel-max-y", &y) ||
	    of_property_read_u32(np, "goodix,super-resolution-factor", &scale) ||
	    !scale)
		return -EINVAL;

	memcpy(reset, stock_reset, sizeof(reset));
	/* Berlin uses a GPIO descriptor with logical reset assertion. */
	reset[2] = cpu_to_be32(GPIO_ACTIVE_LOW);

	ret = k618_add_property(np, "reset-gpios", reset, sizeof(reset));
	if (ret)
		return ret;
	ret = k618_add_u32(np, "vddio-supply", io_supply);
	if (ret)
		return ret;
	ret = k618_add_u32(np, "touchscreen-size-x", x / scale + 1);
	if (ret)
		return ret;
	ret = k618_add_u32(np, "touchscreen-size-y", y / scale + 1);
	if (ret)
		return ret;
	ret = k618_berlin_pinctrl(np);
	if (ret)
		return ret;
	return k618_add_compat(np, "goodix,gt9916");
}

static int __init k618_goodix_dt_init(void)
{
	struct device_node *np;
	int i, ret;

	np = of_find_compatible_node(NULL, NULL, K618_NODE_COMPAT);
	if (!np) {
		pr_info("k618_goodix_dt: no %s node; nothing to do\n", K618_NODE_COMPAT);
		return 0;
	}

	if (berlin) {
		ret = k618_prepare_berlin(np);
		if (ret)
			pr_err("k618_goodix_dt: %pOF Berlin binding failed: %d\n", np, ret);
		else
			pr_info("k618_goodix_dt: %pOF prepared for Goodix Berlin SPI\n", np);
		of_node_put(np);
		return 0;
	}

	for (i = 0; k618_add_compat_list[i]; i++)
		k618_add_compat(np, k618_add_compat_list[i]);
	for (i = 0; i < ARRAY_SIZE(k618_add_u32_list); i++)
		k618_add_u32(np, k618_add_u32_list[i].name,
			     k618_add_u32_list[i].val);
	k618_add_property(np, "goodix,default-thp-config-name",
			  "goodix_cfg_group_vermeer",
			  sizeof("goodix_cfg_group_vermeer"));

	pr_info("k618_goodix_dt: %pOF extended for the 6.18 goodix_core\n", np);
	of_node_put(np);
	return 0;
}
module_init(k618_goodix_dt_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("k618: adapt the vermeer GT9916 device tree for 6.18");
