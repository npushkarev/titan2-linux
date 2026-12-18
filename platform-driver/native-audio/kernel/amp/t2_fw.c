// SPDX-License-Identifier: GPL-2.0-only
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/kernel_read_file.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include "t2_fw_shim.h"

#undef request_firmware
#undef release_firmware

int t2_request_firmware(const struct firmware **out, const char *name, struct device *dev)
{
	struct firmware *fw;
	void *data = NULL;
	char *path;
	ssize_t n;

	fw = kzalloc(sizeof(*fw), GFP_KERNEL);
	path = kasprintf(GFP_KERNEL, "/lib/firmware/%s", name);
	if (!fw || !path) {
		kfree(fw);
		kfree(path);
		return -ENOMEM;
	}
	n = kernel_read_file_from_path_initns(path, 0, &data, INT_MAX, NULL, READING_FIRMWARE);
	if (n < 0) {
		dev_err(dev, "%s: %zd\n", path, n);
		kfree(fw);
		kfree(path);
		return n;
	}
	kfree(path);
	fw->data = data;
	fw->size = n;
	*out = fw;
	return 0;
}

void t2_release_firmware(const struct firmware *fw)
{
	if (fw) {
		vfree(fw->data);
		kfree(fw);
	}
}
