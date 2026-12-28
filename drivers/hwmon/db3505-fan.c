// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek DB3505 fan controller (Konkr Pocket Advance / BW03).
 *
 * The stock DT exposes:
 *   power-gpios     : fan power enable
 *   shift_en-gpios  : level-shifter / driver enable
 *   fg-gpios        : fan tachometer (optional, currently only kept as input)
 *   pwms            : fan PWM, PWM0 @ 25 kHz (40 us period)
 *
 * The stock Android driver uses PWM0 at 25 kHz.  It spins the fan at 100%
 * for 50 ms and then drops to a 30% duty cycle.  Expose the same behaviour
 * and allow the duty cycle to be changed from sysfs.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/hwmon.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/ktime.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#define DB3505_FAN_PERIOD_NS	40000
#define DB3505_FAN_DEFAULT_DUTY	30
#define DB3505_FAN_MIN_DUTY	30
#define DB3505_FAN_MIN_PWM	51
#define DB3505_FAN_MAX_PWM	255
#define DB3505_FAN_TARGET_RPM_MAX	20000
#define DB3505_FAN_DEFAULT_PPR	2

/*
 * MT6359 PMIC AUXADC temperature conversion, from the vendor
 * mtk_pmic_efuse.c.  These are the uncalibrated defaults; they are
 * close enough for fan control and avoid depending on the LVTS
 * sensors, whose MT6785 efuse calibration is not available here.
 */
#define DB3505_PMIC_VREF_MV	1800
#define DB3505_PMIC_ADC_FULL	4096
#define DB3505_PMIC_FACTOR	1863
#define DB3505_PMIC_O_VTS	1600
#define DB3505_PMIC_DEGC_CALI	53
#define DB3505_PMIC_SLOPE1	(100 * 1000 * 10)

struct db3505_fan {
	struct device *dev;
	struct gpio_desc *power;
	struct gpio_desc *shift_en;
	struct gpio_desc *fg;
	struct pwm_device *pwm;
	struct iio_channel *vproc_temp;
	struct iio_channel *vgpu_temp;
	struct thermal_cooling_device *cdev;
	struct thermal_zone_device *tz;
	struct delayed_work work;
	struct mutex lock;
	unsigned int duty;
	int last_temp;
	int pmic_raw[2];
	int pmic_err;
	bool enabled;
	bool auto_mode;

	/* Tach + Fantastic/powermgr 兼容接口 */
	int tach_irq;
	atomic_t tach_pulses;
	u32 pulses_per_revolution;
	unsigned int fan_rpm;
	ktime_t sample_start;
	bool target_control;
	bool recalculate;
	unsigned int fan_target_rpm;
	unsigned int fan_ctrl_duty;
	struct hwmon_chip_info info;
	struct hwmon_channel_info fan_channel;
	u32 fan_channel_config[2];
};

static unsigned int db3505_pwm_to_duty(unsigned int pwm)
{
	if (pwm <= DB3505_FAN_MIN_PWM)
		return DB3505_FAN_MIN_DUTY;
	if (pwm >= DB3505_FAN_MAX_PWM)
		return 100;
	return DB3505_FAN_MIN_DUTY +
	       (pwm - DB3505_FAN_MIN_PWM) * (100 - DB3505_FAN_MIN_DUTY) /
	       (DB3505_FAN_MAX_PWM - DB3505_FAN_MIN_PWM);
}

static unsigned int db3505_duty_to_pwm(unsigned int duty)
{
	if (duty <= DB3505_FAN_MIN_DUTY)
		return DB3505_FAN_MIN_PWM;
	if (duty >= 100)
		return DB3505_FAN_MAX_PWM;
	return DB3505_FAN_MIN_PWM +
	       (duty - DB3505_FAN_MIN_DUTY) *
	       (DB3505_FAN_MAX_PWM - DB3505_FAN_MIN_PWM) /
	       (100 - DB3505_FAN_MIN_DUTY);
}

static irqreturn_t db3505_fan_tach_irq(int irq, void *data)
{
	struct db3505_fan *fan = data;

	atomic_inc(&fan->tach_pulses);
	return IRQ_HANDLED;
}

