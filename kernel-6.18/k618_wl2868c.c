// SPDX-License-Identifier: GPL-2.0-only
/*
 * WL2868C / FAN53870 camera regulators.
 *
 * Copyright (c) 2020 On XiaoMi.
 * liuqinhong@xiaomi.com
 *
 * Register layout, voltage encoding and pin sequence from Vermeer's
 * drivers/regulator/wl2868c.c (MiCode 53ef33eacdc4).
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/of_regulator.h>
#include <linux/slab.h>

#define WL2868C_ADDR		0x2f
#define WL2868C_PRODUCT_ID	0x00
#define WL2868C_LDO_VSET		0x03
#define WL2868C_ENABLE		0x0e
#define WL2868C_NUM_LDOS		7
#define WL2868C_VSTEP_UV		8000

struct wl2868c_ldo {
	struct regulator_desc desc;
	int base_uv;
	int default_uv;
	int max_uv;
};

struct wl2868c_power {
	struct pinctrl *pinctrl;
	struct pinctrl_state *disable;
};

static int wl2868c_write_voltage(struct regmap *regmap,
				const struct wl2868c_ldo *ldo, int min_uv,
				int max_uv, unsigned int *selector)
{
	unsigned int sel;
	int ret;

	/* Selector zero uses the factory default. Linear selectors start at one. */
	min_uv = max(min_uv, ldo->base_uv + WL2868C_VSTEP_UV);
	max_uv = min(max_uv, ldo->max_uv);
	if (min_uv > max_uv)
		return -EINVAL;

	/* The stock driver rounds sensor requests up to the next 8 mV step. */
	sel = DIV_ROUND_UP(min_uv - ldo->base_uv, WL2868C_VSTEP_UV);
	if (sel > U8_MAX || ldo->base_uv + sel * WL2868C_VSTEP_UV > max_uv)
		return -EINVAL;

	ret = regmap_write(regmap, ldo->desc.vsel_reg, sel);
	if (!ret && selector)
		*selector = sel;
	return ret;
}

static int wl2868c_set_voltage(struct regulator_dev *rdev, int min_uv,
			      int max_uv, unsigned int *selector)
{
	return wl2868c_write_voltage(rdev->regmap, rdev_get_drvdata(rdev),
				     min_uv, max_uv, selector);
}

static int wl2868c_get_voltage(struct regulator_dev *rdev)
{
	const struct wl2868c_ldo *ldo = rdev_get_drvdata(rdev);
	unsigned int sel;
	int ret;

	ret = regmap_read(rdev->regmap, ldo->desc.vsel_reg, &sel);
	if (ret)
		return ret;

	return sel ? ldo->base_uv + sel * WL2868C_VSTEP_UV : ldo->default_uv;
}

static const struct regulator_ops wl2868c_ops = {
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.set_voltage = wl2868c_set_voltage,
	.get_voltage = wl2868c_get_voltage,
};

static int wl2868c_register_ldo(struct device *dev, struct regmap *regmap,
			       struct device_node *node, unsigned long *seen)
{
	struct regulator_init_data *init;
	struct regulator_dev *rdev;
	struct wl2868c_ldo *ldo;
	struct regulator_config config = {
		.dev = dev,
		.regmap = regmap,
		.of_node = node,
	};
	u32 initial_uv;
	u32 dropout_uv = 80000;
	u16 offset;
	int ret;

	ret = of_property_read_u16(node, "offset", &offset);
	if (ret)
		return dev_err_probe(dev, ret, "%pOF: missing LDO offset\n", node);
	if (offset >= WL2868C_NUM_LDOS || test_and_set_bit(offset, seen))
		return dev_err_probe(dev, -EINVAL, "%pOF: invalid LDO offset %u\n",
				     node, offset);

	ldo = devm_kzalloc(dev, sizeof(*ldo), GFP_KERNEL);
	if (!ldo)
		return -ENOMEM;

	ldo->base_uv = offset < 2 ? 496000 : 1504000;
	ldo->default_uv = offset < 2 ? 1200000 : 2800000;
	ldo->desc.owner = THIS_MODULE;
	ldo->desc.type = REGULATOR_VOLTAGE;
	ldo->desc.id = offset;
	ldo->desc.n_voltages = 1;
	ldo->desc.ops = &wl2868c_ops;
	ldo->desc.vsel_reg = WL2868C_LDO_VSET + offset;
	ldo->desc.enable_reg = WL2868C_ENABLE;
	ldo->desc.enable_mask = BIT(offset);
	if (of_property_present(dev->of_node, "none-supply"))
		ldo->desc.supply_name = "none";
	of_property_read_u32(node, "min-dropout-voltage", &dropout_uv);
	ldo->desc.min_dropout_uV = dropout_uv;

	init = of_get_regulator_init_data(dev, node, &ldo->desc);
	if (!init || !init->constraints.name || init->constraints.max_uV <= ldo->base_uv)
		return dev_err_probe(dev, -EINVAL, "%pOF: missing voltage constraints\n", node);
	ldo->desc.name = init->constraints.name;
	ldo->max_uv = init->constraints.max_uV;

