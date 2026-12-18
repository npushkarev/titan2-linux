# Titan 2 extra keys

`titan2-keys.service` adds the keys the physical keyboard lacks:

| Input | Result |
| --- | --- |
| Upper left side key | Esc |
| Lower left side key | Tab |
| Finger moving across the keyboard surface | Arrow keys, one per ~1/12 of the width (left/right) or ~1/6 of the height (up/down) |

Existing keyd mappings stay as they are: Back is Esc, holding Sym is Control,
Fn and Sym give the symbol layers.

## How it works

- The upper left key reaches Linux as the unnamed code 249 on `mtk-pmic-keys`,
  the same device as the power key. The service only reads that device and never
  grabs it, so the power key is untouched.
- The lower left key belongs to the vendor `agold_gpio_key` driver (device tree
  node `agold_gpio_key`: GPIO 73, falling-edge interrupt, debounce 200). The
  driver takes its interrupt (`gpio_key-eint`) and owns the `gpio_key-func`
  input device, but never reports a key. The service reads the line labelled
  `deb-gpios` in `/sys/kernel/debug/gpio` (global GPIO 369, low while pressed)
  every 30 ms while the front panel is on and every second otherwise; two equal
  samples make a press, which types Tab. A read costs about 0.05 ms.
- The keyboard touch surface, `touchPad` on I2C bus 2 (X 0–1440, Y 0–720,
  `BTN_TOUCH`), is otherwise unused and is grabbed while the service runs. The
  first sample of a touch is often pinned to the sensor maximum and is skipped;
  the axis locks after the first step; a touch that starts within 0.4 s of a
  key press on `keyd virtual keyboard` counts as typing and is ignored.
- Output goes through one uinput keyboard, `titan2 extra keys`. It advertises
  the ordinary key range so udev tags it `ID_INPUT_KEYBOARD`; without that tag
  Mir/Lomiri ignores the device. It only ever sends Esc, Tab and the arrows,
  and logs each action (`key esc`, `key tab`, `key left`…) to the journal.
- The program lives in `/home/.titan2-keys/` because `/usr` and `/var/lib` are
  read-only on Ubuntu Touch.

```sh
make keys                                         # inspect only
make keys ANSIBLE_ARGS='-e titan2_keys_apply=true' # install and (re)start
```

Verified on the phone on 8 October 2026: the user confirmed Tab on the lower
key (shell completion), Esc on the upper key (Esc then `b` moves back a word in
the shell) and arrows by swiping.
