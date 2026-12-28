// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MT6359 battery voltage monitor.
 *
 * The MT6359 AUXADC exposes the battery voltage through the "batt_v"
 * channel.  This driver exposes it as a simple battery power_supply so
 * userspace can show voltage/capacity/status.  Capacity is a linear
 * interpolation of the pack voltage; this is intentionally conservative
 * until the MT6359 fuel-gauge path is ported.
 */

#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/kstrtox.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/reboot.h>
#include <linux/rtc.h>
#include <linux/regmap.h>
#include <linux/sysfs.h>

/* MT6359 FGADC registers (from the vendor mt6359 register map). */
#define MT6359_FGADC_CON1		0x0d0a
#define MT6359_FGADC_CAR_CON0		0x0d16
#define MT6359_FGADC_CAR_CON1		0x0d18
#define MT6359_FGADC_CUR_CON0		0x0d8a

#define MT6359_FGADC_CON1_SW_READ_PRE	BIT(0)
#define MT6359_FGADC_CON1_SW_CLEAR	BIT(3)
#define MT6359_FGADC_CON1_LATCHDATA_ST	BIT(15)

#define MT6359_FG_UNIT_CHARGE		85
#define MT6359_FG_UNIT_FGCURRENT	610352
#define MT6359_FG_CAR_TUNE		175
#define MT6359_FG_CHARGE_FULL_UAH	4022000
#define MT6359_FG_CHARGE_FULL_DESIGN_UAH	4020000
#define MT6359_RTC_PDN1			0x05b4
#define MT6359_RTC_PROT			0x05bc
#define MT6359_RTC_WRTGR		0x05c2
#define MT6359_RTC_BBPU			0x0588
#define MT6359_RTC_PROT_UNLOCK1		0x586a
#define MT6359_RTC_PROT_UNLOCK2		0x9136
#define MT6359_RTC_BBPU_CBUSY		BIT(6)
#define MT6359_RTC_PDN1_FAST_BOOT	BIT(13)

struct mt6359_battery {
	struct device *dev;
	struct iio_channel *batt_v;
	struct iio_channel *batt_temp;
	struct regmap *regmap;
	int charge_base_uah;
};

static int mt6359_battery_voltage(struct mt6359_battery *bat)
{
	int ret, processed;

	ret = iio_read_channel_processed(bat->batt_v, &processed);
	if (ret)
		return ret;

	/* MT6359 batt_v reports in 0.01 mV units. */
	return processed / 100;
}

static int mt6359_battery_temperature(struct mt6359_battery *bat)
{
	static const struct {
		int temp;
		int resistance;
	} ntc[] = {
		{ -40, 1747920 }, { -35, 1245428 }, { -30, 898485 },
		{ -25, 655802 },  { -20, 483954 },  { -15, 360850 },
		{ -10, 271697 },  { -5, 206463 },   { 0, 158214 },
		{ 5, 122259 },    { 10, 95227 },    { 15, 74730 },
		{ 20, 59065 },    { 25, 47000 },    { 30, 37643 },
		{ 35, 30334 },    { 40, 24591 },    { 45, 20048 },
		{ 50, 16433 },    { 55, 13539 },    { 60, 11210 },
	};
	int raw, ret, i, v_mv;
	s64 r_ntc;

	if (!bat->batt_temp)
		return 0;

	ret = iio_read_channel_raw(bat->batt_temp, &raw);
	if (ret < 0 || raw < 0)
		return 0;

	v_mv = raw * 4500 / 4096;
	if (v_mv >= 1800)
		return 0;

	/* 47K NTC with a 61.9K pull-up to 1.8V. */
	r_ntc = (s64)61900 * v_mv / (1800 - v_mv);
	if (r_ntc >= ntc[0].resistance)
		return ntc[0].temp * 10;
	if (r_ntc <= ntc[ARRAY_SIZE(ntc) - 1].resistance)
		return ntc[ARRAY_SIZE(ntc) - 1].temp * 10;

	for (i = 1; i < ARRAY_SIZE(ntc); i++) {
		if (r_ntc >= ntc[i].resistance) {
			int dr = ntc[i - 1].resistance - ntc[i].resistance;
			int dt = ntc[i - 1].temp - ntc[i].temp;

			return (ntc[i].temp +
				DIV_ROUND_CLOSEST((r_ntc - ntc[i].resistance) * dt,
						  dr)) * 10;
		}
	}

	return 0;
}

