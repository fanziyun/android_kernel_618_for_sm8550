// SPDX-License-Identifier: GPL-2.0
/*
 * k618_tpdbg.c -- page in why the K70's touch does not come up.  The
 * goodix_core (MADRID) module loads and registers its SPI driver
 * "xiaomi,touch-spi", and spi0.0 (the DT's goodix@0, which k618_goodix_dt
 * gives "goodix,gt9916" on top of "xiaomi,vermeer-spi") exists on the SPI
 * bus, yet even a forced bind is refused with -ENODEV and no probe runs.
 *
 * Loaded as a module (init, then 1 s and 5 s later), it prints:
 *   - the compatibles spi0.0's of_node really carries, read back with
 *     of_property_read_string_index (which the /proc/device-tree view
 *     cannot show: that file's size is fixed at creation, so bytes
 *     appended later are cut off);
 *   - every device on the SPI bus with its driver;
 *   - the result of device_reprobe() on spi0.0 (0 no match, 1 bound, a
 *     negative errno from probe -- -517 would be an -EPROBE_DEFER);
 *   - and registers an SPI driver of its own matching the same
 *     compatibles but declining every probe (-ENODEV).  If that driver's
 *     probe runs, of matching works and the fault is in goodix_core's own
 *     table; if it does not, the device is not being matched against any
 *     driver.
 * At the last pass, still unbound, it appends the compatibles the MADRID
 * driver is known to carry ("goodix,gt9615", "xiaomi,touch-spi") to the
 * node and reprobes, so a compatible mismatch repairs the touch in this
 * same boot.
 *
 * The ssusb/dwc3 lines are for the ADSP/USB side: a600000.dwc3 appears
 * only once the role has been switched.
 */
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

static struct delayed_work k618_dump_wq;
static int k618_pass;

static int k618_name_match(struct device *dev, const void *data)
{
	return !strcmp(dev_name(dev), data);
}

static struct device *k618_find(const struct bus_type *bus, const char *name)
{
	struct device *dev = bus_find_device(bus, NULL, name, k618_name_match);

	if (!dev)
		pr_info("k618_tpdbg: %s: not on the %s bus\n", name, bus->name);
	return dev;
}

static void k618_dump_node(struct device *dev, const char *tag)
{
	struct device_node *np = dev->of_node;
	const char *c;
	int i;

	pr_info("k618_tpdbg: %s: driver=%s of_node=%pOF\n", tag,
		dev->driver ? dev->driver->name : "(none)", np);
	if (!np)
		return;
	for (i = 0; of_property_read_string_index(np, "compatible", i,
						  &c) == 0; i++)
		pr_info("k618_tpdbg: %s: compatible[%d]=%s\n", tag, i, c);
	pr_info("k618_tpdbg: %s: has panel=%d irq-gpio=%d reset-gpio=%d\n",
		tag,
		of_find_property(np, "panel", NULL) != NULL,
		of_find_property(np, "goodix,irq-gpio", NULL) != NULL,
		of_find_property(np, "goodix,reset-gpio", NULL) != NULL);
}

static int k618_spi_dev_cb(struct device *dev, void *data)
{
	pr_info("k618_tpdbg: spi device %s driver=%s\n", dev_name(dev),
		dev->driver ? dev->driver->name : "(none)");
	return 0;
}

