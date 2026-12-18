// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 AW9523 keyboard, independently reconstructed from the pinned stock ELF.
 * Development binding of ../../native-keyboard-logical-keys on the stock device
 * tree node, created explicitly through new_device. The stock GPIO21 reference has
 * unknown physical function and is not requested here.
 */
#include <linux/build_bug.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/regulator/consumer.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include "board-node-path.h"
#include "control-core.h"

#define TITAN2_KEYBOARD_NODE "/soc/i2c@11e01000/aw9523b_led@58"
#define TITAN2_KEYBOARD_TAP_MS 300
#define TITAN2_KEYBOARD_CHORD_MS 150

struct titan2_keyboard_device {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset;
	struct gpio_desc *irq_gpio;
	struct titan2_keyboard core;
	/* Transitions drain work outside lock. Work/IRQ take only lock. */
	struct mutex transition_lock;
	struct mutex lock; /* serializes matrix scan state, IRQ enable, and I2C access */
	/* Serialize all teardown callers while IRQ/work/timer are drained. */
	struct mutex stop_lock;
	struct work_struct work;
	struct hrtimer timer;
	int irq;
	bool irq_enabled;
	bool scan_allowed;
	bool ready;
	bool stopping;
	/* Recent or Fn while no other key has gone down since it did. */
	unsigned int tap_key;
	unsigned long tap_deadline;
};

static int titan2_keyboard_read(void *context, unsigned char reg,
				unsigned char *bytes, unsigned int length)
{
	struct titan2_keyboard_device *keyboard = context;
	struct i2c_client *client = keyboard->client;
	struct i2c_msg messages[2] = {
		{.addr = client->addr, .len = 1, .buf = &reg},
		{.addr = client->addr, .flags = I2C_M_RD, .len = length,
		 .buf = bytes},
	};

	return i2c_transfer(client->adapter, messages, ARRAY_SIZE(messages));
}

static int titan2_keyboard_write(void *context, const unsigned char *bytes,
				 unsigned int length)
{
	struct titan2_keyboard_device *keyboard = context;

	return i2c_master_send(keyboard->client, bytes, length);
}

static int titan2_keyboard_supply(void *context, bool enable)
{
	/* VIO28 is left on by the boot chain; the PMIC is read-only on this kernel. */
	(void)context;
	(void)enable;
	return 0;
}

static int titan2_keyboard_reset(void *context, bool raw_high)
{
	struct titan2_keyboard_device *keyboard = context;

	return gpiod_direction_output_raw(keyboard->reset, raw_high);
}

static void titan2_keyboard_delay(void *context, unsigned int microseconds)
{
	(void)context;
	usleep_range(microseconds, microseconds + 100);
}

static void titan2_keyboard_click(struct input_dev *input, unsigned int key)
{
	input_event(input, EV_KEY, key, 1);
	input_event(input, EV_SYN, SYN_REPORT, 0);
	input_event(input, EV_KEY, key, 0);
	input_event(input, EV_SYN, SYN_REPORT, 0);
}

/*
 * Lomiri has no recent-apps or home key, only chords. Recent is Super and Fn is Alt, so holding
 * them still works for the launcher and for chords. A short tap with no other key gives what the
 * key means on stock: Recent opens the app spread (Super+W), Fn opens the app drawer (Super+A).
 */
static void titan2_keyboard_event(void *context, unsigned int type,
				  unsigned int code, int value)
{
	struct titan2_keyboard_device *keyboard = context;
	struct input_dev *input = keyboard->input;
	bool tap = false;

	if (type == EV_KEY && value) {
		keyboard->tap_key = code == KEY_LEFTMETA || code == KEY_LEFTALT ? code : 0;
		keyboard->tap_deadline = jiffies + msecs_to_jiffies(TITAN2_KEYBOARD_TAP_MS);
	} else if (type == EV_KEY) {
		tap = code == keyboard->tap_key && time_before(jiffies, keyboard->tap_deadline);
		keyboard->tap_key = 0;
	}
	/* Super is still down here, so this is the chord. */
	if (tap && code == KEY_LEFTMETA)
		titan2_keyboard_click(input, KEY_W);
	input_event(input, type, code, value);
	if (tap && code == KEY_LEFTALT) {
		input_event(input, EV_SYN, SYN_REPORT, 0);
		input_event(input, EV_KEY, KEY_LEFTMETA, 1);
		input_event(input, EV_SYN, SYN_REPORT, 0);
		titan2_keyboard_click(input, KEY_A);
		/*
		 * The launcher opens its drawer on a timer, and releasing Super
		 * earlier cancels it.
		 */
		msleep(TITAN2_KEYBOARD_CHORD_MS);
		input_event(input, EV_KEY, KEY_LEFTMETA, 0);
	}
}

