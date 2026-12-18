// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 keyboard surface, Synaptics at I2C2 0x20. Development binding on the stock device
 * tree node, created explicitly through new_device, in the manner of ../../keyboard. It powers
 * and resets the pad the way the stock driver does and configures it. It relies on the VTP rail
 * being on: without it the pad answers on I2C but sees no fingers.
 *
 * Finger movement becomes arrow keys here, as this kernel has no uinput for a userspace service
 * and every process costs CPU on this phone. The input device reports those keys and nothing
 * else: with no axes libinput can never take it for a touchpad, and a stray touch can never move
 * a pointer or click. An input handler on the physical keyboard provides the key presses for the
 * typing guard, with no change to the keyboard module.
 *
 * Supports RMI4 F01 Sensor Sleep through the sysfs `sleep` attribute (0/1) so user space can
 * quiet the controller when the screen is dark.
 *
 * Never drives the rail low: the stock driver only ever sets GPIO59 high.
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kstrtox.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include "rmi-core.h"
#include "swipe-core.h"

#define TRACKPAD_CONTROLLER "/soc/i2c@11c22000"
#define TRACKPAD_NODE TRACKPAD_CONTROLLER "/cap_tkpd@2a"
#define TRACKPAD_ADDRESS 0x20
#define TRACKPAD_DISCOVER_TRIES 6
#define TRACKPAD_WAKE_TRIES 5
#define TRACKPAD_WAKE_WAIT_MS 20
/* The stock driver's name, kept: udev rules go by it. */
#define TRACKPAD_INPUT_NAME "touchPad"
#define TRACKPAD_KEYBOARD_NAME "TitanKey"

static bool soft_reset;
module_param(soft_reset, bool, 0444);
MODULE_PARM_DESC(soft_reset, "Send the F01 software reset at probe, as the stock driver does");

static const unsigned short trackpad_keys[] = {
	[TITAN2_SWIPE_LEFT] = KEY_LEFT,
	[TITAN2_SWIPE_RIGHT] = KEY_RIGHT,
	[TITAN2_SWIPE_UP] = KEY_UP,
	[TITAN2_SWIPE_DOWN] = KEY_DOWN,
};

struct titan2_trackpad {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset, *power, *attention;
	struct titan2_rmi_core core;
	struct titan2_swipe swipe;
	struct input_handler typing;
	atomic64_t last_key_ns; /* set in the keyboard's event path, which may not sleep */
	struct mutex pm_lock; /* serializes sysfs sleep/wake transitions across synchronize_irq */
	struct mutex lock; /* core and swipe state; the interrupt thread and stop take it */
	int irq;
	bool irq_enabled, sleeping, stopping;
};

static int trackpad_send(void *context, const rmi_u8 *data, size_t length)
{
	struct titan2_trackpad *pad = context;

	return i2c_master_send(pad->client, (const char *)data, length);
}

static int trackpad_recv(void *context, rmi_u8 *data, size_t length)
{
	struct titan2_trackpad *pad = context;

	return i2c_master_recv(pad->client, (char *)data, length);
}

/* Only the first finger counts, as with the stock driver and the swipes it fed. */
static void trackpad_report(void *context, const struct titan2_rmi_contact *contacts,
			    unsigned int slots)
{
	struct titan2_trackpad *pad = context;
	enum titan2_swipe_direction direction = TITAN2_SWIPE_LEFT;
	unsigned int steps;

	steps = titan2_swipe_frame(&pad->swipe, contacts[0].active, contacts[0].x, contacts[0].y,
				   ktime_get_ns(), atomic64_read(&pad->last_key_ns), &direction);
	while (steps--) {
		input_report_key(pad->input, trackpad_keys[direction], 1);
		input_sync(pad->input);
		input_report_key(pad->input, trackpad_keys[direction], 0);
		input_sync(pad->input);
	}
}

/* Called with interrupts off. Repeats do not count, and neither does a release. */
static void trackpad_typing_event(struct input_handle *handle, unsigned int type,
				  unsigned int code, int value)
{
	struct titan2_trackpad *pad = handle->handler->private;

	if (type == EV_KEY && value == 1)
		atomic64_set(&pad->last_key_ns, ktime_get_ns());
}

static bool trackpad_typing_match(struct input_handler *handler, struct input_dev *dev)
{
	return dev->name && !strcmp(dev->name, TRACKPAD_KEYBOARD_NAME);
}

