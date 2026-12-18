// SPDX-License-Identifier: GPL-2.0-only
/*
 * Native Linux 7.2 Titan 2 side key for the exact reviewed stock GPIO73 node.
 * Stock gpio_key.ko SHA256 a007c32d34e16773cfd1f53d5da41ad297b4a66d317ddc9206d951d4a2d00941;
 * stock V01.00.10 DTBO fragment44: /agold_gpio_key, &pio pin73 flags0,
 * interrupts<73 2>, debounce200 us. Runtime identity is separately inspected
 * through guarded Ansible. This default-off driver matches only the reviewed side-key compatible/node.
 * It leaves standard gpio-keys and volume GPIO54/55 unselected.
 *
 * Report standard KEY_TAB for the proven lower-left key; keep gpio_key-func identity,
 * both IRQ edges and 3200ms wake hold. Unlike the stock global work pointer,
 * all state is per-device, with complete stop/IRQ/work/input cleanup.
 */
#include <linux/completion.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "side-key-core.h"

struct titan2_side_key {
	struct device *dev;
	struct gpio_desc *gpio;
	struct input_dev *input;
	struct mutex lock;
	struct completion stopped;
	struct delayed_work work;
	struct titan2_key_core core;
	int irq;
	bool stopping;
	bool wake_configured;
	bool irq_wake;
};

static bool titan2_key_node_at_path(struct device_node *node, const char *path)
{
	struct device_node *expected = of_find_node_by_path(path);
	bool matches = expected && expected == node;

	of_node_put(expected);
	return matches;
}

static int titan2_key_validate_dt(struct device *dev)
{
	struct device_node *node = dev->of_node, *parent;
	struct of_phandle_args args;
	u32 debounce, interrupts[2];
	int ret;

	if (!node || of_property_count_strings(node, "compatible") != 1 ||
	    !of_device_is_compatible(node, "mediatek,agold_gpio_key") ||
	    !titan2_key_node_at_path(node, "/agold_gpio_key") ||
	    !of_device_is_available(node))
		return -ENODEV;
	if (of_count_phandle_with_args(node, "deb-gpios", "#gpio-cells") != 1 ||
	    of_property_count_u32_elems(node, "interrupt-parent") != 1)
		return -EINVAL;
	ret = of_parse_phandle_with_args(node, "deb-gpios", "#gpio-cells", 0, &args);
	if (ret)
		return ret;
	ret = args.args_count == 2 && args.args[0] == 73 && !args.args[1] &&
		titan2_key_node_at_path(args.np, "/soc/pinctrl") ? 0 : -EINVAL;
	of_node_put(args.np);
	if (ret)
		return ret;
	if (of_property_count_u32_elems(node, "debounce") != 1 ||
	    of_property_read_u32(node, "debounce", &debounce) ||
	    debounce != TITAN2_SIDE_KEY_DEBOUNCE_US ||
	    of_property_count_u32_elems(node, "interrupts") != 2 ||
	    of_property_read_u32_array(node, "interrupts", interrupts, 2) ||
	    interrupts[0] != 73 || interrupts[1] != IRQ_TYPE_EDGE_FALLING)
		return -EINVAL;
	parent = of_parse_phandle(node, "interrupt-parent", 0);
	ret = titan2_key_node_at_path(parent, "/soc/pinctrl") ? 0 : -EINVAL;
	of_node_put(parent);
	return ret;
}

static void titan2_key_emit(struct titan2_side_key *key,
			    const struct titan2_key_result *result)
{
	if (!result->event)
		return;
	input_report_key(key->input, TITAN2_SIDE_KEY_CODE, result->pressed);
	input_sync(key->input);
}

