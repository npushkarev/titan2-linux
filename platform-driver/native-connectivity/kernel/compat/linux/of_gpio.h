#ifndef T2_CONN_OF_GPIO_H
#define T2_CONN_OF_GPIO_H
#include <linux/gpio.h>
#include <linux/gpio/driver.h>
#include <linux/of.h>
/*
 * This header left the kernel. connfem reads its three pins by legacy number and never requests them, which matters: a
 * request would have R89's pinctrl driver switch each pin's mux to GPIO.
 */
static inline int of_gpio_named_count(const struct device_node *np, const char *name)
{
	return of_count_phandle_with_args(np, name, "#gpio-cells");
}

static inline int of_get_named_gpio(const struct device_node *np, const char *name, int index)
{
	struct of_phandle_args args;
	struct gpio_device *gdev;
	int base, ret;

	ret = of_parse_phandle_with_args(np, name, "#gpio-cells", index, &args);
	if (ret)
		return ret;
	gdev = gpio_device_find_by_fwnode(of_fwnode_handle(args.np));
	of_node_put(args.np);
	if (!gdev)
		return -EPROBE_DEFER;
	base = gpio_device_get_base(gdev);
	gpio_device_put(gdev);
	return base + args.args[0];
}
#endif