static int db3505_fan_apply_pwm(struct db3505_fan *fan, unsigned int duty,
				bool enabled)
{
	struct pwm_state state;

	pwm_init_state(fan->pwm, &state);
	state.period = DB3505_FAN_PERIOD_NS;
	state.duty_cycle = DIV_ROUND_CLOSEST(DB3505_FAN_PERIOD_NS * duty, 100);
	state.polarity = PWM_POLARITY_NORMAL;
	state.enabled = enabled;

	return pwm_apply_might_sleep(fan->pwm, &state);
}

static int db3505_fan_set_enable_locked(struct db3505_fan *fan, bool enable)
{
	int ret;

	if (fan->enabled == enable)
		return 0;

	if (enable) {
		gpiod_set_value_cansleep(fan->power, 1);
		gpiod_set_value_cansleep(fan->shift_en, 1);

		/* Kick the fan at 100% like the stock driver, then settle. */
		ret = db3505_fan_apply_pwm(fan, 100, true);
		if (ret)
			goto err_power;

		msleep(50);

		ret = db3505_fan_apply_pwm(fan, fan->duty, true);
		if (ret)
			goto err_power;
	} else {
		ret = db3505_fan_apply_pwm(fan, 0, false);
		if (ret)
			return ret;

		gpiod_set_value_cansleep(fan->power, 0);
		gpiod_set_value_cansleep(fan->shift_en, 0);
	}

	fan->enabled = enable;
	return 0;

err_power:
	gpiod_set_value_cansleep(fan->power, 0);
	gpiod_set_value_cansleep(fan->shift_en, 0);
	return ret;
}

static int db3505_fan_get_max_state(struct thermal_cooling_device *cdev,
				    unsigned long *state)
{
	*state = 3;
	return 0;
}

static int db3505_fan_get_cur_state(struct thermal_cooling_device *cdev,
				    unsigned long *state)
{
	struct db3505_fan *fan = cdev->devdata;

	if (!fan->enabled)
		*state = 0;
	else if (fan->duty <= 30)
		*state = 1;
	else if (fan->duty <= 60)
		*state = 2;
	else
		*state = 3;

	return 0;
}

static int db3505_fan_set_cur_state(struct thermal_cooling_device *cdev,
				    unsigned long state)
{
	struct db3505_fan *fan = cdev->devdata;
	unsigned int duty;
	int ret;

	if (state > 3)
		return -EINVAL;

	mutex_lock(&fan->lock);

	if (state == 0) {
		ret = db3505_fan_set_enable_locked(fan, false);
	} else {
		duty = state == 1 ? 30 : state == 2 ? 60 : 100;
		fan->duty = duty;
		if (!fan->enabled)
			ret = db3505_fan_set_enable_locked(fan, true);
		else
			ret = db3505_fan_apply_pwm(fan, duty, true);
	}

	mutex_unlock(&fan->lock);
	return ret;
}

static const struct thermal_cooling_device_ops db3505_fan_cooling_ops = {
	.get_max_state = db3505_fan_get_max_state,
	.get_cur_state = db3505_fan_get_cur_state,
	.set_cur_state = db3505_fan_set_cur_state,
};

static int db3505_fan_zone_temp(const char *name)
{
	struct thermal_zone_device *tz;
	int temp;

	tz = thermal_zone_get_zone_by_name(name);
	if (IS_ERR(tz))
		return PTR_ERR(tz);

	if (thermal_zone_get_temp(tz, &temp))
		return -EAGAIN;

	return temp;
}