static void titan2_key_work(struct work_struct *work)
{
	struct titan2_side_key *key = container_of(to_delayed_work(work),
						 struct titan2_side_key, work);
	struct titan2_key_result result;
	unsigned long delay;
	int raw, ret;

	mutex_lock(&key->lock);
	if (key->stopping || key->core.paused)
		goto out;
	raw = gpiod_get_raw_value_cansleep(key->gpio);
	ret = titan2_key_sample(&key->core, raw, ktime_to_us(ktime_get()), &result);
	titan2_key_emit(key, &result);
	if (ret)
		dev_err_ratelimited(key->dev, "side key read failed: %d\n", ret);
	if (result.delay_us) {
		/* Delayed work rounds up to a scheduler tick (4ms for HZ250).
		 * Thus software confirmation can exceed stock debounce200us.
		 * No busy-wait or unbounded GPIO retry is performed.
		 */
		delay = max_t(unsigned long, 1, usecs_to_jiffies(result.delay_us));
		mod_delayed_work(system_percpu_wq, &key->work, delay);
	}
out:
	mutex_unlock(&key->lock);
}

static irqreturn_t titan2_key_irq(int irq, void *data)
{
	struct titan2_side_key *key = data;

	mutex_lock(&key->lock);
	if (!key->stopping) {
		pm_wakeup_event(key->dev, TITAN2_SIDE_KEY_WAKE_MS);
		if (!key->core.paused)
			mod_delayed_work(system_percpu_wq, &key->work, 0);
	}
	mutex_unlock(&key->lock);
	(void)irq;
	return IRQ_HANDLED;
}

/* Registered after managed IRQ/input resources; runs before their release.
 * Set the terminal flag before disable_irq/cancel, outside their wait calls.
 */
static void titan2_side_key_stop(void *data)
{
	struct titan2_side_key *key = data;
	struct titan2_key_result result;

	mutex_lock(&key->lock);
	if (key->stopping) {
		mutex_unlock(&key->lock);
		wait_for_completion(&key->stopped);
		return;
	}
	key->stopping = true;
	titan2_key_stop(&key->core, &result);
	titan2_key_emit(key, &result);
	mutex_unlock(&key->lock);
	disable_irq(key->irq);
	cancel_delayed_work_sync(&key->work);
	if (key->irq_wake) {
		disable_irq_wake(key->irq);
		key->irq_wake = false;
	}
	if (key->wake_configured) {
		device_init_wakeup(key->dev, false);
		key->wake_configured = false;
	}
	complete_all(&key->stopped);
}

static int titan2_side_key_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct titan2_side_key *key;
	int ret;

	ret = titan2_key_validate_dt(dev);
	if (ret)
		return dev_err_probe(dev, ret, "unreviewed side key DT resources\n");
	key = devm_kzalloc(dev, sizeof(*key), GFP_KERNEL);
	if (!key)
		return -ENOMEM;
	key->dev = dev;
	mutex_init(&key->lock);
	init_completion(&key->stopped);
	titan2_key_init(&key->core);
	INIT_DELAYED_WORK(&key->work, titan2_key_work);
	key->gpio = devm_gpiod_get(dev, "deb", GPIOD_IN);
	if (IS_ERR(key->gpio))
		return dev_err_probe(dev, PTR_ERR(key->gpio), "cannot acquire side key GPIO\n");
	/* Existing titan2-keys userspace identifies this read-only GPIO label.
	 * Keep its polling fallback usable while native KEY_TAB is evaluated.
	 */
	ret = gpiod_set_consumer_name(key->gpio, "deb-gpios");
	if (ret)
		return dev_err_probe(dev, ret, "cannot preserve side key consumer label\n");
	if (gpiod_is_active_low(key->gpio))
		return dev_err_probe(dev, -EINVAL, "unreviewed side key GPIO flags\n");
	ret = gpiod_set_debounce(key->gpio, TITAN2_SIDE_KEY_DEBOUNCE_US);
	if (ret && ret != -ENOTSUPP && ret != -EINVAL)
		return dev_err_probe(dev, ret, "cannot configure side key debounce\n");
	if (ret)
		dev_info(dev, "hardware debounce unavailable; software confirmation enabled\n");
	key->irq = gpiod_to_irq(key->gpio);
	if (key->irq < 0)
		return dev_err_probe(dev, key->irq, "cannot map side key IRQ\n");
	key->input = devm_input_allocate_device(dev);
	if (!key->input)
		return -ENOMEM;
	key->input->name = "gpio_key-func";
	key->input->phys = "titan2-side-key/input0";
	key->input->id.bustype = BUS_HOST;
	key->input->id.vendor = 0xfa;
	key->input->id.product = 0xfa;
	key->input->id.version = 0x100;
	input_set_capability(key->input, EV_KEY, TITAN2_SIDE_KEY_CODE);
	ret = input_register_device(key->input);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register side key input\n");
	platform_set_drvdata(pdev, key);
	ret = devm_request_threaded_irq(dev, key->irq, NULL, titan2_key_irq,
				       IRQF_ONESHOT |
				       IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
				       "titan2-side-key", key);
	if (ret)
		return dev_err_probe(dev, ret, "cannot request side key IRQ\n");
	ret = devm_add_action_or_reset(dev, titan2_side_key_stop, key);
	if (ret)
		return ret;
	/* device_init_wakeup() sets capability before allocating its source.
	 * The existing stop action must clear even a partially failed attempt. */
	key->wake_configured = true;
	ret = device_init_wakeup(dev, true);
	if (ret)
		return dev_err_probe(dev, ret, "cannot configure side key wakeup\n");
	ret = enable_irq_wake(key->irq);
	if (ret)
		return dev_err_probe(dev, ret, "cannot enable side key IRQ wake\n");
	key->irq_wake = true;
	/* Sample after IRQ registration as well, so a key held at probe or an
	 * edge during registration is reconciled without inventing a press.
	 */
	mutex_lock(&key->lock);
	mod_delayed_work(system_percpu_wq, &key->work, 0);
	mutex_unlock(&key->lock);
	return 0;
}