static int trackpad_typing_connect(struct input_handler *handler, struct input_dev *dev,
				   const struct input_device_id *id)
{
	struct titan2_trackpad *pad = handler->private;
	struct input_handle *handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	int result;

	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = handler->name;
	result = input_register_handle(handle);
	if (result)
		goto free_handle;
	result = input_open_device(handle);
	if (result)
		goto unregister_handle;
	dev_info(&pad->client->dev, "typing guard on %s\n", dev->name);
	return 0;
unregister_handle:
	input_unregister_handle(handle);
free_handle:
	kfree(handle);
	return result;
}

static void trackpad_typing_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id trackpad_typing_ids[] = {
	{ .flags = INPUT_DEVICE_ID_MATCH_EVBIT, .evbit = { BIT_MASK(EV_KEY) } },
	{ }
};

static void trackpad_typing_stop(void *context)
{
	struct titan2_trackpad *pad = context;

	input_unregister_handler(&pad->typing);
}

/* It follows the keyboard if that driver comes later or is reloaded. A passive observer keeps
 * the keyboard open for nobody. A process that grabs the keyboard hides the presses from it.
 */
static int trackpad_typing_start(struct titan2_trackpad *pad)
{
	int result;

	pad->typing.private = pad;
	pad->typing.event = trackpad_typing_event;
	pad->typing.match = trackpad_typing_match;
	pad->typing.connect = trackpad_typing_connect;
	pad->typing.disconnect = trackpad_typing_disconnect;
	pad->typing.passive_observer = true;
	pad->typing.name = "titan2-trackpad-typing";
	pad->typing.id_table = trackpad_typing_ids;
	result = input_register_handler(&pad->typing);
	if (result)
		return result;
	return devm_add_action_or_reset(&pad->client->dev, trackpad_typing_stop, pad);
}

static void trackpad_disable_locked(struct titan2_trackpad *pad)
{
	pad->stopping = true;
	if (pad->irq_enabled) {
		pad->irq_enabled = false;
		disable_irq_nosync(pad->irq);
	}
}

static int trackpad_set_sleep(struct titan2_trackpad *pad, bool sleep)
{
	unsigned int tries;
	int result = 0;

	mutex_lock(&pad->pm_lock);
	mutex_lock(&pad->lock);
	if (pad->stopping) {
		mutex_unlock(&pad->lock);
		mutex_unlock(&pad->pm_lock);
		return -ENODEV;
	}
	if (sleep == pad->sleeping) {
		mutex_unlock(&pad->lock);
		mutex_unlock(&pad->pm_lock);
		return 0;
	}
	if (sleep) {
		pad->sleeping = true;
		if (pad->irq_enabled) {
			pad->irq_enabled = false;
			disable_irq_nosync(pad->irq);
		}
		mutex_unlock(&pad->lock);
		synchronize_irq(pad->irq);
		mutex_lock(&pad->lock);
		if (pad->stopping) {
			mutex_unlock(&pad->lock);
			mutex_unlock(&pad->pm_lock);
			return -ENODEV;
		}
		result = titan2_rmi_sleep(&pad->core);
		if (result) {
			pad->sleeping = false;
			if (!pad->irq_enabled) {
				pad->irq_enabled = true;
				enable_irq(pad->irq);
			}
		} else {
			titan2_swipe_init(&pad->swipe);
		}
		mutex_unlock(&pad->lock);
		mutex_unlock(&pad->pm_lock);
		return result;
	}

	for (tries = TRACKPAD_WAKE_TRIES; tries > 0; --tries) {
		result = titan2_rmi_wake(&pad->core);
		if (result != -ENXIO || tries == 1)
			break;
		msleep(TRACKPAD_WAKE_WAIT_MS);
	}
	if (!result) {
		titan2_swipe_init(&pad->swipe);
		result = titan2_rmi_poll(&pad->core, true);
		if (result)
			trackpad_disable_locked(pad);
	}
	if (!result) {
		pad->sleeping = false;
		if (!pad->irq_enabled) {
			pad->irq_enabled = true;
			enable_irq(pad->irq);
		}
	}
	mutex_unlock(&pad->lock);
	mutex_unlock(&pad->pm_lock);
	return result;
}

static ssize_t sleep_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_trackpad *pad = dev_get_drvdata(dev);
	bool sleeping;

	mutex_lock(&pad->lock);
	sleeping = pad->sleeping;
	mutex_unlock(&pad->lock);
	return sysfs_emit(buf, "%u\n", sleeping ? 1 : 0);
}

