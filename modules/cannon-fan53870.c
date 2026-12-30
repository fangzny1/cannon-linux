// SPDX-License-Identifier: GPL-2.0-only
/*
 * cannon-fan53870: Safe I2C PMIC probe/helper for Fairchild/ONSemi FAN53870@0x35
 * on Xiaomi Redmi Note 9 5G (cannon, i2c9 / dynamic bus i2c-15).
 *
 * Read-only by default on probe (logs chip ID, rev, and LDO1..7 state/enable mask).
 * Optional sysfs params allow reading/toggling LDO enable bits during sensor probing.
 */

#include <linux/clk.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#define MT6853_PIO_BASE		0x10005000
#define MT6853_GPIO_MODE6_OFF	0x360 /* GPIO48..55, 4 bits each */
#define MT6853_MCLK_MASK	0x000ffff0U /* GPIO49..52 */
#define MT6853_MCLK_MODE1	0x00011110U /* CMMCLK0..3 = mode 1 */

#define FAN53870_ADDR		0x35
#define FAN53870_REG_PID	0x00
#define FAN53870_REG_HW_REV	0x01
#define FAN53870_REG_IOUT	0x02
#define FAN53870_REG_ENABLE	0x03 /* bits 0..6 = LDO1..LDO7 enable */
#define FAN53870_REG_LDO1_V	0x04 /* 0x04..0x0a = LDO1..LDO7 VOUT */
#define FAN53870_REG_LDO7_SEQ	0x0e

static int bus_num = 15;
module_param(bus_num, int, 0444);
MODULE_PARM_DESC(bus_num, "Dynamic I2C bus number for i2c9 (default 15)");

static bool enable_vcamio;
module_param(enable_vcamio, bool, 0444);
MODULE_PARM_DESC(enable_vcamio, "Enable MT6359 vcamio 1.8V regulator while loaded");

static bool apply_stock_v;
module_param(apply_stock_v, bool, 0444);
MODULE_PARM_DESC(apply_stock_v, "Program stock FAN53870 LDO1..7 voltages on init");

static bool enable_mclk;
module_param(enable_mclk, bool, 0444);
MODULE_PARM_DESC(enable_mclk, "Enable 24MHz fcamtg{,2,3,4}_ck and GPIO49..52 mode 1");

static unsigned int ldo_init_en;
module_param(ldo_init_en, uint, 0444);
MODULE_PARM_DESC(ldo_init_en, "Initial FAN53870 ENABLE bitmask on init (default 0x00)");

static unsigned int ldo_mask;
static struct i2c_client *fan_client;
static struct regulator *vcamio_reg;
static struct clk *mclk_clks[4];
static void __iomem *pio_mode6;
static u32 saved_mode6;

static void fan_mclk_on(struct device *dev)
{
	static const u32 clk_ids[4] = { 80, 82, 84, 86 }; /* CLK_TOP_CAMTG{,2,3,4} */
	struct device_node *topck;
	struct of_phandle_args args;
	int i;

	topck = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-topckgen");
	if (!topck) {
		dev_warn(dev, "topckgen node not found\n");
		return;
	}
	for (i = 0; i < 4; i++) {
		args.np = topck;
		args.args_count = 1;
		args.args[0] = clk_ids[i];
		mclk_clks[i] = of_clk_get_from_provider(&args);
		if (IS_ERR(mclk_clks[i])) {
			dev_warn(dev, "mclk[%d] id=%u get err=%ld\n",
				 i, clk_ids[i], PTR_ERR(mclk_clks[i]));
			mclk_clks[i] = NULL;
			continue;
		}
		if (clk_prepare_enable(mclk_clks[i])) {
			dev_warn(dev, "mclk[%d] enable failed\n", i);
			clk_put(mclk_clks[i]);
			mclk_clks[i] = NULL;
		} else {
			dev_info(dev, "mclk[%d] enabled rate=%lu\n",
				 i, clk_get_rate(mclk_clks[i]));
		}
	}
	of_node_put(topck);

	pio_mode6 = ioremap(MT6853_PIO_BASE + MT6853_GPIO_MODE6_OFF, 4);
	if (pio_mode6) {
		u32 v = readl(pio_mode6);

		saved_mode6 = v;
		v = (v & ~MT6853_MCLK_MASK) | MT6853_MCLK_MODE1;
		writel(v, pio_mode6);
		dev_info(dev, "GPIO49..52 mode6: 0x%08x -> 0x%08x\n", saved_mode6, readl(pio_mode6));
	}
}

static void fan_mclk_off(void)
{
	int i;

	if (pio_mode6) {
		u32 v = readl(pio_mode6);

		v = (v & ~MT6853_MCLK_MASK) | (saved_mode6 & MT6853_MCLK_MASK);
		writel(v, pio_mode6);
		iounmap(pio_mode6);
		pio_mode6 = NULL;
	}
	for (i = 0; i < 4; i++) {
		if (mclk_clks[i]) {
			clk_disable_unprepare(mclk_clks[i]);
			clk_put(mclk_clks[i]);
			mclk_clks[i] = NULL;
		}
	}
}

