// SPDX-License-Identifier: GPL-2.0-only
/*
 * OCP81375 flashlight LED driver for Titan 2 (I2C 11e01000.i2c @ 0x63, HWEN GPIO 72).
 *
 * Exposes standard /sys/class/leds/titan2:torch (torch mode only, capped at ~90 mA)
 * with kernel-enforced auto-shutoff timeout and guaranteed power-off on remove/shutdown.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/i2c.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/workqueue.h>

#include "ocp81375-core.h"

#define DRIVER_NAME	"titan2-ocp81375"
#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");

struct titan2_torch {
	struct i2c_client *client;
	struct led_classdev cdev;
	struct gpio_device *gdev;
	struct gpio_desc *hwen_desc;
	struct mutex lock; /* serializes HWEN power state and I2C writes */
	struct delayed_work off_work;
	bool hwen_on;
	unsigned int active_level;
};

static unsigned int hwen_gpio = 72;
module_param(hwen_gpio, uint, 0444);
MODULE_PARM_DESC(hwen_gpio, "GPIO number for OCP81375 HWEN pin (default 72)");

static unsigned int timeout_s = OCP81375_DEFAULT_LIMIT_S;
module_param(timeout_s, uint, 0644);
MODULE_PARM_DESC(timeout_s, "Safety auto-shutoff timeout in seconds (0 disables)");

static int ocp_read_reg(struct i2c_client *client, u8 reg, u8 *val)
{
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	int ret = i2c_transfer(client->adapter, msgs, 2);

	return ret == 2 ? 0 : (ret < 0 ? ret : -EIO);
}

static int ocp_write_reg(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = 0,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	if (!ocp81375_write_allowed(reg))
		return -EACCES;
	ret = i2c_transfer(client->adapter, &msg, 1);
	return ret == 1 ? 0 : (ret < 0 ? ret : -EIO);
}

static void torch_power_off_locked(struct titan2_torch *t)
{
	u8 en = 0;

	if (t->hwen_on) {
		if (!ocp_read_reg(t->client, OCP81375_REG_ENABLE, &en))
			ocp_write_reg(t->client, OCP81375_REG_ENABLE,
				      ocp81375_enable_reg_value(en, false));
		gpiod_set_value_cansleep(t->hwen_desc, 0);
		t->hwen_on = false;
	}
	t->active_level = 0;
}

static int torch_power_on_locked(struct titan2_torch *t, u8 level)
{
	u8 devid = 0, en = 0;
	int ret;

	if (!t->hwen_on) {
		gpiod_set_value_cansleep(t->hwen_desc, 1);
		t->hwen_on = true;
		msleep(20);
	}
	ret = ocp_read_reg(t->client, OCP81375_REG_DEVID, &devid);
	if (ret || !ocp81375_device_id_valid(devid)) {
		dev_err(&t->client->dev, "unexpected OCP81375 devid %#x (ret=%d)\n", devid, ret);
		torch_power_off_locked(t);
		return ret ?: -ENODEV;
	}
	ret = ocp_write_reg(t->client, OCP81375_REG_TORCH1, level);
	if (ret) {
		torch_power_off_locked(t);
		return ret;
	}
	ret = ocp_read_reg(t->client, OCP81375_REG_ENABLE, &en);
	if (ret) {
		torch_power_off_locked(t);
		return ret;
	}
	ret = ocp_write_reg(t->client, OCP81375_REG_ENABLE,
			    ocp81375_enable_reg_value(en, true));
	if (ret) {
		torch_power_off_locked(t);
		return ret;
	}
	t->active_level = level;
	return 0;
}

static void titan2_torch_timeout_work(struct work_struct *work)
{
	struct titan2_torch *t = container_of(to_delayed_work(work),
					      struct titan2_torch, off_work);

	mutex_lock(&t->lock);
	if (t->hwen_on) {
		dev_info(&t->client->dev, "torch auto-shutoff after timeout\n");
		torch_power_off_locked(t);
		t->cdev.brightness = LED_OFF;
	}
	mutex_unlock(&t->lock);
}

static int titan2_torch_set_blocking(struct led_classdev *cdev,
				     enum led_brightness brightness)
{
	struct titan2_torch *t = container_of(cdev, struct titan2_torch, cdev);
	u8 level = ocp81375_clamp_level((unsigned int)brightness);
	unsigned int limit = READ_ONCE(timeout_s);
	int ret = 0;

	cancel_delayed_work_sync(&t->off_work);
	mutex_lock(&t->lock);
	if (level == 0) {
		torch_power_off_locked(t);
	} else {
		ret = torch_power_on_locked(t, level);
		if (!ret && limit > 0)
			schedule_delayed_work(&t->off_work, msecs_to_jiffies(limit * 1000U));
	}
	mutex_unlock(&t->lock);
	return ret;
}

