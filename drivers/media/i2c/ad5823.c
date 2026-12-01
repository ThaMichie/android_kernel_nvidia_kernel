// SPDX-License-Identifier: GPL-2.0-only
/*
 * Analog Devices AD5823 voice-coil lens driver
 *
 * The AD5823 drives the autofocus voice coil of camera modules such as the
 * Google Pixel C's rear camera. It takes a 10-bit lens position and moves the
 * lens there with its ringing compensation (ARC); while such a move is under
 * way it doesn't acknowledge I2C writes, so writes are retried.
 *
 * Register map and timings from the AD5823 support in the Pixel C's Android
 * kernel.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>

#define AD5823_REG_MODE			0x02
#define AD5823_REG_VCM_MOVE_TIME	0x03
#define AD5823_REG_VCM_CODE_MSB		0x04
#define AD5823_REG_VCM_CODE_LSB		0x05

#define AD5823_RING_CTRL		BIT(2)	/* in VCM_CODE_MSB: use ARC */
#define AD5823_MOVE_TIME		0x43
#define AD5823_MAX_FOCUS_POS		1023

/* an ARC move with this move time takes about 10.7 ms: retry every 1 ms */
#define AD5823_BUSY_RETRIES		12

struct ad5823_device {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *focus;
	struct regulator *vana;
	/*
	 * Optional: the rail the I2C lines are pulled up to, where that is a
	 * camera rail that is off while the sensor is. Without it the bus is
	 * dead and every write times out.
	 */
	struct regulator *vio;
	struct gpio_desc *enable_gpio;	/* XSHUTDOWN, high = on */
};

static inline struct ad5823_device *sd_to_ad5823(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ad5823_device, sd);
}

static int ad5823_write(struct ad5823_device *ad5823, u8 reg, u8 val)
{
	struct i2c_client *client = v4l2_get_subdevdata(&ad5823->sd);
	unsigned int retries = AD5823_BUSY_RETRIES;
	int ret;

	while (true) {
		ret = i2c_smbus_write_byte_data(client, reg, val);
		if (!ret || !--retries)
			return ret;
		usleep_range(1000, 1100);
	}
}

static int ad5823_set_position(struct ad5823_device *ad5823, u16 pos)
{
	int ret;

	ret = ad5823_write(ad5823, AD5823_REG_VCM_MOVE_TIME, AD5823_MOVE_TIME);
	if (ret)
		return ret;

	ret = ad5823_write(ad5823, AD5823_REG_MODE, 0);
	if (ret)
		return ret;

	ret = ad5823_write(ad5823, AD5823_REG_VCM_CODE_MSB,
			   AD5823_RING_CTRL | (pos >> 8));
	if (ret)
		return ret;

	return ad5823_write(ad5823, AD5823_REG_VCM_CODE_LSB, pos & 0xff);
}

static int ad5823_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ad5823_device *ad5823 =
		container_of(ctrl->handler, struct ad5823_device, ctrls);
	struct device *dev = ad5823->sd.dev;
	int ret;

	if (ctrl->id != V4L2_CID_FOCUS_ABSOLUTE)
		return -EINVAL;

	/* while powered off, the position is applied at the next power-up */
	if (pm_runtime_get_if_in_use(dev) <= 0)
		return 0;

	ret = ad5823_set_position(ad5823, ctrl->val);
	pm_runtime_put(dev);

	return ret;
}

static const struct v4l2_ctrl_ops ad5823_ctrl_ops = {
	.s_ctrl = ad5823_set_ctrl,
};

static int ad5823_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ad5823_device *ad5823 = sd_to_ad5823(sd);
	int ret;

	if (ad5823->vio) {
		ret = regulator_enable(ad5823->vio);
		if (ret)
			return ret;
	}

	ret = regulator_enable(ad5823->vana);
	if (ret)
		goto err_vio;

	/* supply settling, then the AD5823 powers up in about 100 us */
	usleep_range(100, 200);
	gpiod_set_value_cansleep(ad5823->enable_gpio, 1);
	usleep_range(200, 300);

	ret = ad5823_set_position(ad5823, v4l2_ctrl_g_ctrl(ad5823->focus));
	if (ret) {
		gpiod_set_value_cansleep(ad5823->enable_gpio, 0);
		regulator_disable(ad5823->vana);
		goto err_vio;
	}

	return 0;

err_vio:
	if (ad5823->vio)
		regulator_disable(ad5823->vio);

	return ret;
}

