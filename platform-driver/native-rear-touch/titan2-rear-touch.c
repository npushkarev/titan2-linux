// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 rear touchscreen driver (Hynitron CST92xx on I2C2 @ 0x5a, 410x502).
 *
 * Uses the stock DT node /soc/i2c@11c22000/hynitron1@5a (vtp-gpio=GPIO81,
 * reset-gpio=GPIO31, irq-gpio=GPIO13) on verified Unihertz Titan 2.
 * Every I2C transfer stays within titan2-i2c-dev's 16-byte PIO FIFO limit.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "cst92-core.h"

#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");
#define REAR_TOUCH_CONTROLLER "/soc/i2c@11c22000"
#define REAR_TOUCH_NODE REAR_TOUCH_CONTROLLER "/hynitron1@5a"
#define REAR_TOUCH_ADDR 0x5a
#define REAR_TOUCH_INPUT_NAME "titan2-rear-touch"

struct titan2_rear_touch {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *vtp;
	struct gpio_desc *reset;
	struct gpio_desc *irq_gpio;
	struct cst92_info info;
	struct mutex pm_lock; /* serializes sleep/wake rail and IRQ state transitions */
	struct mutex lock; /* serializes I2C transfers and input reporting */
	int irq;
	bool irq_enabled;
	bool sleeping;
	bool stopping;
};