static int db3505_fan_pmic_raw_to_mc(int raw)
{
	s64 vbe_t, intercept, vbe_mv, temp;

	if (raw < 0 || raw >= DB3505_PMIC_ADC_FULL)
		return -ERANGE;

	vbe_t = -((s64)DB3505_PMIC_O_VTS * DB3505_PMIC_VREF_MV /
		  DB3505_PMIC_ADC_FULL) * 1000;
	intercept = div_s64(vbe_t * 1000, -DB3505_PMIC_FACTOR) +
		    DB3505_PMIC_DEGC_CALI * 500;
	vbe_mv = (s64)raw * DB3505_PMIC_VREF_MV / DB3505_PMIC_ADC_FULL;
	temp = intercept +
	       div_s64((s64)DB3505_PMIC_SLOPE1 * vbe_mv,
		       -DB3505_PMIC_FACTOR);

	if (temp < -50000 || temp > 150000)
		return -ERANGE;

	return (int)temp;
}

static int db3505_fan_pmic_temp(struct db3505_fan *fan)
{
	int raw, ret, temp, max = -ENODEV;

	fan->pmic_raw[0] = -1;
	fan->pmic_raw[1] = -1;
	fan->pmic_err = 0;

	if (fan->vproc_temp) {
		ret = iio_read_channel_raw(fan->vproc_temp, &raw);
		if (ret < 0) {
			fan->pmic_err = ret;
		} else {
			fan->pmic_raw[0] = raw;
			temp = db3505_fan_pmic_raw_to_mc(raw);
			if (temp < 0)
				fan->pmic_err = temp;
			else if (temp > max)
				max = temp;
		}
	}

	if (fan->vgpu_temp) {
		ret = iio_read_channel_raw(fan->vgpu_temp, &raw);
		if (ret < 0) {
			fan->pmic_err = ret;
		} else {
			fan->pmic_raw[1] = raw;
			temp = db3505_fan_pmic_raw_to_mc(raw);
			if (temp < 0)
				fan->pmic_err = temp;
			else if (temp > max)
				max = temp;
		}
	}

	return max;
}

static int db3505_fan_tz_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct db3505_fan *fan = thermal_zone_device_priv(tz);
	int t = READ_ONCE(fan->last_temp);

	if (t < -100000 || t > 200000)
		return -ENODATA;
	*temp = t;
	return 0;
}

static const struct thermal_zone_device_ops db3505_fan_tz_ops = {
	.get_temp = db3505_fan_tz_get_temp,
};

static void db3505_fan_tz_unregister(void *data)
{
	thermal_zone_device_unregister(data);
}

static void db3505_fan_auto_work(struct work_struct *work)
{
	struct db3505_fan *fan =
		container_of(to_delayed_work(work), struct db3505_fan, work);
	int temp, t, duty, ret;
	bool update = false;
	unsigned int pulses;
	s64 delta_ms;

	if (fan->target_control) {
		pulses = atomic_xchg(&fan->tach_pulses, 0);
		delta_ms = ktime_ms_delta(ktime_get(), fan->sample_start);
		if (delta_ms > 0) {
			fan->fan_rpm = (unsigned int)(pulses * 60000ULL) /
				       (fan->pulses_per_revolution * delta_ms);
			fan->sample_start = ktime_get();
		}
	}

	temp = db3505_fan_pmic_temp(fan);
	if (temp < 0) {
		temp = -ENODEV;
		if (!fan->tz) {
			t = db3505_fan_zone_temp("cpu-thermal");
			if (t > temp)
				temp = t;
			t = db3505_fan_zone_temp("gpu-thermal");
			if (t > temp)
				temp = t;
		}
	}
	fan->last_temp = temp;

	mutex_lock(&fan->lock);
	if (fan->enabled) {
		if (fan->recalculate && fan->target_control) {
			/* Fantastic 接管：按目标 RPM 做闭环调节 */
			unsigned int target = READ_ONCE(fan->fan_target_rpm);
			unsigned int cur = fan->fan_ctrl_duty;
			unsigned int next;
			int diff, step;

			if (cur < DB3505_FAN_MIN_DUTY)
				cur = DB3505_FAN_MIN_DUTY;
			if (cur > 100)
				cur = 100;
			if (target == 0) {
				next = DB3505_FAN_MIN_DUTY;
			} else {
				diff = (int)target - (int)fan->fan_rpm;
				if (fan->fan_rpm == 0)
					step = 5;
				else if (diff > 100)
					step = clamp(diff / 160, 1, 6);
				else if (diff < -100)
					step = clamp(diff / 160, -6, -1);
				else
					step = 0;
				next = clamp((int)cur + step,
					     DB3505_FAN_MIN_DUTY, 100);
			}
			fan->fan_ctrl_duty = next;
			if (next != fan->duty) {
				ret = db3505_fan_apply_pwm(fan, next, true);
				if (ret)
					dev_warn(fan->dev,
						 "failed to set target fan duty: %d\n",
						 ret);
				else
					fan->duty = next;
			}
		} else if (fan->auto_mode) {
			if (temp < 0 || temp <= 40000)
				duty = DB3505_FAN_MIN_DUTY;
			else if (temp >= 80000)
				duty = 100;
			else
				duty = DB3505_FAN_MIN_DUTY +
				       (temp - 40000) * 70 / 40000;
			if (duty != fan->duty || !fan->enabled) {
				fan->duty = duty;
				update = true;
			}
			if (update) {
				ret = db3505_fan_apply_pwm(fan, duty, true);
				if (ret)
					dev_warn(fan->dev,
						 "failed to set auto fan duty: %d\n",
						 ret);
			}
		}
	} else {
		fan->fan_rpm = 0;
	}
	mutex_unlock(&fan->lock);

	schedule_delayed_work(&fan->work, msecs_to_jiffies(1000));
}