/* Linux input PM/reset can release its key bitmap independently of our
 * physical snapshot. Reconcile only after a complete successful fresh scan.
 * Duplicate downs are filtered by the input core and do not restart repeat.
 * Keeping this on the existing logical policy preserves legacy reporting.
 */
static void titan2_keyboard_reconcile_input_locked(struct titan2_keyboard_device *keyboard)
{
	unsigned int input, output;
	bool held = false;

	if (!IS_ENABLED(CONFIG_KEYBOARD_TITAN2_AW9523_LOGICAL_KEYS))
		return;
	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output)
		for (input = 0; input < TITAN2_MATRIX_INPUTS; ++input)
			if (!(keyboard->core.matrix.samples[output] & (1U << input))) {
				input_event(keyboard->input, EV_KEY,
					    titan2_matrix_keycode(input, output), 1);
				held = true;
			}
	if (held)
		input_event(keyboard->input, EV_SYN, SYN_REPORT, 0);
}

static void titan2_keyboard_disable_irq_locked(struct titan2_keyboard_device *keyboard)
{
	WRITE_ONCE(keyboard->scan_allowed, false);
	if (keyboard->irq_enabled) {
		keyboard->irq_enabled = false;
		disable_irq_nosync(keyboard->irq);
	}
}

static void titan2_keyboard_error_locked(struct titan2_keyboard_device *keyboard,
					 int error,
					 const struct titan2_keyboard_result *result)
{
	titan2_keyboard_disable_irq_locked(keyboard);
	dev_err(&keyboard->client->dev,
		"keyboard stopped after error %d (restore %d, power cleanup %d)\n",
		error, result->matrix.cleanup_error, result->cleanup_error);
}

static void titan2_keyboard_schedule_locked(struct titan2_keyboard_device *keyboard,
					    enum titan2_keyboard_wait wait)
{
	if (wait != TITAN2_KEYBOARD_WAIT_IRQ && keyboard->scan_allowed)
		hrtimer_start(&keyboard->timer, ns_to_ktime((u64)wait * 1000),
			      HRTIMER_MODE_REL);
}

static void titan2_keyboard_work(struct work_struct *work)
{
	struct titan2_keyboard_device *keyboard =
		container_of(work, struct titan2_keyboard_device, work);
	struct titan2_keyboard_result result;
	int ret;

	mutex_lock(&keyboard->lock);
	if (!keyboard->scan_allowed || keyboard->stopping)
		goto unlock;
	ret = titan2_keyboard_step(&keyboard->core, &result);
	if (ret) {
		titan2_keyboard_error_locked(keyboard, ret, &result);
	} else {
		titan2_keyboard_reconcile_input_locked(keyboard);
		titan2_keyboard_schedule_locked(keyboard, result.wait);
	}
unlock:
	mutex_unlock(&keyboard->lock);
}

static enum hrtimer_restart titan2_keyboard_timer(struct hrtimer *timer)
{
	struct titan2_keyboard_device *keyboard =
		container_of(timer, struct titan2_keyboard_device, timer);

	/* Stop/pause first prohibit scheduling, then cancel the timer and drain
	 * this work item. A timer racing that flag is covered by both drains.
	 */
	if (READ_ONCE(keyboard->scan_allowed))
		queue_work(system_percpu_wq, &keyboard->work);
	return HRTIMER_NORESTART;
}

static irqreturn_t titan2_keyboard_irq(int irq, void *context)
{
	struct titan2_keyboard_device *keyboard = context;
	struct titan2_keyboard_result result;
	int ret;

	(void)irq;
	mutex_lock(&keyboard->lock);
	if (!keyboard->scan_allowed || keyboard->stopping)
		goto unlock;
	ret = titan2_keyboard_interrupt(&keyboard->core, &result);
	if (ret)
		titan2_keyboard_error_locked(keyboard, ret, &result);
	else
		titan2_keyboard_schedule_locked(keyboard, result.wait);
unlock:
	mutex_unlock(&keyboard->lock);
	return IRQ_HANDLED;
}

