// SPDX-License-Identifier: GPL-2.0-only
/*
 * Temperature sensor of the Intel xRX500 SoCs (GRX350, GRX550)
 *
 * Copyright (C) 2026 Marc Torlo <github@torlo.de>
 *
 * The sensor has two registers in the chiptop block. It does not run by
 * itself: it is powered up, a conversion is started, and the reading is
 * there when the data register says so. The sequence and the conversion of
 * the reading into a temperature are those of the vendor's thermal driver
 * (ltq_thermal.c in Intel's UGW).
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/math64.h>
#include <linux/mfd/syscon.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#define XRX500_TS_CTRL		0x100
#define XRX500_TS_CTRL_START	BIT(0)
/* The vendor driver clears this bit once. What it does is not known. */
#define XRX500_TS_CTRL_BIT3	BIT(3)
#define XRX500_TS_CTRL_CHANNEL	GENMASK(10, 8)
#define XRX500_TS_CTRL_OFF	BIT(11)

#define XRX500_TS_DATA		0x104
#define XRX500_TS_DATA_CODE	GENMASK(11, 0)
#define XRX500_TS_DATA_VALID	BIT(31)

struct xrx500_temp {
	struct regmap *regmap;
	struct mutex lock;	/* one conversion at a time */
};

static int xrx500_temp_convert_once(struct xrx500_temp *ts, int channel,
				    u32 *code)
{
	u32 data;
	int ret, err;

	ret = regmap_update_bits(ts->regmap, XRX500_TS_CTRL,
				 XRX500_TS_CTRL_CHANNEL | XRX500_TS_CTRL_OFF |
				 XRX500_TS_CTRL_START,
				 FIELD_PREP(XRX500_TS_CTRL_CHANNEL, channel));
	if (ret)
		return ret;
	usleep_range(160, 300);

	ret = regmap_set_bits(ts->regmap, XRX500_TS_CTRL, XRX500_TS_CTRL_START);
	if (!ret) {
		usleep_range(100, 200);
		ret = regmap_read_poll_timeout(ts->regmap, XRX500_TS_DATA, data,
					       data & XRX500_TS_DATA_VALID,
					       100, 50000);
	}

	/* Whatever happened: no conversion, powered down */
	err = regmap_update_bits(ts->regmap, XRX500_TS_CTRL,
				 XRX500_TS_CTRL_OFF | XRX500_TS_CTRL_START,
				 XRX500_TS_CTRL_OFF);
	if (!ret)
		ret = err;
	if (!ret)
		*code = FIELD_GET(XRX500_TS_DATA_CODE, data);

	return ret;
}

/*
 * Once in some ten thousand conversions the sensor does not come up with a
 * reading. Why is not known; the vendor's driver has an error path for it as
 * well. The sensor is powered down after every conversion, so the second one
 * starts from the same state as any other.
 */
static int xrx500_temp_convert(struct xrx500_temp *ts, int channel, u32 *code)
{
	int ret;

	mutex_lock(&ts->lock);
	ret = xrx500_temp_convert_once(ts, channel, code);
	if (ret == -ETIMEDOUT)
		ret = xrx500_temp_convert_once(ts, channel, code);
	mutex_unlock(&ts->lock);

	return ret;
}

/*
 * The reading falls as the temperature rises: 3800 is -40 degrees Celsius
 * and 3421 is 125, with a curve in between. Result in millidegrees.
 */
static long xrx500_temp_from_code(u32 code)
{
	s64 a = (s64)code - 3800;
	s64 b = (s64)code - 3421;

	return div_s64(-40000000 - 435356 * a - 360 * a * b, 1000);
}

static int xrx500_temp_read(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, long *val)
{
	struct xrx500_temp *ts = dev_get_drvdata(dev);
	u32 code;
	int ret;

	ret = xrx500_temp_convert(ts, channel, &code);
	if (ret)
		return ret;

	*val = xrx500_temp_from_code(code);

	return 0;
}

static const struct hwmon_channel_info * const xrx500_temp_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_REGISTER_TZ),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_ops xrx500_temp_ops = {
	.visible = 0444,
	.read = xrx500_temp_read,
};

static const struct hwmon_chip_info xrx500_temp_chip = {
	.ops = &xrx500_temp_ops,
	.info = xrx500_temp_info,
};

static int xrx500_temp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xrx500_temp *ts;
	struct device *hwmon;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->regmap = syscon_regmap_lookup_by_phandle(dev->of_node,
						     "intel,syscon");
	if (IS_ERR(ts->regmap))
		return dev_err_probe(dev, PTR_ERR(ts->regmap),
				     "no chiptop registers\n");

	ret = devm_mutex_init(dev, &ts->lock);
	if (ret)
		return ret;

	/* As the vendor driver leaves it between two conversions */
	ret = regmap_update_bits(ts->regmap, XRX500_TS_CTRL,
				 XRX500_TS_CTRL_START | XRX500_TS_CTRL_BIT3 |
				 XRX500_TS_CTRL_OFF, XRX500_TS_CTRL_OFF);
	if (ret)
		return ret;

	hwmon = devm_hwmon_device_register_with_info(dev, "xrx500_temp", ts,
						     &xrx500_temp_chip, NULL);

	return PTR_ERR_OR_ZERO(hwmon);
}

static const struct of_device_id xrx500_temp_of_match[] = {
	{ .compatible = "intel,xrx500-temp" },
	{ }
};
MODULE_DEVICE_TABLE(of, xrx500_temp_of_match);

static struct platform_driver xrx500_temp_driver = {
	.probe = xrx500_temp_probe,
	.driver = {
		.name = "xrx500-temp",
		.of_match_table = xrx500_temp_of_match,
	},
};
module_platform_driver(xrx500_temp_driver);

MODULE_AUTHOR("Marc Torlo <github@torlo.de>");
MODULE_DESCRIPTION("Temperature sensor of the Intel xRX500 SoCs");
MODULE_LICENSE("GPL");