static int rear_i2c_write(struct i2c_client *client, const u8 *buf, u16 len)
{
	int ret;

	ret = i2c_master_send(client, (const char *)buf, len);
	if (ret == len)
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int rear_i2c_read_reg16(struct i2c_client *client, u8 hi, u8 lo, u8 *out, u16 len)
{
	u8 cmd[2] = { hi, lo };
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 2,
			.buf = cmd,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = out,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret == ARRAY_SIZE(msgs))
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int rear_board_check(struct i2c_client *client)
{
	struct device *controller = client->adapter->dev.parent;
	struct device_node *root, *expected, *node;
	const char *serial = NULL;
	bool ok;

	if (client->addr != REAR_TOUCH_ADDR || !controller)
		return -ENODEV;
	root = of_find_node_by_path("/");
	if (!root)
		return -ENODEV;
	ok = !of_property_read_string(root, "unihertz,reviewed-device-serial", &serial) &&
	     serial && (expected_serial[0] ? !strcmp(serial, expected_serial) :
		!strncmp(serial, TITAN2_SERIAL_PREFIX, sizeof(TITAN2_SERIAL_PREFIX) - 1));
	of_node_put(root);
	if (!ok)
		return -ENODEV;

	expected = of_find_node_by_path(REAR_TOUCH_CONTROLLER);
	ok = expected && expected == controller->of_node;
	of_node_put(expected);
	if (!ok)
		return -ENODEV;

	node = of_find_node_by_path(REAR_TOUCH_NODE);
	if (!node)
		return -ENODEV;
	device_set_node(&client->dev, of_fwnode_handle(node));
	of_node_put(node);
	return 0;
}

static int rear_power_on(struct titan2_rear_touch *ts)
{
	int ret;

	ret = gpiod_direction_output_raw(ts->vtp, 1);
	if (ret)
		return ret;
	ret = gpiod_direction_output_raw(ts->reset, 0);
	if (ret)
		return ret;
	msleep(20);
	ret = gpiod_direction_output_raw(ts->reset, 1);
	if (ret)
		return ret;
	msleep(60);
	return 0;
}

static void rear_power_off(struct titan2_rear_touch *ts)
{
	if (ts->reset)
		gpiod_direction_output_raw(ts->reset, 0);
	if (ts->vtp)
		gpiod_direction_output_raw(ts->vtp, 0);
}

static int rear_read_info(struct titan2_rear_touch *ts)
{
	static const u8 cmd_info_start[2] = { 0xd1, 0x01 };
	static const u8 cmd_info_end[2] = { 0xd1, 0x09 };
	u8 d1fc[4], d1f8[4], d204[4], d208[4];
	int ret;

	ret = rear_i2c_write(ts->client, cmd_info_start, sizeof(cmd_info_start));
	if (ret)
		return ret;
	fsleep(15000);

	ret = rear_i2c_read_reg16(ts->client, 0xd1, 0xfc, d1fc, sizeof(d1fc));
	if (!ret)
		ret = rear_i2c_read_reg16(ts->client, 0xd1, 0xf8, d1f8, sizeof(d1f8));
	if (!ret)
		ret = rear_i2c_read_reg16(ts->client, 0xd2, 0x04, d204, sizeof(d204));
	if (!ret)
		ret = rear_i2c_read_reg16(ts->client, 0xd2, 0x08, d208, sizeof(d208));
	if (!ret)
		ret = cst92_decode_info(d1fc, d1f8, d204, d208, &ts->info);

	/* Return chip to normal touch reporting mode even on decode failure. */
	rear_i2c_write(ts->client, cmd_info_end, sizeof(cmd_info_end));
	fsleep(10000);
	return ret;
}

static void rear_release_contacts_locked(struct titan2_rear_touch *ts)
{
	unsigned int slot;

	if (!ts->input)
		return;
	for (slot = 0; slot < CST92_MAX_SLOTS; ++slot) {
		input_mt_slot(ts->input, slot);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static int rear_set_sleep(struct titan2_rear_touch *ts, bool sleep)
{
	int ret;

	mutex_lock(&ts->pm_lock);
	mutex_lock(&ts->lock);
	if (ts->stopping) {
		mutex_unlock(&ts->lock);
		mutex_unlock(&ts->pm_lock);
		return -ENODEV;
	}
	if (sleep == ts->sleeping) {
		mutex_unlock(&ts->lock);
		mutex_unlock(&ts->pm_lock);
		return 0;
	}
	if (sleep) {
		ts->sleeping = true;
		if (ts->irq_enabled) {
			ts->irq_enabled = false;
			disable_irq_nosync(ts->irq);
		}
		mutex_unlock(&ts->lock);
		synchronize_irq(ts->irq);
		mutex_lock(&ts->lock);
		if (ts->stopping) {
			mutex_unlock(&ts->lock);
			mutex_unlock(&ts->pm_lock);
			return -ENODEV;
		}
		rear_release_contacts_locked(ts);
		rear_power_off(ts);
		mutex_unlock(&ts->lock);
		mutex_unlock(&ts->pm_lock);
		return 0;
	}

	ret = rear_power_on(ts);
	if (!ret)
		ret = rear_read_info(ts);
	if (ret) {
		rear_power_off(ts);
		mutex_unlock(&ts->lock);
		mutex_unlock(&ts->pm_lock);
		return ret;
	}
	ts->sleeping = false;
	if (!ts->irq_enabled) {
		ts->irq_enabled = true;
		enable_irq(ts->irq);
	}
	mutex_unlock(&ts->lock);
	mutex_unlock(&ts->pm_lock);
	return 0;
}

static ssize_t sleep_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_rear_touch *ts = dev_get_drvdata(dev);
	bool sleeping;

	mutex_lock(&ts->lock);
	sleeping = ts->sleeping;
	mutex_unlock(&ts->lock);
	return sysfs_emit(buf, "%u\n", sleeping ? 1 : 0);
}

static ssize_t sleep_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct titan2_rear_touch *ts = dev_get_drvdata(dev);
	bool sleep;
	int ret;

	ret = kstrtobool(buf, &sleep);
	if (ret)
		return ret;
	ret = rear_set_sleep(ts, sleep);
	return ret ?: count;
}
static DEVICE_ATTR_RW(sleep);

static struct attribute *rear_touch_attrs[] = {
	&dev_attr_sleep.attr,
	NULL,
};
ATTRIBUTE_GROUPS(rear_touch);

static irqreturn_t rear_touch_irq(int irq, void *context)
{
	static const u8 cmd_ack[3] = { 0xd0, 0x00, 0xab };
	struct titan2_rear_touch *ts = context;
	u8 buf[CST92_REPORT_LEN];
	struct cst92_frame frame;
	unsigned int slot;
	int ret;

	mutex_lock(&ts->lock);
	if (ts->stopping || ts->sleeping) {
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}
	ret = rear_i2c_read_reg16(ts->client, 0xd0, 0x00, buf, sizeof(buf));
	if (ret) {
		dev_dbg(&ts->client->dev, "read error %d\n", ret);
		mutex_unlock(&ts->lock);
		return IRQ_HANDLED;
	}
	/* Always acknowledge touch packet so the controller releases INT. */
	rear_i2c_write(ts->client, cmd_ack, sizeof(cmd_ack));

	ret = cst92_decode_report(buf, ts->info.max_x, ts->info.max_y, &frame);
	if (!ret) {
		for (slot = 0; slot < CST92_MAX_SLOTS; ++slot) {
			input_mt_slot(ts->input, slot);
			if (frame.slot[slot].active) {
				input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
				input_report_abs(ts->input, ABS_MT_POSITION_X, frame.slot[slot].x);
				input_report_abs(ts->input, ABS_MT_POSITION_Y, frame.slot[slot].y);
				input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR,
						 frame.slot[slot].pressure);
			} else {
				input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
			}
		}
		input_mt_sync_frame(ts->input);
		input_sync(ts->input);
	}
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

static void rear_touch_stop(void *context)
{
	struct titan2_rear_touch *ts = context;

	mutex_lock(&ts->lock);
	ts->stopping = true;
	if (ts->irq_enabled) {
		ts->irq_enabled = false;
		disable_irq_nosync(ts->irq);
	}
	mutex_unlock(&ts->lock);
	synchronize_irq(ts->irq);
	mutex_lock(&ts->lock);
	rear_power_off(ts);
	mutex_unlock(&ts->lock);
}

static int rear_touch_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct titan2_rear_touch *ts;
	struct input_dev *input;
	int ret;

	ret = rear_board_check(client);
	if (ret)
		return dev_err_probe(dev, ret, "not the Titan 2 rear touch position\n");
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	mutex_init(&ts->pm_lock);
	mutex_init(&ts->lock);

	ts->vtp = devm_gpiod_get(dev, "vtp", GPIOD_ASIS);
	if (IS_ERR(ts->vtp))
		return dev_err_probe(dev, PTR_ERR(ts->vtp), "vtp GPIO\n");
	ts->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset), "reset GPIO\n");
	ts->irq_gpio = devm_gpiod_get(dev, "irq", GPIOD_IN);
	if (IS_ERR(ts->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(ts->irq_gpio), "irq GPIO\n");

	ts->irq = gpiod_to_irq(ts->irq_gpio);
	if (ts->irq < 0)
		return ts->irq;

	ret = rear_power_on(ts);
	if (ret)
		return dev_err_probe(dev, ret, "power/reset failed\n");

	ret = rear_read_info(ts);
	if (ret) {
		rear_power_off(ts);
		return dev_err_probe(dev, ret, "Hynitron CST92xx probe failed\n");
	}
	dev_info(dev, "Hynitron CST92xx ready: %ux%u chk=0x%08x chip=0x%08x fw=0x%08x\n",
		 ts->info.max_x, ts->info.max_y, ts->info.checkcode,
		 ts->info.chip_id, ts->info.fw_version);

	input = devm_input_allocate_device(dev);
	if (!input) {
		rear_power_off(ts);
		return -ENOMEM;
	}
	input->name = REAR_TOUCH_INPUT_NAME;
	input->id.bustype = BUS_I2C;
	input->id.vendor = 0x2c68;
	input->id.product = (u16)(ts->info.chip_id & 0xffffu);

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, ts->info.max_x - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, ts->info.max_y - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	ret = input_mt_init_slots(input, CST92_MAX_SLOTS, INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret) {
		rear_power_off(ts);
		return ret;
	}
	ret = input_register_device(input);
	if (ret) {
		rear_power_off(ts);
		return ret;
	}
	ts->input = input;

	ret = devm_request_threaded_irq(dev, ts->irq, NULL, rear_touch_irq,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
					REAR_TOUCH_INPUT_NAME, ts);
	if (ret) {
		rear_power_off(ts);
		return ret;
	}

	i2c_set_clientdata(client, ts);
	ret = devm_add_action_or_reset(dev, rear_touch_stop, ts);
	if (ret)
		return ret;

	mutex_lock(&ts->lock);
	ts->irq_enabled = true;
	enable_irq(ts->irq);
	mutex_unlock(&ts->lock);
	return 0;
}

static void rear_touch_shutdown(struct i2c_client *client)
{
	struct titan2_rear_touch *ts = i2c_get_clientdata(client);

	if (ts)
		rear_touch_stop(ts);
}

static const struct i2c_device_id rear_touch_id[] = {
	{ "titan2-rear-touch" },
	{}
};
MODULE_DEVICE_TABLE(i2c, rear_touch_id);

static struct i2c_driver rear_touch_driver = {
	.probe = rear_touch_probe,
	.shutdown = rear_touch_shutdown,
	.driver = {
		.name = "titan2-rear-touch",
		.dev_groups = rear_touch_groups,
	},
	.id_table = rear_touch_id,
};
module_i2c_driver(rear_touch_driver);

MODULE_DESCRIPTION("Titan 2 rear touchscreen (Hynitron CST92xx on I2C2 0x5a)");
MODULE_LICENSE("GPL");
