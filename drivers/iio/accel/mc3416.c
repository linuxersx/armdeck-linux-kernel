// SPDX-License-Identifier: GPL-2.0-only
/*
 * MEMSIC MC3416 3-axis accelerometer
 *
 * The MC3416 is a 16-bit, I2C (address 0x4C) accelerometer.  It is often
 * confused with the MMA7660 because both sit at 0x4C, but the register map
 * and data format are completely different:
 *
 *   0x07 MODE       STATE[1:0] (00 standby, 01 wake)
 *   0x08 SR         output data rate
 *   0x0D..0x0E      XOUT LSB/MSB
 *   0x0F..0x10      YOUT LSB/MSB
 *   0x11..0x12      ZOUT LSB/MSB
 *   0x18 CHIP_ID    0xA0
 *   0x20 RANGE      range select (default 0x00 = +/-2g)
 *
 * The output registers are 16-bit little-endian and are not updated while
 * an I2C cycle is in progress, so a single 6-byte block read is atomic.
 */

#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>

#define MC3416_REG_MODE		0x07
#define MC3416_REG_SR		0x08
#define MC3416_REG_XOUT_L	0x0D
#define MC3416_REG_CHIP_ID	0x18
#define MC3416_REG_RANGE	0x20

#define MC3416_CHIP_ID		0xA0
#define MC3416_MODE_WAKE	0x01
#define MC3416_MODE_STANDBY	0x00

/* +/-2g, 16384 LSB/g: 9.80665 / 16384 = 0.00059855 m/s^2 per LSB */
#define MC3416_SCALE_NANO	598550

struct mc3416_data {
	struct i2c_client *client;
	struct regmap *regmap;
	struct mutex lock;
	struct iio_mount_matrix orientation;
};

static const struct iio_mount_matrix *
mc3416_get_mount_matrix(const struct iio_dev *indio_dev,
			const struct iio_chan_spec *chan)
{
	struct mc3416_data *data = iio_priv(indio_dev);

	return &data->orientation;
}

static const struct iio_chan_spec_ext_info mc3416_ext_info[] = {
	IIO_MOUNT_MATRIX(IIO_SHARED_BY_DIR, mc3416_get_mount_matrix),
	{ }
};

#define MC3416_CHAN(_axis, _idx) {			\
	.type = IIO_ACCEL,				\
	.modified = 1,					\
	.channel2 = IIO_MOD_##_axis,			\
	.address = _idx,				\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),	\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE), \
	.ext_info = mc3416_ext_info,			\
}

static const struct iio_chan_spec mc3416_channels[] = {
	MC3416_CHAN(X, 0),
	MC3416_CHAN(Y, 1),
	MC3416_CHAN(Z, 2),
};

static int mc3416_read_raw(struct iio_dev *indio_dev,
			   struct iio_chan_spec const *chan,
			   int *val, int *val2, long mask)
{
	struct mc3416_data *data = iio_priv(indio_dev);
	u8 buf[6];
	s16 x, y, z;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		mutex_lock(&data->lock);
		ret = regmap_bulk_read(data->regmap, MC3416_REG_XOUT_L, buf,
				       sizeof(buf));
		mutex_unlock(&data->lock);
		if (ret)
			return ret;

		x = (s16)(buf[0] | (buf[1] << 8));
		y = (s16)(buf[2] | (buf[3] << 8));
		z = (s16)(buf[4] | (buf[5] << 8));

		switch (chan->address) {
		case 0:
			*val = x;
			break;
		case 1:
			*val = y;
			break;
		default:
			*val = z;
			break;
		}
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		*val = 0;
		*val2 = MC3416_SCALE_NANO;
		return IIO_VAL_INT_PLUS_NANO;

	default:
		return -EINVAL;
	}
}

static const struct iio_info mc3416_info = {
	.read_raw = mc3416_read_raw,
};

static const struct regmap_config mc3416_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = 0x44,
};

static int mc3416_init(struct mc3416_data *data)
{
	int ret;

	/* Configure range/ODR in standby, then enter wake. */
	ret = regmap_write(data->regmap, MC3416_REG_RANGE, 0x00);
	if (ret)
		return ret;

	ret = regmap_write(data->regmap, MC3416_REG_SR, 0x00);
	if (ret)
		return ret;

	return regmap_write(data->regmap, MC3416_REG_MODE, MC3416_MODE_WAKE);
}

static int mc3416_probe(struct i2c_client *client)
{
	struct mc3416_data *data;
	struct iio_dev *indio_dev;
	unsigned int chip_id;
	int ret;

	indio_dev = devm_iio_device_alloc(&client->dev, sizeof(*data));
	if (!indio_dev)
		return -ENOMEM;

	data = iio_priv(indio_dev);
	data->client = client;
	data->regmap = devm_regmap_init_i2c(client, &mc3416_regmap_config);
	if (IS_ERR(data->regmap))
		return dev_err_probe(&client->dev, PTR_ERR(data->regmap),
				     "failed to init regmap\n");

	mutex_init(&data->lock);
	i2c_set_clientdata(client, data);

	ret = regmap_read(data->regmap, MC3416_REG_CHIP_ID, &chip_id);
	if (ret)
		return dev_err_probe(&client->dev, ret, "failed to read chip ID\n");
	if (chip_id != MC3416_CHIP_ID)
		return dev_err_probe(&client->dev, -ENODEV,
				     "unexpected chip ID 0x%02x\n", chip_id);

	ret = iio_read_mount_matrix(&client->dev, &data->orientation);
	if (ret)
		return ret;

	ret = mc3416_init(data);
	if (ret)
		return dev_err_probe(&client->dev, ret, "failed to init chip\n");

	indio_dev->info = &mc3416_info;
	indio_dev->name = "mc3416";
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = mc3416_channels;
	indio_dev->num_channels = ARRAY_SIZE(mc3416_channels);

	return devm_iio_device_register(&client->dev, indio_dev);
}

static void mc3416_remove(struct i2c_client *client)
{
	struct mc3416_data *data = i2c_get_clientdata(client);

	regmap_write(data->regmap, MC3416_REG_MODE, MC3416_MODE_STANDBY);
}

static int mc3416_suspend(struct device *dev)
{
	struct mc3416_data *data = i2c_get_clientdata(to_i2c_client(dev));

	return regmap_write(data->regmap, MC3416_REG_MODE, MC3416_MODE_STANDBY);
}

static int mc3416_resume(struct device *dev)
{
	struct mc3416_data *data = i2c_get_clientdata(to_i2c_client(dev));

	return mc3416_init(data);
}

static DEFINE_SIMPLE_DEV_PM_OPS(mc3416_pm_ops, mc3416_suspend, mc3416_resume);

static const struct of_device_id mc3416_of_match[] = {
	{ .compatible = "memsic,mc3416" },
	{ }
};
MODULE_DEVICE_TABLE(of, mc3416_of_match);

static const struct i2c_device_id mc3416_i2c_id[] = {
	{ "mc3416" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mc3416_i2c_id);

static struct i2c_driver mc3416_driver = {
	.driver = {
		.name = "mc3416",
		.of_match_table = mc3416_of_match,
		.pm = pm_sleep_ptr(&mc3416_pm_ops),
	},
	.probe = mc3416_probe,
	.remove = mc3416_remove,
	.id_table = mc3416_i2c_id,
};
module_i2c_driver(mc3416_driver);

MODULE_AUTHOR("armdeck");
MODULE_DESCRIPTION("MEMSIC MC3416 3-axis accelerometer");
MODULE_LICENSE("GPL");