static void db3505_fan_cancel_work(void *data)
{
	struct db3505_fan *fan = data;

	cancel_delayed_work_sync(&fan->work);
}

static ssize_t fan_enable_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fan->enabled);
}

static ssize_t fan_enable_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&fan->lock);
	ret = db3505_fan_set_enable_locked(fan, enable);
	mutex_unlock(&fan->lock);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(fan_enable);

static ssize_t fan_duty_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", fan->duty);
}

static ssize_t fan_duty_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);
	unsigned int duty;
	int ret;

	ret = kstrtouint(buf, 0, &duty);
	if (ret)
		return ret;
	if (duty > 100)
		return -EINVAL;

	mutex_lock(&fan->lock);
	fan->auto_mode = false;
	fan->duty = duty;
	if (fan->enabled) {
		ret = db3505_fan_apply_pwm(fan, duty, true);
		if (ret) {
			mutex_unlock(&fan->lock);
			return ret;
		}
	}
	mutex_unlock(&fan->lock);

	return count;
}

static DEVICE_ATTR_RW(fan_duty);

static ssize_t fan_mode_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", fan->auto_mode ? "auto" : "manual");
}

static ssize_t fan_mode_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);
	bool auto_mode;

	if (sysfs_streq(buf, "auto"))
		auto_mode = true;
	else if (sysfs_streq(buf, "manual"))
		auto_mode = false;
	else
		return -EINVAL;

	mutex_lock(&fan->lock);
	fan->auto_mode = auto_mode;
	mutex_unlock(&fan->lock);

	if (auto_mode)
		schedule_delayed_work(&fan->work, 0);

	return count;
}

static DEVICE_ATTR_RW(fan_mode);

static ssize_t fan_temp_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fan->last_temp);
}

static DEVICE_ATTR_RO(fan_temp);

static ssize_t fan_raw_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d %d %d\n", fan->pmic_raw[0],
			  fan->pmic_raw[1], fan->pmic_err);
}

static DEVICE_ATTR_RO(fan_raw);

static struct attribute *db3505_fan_attrs[] = {
	&dev_attr_fan_enable.attr,
	&dev_attr_fan_duty.attr,
	&dev_attr_fan_mode.attr,
	&dev_attr_fan_temp.attr,
	&dev_attr_fan_raw.attr,
	NULL,
};

static struct attribute_group db3505_fan_group = {
	.attrs = db3505_fan_attrs,
};

static umode_t db3505_fan_hwmon_is_visible(const void *data,
					   enum hwmon_sensor_types type,
					   u32 attr, int channel)
{
	switch (type) {
	case hwmon_pwm:
		if (attr == hwmon_pwm_input || attr == hwmon_pwm_enable)
			return 0644;
		return 0;
	case hwmon_fan:
		if (attr == hwmon_fan_target)
			return 0644;
		if (attr == hwmon_fan_input || attr == hwmon_fan_label)
			return 0444;
		return 0;
	default:
		return 0;
	}
}

