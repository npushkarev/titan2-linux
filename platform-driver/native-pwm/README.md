# PWM users on native Linux: IR transmitter and keyboard backlight

`kernel/titan2-pwm.c` drives the two users of the PWM block on R89, which has neither `CONFIG_PWM` nor
`CONFIG_RC_CORE`. One lock covers the registers they share: the enable word and the source clock fields.

- The IR LED: the module binds the `irtx-pwm` node and gives `/dev/lirc0`.
- The keyboard backlight: the module binds the `keypad_led` node and gives the LED `titan2::kbd_backlight`
  (0-255). Its channel 2, out on GPIO21, repeats a 64-bit pattern of 1 µs bits, about 15.6 kHz, in FIFO mode
  with `WAVE_NUM` 0; the brightness is the share of 1 bits, at least the node's `min_brightness`.
  `screen-powerd` sets it to 255 with the screen and 0 without it.

The IR device speaks the part of the LIRC interface
that `owner/ir` uses: pulse/space writes, `LIRC_SET_SEND_CARRIER` and `LIRC_SET_SEND_DUTY_CYCLE`.

```
ir tv-lg power                    # ir --list shows all 8 TV brands + AC presets
ir nec 0x04 0x08
ir necext 0x00 0xBF 0x0D          # Hisense VIDAA/EN2B27
ir samsung 0x07 0x02
ir sony 0x01 0x15                 # 40 kHz, 3 repeats by default
ir --toggle 1 rc5 0x00 0x0C       # Philips RC5/RC5X (36 kHz)
ir panasonic 128 0 61             # Panasonic Kaseikyo 48-bit (36.7 kHz)
ir coolix-ac on cool 22 auto      # Coolix/Midea/Ballu split AC (199-pulse dual packet)
ir gree-ac on cool 22 max swing   # Gree/C&H split AC (139-pulse dual block)
ir raw 9000 4500 560 ...
```

The Lomiri app `titan2-ir` (`ansible/roles/titan2_native_pwm/files/{titan2-ir,Main.qml}`) wraps
`/usr/local/bin/ir` with three tabs (**TV**, **AC**, **Custom**): 8 TV brands with a power-test
scanner, press-and-hold auto-repeat on volume/channel/D-pad/temperature, collapsible 0–9 numpad
and media keys, Coolix and Gree AC panels, custom button CRUD with input validation and persistent
`~/.local/share/titan2-ir/state.json` (`0600`), non-blocking background TX worker with visual LED
flash and optional tactile click (`titan2-hw-ctl vibrate`), and physical QWERTY keyboard shortcuts.

## How it sends

It follows the vendor `mtk_irtx_pwm` bit for bit:

- Each pulse or space becomes whole carrier periods of three bits. A pulse turns on one bit of each period (a
  third), a space none.
- The bits go into a DMA buffer, inverted as `pwm-data-invert` asks.
- PWM channel `pwm-ch` (1, out on GPIO20) reads the buffer by itself in memory mode at 26 MHz: a bit lasts
  `26 MHz / (carrier × 3)` ticks.

The PWM block is `pwm@11008000`, version 3. Channel n's registers are at 0x100·(n+1); the enable word is at 0.
The module writes its channels' registers, their enable bits, and the PWM source clock fields in `pericfg_ao`
0x20. It sets the shared field and each channel's to 26 MHz and leaves them so: the other channel may use the
shared one.

The module writes nothing else: no clock gate, no pin, no regulator. The boot chain leaves these ready:

- the `pericfg_ao` PWM gates (status 0x10, bits 4–9) and topckgen `pwm_sel` (CLK_CFG_12 bit 15) open;
- GPIO19–22 in mode 1, PWM_0–3;
- VIO28, the `pwm-supply`, on.

At probe the module reads the gates. It refuses to load if one is closed, because a register access to a gated
block hangs the CPU.

`/dev/lirc0` is mode 0666: the session account is in no device group, and sending IR harms nothing. After
each frame the module logs how many waves the channel sent. `1 of 1 wave sent` means the PWM read the whole
buffer by DMA. The buffer may sit above 4 GiB: the upper address bits go in `BUF_BASE_ADDR2`.

## Build and install

```
platform-driver/native-pwm/kernel/build.sh ~/.cache/titan2-native/pwm
ansible-playbook -i ~/.config/titan2-native/inventory.json ansible/playbooks/native-pwm.yml
```

The role does the following:

- checks the device, the kernel and the module's pinned sha256;
- installs the module in `/usr/local/lib/titan2-native` and the tool as `/usr/local/bin/ir`;
- loads the module at boot through `titan2-native-pwm.service`, replacing the IR-only `titan2-native-ir`;
  `start-lomiri` also starts PWM before screen power, whose first screen-on then sees the LED;
- sends a 3 ms burst that is no remote code, as the session account, and checks for `1 of 1 wave sent`.

## Status, 2026-12-18

Measured on the phone:

- after a full R89 reboot with a new boot ID, the unit's condition passed and it finished `active (exited)` with
  `status=0/SUCCESS`; `/dev/lirc0` appeared and the LED was 255 with the panel on;
- all 10 protocols in `/usr/local/bin/ir` transmit cleanly as `t2-lomiri` with `1 of 1 wave sent` in `dmesg`,
  including 36 kHz RC5/RC5X (21–23 pulses), 36.7 kHz Panasonic Kaseikyo (99 pulses), 40 kHz Sony SIRC-12,
  199-pulse Coolix AC (655 DMA words), and 139-pulse Gree AC (441–471 DMA words);
- `titan2-ir` `Main.qml` loads cleanly under the phone's Qt 5.15 + Lomiri.Components 1.3 stack with zero warnings;
- the channel's last fetched word holds the inverted one-third carrier pattern;
- the keyboard channel runs on its own: its sent-wave counter climbs while the LED is at 255.

Not yet checked:

- whether a physical TV or air conditioner reacts, which needs the owner to aim the phone at one;
- whether the keyboard visibly lights and follows the screen, which needs the owner's eye.