static ssize_t sleep_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct titan2_trackpad *pad = dev_get_drvdata(dev);
	bool sleep;
	int result;

	result = kstrtobool(buf, &sleep);
	if (result)
		return result;
	result = trackpad_set_sleep(pad, sleep);
	return result ?: count;
}
static DEVICE_ATTR_RW(sleep);

static struct attribute *trackpad_attrs[] = {
	&dev_attr_sleep.attr,
	NULL,
};
ATTRIBUTE_GROUPS(trackpad);

static irqreturn_t trackpad_interrupt(int irq, void *context)
{
	struct titan2_trackpad *pad = context;
	int result = 0;

	mutex_lock(&pad->lock);
	if (!pad->stopping && !pad->sleeping)
		result = titan2_rmi_poll(&pad->core, false);
	if (result) {
		trackpad_disable_locked(pad);
		dev_err(&pad->client->dev, "trackpad stopped after error %d\n", result);
	}
	mutex_unlock(&pad->lock);
	return IRQ_HANDLED;
}

static void trackpad_stop(void *context)
{
	struct titan2_trackpad *pad = context;

	mutex_lock(&pad->lock);
	trackpad_disable_locked(pad);
	titan2_rmi_stop(&pad->core);
	mutex_unlock(&pad->lock);
	synchronize_irq(pad->irq);
}

static int trackpad_board(struct i2c_client *client)
{
	struct device *controller = client->adapter->dev.parent;
	struct device_node *expected, *node;
	bool here;

	if (client->addr != TRACKPAD_ADDRESS || !controller)
		return -ENODEV;
	expected = of_find_node_by_path(TRACKPAD_CONTROLLER);
	here = expected && expected == controller->of_node;
	of_node_put(expected);
	if (!here)
		return -ENODEV;
	node = of_find_node_by_path(TRACKPAD_NODE);
	if (!node)
		return -ENODEV;
	device_set_node(&client->dev, of_fwnode_handle(node));
	of_node_put(node);
	return 0;
}

/* synaptics_rmi4_probe, 0xfba4..0xfe1c: both lines to high, then 20 ms, 200 ms, reset low
 * for 20 ms, reset high and 120 ms. The panel does not share either line in the device tree.
 */
static int trackpad_power(struct titan2_trackpad *pad)
{
	int result = gpiod_direction_output_raw(pad->reset, 1);

	if (result)
		return result;
	result = gpiod_direction_output_raw(pad->power, 1);
	if (result)
		return result;
	msleep(220);
	result = gpiod_direction_output_raw(pad->reset, 0);
	if (result)
		return result;
	msleep(20);
	result = gpiod_direction_output_raw(pad->reset, 1);
	if (result)
		return result;
	msleep(120);
	return 0;
}

static void trackpad_show(struct titan2_trackpad *pad, int result)
{
	const struct titan2_rmi_layout *l = &pad->core.layout;

	dev_info(&pad->client->dev,
		 "discover %d: product %10ph F01 query %#x control %#x data %#x irq %#x F12 query %#x control %#x data %#x irq %#x status %#x control0 %#x\n",
		 result, l->product, l->f01.query, l->f01.control, l->f01.data, l->f01.irq_mask,
		 l->f12.query, l->f12.control, l->f12.data, l->f12.irq_mask,
		 l->status, l->control0);
	dev_info(&pad->client->dev,
		 "query5 %5ph query8 %3ph control8 %14ph control23 %2ph control28 %#x = %#x data1 %#x fingers %u max %u %u\n",
		 l->query5, l->query8, l->control8, l->control23, l->control28, l->control28_value,
		 l->data1, l->slots, l->max_x, l->max_y);
}

static int trackpad_discover(struct titan2_trackpad *pad)
{
	int result, tries = TRACKPAD_DISCOVER_TRIES;

	do {
		result = titan2_rmi_discover(&pad->core);
		if (result != -EAGAIN)
			break;
		msleep(20);
	} while (--tries);
	trackpad_show(pad, result);
	return result;
}

static int trackpad_input(struct titan2_trackpad *pad)
{
	struct device *dev = &pad->client->dev;
	struct input_dev *input = devm_input_allocate_device(dev);
	unsigned int i;
	int result;

	if (!input)
		return -ENOMEM;
	input->name = TRACKPAD_INPUT_NAME;
	input->id.bustype = BUS_I2C;
	input->id.vendor = 0x06cb;
	for (i = 0; i < ARRAY_SIZE(trackpad_keys); ++i)
		input_set_capability(input, EV_KEY, trackpad_keys[i]);
	result = input_register_device(input);
	if (result)
		return result;
	pad->input = input;
	return 0;
}

