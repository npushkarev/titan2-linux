# SPDX-License-Identifier: GPL-2.0-only
# The kernel has RMI4_CORE off. The core is built here with only F01 and F12; F34 (firmware
# flash) stays out. Load rmi_core.ko first, then titan2-rmi-i2c.ko.
obj-m += rmi_core.o titan2-rmi-i2c.o
rmi_core-y := rmi_bus.o rmi_driver.o rmi_f01.o rmi_2d_sensor.o rmi_f12.o
ccflags-y += -DCONFIG_RMI4_F12=1