static int mt6359_battery_fg_ready(struct mt6359_battery *bat, bool ready)
{
	unsigned int val;
	int i, ret;

	for (i = 0; i < 100; i++) {
		ret = regmap_read(bat->regmap, MT6359_FGADC_CON1, &val);
		if (ret)
			return ret;

		if (!!(val & MT6359_FGADC_CON1_LATCHDATA_ST) == ready)
			return 0;

		usleep_range(1000, 2000);
	}

	return -ETIMEDOUT;
}

static int mt6359_battery_car(struct mt6359_battery *bat)
{
	unsigned int lo, hi;
	u32 raw;
	s64 value;
	bool negative;
	int ret;

	if (!bat->regmap)
		return -ENODEV;

	ret = regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
				 MT6359_FGADC_CON1_SW_READ_PRE,
				 MT6359_FGADC_CON1_SW_READ_PRE);
	if (ret)
		return ret;

	ret = mt6359_battery_fg_ready(bat, true);
	if (ret)
		goto out_pre;

	ret = regmap_read(bat->regmap, MT6359_FGADC_CAR_CON0, &lo);
	if (!ret)
		ret = regmap_read(bat->regmap, MT6359_FGADC_CAR_CON1, &hi);
	if (ret)
		goto out_pre;

	raw = (lo & 0xffff) | ((hi & 0x7fff) << 16);
	negative = !!(hi & 0x8000);

	regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
			   MT6359_FGADC_CON1_SW_READ_PRE |
			   MT6359_FGADC_CON1_SW_CLEAR,
			   MT6359_FGADC_CON1_SW_CLEAR);
	mt6359_battery_fg_ready(bat, false);
	regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
			   MT6359_FGADC_CON1_SW_CLEAR, 0);

	if (!raw)
		return 0;

	if (negative) {
		value = (s64)raw - 0x7fffffff;
		value = value - value * 2;
	} else {
		value = raw;
	}

	value = value * MT6359_FG_UNIT_CHARGE / 1000;
	value = (value / 10 + 5) / 10;
	if (negative)
		value = value - value * 2;

	/* 0.1 mAh -> uAh */
	value *= 100;
	value = value * MT6359_FG_CAR_TUNE / 1000;
	if (value > MT6359_FG_CHARGE_FULL_UAH * 2 ||
	    value < -MT6359_FG_CHARGE_FULL_UAH * 2)
		return 0;

	return (int)value;

out_pre:
	regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
			   MT6359_FGADC_CON1_SW_READ_PRE, 0);
	return ret;
}

static int mt6359_battery_current(struct mt6359_battery *bat)
{
	unsigned int val;
	s64 current_ma;
	int ret;

	if (!bat->regmap)
		return 0;

	ret = regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
				 MT6359_FGADC_CON1_SW_READ_PRE,
				 MT6359_FGADC_CON1_SW_READ_PRE);
	if (ret)
		return 0;

	ret = mt6359_battery_fg_ready(bat, true);
	if (!ret) {
		ret = regmap_read(bat->regmap, MT6359_FGADC_CUR_CON0, &val);
		regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
				   MT6359_FGADC_CON1_SW_READ_PRE |
				   MT6359_FGADC_CON1_SW_CLEAR,
				   MT6359_FGADC_CON1_SW_CLEAR);
		mt6359_battery_fg_ready(bat, false);
		regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
				   MT6359_FGADC_CON1_SW_CLEAR, 0);
	} else {
		regmap_update_bits(bat->regmap, MT6359_FGADC_CON1,
				   MT6359_FGADC_CON1_SW_READ_PRE, 0);
		return 0;
	}

	if (ret)
		return 0;

	current_ma = (s64)(s16)val * MT6359_FG_UNIT_FGCURRENT;
	current_ma = div_s64(current_ma, 100000);
	current_ma = current_ma * MT6359_FG_CAR_TUNE / 1000;
	if (current_ma > 10000 || current_ma < -10000)
		return 0;

	return (int)(current_ma * 1000);
}