static int trackpad_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct titan2_trackpad *pad;
	struct titan2_rmi_io io;
	int result;

	result = trackpad_board(client);
	if (result)
		return dev_err_probe(dev, result, "not the Titan 2 trackpad position\n");
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	pad = devm_kzalloc(dev, sizeof(*pad), GFP_KERNEL);
	if (!pad)
		return -ENOMEM;
	pad->client = client;
	mutex_init(&pad->pm_lock);
	mutex_init(&pad->lock);
	titan2_swipe_init(&pad->swipe);
	atomic64_set(&pad->last_key_ns, TITAN2_SWIPE_NO_KEY);
	io.context = pad;
	io.send = trackpad_send;
	io.recv = trackpad_recv;
	result = titan2_rmi_init(&pad->core, &io, trackpad_report, pad, 1);
	if (result)
		return result;
	pad->reset = devm_gpiod_get(dev, "cap_tkpd_mtk,rst", GPIOD_ASIS);
	if (IS_ERR(pad->reset))
		return dev_err_probe(dev, PTR_ERR(pad->reset), "reset GPIO\n");
	pad->power = devm_gpiod_get(dev, "touch_pad,pwr", GPIOD_ASIS);
	if (IS_ERR(pad->power))
		return dev_err_probe(dev, PTR_ERR(pad->power), "power GPIO\n");
	pad->attention = devm_gpiod_get(dev, "touch_pad,irq", GPIOD_IN);
	if (IS_ERR(pad->attention))
		return dev_err_probe(dev, PTR_ERR(pad->attention), "attention GPIO\n");
	pad->irq = gpiod_to_irq(pad->attention);
	if (pad->irq < 0)
		return pad->irq;
	result = trackpad_power(pad);
	if (result)
		return dev_err_probe(dev, result, "power and reset\n");
	result = trackpad_discover(pad);
	if (result)
		return dev_err_probe(dev, result, "reading the pad\n");
	if (soft_reset) {
		result = titan2_rmi_soft_reset(&pad->core);
		if (result)
			return dev_err_probe(dev, result, "resetting the pad\n");
		msleep(TITAN2_RMI_SOFT_RESET_MS);
		result = trackpad_discover(pad);
		if (result)
			return dev_err_probe(dev, result, "reading the pad after its reset\n");
	}
	result = titan2_rmi_configure(&pad->core);
	if (result)
		return dev_err_probe(dev, result, "configuring the pad\n");
	result = trackpad_input(pad);
	if (result)
		return result;
	/*
	 * The flags are the stock driver's, probe 0x10410; the interrupt stays off until the
	 * first frame has cleared whatever the pad holds.
	 */
	result = devm_request_threaded_irq(dev, pad->irq, NULL, trackpad_interrupt,
					   IRQF_TRIGGER_LOW | IRQF_ONESHOT | IRQF_NO_AUTOEN,
					   "titan2-trackpad", pad);
	if (result)
		return result;
	/* Before the interrupt can run: the guard counts from the first frame. */
	result = trackpad_typing_start(pad);
	if (result)
		return result;
	i2c_set_clientdata(client, pad);
	/* Registered last: released first, while the interrupt, handler and input still exist. */
	result = devm_add_action_or_reset(dev, trackpad_stop, pad);
	if (result)
		return result;
	mutex_lock(&pad->lock);
	result = titan2_rmi_start(&pad->core);
	if (!result)
		result = titan2_rmi_poll(&pad->core, true);
	if (!result) {
		pad->irq_enabled = true;
		enable_irq(pad->irq);
	}
	mutex_unlock(&pad->lock);
	return result;
}

static void trackpad_shutdown(struct i2c_client *client)
{
	struct titan2_trackpad *pad = i2c_get_clientdata(client);

	if (pad)
		trackpad_stop(pad);
}

static const struct i2c_device_id trackpad_id[] = {
	{"titan2-trackpad"},
	{}
};

static struct i2c_driver trackpad_driver = {
	.probe = trackpad_probe,
	.shutdown = trackpad_shutdown,
	.driver = {
		.name = "titan2-trackpad",
		.dev_groups = trackpad_groups,
	},
	.id_table = trackpad_id,
};
module_i2c_driver(trackpad_driver);

MODULE_DESCRIPTION("Titan 2 keyboard surface as arrow keys, development binding");
MODULE_LICENSE("GPL");
