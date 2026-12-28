// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 ArmDeck
/*
 * AYANEO Pocket Air Mini 的 MediaTek MTK 手柄驱动。
 * MediaTek MTK gamepad driver for AYANEO Pocket Air Mini.
 *
 * 手柄 MCU 是 0x48 上的 SGM58031 兼容 I2C ADC。两个扳机（霍尔）通道
 * The gamepad MCU is an SGM58031-compatible I2C ADC at 0x48. The two trigger (Hall) channels
 * 走 I2C，四个摇杆轴走 AP AUXADC；按键 GPIO 也由本驱动解析，最终
 * use I2C, the four stick axes use AP AUXADC; button GPIOs are also parsed by this driver and finally
 * 统一注册为一个 input_dev。
 * registered together as one input_dev.
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define MTK_GP_POLL_MS		8
#define SGM_REG_CONV		0x00
#define SGM_REG_CFG		0x01
#define SGM_CFG_L2		0xc3e2
#define SGM_CFG_R2		0xd3e2

enum mtk_gamepad_mode {
	MTK_GP_MODE_ANALOG = 0,
	MTK_GP_MODE_BUTTON,
	MTK_GP_MODE_BOTH,
};

struct mtk_button {
	struct gpio_desc *gpiod;
	u32 code;
	unsigned int threshold;
	unsigned int count;
	int last;
	int reported;
};

struct mtk_gamepad {
	struct i2c_client *client;
	struct regmap *regmap;
	struct input_dev *input;
	struct regulator *vcc;
	struct gpio_desc *enable;
	struct gpio_desc *rdy;
	int rdy_irq;
	struct completion done;
	int poll_ms;
	int mode;
	bool l2_pressed;
	bool r2_pressed;
	struct iio_channel *stk[4];
	bool stk_logged;
	struct mtk_button *buttons;
	int nbuttons;
	bool normalized;
	struct delayed_work btn_work;
	struct delayed_work stick_work;
	struct delayed_work trig_work;
};

static const struct regmap_config mtk_gamepad_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.max_register = 0x0f,
	.cache_type = REGCACHE_NONE,
};

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct mtk_gamepad *gp = i2c_get_clientdata(to_i2c_client(dev));
	const char *mode;

	if (!gp)
		return -ENODEV;
	mode = gp->mode == MTK_GP_MODE_BUTTON ? "button" :
	       gp->mode == MTK_GP_MODE_BOTH ? "both" : "analog";
	return sysfs_emit(buf, "%s\n", mode);
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct mtk_gamepad *gp = i2c_get_clientdata(to_i2c_client(dev));
	int mode;

	if (!gp)
		return -ENODEV;
	if (sysfs_streq(buf, "analog"))
		mode = MTK_GP_MODE_ANALOG;
	else if (sysfs_streq(buf, "button"))
		mode = MTK_GP_MODE_BUTTON;
	else if (sysfs_streq(buf, "both"))
		mode = MTK_GP_MODE_BOTH;
	else
		return -EINVAL;

	if (gp->input) {
		input_report_key(gp->input, BTN_TL2, 0);
		input_report_key(gp->input, BTN_TR2, 0);
		input_sync(gp->input);
	}
	gp->mode = mode;
	gp->l2_pressed = false;
	gp->r2_pressed = false;
	return count;
}
static DEVICE_ATTR_RW(mode);

static struct attribute *mtk_gamepad_attrs[] = {
	&dev_attr_mode.attr,
	NULL,
};

static const struct attribute_group mtk_gamepad_attr_group = {
	.attrs = mtk_gamepad_attrs,
};

static int mtk_gamepad_read_adc(struct mtk_gamepad *gp, u16 cfg)
{
	unsigned int val;
	int ret;

	ret = regmap_write(gp->regmap, SGM_REG_CFG, cfg);
	if (ret)
		return ret;
	msleep(20);
	ret = regmap_read(gp->regmap, SGM_REG_CONV, &val);
	if (ret)
		return ret;
	return (s16)val;
}

/*
 * Air Mini 的摇杆是 AP AUXADC 原始值（0..4095，实测中心不是中点）。
 * Air Mini stick axes are raw AP AUXADC values (0..4095; measured center is not midpoint).
 * 归一化成标准 Linux ABS：-32767..32767，中心 0；Y 轴向上为负。
 * Normalize to standard Linux ABS: -32767..32767, center 0; Y axis is negative upward.
 * 这样 InputPlumber / SDL / switchp 都不用再自己校准。
 * This way InputPlumber / SDL / switchp do not need their own calibration.
 */
