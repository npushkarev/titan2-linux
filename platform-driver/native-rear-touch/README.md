# Native Rear Touchscreen Driver (`titan2-rear-touch-dev`)

Native Linux 7.2 I2C multitouch driver for the Titan 2 rear touchscreen
(Hynitron CST92xx at `0x5a` on I2C2 `11c22000.i2c`, 410×502, 2 fingers).

## Hardware wiring (verified on Unihertz Titan 2)

- DT node: `/soc/i2c@11c22000/hynitron1@5a`
- `vtp-gpio`: GPIO 81 (power enable)
- `reset-gpio`: GPIO 31 (active-low reset pulse)
- `irq-gpio`: GPIO 13 (falling-edge interrupt)
- Verified live identity: `410×502`, checkcode `0xcbcb7530`, chip ID `0x916e651c`,
  firmware `0x01000006`.
- All I2C transactions are ≤ 13 bytes (within `titan2-i2c-dev`'s 16-byte FIFO).
- Installed with a udev rule (`LIBINPUT_IGNORE_DEVICE=1`) so stray touches on
  the back of the phone do not trigger input on Lomiri's front screen.

## Host tests & R89 module build

```sh
make -C platform-driver/native-rear-touch test
ansible/bin/titan2-native-build 7.2.0-native-t2-vt-no-binder-native-front-r89 \
  titan2-rear-touch-dev /tmp/rear-touch-out platform-driver/native-rear-touch
```
