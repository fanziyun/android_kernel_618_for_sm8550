// SPDX-License-Identifier: GPL-2.0
/*
 * k618_adsp.c -- the one part of Xiaomi's adsp_loader_dlkm that user
 * space uses.  The 5.15 module cannot load on this kernel, and all its
 * "boot" node does is rproc_boot() the ADSP the qcom,adsp-loader node
 * names in qcom,rproc-handle.
 *
 * /vendor/bin/init.qti.write.sh waits for /sys/kernel/boot_adsp/boot and
 * echoes 1 into it; with the ADSP started, PMIC GLINK, UCSI, the charger
 * and the USB role probe in turn and adbd's gadget finally has its UDC.
 * The node's "ssr" file exists with the stock write-only permissions
 * only so nothing that looks for stock's two files finds one missing.
 */
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/remoteproc.h>
#include <linux/sysfs.h>

static struct kobject *k618_adsp_kobj;
static u32 k618_adsp_phandle;
static bool k618_adsp_booted;

static ssize_t boot_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	struct rproc *rproc;
	int ret;

	if (k618_adsp_booted)
		return count;
	if (!k618_adsp_phandle)
		return -ENODEV;

	rproc = rproc_get_by_phandle(k618_adsp_phandle);
	if (!rproc) {
		pr_err("k618_adsp: no remote processor for phandle %#x\n",
		       k618_adsp_phandle);
		return -ENODEV;
	}

	ret = rproc_boot(rproc);
	if (ret)
		pr_err("k618_adsp: rproc_boot(%s) failed: %d\n",
		       rproc->name, ret);
	else {
		k618_adsp_booted = true;
		pr_info("k618_adsp: %s booted\n", rproc->name);
	}

	/* the boot holds its own; this was just our lookup */
	rproc_put(rproc);
	return ret ? ret : count;
}

static ssize_t ssr_store(struct kobject *kobj, struct kobj_attribute *attr,
			 const char *buf, size_t count)
{
	pr_info("k618_adsp: ssr write %s (nothing to restart)\n", buf);
	return count;
}

static struct kobj_attribute boot_attr = __ATTR(boot, 0220, NULL, boot_store);
static struct kobj_attribute ssr_attr = __ATTR(ssr, 0220, NULL, ssr_store);

static struct attribute *k618_adsp_attrs[] = {
	&boot_attr.attr,
	&ssr_attr.attr,
	NULL,
};

static const struct attribute_group k618_adsp_group = {
	.attrs = k618_adsp_attrs,
};

static int k618_adsp_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	int ret;

	if (!np || of_property_read_u32(np, "qcom,rproc-handle",
					&k618_adsp_phandle))
		return -EINVAL;

	k618_adsp_kobj = kobject_create_and_add("boot_adsp", kernel_kobj);
	if (!k618_adsp_kobj)
		return -ENOMEM;

	ret = sysfs_create_group(k618_adsp_kobj, &k618_adsp_group);
	if (ret) {
		kobject_put(k618_adsp_kobj);
		k618_adsp_kobj = NULL;
		return ret;
	}

	pr_info("k618_adsp: boot node ready, rproc phandle %#x\n",
		k618_adsp_phandle);
	return 0;
}

static void k618_adsp_remove(struct platform_device *pdev)
{
	if (!k618_adsp_kobj)
		return;
	sysfs_remove_group(k618_adsp_kobj, &k618_adsp_group);
	kobject_put(k618_adsp_kobj);
	k618_adsp_kobj = NULL;
}

static const struct of_device_id k618_adsp_of_match[] = {
	{ .compatible = "qcom,adsp-loader" },
	{ }
};
MODULE_DEVICE_TABLE(of, k618_adsp_of_match);

static struct platform_driver k618_adsp_driver = {
	.probe = k618_adsp_probe,
	.remove = k618_adsp_remove,
	.driver = {
		.name = "k618_adsp",
		.of_match_table = k618_adsp_of_match,
	},
};
module_platform_driver(k618_adsp_driver);

MODULE_DESCRIPTION("k618: /sys/kernel/boot_adsp/boot for the stock init");
MODULE_LICENSE("GPL");