static bool right_device(void)
{
	struct device_node *root = of_find_node_by_path("/");
	const char *serial = NULL;
	bool ok;

	if (!root)
		return false;
	of_property_read_string(root, "unihertz,reviewed-device-serial", &serial);
	ok = serial && (expected_serial[0] ? !strcmp(serial, expected_serial) :
		!strncmp(serial, TITAN2_SERIAL_PREFIX, sizeof(TITAN2_SERIAL_PREFIX) - 1));
	of_node_put(root);
	return ok;
}

static void titan2_torch_release_gpio(void *data)
{
	struct titan2_torch *t = data;

	if (!IS_ERR_OR_NULL(t->hwen_desc))
		gpiochip_free_own_desc(t->hwen_desc);
	if (t->gdev)
		gpio_device_put(t->gdev);
}

static int titan2_torch_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct titan2_torch *t;
	struct gpio_chip *gc;
	u8 devid = 0;
	int ret;

	if (!right_device())
		return -ENODEV;
	if (client->addr != 0x63)
		return -ENODEV;

	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	t->client = client;
	ret = devm_mutex_init(dev, &t->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&t->off_work, titan2_torch_timeout_work);
	i2c_set_clientdata(client, t);

	t->gdev = gpio_device_find_by_label("pinctrl_paris");
	if (!t->gdev)
		return dev_err_probe(dev, -EPROBE_DEFER, "pinctrl_paris GPIO chip not found\n");
	gc = gpio_device_get_chip(t->gdev);
	if (!gc) {
		gpio_device_put(t->gdev);
		return -ENODEV;
	}
	t->hwen_desc = gpiochip_request_own_desc(gc, hwen_gpio, "titan2-torch-hwen",
						 GPIO_ACTIVE_HIGH, GPIOD_OUT_LOW);
	if (IS_ERR(t->hwen_desc)) {
		ret = PTR_ERR(t->hwen_desc);
		t->hwen_desc = NULL;
		gpio_device_put(t->gdev);
		return dev_err_probe(dev, ret, "cannot request HWEN GPIO %u\n", hwen_gpio);
	}
	ret = devm_add_action_or_reset(dev, titan2_torch_release_gpio, t);
	if (ret)
		return ret;

	/* Briefly wake HWEN to verify device ID 0x3a, then power back down. */
	gpiod_set_value_cansleep(t->hwen_desc, 1);
	t->hwen_on = true;
	msleep(20);
	ret = ocp_read_reg(client, OCP81375_REG_DEVID, &devid);
	torch_power_off_locked(t);
	if (ret)
		return dev_err_probe(dev, ret, "OCP81375 probe I2C read failed\n");
	if (!ocp81375_device_id_valid(devid)) {
		dev_err(dev, "unexpected OCP81375 device id %#x (expected %#x)\n",
			devid, OCP81375_EXPECTED_DEVID);
		return -ENODEV;
	}

	t->cdev.name = "titan2:torch";
	t->cdev.max_brightness = OCP81375_MAX_LEVEL;
	t->cdev.brightness = LED_OFF;
	t->cdev.brightness_set_blocking = titan2_torch_set_blocking;

	ret = devm_led_classdev_register(dev, &t->cdev);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register titan2:torch LED\n");

	dev_info(dev, "OCP81375 torch LED registered (devid=%#x, hwen=gpio%u, max=%u, timeout=%us)\n",
		 devid, hwen_gpio, OCP81375_MAX_LEVEL, timeout_s);
	return 0;
}

static void titan2_torch_remove(struct i2c_client *client)
{
	struct titan2_torch *t = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&t->off_work);
	mutex_lock(&t->lock);
	torch_power_off_locked(t);
	mutex_unlock(&t->lock);
}

static void titan2_torch_shutdown(struct i2c_client *client)
{
	struct titan2_torch *t = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&t->off_work);
	mutex_lock(&t->lock);
	torch_power_off_locked(t);
	mutex_unlock(&t->lock);
}

static const struct i2c_device_id titan2_torch_ids[] = {
	{ DRIVER_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, titan2_torch_ids);

static struct i2c_driver titan2_torch_driver = {
	.driver = {
		.name = DRIVER_NAME,
	},
	.probe = titan2_torch_probe,
	.remove = titan2_torch_remove,
	.shutdown = titan2_torch_shutdown,
	.id_table = titan2_torch_ids,
};
module_i2c_driver(titan2_torch_driver);

MODULE_DESCRIPTION("Titan 2 OCP81375 flashlight torch LED driver");
MODULE_LICENSE("GPL");