static int mt6359_battery_capacity(int voltage_uv)
{
	static const int volt[] = {
		4200000, 4100000, 4000000, 3900000, 3800000,
		3700000, 3600000, 3500000, 3400000, 3300000,
	};
	static const int cap[] = {
		100, 90, 80, 65, 50, 30, 15, 5, 1, 0,
	};
	int i;

	if (voltage_uv >= volt[0])
		return 100;
	if (voltage_uv <= volt[ARRAY_SIZE(volt) - 1])
		return 0;

	for (i = 0; i < ARRAY_SIZE(volt) - 1; i++) {
		if (voltage_uv >= volt[i + 1]) {
			int dv = volt[i] - volt[i + 1];
			int dc = cap[i] - cap[i + 1];

			return cap[i + 1] +
			       DIV_ROUND_CLOSEST((voltage_uv - volt[i + 1]) * dc, dv);
		}
	}

	return 0;
}

static int mt6359_battery_charge_counter(struct mt6359_battery *bat)
{
	int car, voltage, capacity;
	s64 total;

	if (!bat->charge_base_uah) {
		voltage = mt6359_battery_voltage(bat);
		if (voltage > 0) {
			capacity = mt6359_battery_capacity(voltage);
			bat->charge_base_uah =
				(s64)capacity * MT6359_FG_CHARGE_FULL_UAH / 100;
		}
	}

	if (!bat->charge_base_uah)
		return -ENODEV;

	car = mt6359_battery_car(bat);
	if (car == -ENODEV)
		return -ENODEV;

	/* The hardware CAR is relative to the last gauge reset. */
	if (abs(car) > MT6359_FG_CHARGE_FULL_UAH / 2)
		car = 0;

	total = (s64)bat->charge_base_uah + car;
	if (total < 0)
		total = 0;
	if (total > MT6359_FG_CHARGE_FULL_UAH)
		total = MT6359_FG_CHARGE_FULL_UAH;

	return (int)total;
}

static int mt6359_battery_status(struct mt6359_battery *bat)
{
	struct power_supply *chg;
	union power_supply_propval val = { 0 };
	int status;

	chg = power_supply_get_by_name("mt6360-chg.3.auto");
	if (!chg)
		return POWER_SUPPLY_STATUS_DISCHARGING;

	if (!power_supply_get_property(chg, POWER_SUPPLY_PROP_STATUS, &val)) {
		status = val.intval;
		power_supply_put(chg);

		if (status == POWER_SUPPLY_STATUS_CHARGING ||
		    status == POWER_SUPPLY_STATUS_FULL ||
		    status == POWER_SUPPLY_STATUS_DISCHARGING ||
		    status == POWER_SUPPLY_STATUS_NOT_CHARGING)
			return status;

		return POWER_SUPPLY_STATUS_DISCHARGING;
	}

	power_supply_put(chg);
	return POWER_SUPPLY_STATUS_DISCHARGING;
}

static int mt6359_battery_get_property(struct power_supply *psy,
				       enum power_supply_property psp,
				       union power_supply_propval *val)
{
	struct mt6359_battery *bat = power_supply_get_drvdata(psy);
	int voltage, ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = mt6359_battery_status(bat);
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = mt6359_battery_voltage(bat);
		if (ret < 0)
			return ret;
		val->intval = ret;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		ret = mt6359_battery_charge_counter(bat);
		if (ret >= 0) {
			val->intval = DIV_ROUND_CLOSEST(ret * 100,
							MT6359_FG_CHARGE_FULL_UAH);
			return 0;
		}

		ret = mt6359_battery_voltage(bat);
		if (ret < 0)
			return ret;
		val->intval = mt6359_battery_capacity(ret);
		return 0;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = mt6359_battery_charge_counter(bat);
		if (ret < 0) {
			val->intval = 0;
			return 0;
		}

		val->intval = mt6359_battery_current(bat);
		/*
		 * The FG current register is not calibrated on this boot
		 * chain (it reports values far above the charger limit).
		 * Do not expose an obviously bogus current to userspace.
		 */
		if (abs(val->intval) > 1000000)
			val->intval = 0;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		ret = mt6359_battery_charge_counter(bat);
		val->intval = ret >= 0 ? ret : 0;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = MT6359_FG_CHARGE_FULL_UAH;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = MT6359_FG_CHARGE_FULL_DESIGN_UAH;
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = mt6359_battery_temperature(bat);
		return 0;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = "MT6359";
		return 0;
	case POWER_SUPPLY_PROP_MANUFACTURER:
		val->strval = "MediaTek";
		return 0;
	default:
		return -EINVAL;
	}
}