static int db3505_fan_hwmon_read(struct device *dev,
				 enum hwmon_sensor_types type,
				 u32 attr, int channel, long *val)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_pwm:
		if (attr == hwmon_pwm_input) {
			*val = db3505_duty_to_pwm(READ_ONCE(fan->duty));
			return 0;
		}
		if (attr == hwmon_pwm_enable) {
			*val = READ_ONCE(fan->enabled) ? 1 : 0;
			return 0;
		}
		return -EOPNOTSUPP;
	case hwmon_fan:
		if (channel != 0)
			return -EINVAL;
		if (attr == hwmon_fan_input) {
			*val = READ_ONCE(fan->fan_rpm);
			return 0;
		}
		if (attr == hwmon_fan_target) {
			*val = READ_ONCE(fan->fan_target_rpm);
			return 0;
		}
		return -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}
}

static int db3505_fan_hwmon_read_string(struct device *dev,
					enum hwmon_sensor_types type,
					u32 attr, int channel,
					const char **str)
{
	if (type == hwmon_fan && attr == hwmon_fan_label && channel == 0) {
		*str = "db3505fan";
		return 0;
	}
	return -EOPNOTSUPP;
}

static int db3505_fan_hwmon_write(struct device *dev,
				  enum hwmon_sensor_types type,
				  u32 attr, int channel, long val)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);
	unsigned int duty;
	int ret = 0;

	switch (type) {
	case hwmon_pwm:
		if (attr == hwmon_pwm_input) {
			if (val < 0 || val > DB3505_FAN_MAX_PWM)
				return -EINVAL;
			duty = db3505_pwm_to_duty((unsigned int)val);
			mutex_lock(&fan->lock);
			fan->auto_mode = false;
			fan->duty = duty;
			if (fan->enabled) {
				ret = db3505_fan_apply_pwm(fan, duty, true);
				if (ret) {
					mutex_unlock(&fan->lock);
					return ret;
				}
			}
			mutex_unlock(&fan->lock);
			return 0;
		}
		if (attr == hwmon_pwm_enable) {
			bool enable;

			if (val < 0 || val > 3)
				return -EINVAL;
			enable = val != 0;
			mutex_lock(&fan->lock);
			ret = db3505_fan_set_enable_locked(fan, enable);
			mutex_unlock(&fan->lock);
			return ret;
		}
		return -EOPNOTSUPP;
	case hwmon_fan:
		if (attr != hwmon_fan_target || channel != 0 ||
		    !fan->target_control)
			return -EOPNOTSUPP;
		if (val < 0 || val > DB3505_FAN_TARGET_RPM_MAX)
			return -EINVAL;
		WRITE_ONCE(fan->fan_target_rpm, (unsigned int)val);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static const struct hwmon_ops db3505_fan_hwmon_ops = {
	.is_visible = db3505_fan_hwmon_is_visible,
	.read = db3505_fan_hwmon_read,
	.read_string = db3505_fan_hwmon_read_string,
	.write = db3505_fan_hwmon_write,
};

static ssize_t recalculate_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(fan->recalculate) ? 1 : 0);
}

static ssize_t recalculate_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct db3505_fan *fan = dev_get_drvdata(dev);
	unsigned int val;
	int ret = 0;

	if (kstrtouint(buf, 0, &val) || val > 1)
		return -EINVAL;
	if (val && !fan->target_control)
		return -EOPNOTSUPP;

	mutex_lock(&fan->lock);
	if (val) {
		if (!fan->enabled) {
			ret = db3505_fan_set_enable_locked(fan, true);
			if (ret) {
				mutex_unlock(&fan->lock);
				return ret;
			}
		}
		fan->recalculate = true;
		if (fan->duty < DB3505_FAN_MIN_DUTY) {
			ret = db3505_fan_apply_pwm(fan, DB3505_FAN_MIN_DUTY,
						   true);
			if (!ret)
				fan->duty = DB3505_FAN_MIN_DUTY;
		}
		fan->fan_ctrl_duty = fan->duty;
	} else {
		fan->recalculate = false;
		fan->fan_target_rpm = 0;
	}
	mutex_unlock(&fan->lock);

	if (!ret)
		schedule_delayed_work(&fan->work, 0);
	return ret ? ret : count;
}