static int ad5823_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct ad5823_device *ad5823 = sd_to_ad5823(sd);

	gpiod_set_value_cansleep(ad5823->enable_gpio, 0);
	regulator_disable(ad5823->vana);
	if (ad5823->vio)
		regulator_disable(ad5823->vio);

	return 0;
}

static int ad5823_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	return pm_runtime_resume_and_get(sd->dev);
}

static int ad5823_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	pm_runtime_put(sd->dev);

	return 0;
}

static const struct v4l2_subdev_internal_ops ad5823_internal_ops = {
	.open = ad5823_open,
	.close = ad5823_close,
};

static const struct v4l2_subdev_core_ops ad5823_core_ops = {
	.log_status = v4l2_ctrl_subdev_log_status,
	.subscribe_event = v4l2_ctrl_subdev_subscribe_event,
	.unsubscribe_event = v4l2_event_subdev_unsubscribe,
};

static const struct v4l2_subdev_ops ad5823_ops = {
	.core = &ad5823_core_ops,
};

static int ad5823_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct ad5823_device *ad5823;
	int ret;

	ad5823 = devm_kzalloc(dev, sizeof(*ad5823), GFP_KERNEL);
	if (!ad5823)
		return -ENOMEM;

	/* binding: adi,ad5820.yaml, which lists the AD5823 */
	ad5823->vana = devm_regulator_get(dev, "VANA");
	if (IS_ERR(ad5823->vana))
		return dev_err_probe(dev, PTR_ERR(ad5823->vana),
				     "failed to get VANA supply\n");

	ad5823->vio = devm_regulator_get_optional(dev, "VIO");
	if (IS_ERR(ad5823->vio)) {
		if (PTR_ERR(ad5823->vio) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(ad5823->vio),
					     "failed to get VIO supply\n");
		ad5823->vio = NULL;
	}

	ad5823->enable_gpio = devm_gpiod_get_optional(dev, "enable",
						      GPIOD_OUT_LOW);
	if (IS_ERR(ad5823->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(ad5823->enable_gpio),
				     "failed to get enable GPIO\n");

	v4l2_i2c_subdev_init(&ad5823->sd, client, &ad5823_ops);
	ad5823->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE |
			    V4L2_SUBDEV_FL_HAS_EVENTS;
	ad5823->sd.internal_ops = &ad5823_internal_ops;

	v4l2_ctrl_handler_init(&ad5823->ctrls, 1);
	ad5823->focus = v4l2_ctrl_new_std(&ad5823->ctrls, &ad5823_ctrl_ops,
					  V4L2_CID_FOCUS_ABSOLUTE, 0,
					  AD5823_MAX_FOCUS_POS, 1, 0);
	if (ad5823->ctrls.error) {
		ret = ad5823->ctrls.error;
		goto err_free_ctrls;
	}
	ad5823->sd.ctrl_handler = &ad5823->ctrls;

	ret = media_entity_pads_init(&ad5823->sd.entity, 0, NULL);
	if (ret)
		goto err_free_ctrls;
	ad5823->sd.entity.function = MEDIA_ENT_F_LENS;

	/* powered off until the subdevice is opened */
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev(&ad5823->sd);
	if (ret)
		goto err_pm;

	return 0;

err_pm:
	pm_runtime_disable(dev);
	media_entity_cleanup(&ad5823->sd.entity);
err_free_ctrls:
	v4l2_ctrl_handler_free(&ad5823->ctrls);

	return ret;
}

static void ad5823_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ad5823_device *ad5823 = sd_to_ad5823(sd);

	v4l2_async_unregister_subdev(sd);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		ad5823_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&ad5823->ctrls);
}

static DEFINE_RUNTIME_DEV_PM_OPS(ad5823_pm_ops, ad5823_power_off,
				 ad5823_power_on, NULL);

static const struct of_device_id ad5823_of_match[] = {
	{ .compatible = "adi,ad5823" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ad5823_of_match);

static const struct i2c_device_id ad5823_id[] = {
	{ "ad5823" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, ad5823_id);

static struct i2c_driver ad5823_i2c_driver = {
	.driver = {
		.name = "ad5823",
		.of_match_table = ad5823_of_match,
		.pm = pm_ptr(&ad5823_pm_ops),
	},
	.probe = ad5823_probe,
	.remove = ad5823_remove,
	.id_table = ad5823_id,
};
module_i2c_driver(ad5823_i2c_driver);

MODULE_DESCRIPTION("Analog Devices AD5823 voice-coil lens driver");
MODULE_LICENSE("GPL");