static int fan_dump_regs(struct i2c_client *c)
{
	int r, i;
	u8 vals[16] = { 0 };

	for (i = 0; i < 16; i++) {
		r = i2c_smbus_read_byte_data(c, i);
		if (r < 0)
			return r;
		vals[i] = (u8)r;
	}
	dev_info(&c->dev,
		 "FAN53870@0x%02x pid=0x%02x rev=0x%02x en=0x%02x LDO1-7=%02x %02x %02x %02x %02x %02x %02x\n",
		 c->addr, vals[0], vals[1], vals[FAN53870_REG_ENABLE],
		 vals[4], vals[5], vals[6], vals[7], vals[8], vals[9], vals[10]);
	ldo_mask = vals[FAN53870_REG_ENABLE];
	return 0;
}

static int fan_set_enable(const char *val, const struct kernel_param *kp)
{
	unsigned int mask;
	int ret;

	if (!fan_client)
		return -ENODEV;
	ret = kstrtouint(val, 0, &mask);
	if (ret)
		return ret;
	mask &= 0x7f; /* bits 0..6 = LDO1..7 */
	ret = i2c_smbus_write_byte_data(fan_client, FAN53870_REG_ENABLE, (u8)mask);
	if (ret < 0)
		return ret;
	ldo_mask = mask;
	dev_info(&fan_client->dev, "FAN53870 enable set to 0x%02x\n", mask);
	return 0;
}

static int fan_get_enable(char *buf, const struct kernel_param *kp)
{
	if (!fan_client)
		return sysfs_emit(buf, "nodev\n");
	return sysfs_emit(buf, "0x%02x\n",
			  i2c_smbus_read_byte_data(fan_client, FAN53870_REG_ENABLE));
}

static const struct kernel_param_ops fan_enable_ops = {
	.set = fan_set_enable,
	.get = fan_get_enable,
};
module_param_cb(ldo_enable, &fan_enable_ops, NULL, 0644);

static int __init cannon_fan53870_init(void)
{
	struct i2c_adapter *adap;
	struct i2c_board_info info = {
		I2C_BOARD_INFO("cannon-fan53870", FAN53870_ADDR),
	};
	int ret;

	adap = i2c_get_adapter(bus_num);
	if (!adap) {
		pr_err("cannon-fan53870: i2c-%d not found\n", bus_num);
		return -ENODEV;
	}
	fan_client = i2c_new_client_device(adap, &info);
	i2c_put_adapter(adap);
	if (IS_ERR(fan_client)) {
		ret = PTR_ERR(fan_client);
		fan_client = NULL;
		return ret;
	}
	if (apply_stock_v) {
		static const u8 stock_v[7] = { 0x8f, 0x95, 0xb2, 0xb2, 0xb2, 0xb2, 0xb2 };
		int i;

		for (i = 0; i < 7; i++)
			i2c_smbus_write_byte_data(fan_client, FAN53870_REG_LDO1_V + i, stock_v[i]);
	}
	if (ldo_init_en)
		i2c_smbus_write_byte_data(fan_client, FAN53870_REG_ENABLE, (u8)(ldo_init_en & 0x7f));
	if (enable_vcamio) {
		struct regulator *reg = regulator_get_optional(NULL, "vcamio");

		if (!IS_ERR(reg)) {
			if (regulator_get_voltage(reg) != 1800000)
				regulator_set_voltage(reg, 1800000, 1800000);
			if (!regulator_enable(reg)) {
				vcamio_reg = reg;
				dev_info(&fan_client->dev, "vcamio 1.8V enabled\n");
			} else {
				dev_warn(&fan_client->dev, "vcamio enable failed\n");
				regulator_put(reg);
			}
		} else {
			dev_warn(&fan_client->dev, "vcamio get failed: %ld\n", PTR_ERR(reg));
		}
	}
	if (enable_mclk)
		fan_mclk_on(&fan_client->dev);
	ret = fan_dump_regs(fan_client);
	if (ret) {
		dev_err(&fan_client->dev, "FAN53870 reg read failed: %d\n", ret);
		fan_mclk_off();
		if (vcamio_reg) {
			regulator_disable(vcamio_reg);
			regulator_put(vcamio_reg);
			vcamio_reg = NULL;
		}
		i2c_unregister_device(fan_client);
		fan_client = NULL;
		return ret;
	}
	return 0;
}

static void __exit cannon_fan53870_exit(void)
{
	fan_mclk_off();
	if (fan_client) {
		i2c_smbus_write_byte_data(fan_client, FAN53870_REG_ENABLE, 0x00);
		i2c_unregister_device(fan_client);
		fan_client = NULL;
	}
	if (vcamio_reg) {
		regulator_disable(vcamio_reg);
		regulator_put(vcamio_reg);
		vcamio_reg = NULL;
	}
}

module_init(cannon_fan53870_init);
module_exit(cannon_fan53870_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Xiaomi cannon FAN53870 camera PMIC probe helper");