static DEVICE_ATTR_RW(recalculate);

static struct attribute *db3505_fan_extra_attrs[] = {
	&dev_attr_recalculate.attr,
	NULL,
};

static struct attribute_group db3505_fan_extra_group = {
	.attrs = db3505_fan_extra_attrs,
};

static const struct attribute_group *db3505_fan_extra_groups[] = {
	&db3505_fan_extra_group,
	NULL,
};

static int db3505_fan_probe(struct platform_device *pdev)
{
	const struct hwmon_channel_info **channels;
	struct device *hwmon;
	struct db3505_fan *fan;
	int ret;

	fan = devm_kzalloc(&pdev->dev, sizeof(*fan), GFP_KERNEL);
	if (!fan)
		return -ENOMEM;

	mutex_init(&fan->lock);
	fan->dev = &pdev->dev;
	fan->duty = DB3505_FAN_DEFAULT_DUTY;
	fan->fan_ctrl_duty = fan->duty;
	fan->last_temp = -ENODEV;
	fan->pmic_raw[0] = -1;
	fan->pmic_raw[1] = -1;
	fan->auto_mode = true;
	fan->pulses_per_revolution = DB3505_FAN_DEFAULT_PPR;
	fan->sample_start = ktime_get();
	atomic_set(&fan->tach_pulses, 0);
	INIT_DELAYED_WORK(&fan->work, db3505_fan_auto_work);

	fan->power = devm_gpiod_get(&pdev->dev, "power", GPIOD_OUT_LOW);
	if (IS_ERR(fan->power))
		return dev_err_probe(&pdev->dev, PTR_ERR(fan->power),
				     "failed to get power gpio\n");

	fan->shift_en = devm_gpiod_get(&pdev->dev, "shift_en", GPIOD_OUT_LOW);
	if (IS_ERR(fan->shift_en))
		return dev_err_probe(&pdev->dev, PTR_ERR(fan->shift_en),
				     "failed to get shift_en gpio\n");

	fan->fg = devm_gpiod_get_optional(&pdev->dev, "fg", GPIOD_IN);
	if (IS_ERR(fan->fg))
		return dev_err_probe(&pdev->dev, PTR_ERR(fan->fg),
				     "failed to get fg gpio\n");

	if (fan->fg) {
		int irq = gpiod_to_irq(fan->fg);

		if (irq > 0) {
			device_property_read_u32(&pdev->dev,
						 "pulses-per-revolution",
						 &fan->pulses_per_revolution);
			if (!fan->pulses_per_revolution)
				fan->pulses_per_revolution =
					DB3505_FAN_DEFAULT_PPR;
			ret = devm_request_irq(&pdev->dev, irq,
					       db3505_fan_tach_irq,
					       IRQF_TRIGGER_FALLING,
					       "db3505-fan-tach", fan);
			if (!ret) {
				fan->tach_irq = irq;
				fan->target_control = true;
			} else {
				dev_warn(&pdev->dev,
					 "failed to request tach irq %d: %d\n",
					 irq, ret);
			}
		} else {
			dev_warn(&pdev->dev,
				 "fg gpio has no valid irq: %d\n", irq);
		}
	}
	dev_info(&pdev->dev, "tach irq=%d ppr=%u target_control=%d\n",
		 fan->tach_irq, fan->pulses_per_revolution,
		 fan->target_control);

	fan->pwm = devm_pwm_get(&pdev->dev, NULL);
	if (IS_ERR(fan->pwm))
		return dev_err_probe(&pdev->dev, PTR_ERR(fan->pwm),
				     "failed to get fan pwm\n");

	fan->vproc_temp = devm_iio_channel_get(&pdev->dev, "vproc-temp");
	if (IS_ERR(fan->vproc_temp)) {
		ret = PTR_ERR(fan->vproc_temp);
		if (ret == -EPROBE_DEFER)
			return ret;
		dev_info(&pdev->dev, "no vproc-temp channel (%d)\n", ret);
		fan->vproc_temp = NULL;
	}

	fan->vgpu_temp = devm_iio_channel_get(&pdev->dev, "vgpu-temp");
	if (IS_ERR(fan->vgpu_temp)) {
		ret = PTR_ERR(fan->vgpu_temp);
		if (ret == -EPROBE_DEFER)
			return ret;
		dev_info(&pdev->dev, "no vgpu-temp channel (%d)\n", ret);
		fan->vgpu_temp = NULL;
	}

	platform_set_drvdata(pdev, fan);

	/* Default on, matching the current board behaviour. */
	mutex_lock(&fan->lock);
	ret = db3505_fan_set_enable_locked(fan, true);
	mutex_unlock(&fan->lock);
	if (ret)
		return ret;

	ret = devm_device_add_group(&pdev->dev, &db3505_fan_group);
	if (ret)
		return ret;

	fan->cdev = devm_thermal_of_cooling_device_register(
		&pdev->dev, 0, "db3505-fan", fan, &db3505_fan_cooling_ops);
	if (IS_ERR(fan->cdev))
		return dev_err_probe(&pdev->dev, PTR_ERR(fan->cdev),
				     "failed to register thermal cooling device\n");

	ret = devm_add_action_or_reset(&pdev->dev, db3505_fan_cancel_work,
				       fan);
	if (ret)
		return ret;

	channels = devm_kcalloc(&pdev->dev, 3, sizeof(*channels),
				GFP_KERNEL);
	if (!channels)
		return -ENOMEM;
	channels[0] = HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT |
						 HWMON_PWM_ENABLE);
	if (fan->target_control) {
		fan->fan_channel_config[0] = HWMON_F_INPUT | HWMON_F_LABEL |
					     HWMON_F_TARGET;
		fan->fan_channel.type = hwmon_fan;
		fan->fan_channel.config = fan->fan_channel_config;
		channels[1] = &fan->fan_channel;
	}
	fan->info.ops = &db3505_fan_hwmon_ops;
	fan->info.info = channels;
	hwmon = devm_hwmon_device_register_with_info(
		&pdev->dev, "db3505fan", fan, &fan->info,
		fan->target_control ? db3505_fan_extra_groups : NULL);
	if (IS_ERR(hwmon))
		return dev_err_probe(&pdev->dev, PTR_ERR(hwmon),
				     "failed to register hwmon device\n");

	fan->last_temp = db3505_fan_pmic_temp(fan);
	if (fan->last_temp < 0)
		fan->last_temp = -ENODEV;
	fan->tz = thermal_tripless_zone_device_register("cpu-thermal", fan,
							&db3505_fan_tz_ops,
							NULL);
	if (IS_ERR(fan->tz)) {
		dev_warn(&pdev->dev, "failed to register thermal zone: %ld\n",
			 PTR_ERR(fan->tz));
		fan->tz = NULL;
	} else {
		ret = devm_add_action_or_reset(&pdev->dev,
					       db3505_fan_tz_unregister,
					       fan->tz);
		if (ret)
			return ret;
	}

	schedule_delayed_work(&fan->work, msecs_to_jiffies(1000));
	return 0;
}

static const struct of_device_id db3505_fan_of_match[] = {
	{ .compatible = "mediatek,db3505_fan" },
	{ }
};
MODULE_DEVICE_TABLE(of, db3505_fan_of_match);

static struct platform_driver db3505_fan_driver = {
	.probe = db3505_fan_probe,
	.driver = {
		.name = "db3505-fan",
		.of_match_table = db3505_fan_of_match,
	},
};
module_platform_driver(db3505_fan_driver);

MODULE_DESCRIPTION("MediaTek DB3505 PWM fan controller");
MODULE_LICENSE("GPL v2");