static void titan2_keyboard_drain(struct titan2_keyboard_device *keyboard)
{
	synchronize_irq(keyboard->irq);
	hrtimer_cancel(&keyboard->timer);
	cancel_work_sync(&keyboard->work);
}

static int titan2_keyboard_activate_locked(struct titan2_keyboard_device *keyboard)
{
	struct titan2_keyboard_result result;
	int ret;

	if (!keyboard->ready || keyboard->stopping ||
	    !titan2_keyboard_active(&keyboard->core))
		return 0;
	ret = titan2_keyboard_step(&keyboard->core, &result);
	if (ret) {
		titan2_keyboard_error_locked(keyboard, ret, &result);
		return ret;
	}
	titan2_keyboard_reconcile_input_locked(keyboard);
	WRITE_ONCE(keyboard->scan_allowed, true);
	if (!keyboard->irq_enabled) {
		keyboard->irq_enabled = true;
		enable_irq(keyboard->irq);
	}
	titan2_keyboard_schedule_locked(keyboard, result.wait);
	return 0;
}

static int titan2_keyboard_set_pause(struct titan2_keyboard_device *keyboard,
				     bool display, bool pause)
{
	struct titan2_keyboard_result result;
	bool was_active;
	int ret;

	mutex_lock(&keyboard->transition_lock);
	mutex_lock(&keyboard->lock);
	if (keyboard->stopping) {
		ret = -ENODEV;
		goto unlock;
	}
	was_active = keyboard->scan_allowed;
	if (pause)
		titan2_keyboard_disable_irq_locked(keyboard);
	ret = titan2_keyboard_pause(&keyboard->core, display, pause, &result);
	/* A latched fault is safe to suspend past only when cleanup confirmed the
	 * chip's reset is asserted. If reset cleanup failed, hardware state is
	 * unknown and the PM core must still see the error.
	 */
	if (ret && pause && titan2_keyboard_quiesced(&keyboard->core))
		ret = 0;
	if (ret)
		titan2_keyboard_error_locked(keyboard, ret, &result);
	mutex_unlock(&keyboard->lock);
	/* The transition mutex prevents resume from arming new work during this
	 * drain. Neither IRQ nor work needs that mutex, so no lock cycle occurs.
	 */
	if (pause || ret)
		titan2_keyboard_drain(keyboard);
	mutex_lock(&keyboard->lock);
	if (!ret && !pause && !was_active)
		ret = titan2_keyboard_activate_locked(keyboard);
unlock:
	mutex_unlock(&keyboard->lock);
	mutex_unlock(&keyboard->transition_lock);
	return ret;
}

static ssize_t sleep_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_keyboard_device *keyboard = dev_get_drvdata(dev);
	bool sleeping;

	mutex_lock(&keyboard->lock);
	sleeping = keyboard->core.display_paused;
	mutex_unlock(&keyboard->lock);
	return sysfs_emit(buf, "%u\n", sleeping ? 1 : 0);
}

static ssize_t sleep_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct titan2_keyboard_device *keyboard = dev_get_drvdata(dev);
	bool sleep;
	int ret;

	ret = kstrtobool(buf, &sleep);
	if (ret)
		return ret;
	ret = titan2_keyboard_set_pause(keyboard, true, sleep);
	return ret ?: count;
}
static DEVICE_ATTR_RW(sleep);

static struct attribute *titan2_keyboard_attrs[] = {
	&dev_attr_sleep.attr,
	NULL,
};
ATTRIBUTE_GROUPS(titan2_keyboard);

static void titan2_keyboard_stop_action(void *context)
{
	struct titan2_keyboard_device *keyboard = context;
	struct titan2_keyboard_result result;
	int ret;

	mutex_lock(&keyboard->stop_lock);
	mutex_lock(&keyboard->transition_lock);
	mutex_lock(&keyboard->lock);
	keyboard->stopping = true;
	titan2_keyboard_disable_irq_locked(keyboard);
	mutex_unlock(&keyboard->lock);
	titan2_keyboard_drain(keyboard);
	mutex_lock(&keyboard->lock);
	ret = titan2_keyboard_stop(&keyboard->core, &result);
	if (ret)
		dev_err(&keyboard->client->dev, "keyboard terminal cleanup: %d\n", ret);
	mutex_unlock(&keyboard->lock);
	mutex_unlock(&keyboard->transition_lock);
	mutex_unlock(&keyboard->stop_lock);
}

