// SPDX-License-Identifier: GPL-2.0
/*
 * k618_goodix_dt: let the 18 Pro Max's (madrid) 6.18 goodix_core.ko bind vermeer's touchscreen.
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
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

#define K618_NODE_COMPAT	"xiaomi,vermeer-spi"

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
static void k618_add_compat(struct device_node *np, const char *s)
{
	struct property *prop;
	const char *old;
	size_t add = strlen(s) + 1;
	int oldlen, i;
	char *newv;

	prop = of_find_property(np, "compatible", NULL);
	if (!prop)
		return;
	old = prop->value;
	oldlen = prop->length;
	for (i = 0; i < oldlen; i += strlen(old + i) + 1)
		if (!strcmp(old + i, s))
			return;

	newv = kmalloc(oldlen + add, GFP_KERNEL);
	if (!newv)
		return;
	memcpy(newv, old, oldlen);
	memcpy(newv + oldlen, s, add);
	prop->value = newv;
	prop->length = oldlen + add;
}

/* the old value is left allocated, as before; it is freed only with the tree */
static int k618_add_u32(struct device_node *np, const char *name, u32 val)
{
	struct property *p;
	int ret;

	if (of_find_property(np, name, NULL))
		return 0;
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->name = kstrdup(name, GFP_KERNEL);
	p->length = sizeof(val);
	p->value = kmalloc(sizeof(val), GFP_KERNEL);
	if (!p->name || !p->value) {
		kfree(p->name);
		kfree(p->value);
		kfree(p);
		return -ENOMEM;
	}
	*(__be32 *)p->value = cpu_to_be32(val);
	ret = of_add_property(np, p);
	if (ret) {
		kfree(p->name);
		kfree(p->value);
		kfree(p);
	}
	return ret;
}

static int k618_add_str(struct device_node *np, const char *name,
			const char *val)
{
	struct property *p;
	int ret;

	if (of_find_property(np, name, NULL))
		return 0;
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->name = kstrdup(name, GFP_KERNEL);
	p->length = strlen(val) + 1;
	p->value = kstrdup(val, GFP_KERNEL);
	if (!p->name || !p->value) {
		kfree(p->name);
		kfree(p->value);
		kfree(p);
		return -ENOMEM;
	}
	ret = of_add_property(np, p);
	if (ret) {
		kfree(p->name);
		kfree(p->value);
		kfree(p);
	}
	return ret;
}

static int __init k618_goodix_dt_init(void)
{
	struct device_node *np;
	int i;

	np = of_find_compatible_node(NULL, NULL, K618_NODE_COMPAT);
	if (!np) {
		pr_info("k618_goodix_dt: no %s node; nothing to do\n", K618_NODE_COMPAT);
		return 0;
	}

	for (i = 0; k618_add_compat_list[i]; i++)
		k618_add_compat(np, k618_add_compat_list[i]);
	for (i = 0; i < ARRAY_SIZE(k618_add_u32_list); i++)
		k618_add_u32(np, k618_add_u32_list[i].name,
			     k618_add_u32_list[i].val);
	k618_add_str(np, "goodix,default-thp-config-name",
		     "goodix_cfg_group_vermeer");

	pr_info("k618_goodix_dt: %pOF extended for the 6.18 goodix_core\n", np);
	of_node_put(np);
	return 0;
}
module_init(k618_goodix_dt_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("k618: give vermeer's touch node madrid's goodix 6.18 binding");