static int mt6359_battery_rtc_trigger(struct mt6359_battery *bat)
{
	unsigned int val;
	int i, ret;

	ret = regmap_write(bat->regmap, MT6359_RTC_WRTGR, 1);
	if (ret)
		return ret;

	for (i = 0; i < 100; i++) {
		ret = regmap_read(bat->regmap, MT6359_RTC_BBPU, &val);
		if (ret)
			return ret;
		if (!(val & MT6359_RTC_BBPU_CBUSY))
			return 0;
		usleep_range(100, 200);
	}

	return -ETIMEDOUT;
}

/* Set/clear the RTC PDN1 FAST_BOOT bit (LK menu on the next cold boot). */
static int mt6359_battery_fastboot_set(struct mt6359_battery *bat, bool on)
{
	unsigned int val;
	int ret;

	if (!bat->regmap)
		return -ENODEV;

	/* Unlock the RTC write interface, like the LK does. */
	ret = regmap_write(bat->regmap, MT6359_RTC_PROT,
			   MT6359_RTC_PROT_UNLOCK1);
	if (ret)
		return ret;
	ret = mt6359_battery_rtc_trigger(bat);
	if (ret)
		return ret;
	ret = regmap_write(bat->regmap, MT6359_RTC_PROT,
			   MT6359_RTC_PROT_UNLOCK2);
	if (ret)
		return ret;
	ret = mt6359_battery_rtc_trigger(bat);
	if (ret)
		return ret;

	ret = regmap_read(bat->regmap, MT6359_RTC_PDN1, &val);
	if (ret)
		return ret;
	if (on)
		val |= MT6359_RTC_PDN1_FAST_BOOT;
	else
		val &= ~MT6359_RTC_PDN1_FAST_BOOT;
	ret = regmap_write(bat->regmap, MT6359_RTC_PDN1, val);
	if (ret)
		return ret;
	return mt6359_battery_rtc_trigger(bat);
}

/* 冷启动进 LK：置好 RTC FAST_BOOT 位后真正断电，并让 RTC 5 秒后自动唤醒。
 * 不能用 kernel_restart()：热重启不会给 PMIC/外设断电，MT6785 上 SD/USB/DSI
 * 会保留 Linux 留下的状态，LK 交棒后 Linux 常常起不来。
 * 断电 + RTC 唤醒等价于"长按电源关机再开机"，是已知可靠的冷启动路径。 */
static void armdeck_cold_reboot_to_lk(void)
{
	struct rtc_device *rtc;
	struct rtc_wkalrm alm;
	struct rtc_time tm;

	rtc = rtc_class_open("rtc0");
	if (rtc) {
		if (rtc_read_time(rtc, &tm) == 0) {
			rtc_time64_to_tm(rtc_tm_to_time64(&tm) + 5, &tm);
			memset(&alm, 0, sizeof(alm));
			alm.enabled = 1;
			alm.time = tm;
			rtc_set_alarm(rtc, &alm);
		}
		rtc_class_close(rtc);
	}
	kernel_power_off();
}

static ssize_t bootloader_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct mt6359_battery *bat = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	if (!bat || !bat->regmap)
		return -ENODEV;
	ret = regmap_read(bat->regmap, MT6359_RTC_PDN1, &val);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", !!(val & MT6359_RTC_PDN1_FAST_BOOT));
}

static ssize_t bootloader_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct mt6359_battery *bat = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;
	if (!bat || !bat->regmap)
		return -ENODEV;

	ret = mt6359_battery_fastboot_set(bat, enable);
	if (ret)
		return ret;

	if (!enable) {
		dev_info(dev, "RTC fastboot bit cleared\n");
		return count;
	}

	dev_info(dev, "RTC fastboot bit set, power off + RTC wake into LK in 5s\n");
	armdeck_cold_reboot_to_lk();
	return count;
}

static DEVICE_ATTR_RW(bootloader);