/*
 * Development binding on the stock device tree node. The client is created through
 * new_device on the I2C6 controller, so it has no OF node of its own yet. The GPIOs
 * come from the stock node; reset-gpio and irq-gpio are the names it uses.
 */
static int titan2_keyboard_board(struct i2c_client *client)
{
	struct device *controller = client->adapter->dev.parent;
	struct device_node *node;

	if (client->addr != 0x58 || !controller ||
	    !titan2_node_is_at_path(controller->of_node, "/soc/i2c@11e01000"))
		return -ENODEV;
	node = of_find_node_by_path(TITAN2_KEYBOARD_NODE);
	if (!node)
		return -ENODEV;
	device_set_node(&client->dev, of_fwnode_handle(node));
	of_node_put(node);
	return 0;
}

static int titan2_keyboard_probe(struct i2c_client *client)
{
	struct titan2_keyboard_device *keyboard;
	struct titan2_keyboard_io io;
	struct titan2_keyboard_result result;
	unsigned int input, output;
	int ret;

	ret = titan2_keyboard_board(client);
	if (ret)
		return dev_err_probe(&client->dev, ret, "not the Titan 2 keyboard position\n");
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	keyboard = devm_kzalloc(&client->dev, sizeof(*keyboard), GFP_KERNEL);
	if (!keyboard)
		return -ENOMEM;
	keyboard->client = client;
	mutex_init(&keyboard->lock);
	mutex_init(&keyboard->transition_lock);
	mutex_init(&keyboard->stop_lock);
	INIT_WORK(&keyboard->work, titan2_keyboard_work);
	hrtimer_setup(&keyboard->timer, titan2_keyboard_timer,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	keyboard->reset = devm_gpiod_get(&client->dev, "reset", GPIOD_ASIS);
	if (IS_ERR(keyboard->reset))
		return dev_err_probe(&client->dev, PTR_ERR(keyboard->reset), "reset\n");
	keyboard->irq_gpio = devm_gpiod_get(&client->dev, "irq", GPIOD_IN);
	if (IS_ERR(keyboard->irq_gpio))
		return dev_err_probe(&client->dev, PTR_ERR(keyboard->irq_gpio), "IRQ GPIO\n");
	keyboard->irq = gpiod_to_irq(keyboard->irq_gpio);
	if (keyboard->irq < 0)
		return keyboard->irq;
	keyboard->input = devm_input_allocate_device(&client->dev);
	if (!keyboard->input)
		return -ENOMEM;
	keyboard->input->name = "TitanKey";
	keyboard->input->id.bustype = BUS_I2C;
	keyboard->input->id.vendor = 0x2533;
	keyboard->input->id.product = 0x2533;
	/* The input core owns repeat timing; matrix polls report edges only. */
	__set_bit(EV_REP, keyboard->input->evbit);
	for (input = 0; input < TITAN2_MATRIX_INPUTS; ++input)
		for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output)
			input_set_capability(keyboard->input, EV_KEY,
					     titan2_matrix_keycode(input, output));
	/* Stock advertises CUT even though the64th record is outside9x7. */
	input_set_capability(keyboard->input, EV_KEY, 137);
	ret = input_register_device(keyboard->input);
	if (ret)
		return ret;
	io.context = keyboard;
	io.read = titan2_keyboard_read;
	io.write = titan2_keyboard_write;
	io.supply = titan2_keyboard_supply;
	io.reset = titan2_keyboard_reset;
	io.delay_us = titan2_keyboard_delay;
	io.event = titan2_keyboard_event;
	ret = titan2_keyboard_init(&keyboard->core, &io);
	if (ret)
		return ret;
	if (IS_ENABLED(CONFIG_KEYBOARD_TITAN2_AW9523_LOGICAL_KEYS)) {
		ret = titan2_matrix_enable_logical_keys(&keyboard->core.matrix);
		if (ret)
			return ret;
	}
	ret = devm_request_threaded_irq(&client->dev, keyboard->irq, NULL,
					titan2_keyboard_irq,
					IRQF_ONESHOT | IRQF_TRIGGER_LOW | IRQF_NO_AUTOEN,
					"TitanKey", keyboard);
	if (ret)
		return ret;
	i2c_set_clientdata(client, keyboard);
	/* Registered last: this drains activity while input/IRQ/GPIO/supply still
	 * exist. Probe failures also invoke it before any devres is released.
	 */
	ret = devm_add_action_or_reset(&client->dev, titan2_keyboard_stop_action, keyboard);
	if (ret)
		return ret;
	mutex_lock(&keyboard->lock);
	ret = titan2_keyboard_start(&keyboard->core, &result);
	if (ret)
		titan2_keyboard_error_locked(keyboard, ret, &result);
	mutex_unlock(&keyboard->lock);
	if (ret)
		return ret;
	mutex_lock(&keyboard->transition_lock);
	mutex_lock(&keyboard->lock);
	keyboard->ready = true;
	ret = titan2_keyboard_activate_locked(keyboard);
	mutex_unlock(&keyboard->lock);
	mutex_unlock(&keyboard->transition_lock);
	return ret;
}

