// SPDX-License-Identifier: GPL-2.0-only
/*
 * cannon-fan53870: Safe I2C PMIC probe/helper for Fairchild/ONSemi FAN53870@0x35
 * on Xiaomi Redmi Note 9 5G (cannon, i2c9 / dynamic bus i2c-15).
 *
 * Read-only by default on probe (logs chip ID, rev, and LDO1..7 state/enable mask).
 * Optional sysfs params allow reading/toggling LDO enable bits during sensor probing.
 */

#include <linux/i2c.h>
#include <linux/module.h>

#define FAN53870_ADDR		0x35
#define FAN53870_REG_PID	0x00
#define FAN53870_REG_HW_REV	0x01
#define FAN53870_REG_UVLO	0x02
#define FAN53870_REG_ENABLE	0x0e
#define FAN53870_REG_LDO1_V	0x03 /* 0x03..0x09 = LDO1..LDO7 */

static int bus_num = 15;
module_param(bus_num, int, 0444);
MODULE_PARM_DESC(bus_num, "Dynamic I2C bus number for i2c9 (default 15)");

static unsigned int ldo_mask;
static struct i2c_client *fan_client;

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
		 vals[3], vals[4], vals[5], vals[6], vals[7], vals[8], vals[9]);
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
	ret = fan_dump_regs(fan_client);
	if (ret) {
		dev_err(&fan_client->dev, "FAN53870 reg read failed: %d\n", ret);
		i2c_unregister_device(fan_client);
		fan_client = NULL;
		return ret;
	}
	return 0;
}

static void __exit cannon_fan53870_exit(void)
{
	if (fan_client) {
		i2c_unregister_device(fan_client);
		fan_client = NULL;
	}
}

module_init(cannon_fan53870_init);
module_exit(cannon_fan53870_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Xiaomi cannon FAN53870 camera PMIC probe helper");