static struct attribute *mt6359_battery_attrs[] = {
	&dev_attr_bootloader.attr,
	NULL,
};

static const struct attribute_group mt6359_battery_group = {
	.attrs = mt6359_battery_attrs,
};

static enum power_supply_property mt6359_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_MANUFACTURER,
};

static int mt6359_battery_probe(struct platform_device *pdev)
{
	struct mt6359_battery *bat;
	struct power_supply_config cfg = { };
	struct power_supply_desc *desc;
	struct power_supply *psy;
	struct device_node *pmic_np;
	struct platform_device *pmic_pdev;

	bat = devm_kzalloc(&pdev->dev, sizeof(*bat), GFP_KERNEL);
	if (!bat)
		return -ENOMEM;

	bat->dev = &pdev->dev;
	bat->batt_v = devm_iio_channel_get(&pdev->dev, "batt-v");
	if (IS_ERR(bat->batt_v))
		return dev_err_probe(&pdev->dev, PTR_ERR(bat->batt_v),
				     "failed to get batt-v channel\n");

	bat->batt_temp = devm_iio_channel_get(&pdev->dev, "batt-temp");
	if (IS_ERR(bat->batt_temp)) {
		int ret = PTR_ERR(bat->batt_temp);

		if (ret == -EPROBE_DEFER)
			return ret;
		dev_info(&pdev->dev, "no batt-temp channel (%d)\n", ret);
		bat->batt_temp = NULL;
	}

	pmic_np = of_parse_phandle(pdev->dev.of_node, "mediatek,pmic", 0);
	if (pmic_np) {
		pmic_pdev = of_find_device_by_node(pmic_np);
		if (pmic_pdev) {
			/*
			 * The MT6397 MFD gets its regmap from the SoC PMIC
			 * wrapper (the parent of the pmic device), not from
			 * the pmic device itself.
			 */
			bat->regmap = dev_get_regmap(pmic_pdev->dev.parent,
						     NULL);
			if (!bat->regmap)
				bat->regmap = dev_get_regmap(&pmic_pdev->dev,
							     NULL);
			platform_device_put(pmic_pdev);
		}
		of_node_put(pmic_np);
	}

	if (!bat->regmap)
		dev_warn(&pdev->dev,
			 "no PMIC regmap, fuel-gauge fields unavailable\n");

	desc = devm_kzalloc(&pdev->dev, sizeof(*desc), GFP_KERNEL);
	if (!desc)
		return -ENOMEM;

	desc->name = "battery";
	desc->type = POWER_SUPPLY_TYPE_BATTERY;
	desc->properties = mt6359_battery_props;
	desc->num_properties = ARRAY_SIZE(mt6359_battery_props);
	desc->get_property = mt6359_battery_get_property;

	cfg.drv_data = bat;
	cfg.fwnode = dev_fwnode(&pdev->dev);

	psy = devm_power_supply_register(&pdev->dev, desc, &cfg);
	if (IS_ERR(psy))
		return dev_err_probe(&pdev->dev, PTR_ERR(psy),
				     "failed to register battery power supply\n");

	platform_set_drvdata(pdev, bat);

	/* A previous `echo 1 > bootloader` (reboot-lk test) must not leak into
	 * the next cold reboot.  LK has already consumed the bit by the time
	 * Linux probes, so clearing it here is safe. */
	if (bat->regmap) {
		int ret = mt6359_battery_fastboot_set(bat, false);

		if (ret)
			dev_warn(&pdev->dev,
				 "failed to clear stale RTC fastboot bit: %d\n",
				 ret);
		else
			dev_info(&pdev->dev, "cleared stale RTC fastboot bit\n");
	}

	return devm_device_add_group(&pdev->dev, &mt6359_battery_group);
}

static const struct of_device_id mt6359_battery_of_match[] = {
	{ .compatible = "mediatek,mt6359-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6359_battery_of_match);

static struct platform_driver mt6359_battery_driver = {
	.probe = mt6359_battery_probe,
	.driver = {
		.name = "mt6359-battery",
		.of_match_table = mt6359_battery_of_match,
	},
};
module_platform_driver(mt6359_battery_driver);

MODULE_DESCRIPTION("MediaTek MT6359 battery voltage monitor");
MODULE_LICENSE("GPL v2");