struct mtk_stick_cal {
	int min;
	int center;
	int max;
	bool invert;
};

static const struct mtk_stick_cal mtk_stick_cal[4] = {
	{  954, 2170, 3143, false },	/* ABS_X  */
	{ 1111, 2040, 3073, true  },	/* ABS_Y  */
	{ 1166, 2119, 3220, false },	/* ABS_RX */
	{ 1237, 2143, 3121, true  },	/* ABS_RY */
};

static int mtk_gamepad_map_stick(const struct mtk_stick_cal *c, int raw)
{
	long out;

	if (raw >= c->center)
		out = 32767L * (raw - c->center) / (c->max - c->center);
	else
		out = -32767L * (c->center - raw) / (c->center - c->min);

	/* 约 6% 死区，匹配旧 gamepad-xboxd 的自适应死区 */
	/* About 6% deadzone, matching the old gamepad-xboxd adaptive deadzone */
	if (out > -2000 && out < 2000)
		out = 0;
	if (c->invert)
		out = -out;
	if (out < -32767)
		out = -32767;
	if (out > 32767)
		out = 32767;
	return (int)out;
}

static void mtk_gamepad_btn_poll(struct work_struct *work)
{
	struct mtk_gamepad *gp = container_of(to_delayed_work(work),
					      struct mtk_gamepad, btn_work);
	bool sync = false;
	int i;

	for (i = 0; i < gp->nbuttons; i++) {
		struct mtk_button *b = &gp->buttons[i];
		int state = gpiod_get_value_cansleep(b->gpiod);

		if (state < 0)
			continue;
		if (state != b->last) {
			b->last = state;
			b->count = 0;
		} else if (b->count < b->threshold) {
			b->count++;
		}
		if (b->count >= b->threshold && state != b->reported) {
			b->reported = state;
			input_report_key(gp->input, b->code, state);
			sync = true;
		}
	}
	if (sync)
		input_sync(gp->input);
	queue_delayed_work(system_freezable_wq, &gp->btn_work, msecs_to_jiffies(gp->poll_ms));
}

static void mtk_gamepad_stick_poll(struct work_struct *work)
{
	struct mtk_gamepad *gp = container_of(to_delayed_work(work),
					      struct mtk_gamepad, stick_work);
	static const int stick_codes[4] = { ABS_X, ABS_Y, ABS_RX, ABS_RY };
	int i;

	for (i = 0; i < 4; i++) {
		int val = -1, ret;

		if (!gp->stk[i])
			continue;
		ret = iio_read_channel_raw(gp->stk[i], &val);
		if (!gp->stk_logged)
			dev_info(&gp->client->dev, "stick %d ret=%d val=%d\n",
				 i, ret, val);
		if (ret >= 0) {
			int out = gp->normalized ?
				mtk_gamepad_map_stick(&mtk_stick_cal[i], val) :
				val;

			input_report_abs(gp->input, stick_codes[i], out);
		}
	}
	if (!gp->stk_logged)
		gp->stk_logged = true;

	input_sync(gp->input);
	queue_delayed_work(system_freezable_wq, &gp->stick_work,
			      msecs_to_jiffies(gp->poll_ms));
}

