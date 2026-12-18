/* R89 has CONFIG_FW_LOADER off, so linux/firmware.h gives -EINVAL stubs. Read the file directly. */
#ifndef T2_FW_SHIM_H
#define T2_FW_SHIM_H
#include <linux/firmware.h>
int t2_request_firmware(const struct firmware **fw, const char *name, struct device *dev);
void t2_release_firmware(const struct firmware *fw);
#define request_firmware t2_request_firmware
#define release_firmware t2_release_firmware
#endif
