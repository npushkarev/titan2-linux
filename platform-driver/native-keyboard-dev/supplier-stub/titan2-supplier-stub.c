// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marks a boot-configured block as ready for the driver core.
 *
 * Device links make a consumer defer until each of its suppliers has a driver. A clock
 * bank LK left running has none on this kernel, so a consumer that only reads its gate
 * status would wait forever. Bind this to such a block with driver_override. It touches
 * no hardware and provides nothing.
 */
#include <linux/module.h>
#include <linux/platform_device.h>

static int titan2_supplier_stub_probe(struct platform_device *pdev)
{
	return 0;
}

static struct platform_driver titan2_supplier_stub_driver = {
	.probe = titan2_supplier_stub_probe,
	.driver = {
		.name = "titan2-supplier-stub",
	},
};
module_platform_driver(titan2_supplier_stub_driver);

MODULE_DESCRIPTION("Marks a boot-configured block as ready for its consumers");
MODULE_LICENSE("GPL");