static void titan2_side_key_remove(struct platform_device *pdev)
{
	titan2_side_key_stop(platform_get_drvdata(pdev));
}

static void titan2_side_key_shutdown(struct platform_device *pdev)
{
	titan2_side_key_stop(platform_get_drvdata(pdev));
}

static int titan2_side_key_suspend(struct device *dev)
{
	struct titan2_side_key *key = dev_get_drvdata(dev);

	/* IRQ wake is armed by the IRQ core at suspend_device_irqs(). Do not
	 * combine IRQF_NO_SUSPEND with enable_irq_wake() for this device.
	 * An edge in the earlier suspend phase may hold/abort system sleep,
	 * but must not queue GPIO reads after the supplier is suspended.
	 */
	mutex_lock(&key->lock);
	titan2_key_pause(&key->core);
	mutex_unlock(&key->lock);
	cancel_delayed_work_sync(&key->work);
	return 0;
}

static int titan2_side_key_resume(struct device *dev)
{
	struct titan2_side_key *key = dev_get_drvdata(dev);

	mutex_lock(&key->lock);
	if (!key->stopping) {
		titan2_key_resume(&key->core);
		mod_delayed_work(system_percpu_wq, &key->work, 0);
	}
	mutex_unlock(&key->lock);
	return 0;
}

static const struct dev_pm_ops titan2_side_key_pm = {
	.suspend = titan2_side_key_suspend,
	.resume = titan2_side_key_resume,
	.freeze = titan2_side_key_suspend,
	.thaw = titan2_side_key_resume,
	.poweroff = titan2_side_key_suspend,
	.restore = titan2_side_key_resume,
};

static const struct of_device_id titan2_side_key_match[] = {
	{ .compatible = "mediatek,agold_gpio_key" },
	{ }
};
MODULE_DEVICE_TABLE(of, titan2_side_key_match);

static struct platform_driver titan2_side_key_driver = {
	.probe = titan2_side_key_probe,
	.remove = titan2_side_key_remove,
	.shutdown = titan2_side_key_shutdown,
	.driver = {
		.name = "titan2-side-key",
		.of_match_table = titan2_side_key_match,
		.pm = &titan2_side_key_pm,
	},
};
module_platform_driver(titan2_side_key_driver);

MODULE_DESCRIPTION("Native Titan 2 side key on exact reviewed stock GPIO73 binding");
MODULE_AUTHOR("Titan 2 driver contributors");
MODULE_LICENSE("GPL");
