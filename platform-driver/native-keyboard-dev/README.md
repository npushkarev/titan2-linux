# Input and battery modules on the running kernel

This package runs the physical keyboard, the front touch, the keyboard surface and the
battery gauge as development modules, on a kernel that has no I2C driver and the stock
device tree, so no new boot image is needed.

- `supplier-stub/`: binds to the clock bank at `11e04000`. Without a driver on that block,
  device links keep the I2C controller deferred forever.
- `i2c6/`: the I2C6 controller in FIFO mode for transfers up to 16 bytes, which never
  starts APDMA. It reads the clock gates that the boot chain left on and refuses to bind
  if they are off. It never writes them.
- `i2c/`: the same driver for the other buses, bound through sysfs by `bringup`: I2C11 (gauge),
  I2C0 (front touch) and I2C2 (keyboard surface). `t2-i2c-read.py` does one read at a listed address.
- `keyboard/`: `native-keyboard-logical-keys` with its board check replaced by a position
  check, the stock node's `reset-gpio` and `irq-gpio`, and no regulator calls, as the PMIC
  is read-only on this kernel. It relies on VIO28 being on. Sym is Ctrl, Fn is left Alt,
  Recent is Super and Back is Esc, which the Lomiri toolkit takes as back: see `back-key/`. With no page to
  go back to, Back closes an open popup, then leaves the app, as at the bottom of an Android app's stack; the
  terminal keeps Esc. A short tap on Recent or Fn sends Lomiri's chord for the app spread or the app drawer.
- `keyboard/xkb-symbols-titan2`: the XKB layouts `titan2` and `titan2(ru)`. alt gives the digits and
  symbols printed on the keys; Shift and alt both work held, tapped for one key, or double-tapped to stay.
  `titan2(ru)` puts the Russian letters where ЙЦУКЕН has them; the seven without a key of their own are on
  alt (see the file). Lomiri takes the keymap from the account's AccountsService InputSources, not from
  `MIR_SERVER_KEYMAP` (it falls back to "us"), so the role sets one source, xkb `titan2,titan2+,ru`: one
  keymap, English and Russian as its two groups, Fn+Space between them. Swapping whole keymaps (two sources,
  Super+Space) does not reach running apps on this Mir. `keyboard/test_xkb_titan2.py` types through the
  keymap with libxkbcommon, as Mir does.
- `touch-rail/`: turns on the MT6369 VTP rail. See below.
- `front-touch/rmi/`: the RMI4 core with only F01 and F12, and the I2C transport with the
  stock driver's transfer shape.
- `trackpad/module/`: the keyboard surface, Synaptics at I2C2 `0x20`. Finger movement becomes
  arrow keys inside the module, as this kernel has no uinput. The input device reports those
  keys and nothing else. `trackpad/tests/` has host tests with synthetic touches, and
  `trackpad/probe/` has the programs used to find out how the pad works.
- `fuel-gauge/gauge/`: read-only SH366100 battery monitor, as
  `/sys/class/power_supply/battery`. `fuel-gauge/tools/` reads the gauge and the
  thermistors, and `load_test.py` runs a CPU load that stops on a battery limit.

`ansible/playbooks/native-session.yml` builds them on the Mac, uploads them and links the
units, and `bringup` loads them at every boot.

## Touch rail

The MT6369 VTP rail is off from the bootloader (enable `00`, vosel `04`). Without it the
front touch and the keyboard surface answer on I2C but see no fingers. `touch-rail/` writes
the PMIC directly through PMIF at every boot: VOSEL 9 (2.8 V, not measured with a meter) and
the enable bit. The device tree names only the front touch as consumer. The direct write
remains because the built-in SPMI driver refuses writes.

## Volume keys

`volume-keys/` builds the kernel's own `gpio_keys.c`, unmodified, for the `gpio-keys` device already in
the device tree: GPIO54 for volume up and GPIO55 for volume down. R89 did not select the driver. The
user confirmed that both keys together take a screenshot. One key alone has nothing to act on while
there is no sound. The power key is in [`native-power-key`](../native-power-key/README.md).

## Results on the phone, 2026-11-05

The user confirmed, on R89:

- Front touch.
- Keyboard letters, and digits and symbols through the alt key.
- Swipes on the keyboard surface move the cursor as arrow keys.
- A Recent tap opens the app spread, and a fn tap opens the app drawer.
- The battery icon appears in a screenshot.
- Autostart after a reboot, on R87 and R89.

Measured without the user: the trackpad interrupt count went from 0 to 1497 during three
swipes once VTP was on.

## Local checks

The two files in `trackpad/tests/` build and run on the Mac with the command at the top of
each. They use synthetic data, so a pass says nothing about the real pad, and `make validate`
does not run them.

## Limits

- These are development modules, not the Linux-owned drivers.
- The whole key matrix, key repeat and simultaneous presses have no recorded check.
- The first scans after reset report a phantom row of 7 keys for about 2 seconds. `bringup`
  waits this out before the session starts; the cause is not known.
- A transfer over 16 bytes on I2C6 would take the unqualified APDMA path. The other buses
  refuse it.
- There is no sleep or wake, and no regulator accounting for VIO28 or VTP.
- The charging status comes only from the gauge's current sign, which is inferred. There is
  no charging control.