static void mtk_gamepad_trigger_poll(struct work_struct *work)
{
	struct mtk_gamepad *gp = container_of(to_delayed_work(work),
					      struct mtk_gamepad, trig_work);
	int l2, r2;

	l2 = mtk_gamepad_read_adc(gp, SGM_CFG_L2);
	r2 = mtk_gamepad_read_adc(gp, SGM_CFG_R2);

	if (l2 >= 0) {
		int v = clamp((l2 - 13480) * 255 / 3250, 0, 255);
		bool pressed = gp->l2_pressed ? v > 40 : v > 64;

		gp->l2_pressed = pressed;
		if (gp->mode != MTK_GP_MODE_BUTTON)
			input_report_abs(gp->input, ABS_BRAKE, v);
		if (gp->mode != MTK_GP_MODE_ANALOG)
			input_report_key(gp->input, BTN_TL2, pressed);
	}
	if (r2 >= 0) {
		int v = clamp((r2 - 13440) * 255 / 2400, 0, 255);
		bool pressed = gp->r2_pressed ? v > 40 : v > 64;

		gp->r2_pressed = pressed;
		if (gp->mode != MTK_GP_MODE_BUTTON)
			input_report_abs(gp->input, ABS_GAS, v);
		if (gp->mode != MTK_GP_MODE_ANALOG)
			input_report_key(gp->input, BTN_TR2, pressed);
	}
	input_sync(gp->input);

	/* SGM58031 单次转换每次要 ~20ms（两个通道 ~40ms），这里不能
	 * SGM58031 single conversion takes ~20ms (~40ms for two channels), so scheduling cannot
	 * 按 8ms 排；摇杆和按键已经拆到各自的 work，互不阻塞。
	 * be at 8ms; sticks and buttons are split into their own work and do not block each other.
	 */
	queue_delayed_work(system_freezable_wq, &gp->trig_work,
			      msecs_to_jiffies(gp->poll_ms));
}

static int mtk_gamepad_parse_buttons(struct mtk_gamepad *gp)
{
	struct device *dev = &gp->client->dev;
	struct fwnode_handle *child;
	int n = device_get_child_node_count(dev);
	int i = 0;

	if (!n)
		return 0;

	gp->buttons = devm_kcalloc(dev, n, sizeof(*gp->buttons), GFP_KERNEL);
	if (!gp->buttons)
		return -ENOMEM;

	device_for_each_child_node(dev, child) {
		struct mtk_button *b = &gp->buttons[i];
		struct gpio_desc *gpiod;
		u32 code, debounce = 20;
		long err;

		if (fwnode_property_read_u32(child, "linux,code", &code))
			continue;

		/* 子节点用的是标准 gpio-keys 的 "gpios" 属性；
		 * Child nodes use the standard gpio-keys "gpios" property;
		 * con_id 必须为 NULL，否则会去找 "gpios-gpios"。
		 * con_id must be NULL, otherwise it looks for "gpios-gpios".
		 */
		gpiod = devm_fwnode_gpiod_get(dev, child, NULL,
					      GPIOD_IN, NULL);
		if (IS_ERR(gpiod)) {
			err = PTR_ERR(gpiod);
			if (err == -EPROBE_DEFER)
				return -EPROBE_DEFER;
			dev_warn(dev, "button gpio unavailable: %ld\n", err);
			continue;
		}

		fwnode_property_read_u32(child, "debounce-interval", &debounce);
		b->gpiod = gpiod;
		b->code = code;
		b->threshold = DIV_ROUND_UP(debounce, gp->poll_ms);
		if (!b->threshold)
			b->threshold = 1;
		i++;
	}

	gp->nbuttons = i;
	if (i)
		dev_info(dev, "gamepad buttons: %d\n", i);
	return 0;
}