/* append one more string to the node's compatible, as k618_goodix_dt does */
static int k618_add_compat(struct device_node *np, const char *s)
{
	struct property *prop;
	size_t add = strlen(s) + 1;
	char *v;
	int len;

	if (of_property_match_string(np, "compatible", s) >= 0)
		return 0;
	prop = of_find_property(np, "compatible", NULL);
	if (!prop)
		return -ENOENT;

	len = prop->length;
	v = kmalloc(len + add, GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	memcpy(v, prop->value, len);
	memcpy(v + len, s, add);
	/* the old buffer is deliberately not freed, as in k618_goodix_dt */
	prop->value = v;
	prop->length = len + add;
	return 0;
}

/* a u32 property the MADRID driver parses but the K70's node does not carry */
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

static void k618_reprobe(struct device *dev, const char *tag)
{
	int ret;

	ret = device_reprobe(dev);
	pr_info("k618_tpdbg: %s: device_reprobe -> %d, driver now %s\n", tag,
		ret, dev->driver ? dev->driver->name : "(none)");
}

/* every platform device of the touch core the SPI probe creates (goodix_ts.N) */
static int k618_touch_dev_cb(struct device *dev, void *data)
{
	if (!strncmp(dev_name(dev), "goodix_ts", 9)) {
		k618_dump_node(dev, dev_name(dev));
		if (!dev->driver)
			k618_reprobe(dev, dev_name(dev));
	}
	return 0;
}

static void k618_dump_work(struct work_struct *work)
{
	struct device *dev;
	struct device_node *np;

	k618_pass++;
	pr_info("k618_tpdbg: ---- pass %d at %u ms ----\n", k618_pass,
		jiffies_to_msecs(jiffies));

	bus_for_each_dev(&spi_bus_type, NULL, NULL, k618_spi_dev_cb);

	dev = k618_find(&spi_bus_type, "spi0.0");
	if (dev) {
		k618_dump_node(dev, "spi0.0");
		if (!dev->driver)
			k618_reprobe(dev, "spi0.0");
		if (k618_pass >= 3) {
			np = dev->of_node;
			if (np) {
				k618_add_compat(np, "goodix,gt9615");
				k618_add_compat(np, "xiaomi,touch-spi");
				/* the values madrid's DT gives both of its goodix nodes */
				k618_add_u32(np, "goodix,max-x", 1440);
				k618_add_u32(np, "goodix,max-y", 3200);
				k618_add_u32(np, "goodix,frame-data-buf-size", 10);
				k618_add_u32(np, "goodix,raw-data-page-size", 5);
				k618_add_u32(np, "goodix,raw-data-buf-size", 5);
				k618_add_u32(np, "goodix,support-super-resolution", 100);
				k618_add_str(np, "goodix,default-thp-config-name",
					     "goodix_cfg_group_vermeer");
				pr_info("k618_tpdbg: spi0.0: dt extended: gt9615/touch-spi/max-x/max-y/buf-sizes/super-res/thp-cfg\n");
			}
			if (!dev->driver)
				k618_reprobe(dev, "spi0.0");
		}
		put_device(dev);
	}

	if (k618_pass >= 3)
		bus_for_each_dev(&platform_bus_type, NULL, NULL,
				 k618_touch_dev_cb);

	dev = k618_find(&platform_bus_type, "a600000.ssusb");
	if (dev) {
		k618_dump_node(dev, "ssusb");
		if (!dev->driver)
			k618_reprobe(dev, "ssusb");
		put_device(dev);
	}

	dev = k618_find(&platform_bus_type, "a600000.dwc3");
	if (dev) {
		k618_dump_node(dev, "dwc3");
		put_device(dev);
	}

	if (k618_pass == 1)
		schedule_delayed_work(&k618_dump_wq, msecs_to_jiffies(1000));
	else if (k618_pass == 2)
		schedule_delayed_work(&k618_dump_wq, msecs_to_jiffies(4000));
}

static int k618_tp_probe(struct spi_device *spi)
{
	pr_info("k618_tpdbg: match-only driver ran on %s (modalias %s)\n",
		dev_name(&spi->dev), spi->modalias);
	return -ENODEV;	/* decline: never keep the device from goodix_core */
}

static const struct of_device_id k618_tp_of_match[] = {
	{ .compatible = "goodix,gt9916" },
	{ .compatible = "goodix,gt9615" },
	{ .compatible = "xiaomi,vermeer-spi" },
	{ .compatible = "xiaomi,touch-spi" },
	{ }
};

static struct spi_driver k618_tp_driver = {
	.driver = {
		.name = "k618_tpdbg",
		.of_match_table = k618_tp_of_match,
	},
	.probe = k618_tp_probe,
};

static int __init k618_tpdbg_init(void)
{
	int ret;

	ret = spi_register_driver(&k618_tp_driver);
	pr_info("k618_tpdbg: loaded, match-only SPI driver registered: %d\n",
		ret);

	INIT_DELAYED_WORK(&k618_dump_wq, k618_dump_work);
	schedule_delayed_work(&k618_dump_wq, 0);
	return 0;
}

static void __exit k618_tpdbg_exit(void)
{
	cancel_delayed_work_sync(&k618_dump_wq);
	spi_unregister_driver(&k618_tp_driver);
}

module_init(k618_tpdbg_init);
module_exit(k618_tpdbg_exit);

MODULE_DESCRIPTION("k618: touch SPI bind diagnostics");
MODULE_LICENSE("GPL");
