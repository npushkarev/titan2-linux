// SPDX-License-Identifier: GPL-2.0-only
/*
 * Test only: lets a script press keys, as this kernel has no uinput. The first device's name makes
 * screen-powerd take it as a power key. The second device is an ordinary key source: read it to see
 * whether an event would reach a client such as Weston, which the udev rule keeps away from both.
 *
 *   echo 1 > /sys/module/titan2_screen_test/parameters/power_key   and 0 to release
 *   echo 1 > /sys/module/titan2_screen_test/parameters/other_key   KEY_A; and 0 to release
 *
 * It touches no hardware. Do not leave it loaded.
 */
#include <linux/input.h>
#include <linux/module.h>

static struct input_dev *power_input, *other_input;

static int register_one(struct input_dev **out, const char *name, unsigned int code)
{
	struct input_dev *input = input_allocate_device();
	int ret;

	if (!input)
		return -ENOMEM;
	input->name = name;
	input->id.bustype = BUS_VIRTUAL;
	input_set_capability(input, EV_KEY, code);
	ret = input_register_device(input);
	if (ret) {
		input_free_device(input);
		return ret;
	}
	*out = input;
	return 0;
}

static int press(const char *value, struct input_dev *input, unsigned int code)
{
	bool down;
	int ret = kstrtobool(value, &down);

	if (ret)
		return ret;
	if (!input)
		return -ENODEV;
	input_report_key(input, code, down);
	input_sync(input);
	return 0;
}

static int set_power_key(const char *value, const struct kernel_param *param)
{
	return press(value, power_input, KEY_POWER);
}

static int set_other_key(const char *value, const struct kernel_param *param)
{
	return press(value, other_input, KEY_A);
}

static const struct kernel_param_ops power_key_ops = { .set = set_power_key };
static const struct kernel_param_ops other_key_ops = { .set = set_other_key };
module_param_cb(power_key, &power_key_ops, NULL, 0200);
module_param_cb(other_key, &other_key_ops, NULL, 0200);

static int __init screen_test_init(void)
{
	int ret = register_one(&power_input, "titan2-power-key-test", KEY_POWER);

	if (ret)
		return ret;
	ret = register_one(&other_input, "titan2-keys-test", KEY_A);
	if (ret)
		input_unregister_device(power_input);
	return ret;
}

static void __exit screen_test_exit(void)
{
	input_unregister_device(other_input);
	input_unregister_device(power_input);
}

module_init(screen_test_init);
module_exit(screen_test_exit);

MODULE_DESCRIPTION("Test keys for the Titan 2 screen power daemon");
MODULE_LICENSE("GPL");