static int mtk_gamepad_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct mtk_gamepad *gp;
	unsigned int id;
	int ret;

	gp = devm_kzalloc(dev, sizeof(*gp), GFP_KERNEL);
	if (!gp)
		return -ENOMEM;

	gp->client = client;
	gp->mode = MTK_GP_MODE_ANALOG;
	gp->poll_ms = MTK_GP_POLL_MS;
	of_property_read_u32(dev->of_node, "poll-interval", &gp->poll_ms);
	if (!gp->poll_ms)
		gp->poll_ms = MTK_GP_POLL_MS;

	gp->enable = devm_gpiod_get_optional(dev, "enable", GPIOD_OUT_HIGH);
	if (IS_ERR(gp->enable))
		return dev_err_probe(dev, PTR_ERR(gp->enable),
				     "failed to get enable gpio\n");

	gp->vcc = devm_regulator_get(dev, "vcc3v3");
	if (IS_ERR(gp->vcc))
		return dev_err_probe(dev, PTR_ERR(gp->vcc),
				     "failed to get vcc3v3\n");
	ret = regulator_set_voltage(gp->vcc, 3300000, 3300000);
	if (ret)
		dev_warn(dev, "vcc3v3 set 3.3V failed: %d\n", ret);
	/* 先申请摇杆通道：auxadc 未就绪时直接 defer，此时还没有上电，
	 * Request stick channels first: if auxadc is not ready, defer directly before powering on,
	 * 避免 devres 释放已使能的 regulator 触发 WARN_ON(enable_count)。
	 * avoiding devres releasing an already-enabled regulator and triggering WARN_ON(enable_count).
	 */
	{
		static const char * const names[4] = { "lx", "ly", "rx", "ry" };
		int i;

		for (i = 0; i < 4; i++) {
			gp->stk[i] = devm_iio_channel_get(dev, names[i]);
			if (IS_ERR(gp->stk[i])) {
				long err = PTR_ERR(gp->stk[i]);

				if (err == -EPROBE_DEFER)
					return -EPROBE_DEFER;
				dev_warn(dev, "stick channel %s unavailable: %ld\n",
					 names[i], err);
				gp->stk[i] = NULL;
			}
		}
	}

	ret = mtk_gamepad_parse_buttons(gp);
	if (ret)
		return ret;

	ret = regulator_enable(gp->vcc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable vcc3v3\n");
	dev_info(dev, "vcc3v3 voltage=%d uV\n", regulator_get_voltage(gp->vcc));

	if (gp->enable)
		gpiod_set_value_cansleep(gp->enable, 1);
	msleep(100);

	init_completion(&gp->done);

	gp->regmap = devm_regmap_init_i2c(client, &mtk_gamepad_regmap_config);
	if (IS_ERR(gp->regmap))
		return dev_err_probe(dev, PTR_ERR(gp->regmap),
				     "failed to init regmap\n");

	/* 和厂商驱动一致的 SGM58031 初始化流程。 */
	/* SGM58031 initialization flow consistent with the vendor driver. */
	if (!regmap_read(gp->regmap, 0x05, &id))
		dev_info(dev, "SGM58031 id=%#x\n", id);
	regmap_write(gp->regmap, 0x02, 0x0000);
	msleep(10);
	regmap_write(gp->regmap, 0x03, 0xffff);
	msleep(10);
	regmap_write(gp->regmap, 0x04, 0x0080);
	msleep(50);

	gp->input = devm_input_allocate_device(dev);
	if (!gp->input)
		return -ENOMEM;
	/* 有 button 子节点 = 新 DTB 的合并设备；没有 = 旧 DTB 的
	 * Having button child nodes = merged device in new DTB; not having them = old DTB's
	 * gpio-keys + mtk-gamepad 双设备，保持原始 ADC 值给用户态校准。
	 * gpio-keys + mtk-gamepad dual-device setup, keep raw ADC values for userspace calibration.
	 */
	gp->normalized = gp->nbuttons > 0;
	gp->input->name = "mtk-gamepad";
	gp->input->phys = "mtk-gamepad/input0";
	gp->input->id.bustype = BUS_I2C;
	of_property_read_string(dev->of_node, "input-name", &gp->input->name);

	input_set_capability(gp->input, EV_KEY, BTN_TL2);
	input_set_capability(gp->input, EV_KEY, BTN_TR2);
	for (int i = 0; i < gp->nbuttons; i++)
		input_set_capability(gp->input, EV_KEY, gp->buttons[i].code);

	input_set_abs_params(gp->input, ABS_GAS, 0, 255, 0, 0);
	input_set_abs_params(gp->input, ABS_BRAKE, 0, 255, 0, 0);
	if (gp->normalized) {
		input_set_abs_params(gp->input, ABS_X, -32767, 32767, 16, 0);
		input_set_abs_params(gp->input, ABS_Y, -32767, 32767, 16, 0);
		input_set_abs_params(gp->input, ABS_RX, -32767, 32767, 16, 0);
		input_set_abs_params(gp->input, ABS_RY, -32767, 32767, 16, 0);
	} else {
		input_set_abs_params(gp->input, ABS_X, 0, 4095, 4, 20);
		input_set_abs_params(gp->input, ABS_Y, 0, 4095, 4, 20);
		input_set_abs_params(gp->input, ABS_RX, 0, 4095, 4, 20);
		input_set_abs_params(gp->input, ABS_RY, 0, 4095, 4, 20);
	}

	ret = input_register_device(gp->input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input\n");

	i2c_set_clientdata(client, gp);

	ret = devm_device_add_group(dev, &mtk_gamepad_attr_group);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add mode attribute\n");
	INIT_DELAYED_WORK(&gp->stick_work, mtk_gamepad_stick_poll);
	INIT_DELAYED_WORK(&gp->trig_work, mtk_gamepad_trigger_poll);
	queue_delayed_work(system_freezable_wq, &gp->stick_work, msecs_to_jiffies(gp->poll_ms));
	queue_delayed_work(system_freezable_wq, &gp->trig_work, msecs_to_jiffies(gp->poll_ms));
	INIT_DELAYED_WORK(&gp->btn_work, mtk_gamepad_btn_poll);
	if (gp->nbuttons)
		queue_delayed_work(system_freezable_wq, &gp->btn_work,
				      msecs_to_jiffies(gp->poll_ms));

	dev_info(dev, "MTK gamepad ready (poll %d ms, buttons %d)\n",
		 gp->poll_ms, gp->nbuttons);
	return 0;
}

static void mtk_gamepad_remove(struct i2c_client *client)
{
	struct mtk_gamepad *gp = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&gp->stick_work);
	cancel_delayed_work_sync(&gp->trig_work);
	cancel_delayed_work_sync(&gp->btn_work);
	if (gp->vcc)
		regulator_disable(gp->vcc);
	if (gp->enable)
		gpiod_set_value_cansleep(gp->enable, 0);
}

static const struct of_device_id mtk_gamepad_of_match[] = {
	{ .compatible = "mediatek,mtk-gamepad" },
	{ }
};
MODULE_DEVICE_TABLE(of, mtk_gamepad_of_match);

static const struct i2c_device_id mtk_gamepad_i2c_id[] = {
	{ "mtk-gamepad", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mtk_gamepad_i2c_id);

static struct i2c_driver mtk_gamepad_driver = {
	.driver = {
		.name = "mtk-gamepad",
		.of_match_table = mtk_gamepad_of_match,
	},
	.probe = mtk_gamepad_probe,
	.remove = mtk_gamepad_remove,
	.id_table = mtk_gamepad_i2c_id,
};
module_i2c_driver(mtk_gamepad_driver);

MODULE_DESCRIPTION("MediaTek MTK gamepad (SGM58031) driver");
MODULE_LICENSE("GPL");