static void titan2_keyboard_remove(struct i2c_client *client)
{
	titan2_keyboard_stop_action(i2c_get_clientdata(client));
}

static void titan2_keyboard_shutdown(struct i2c_client *client)
{
	titan2_keyboard_stop_action(i2c_get_clientdata(client));
}

static int titan2_keyboard_suspend(struct device *device)
{
	return titan2_keyboard_set_pause(dev_get_drvdata(device), false, true);
}

static int titan2_keyboard_resume(struct device *device)
{
	return titan2_keyboard_set_pause(dev_get_drvdata(device), false, false);
}

static const struct dev_pm_ops titan2_keyboard_pm = {
	.suspend = titan2_keyboard_suspend,
	.resume = titan2_keyboard_resume,
	.freeze = titan2_keyboard_suspend,
	.thaw = titan2_keyboard_resume,
	.poweroff = titan2_keyboard_suspend,
	.restore = titan2_keyboard_resume,
};

static const struct i2c_device_id titan2_keyboard_id[] = {
	{"titan2-aw9523"},
	{}
};

static struct i2c_driver titan2_keyboard_driver = {
	.probe = titan2_keyboard_probe,
	.remove = titan2_keyboard_remove,
	.shutdown = titan2_keyboard_shutdown,
	.driver = {
		.name = "titan2-keyboard",
		.dev_groups = titan2_keyboard_groups,
		.pm = &titan2_keyboard_pm,
	},
	.id_table = titan2_keyboard_id,
};
module_i2c_driver(titan2_keyboard_driver);

static_assert(__same_type(&titan2_keyboard_probe, ((struct i2c_driver *)0)->probe));
static_assert(__same_type(&titan2_keyboard_remove, ((struct i2c_driver *)0)->remove));
static_assert(__same_type(&titan2_keyboard_shutdown, ((struct i2c_driver *)0)->shutdown));
static_assert(__same_type(&titan2_keyboard_irq, (irq_handler_t)0));
static_assert(__same_type(&titan2_keyboard_work, ((struct work_struct *)0)->func));
static_assert(__same_type(&titan2_keyboard_timer, ((struct hrtimer *)0)->function));
static_assert(__same_type(&titan2_keyboard_suspend, ((const struct dev_pm_ops *)0)->suspend));
static_assert(__same_type(&titan2_keyboard_resume, ((const struct dev_pm_ops *)0)->resume));
static_assert(__same_type(&titan2_keyboard_read, ((struct titan2_keyboard_io *)0)->read));
static_assert(__same_type(&titan2_keyboard_write, ((struct titan2_keyboard_io *)0)->write));
static_assert(__same_type(&titan2_keyboard_supply, ((struct titan2_keyboard_io *)0)->supply));
static_assert(__same_type(&titan2_keyboard_reset, ((struct titan2_keyboard_io *)0)->reset));
static_assert(__same_type(&titan2_keyboard_delay, ((struct titan2_keyboard_io *)0)->delay_us));
static_assert(__same_type(&titan2_keyboard_event, ((struct titan2_keyboard_io *)0)->event));

MODULE_DESCRIPTION("Titan 2 AW9523 keyboard, development binding on the stock device tree node");
MODULE_LICENSE("GPL");
