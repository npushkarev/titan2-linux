#ifndef T2_AUDIO_OF_GPIO_H
#define T2_AUDIO_OF_GPIO_H
#include <linux/gpio.h>
#include <linux/gpio/driver.h>
#include <linux/of.h>
static inline int of_get_named_gpio(const struct device_node *np, const char *n, int i)
{
	struct of_phandle_args a;
	struct gpio_device *g;
	int base, ret;
	ret = of_parse_phandle_with_args(np, n, "#gpio-cells", i, &a);
	if (ret)
		return ret;
	g = gpio_device_find_by_fwnode(of_fwnode_handle(a.np));
	of_node_put(a.np);
	if (!g)
		return -EPROBE_DEFER;
	base = gpio_device_get_base(g);
	gpio_device_put(g);
	return base + a.args[0];
}
#endif