	if (!of_property_read_u32(node, "init-voltage", &initial_uv) && initial_uv) {
		if (initial_uv < init->constraints.min_uV || initial_uv > ldo->max_uv)
			return dev_err_probe(dev, -EINVAL, "%pOF: invalid initial voltage\n", node);
		ret = wl2868c_write_voltage(regmap, ldo, initial_uv, ldo->max_uv, NULL);
		if (ret)
			return dev_err_probe(dev, ret, "%pOF: failed to set initial voltage\n", node);
	}

	init->constraints.input_uV = ldo->max_uv;
	init->constraints.valid_ops_mask |= REGULATOR_CHANGE_STATUS | REGULATOR_CHANGE_VOLTAGE;
	config.driver_data = ldo;
	config.init_data = init;
	rdev = devm_regulator_register(dev, &ldo->desc, &config);
	if (IS_ERR(rdev))
		return dev_err_probe(dev, PTR_ERR(rdev), "%pOF: failed to register LDO\n", node);
	return 0;
}

static void wl2868c_power_off(void *data)
{
	struct wl2868c_power *power = data;

	pinctrl_select_state(power->pinctrl, power->disable);
}

static int wl2868c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct wl2868c_power *power;
	struct pinctrl_state *enable;
	struct i2c_client *pmic = client;
	static const struct regmap_config regmap_config = {
		.reg_bits = 8,
		.val_bits = 8,
	};
	struct regmap *regmap;
	unsigned long seen = 0;
	unsigned int product_id;
	int ret;
	int attempt;

	/*
	 * Vermeer's DT names this node at 0x35, but the stock driver
	 * addresses the PMIC at 0x2f. Keep the DT client as the regulator parent.
	 */
	if (client->addr != WL2868C_ADDR) {
		pmic = devm_i2c_new_dummy_device(dev, client->adapter, WL2868C_ADDR);
		if (IS_ERR(pmic))
			return dev_err_probe(dev, PTR_ERR(pmic), "failed to reserve PMIC address\n");
	}

	power = devm_kzalloc(dev, sizeof(*power), GFP_KERNEL);
	if (!power)
		return -ENOMEM;
	power->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(power->pinctrl))
		return dev_err_probe(dev, PTR_ERR(power->pinctrl), "failed to get pinctrl\n");
	power->disable = pinctrl_lookup_state(power->pinctrl, "wl2868c_disable");
	if (IS_ERR(power->disable))
		return dev_err_probe(dev, PTR_ERR(power->disable), "missing disable pin state\n");
	enable = pinctrl_lookup_state(power->pinctrl, "wl2868c_enable");
	if (IS_ERR(enable))
		return dev_err_probe(dev, PTR_ERR(enable), "missing enable pin state\n");

	ret = pinctrl_select_state(power->pinctrl, power->disable);
	if (ret)
		return dev_err_probe(dev, ret, "failed to disable PMIC\n");
	msleep(25);
	ret = devm_add_action_or_reset(dev, wl2868c_power_off, power);
	if (ret)
		return ret;
	ret = pinctrl_select_state(power->pinctrl, enable);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable PMIC\n");
	msleep(25);

	regmap = devm_regmap_init_i2c(pmic, &regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(dev, PTR_ERR(regmap), "failed to create PMIC regmap\n");
	for (attempt = 0; attempt < 4; attempt++) {
		ret = regmap_read(regmap, WL2868C_PRODUCT_ID, &product_id);
		if (!ret)
			break;
		msleep(1);
	}
	if (ret)
		return dev_err_probe(dev, ret, "failed to read product ID at 0x%02x\n", pmic->addr);

	for_each_available_child_of_node_scoped(dev->of_node, child) {
		if (!of_property_present(child, "regulator-name"))
			continue;
		ret = wl2868c_register_ldo(dev, regmap, child, &seen);
		if (ret)
			return ret;
	}
	if (!seen)
		return dev_err_probe(dev, -ENODEV, "no camera LDOs described\n");

	dev_info(dev, "camera LDOs %#lx registered, product ID %#02x at 0x%02x\n",
		 seen, product_id, pmic->addr);
	return 0;
}

static const struct of_device_id wl2868c_of_match[] = {
	{ .compatible = "onsemi,fan53870" },
	{ .compatible = "willsemi,wl2868c" },
	{ }
};
MODULE_DEVICE_TABLE(of, wl2868c_of_match);

static const struct i2c_device_id wl2868c_id[] = {
	{ "wl2868c-regulator" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, wl2868c_id);

static struct i2c_driver wl2868c_driver = {
	.driver = {
		.name = "wl2868c-regulator",
		.of_match_table = wl2868c_of_match,
	},
	.probe = wl2868c_probe,
	.id_table = wl2868c_id,
};
module_i2c_driver(wl2868c_driver);

MODULE_DESCRIPTION("WL2868C / FAN53870 camera regulators");
MODULE_LICENSE("GPL v2");
