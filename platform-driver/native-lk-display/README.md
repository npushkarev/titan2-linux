# Front screen on the bootloader's display pipeline

The bootloader (LK) brings up power, clocks, DSI0, the panel and the OVL0 to DSI0
route, and draws its logo. Native Linux keeps all of it alive because the kernel
command line has `clk_ignore_unused pd_ignore_unused`. This package uses that
state instead of initialising the hardware again.

- `titan2-lk-kms.c`: a KMS driver. It points OVL0 layer 0 at a CMA buffer and
  starts one command-mode frame per commit, paced by the panel's tearing signal. It
  also gives `/sys/class/backlight/titan2-front` and DPMS screen off and on.
- `t2disp.c`: a userspace probe with `/dev/mem`. It dumps the registers, including
  the backlight route, and paints test patterns.

Build and load on the running kernel, with no flash:

```sh
ansible-playbook -i INVENTORY ansible/playbooks/native-module.yml \
  -e native_module_source=$PWD/platform-driver/native-lk-display \
  -e native_module_file=titan2-lk-kms.ko -e native_module_action=load
```

The driver checks the power, clock and bus words before its first access to a
display block and refuses to load if LK did not leave them on. This refusal path has
not been run on the phone. On unload the code restores LK's layer registers and
sends one frame. An unload and reload with Lomiri stopped completed without kernel
errors on 2026-11-08; visual restoration of the LK image is not accepted.

`select_display_cma()` assigns the existing 64 MiB `ssmr-reserved-cma-memory`
`shared-dma-pool` through `of_reserved_mem_device_init_by_idx()`. It requires the
`reusable` flag, no `no-map`, room for at least three full frames and a range inside
the OVL's 34-bit DMA mask. A stack-only node supplies the pool's real phandle because
this synthetic platform device has no DT node; the live Device Tree is unchanged.
`drmm_add_action_or_reset()` releases the assignment only after the final DRM reference,
including userspace GEM/VMA resources, has gone away; device-managed unbind cleanup would
be too early. The pool name, base and size are logged at probe. Before this binding, the shared default
pool could supply only one 8 MiB frame to Weston, and the next
`DRM_IOCTL_MODE_CREATE_DUMB` failed with `ENOMEM` in both GL and pixman modes.
Four temporary 8 MiB allocations from the assigned pool succeeded and were released
on 2026-11-08, and both compositor modes started. Physical image acceptance remains
separate.

## Results on the phone, 2026-11-05, kernel R87, no flash

| Step | Software observed | User saw |
| --- | --- | --- |
| `t2disp dump` | DISP and MM_INFRA on, gates open, DSI0 idle in command mode, OVL0 scanning LK's plane | not a visual step |
| `t2disp tile` | 128x128 tile sent through the DSI0 command queue | Red square in the centre |
| `t2disp kick` | Full frame in 14 ms | LK's logo and text with correct colours; the user sent a photo |
| `titan2-lk-kms.ko` | `/dev/dri/card0`, `DSI-1`, 1440x1440; `modetest` from a CMA buffer | `modetest` colour bars |
| Weston DRM backend with pixman | `weston --backend=drm-backend.so --renderer=pixman` running | `weston-terminal` running `top`, updating every 2 s |
| Lomiri under Weston DRM, started by hand | `lomiri.service` active, `weston --backend=drm-backend.so` running | Lomiri on the panel; not accepted |

`ansible/playbooks/native-lomiri.yml` starts Lomiri on it. Weston's output scale above
1 on its own crashes qtmir in `PlatformScreen::makeCurrent`, so `titan2-half-size.c`, preloaded
into Lomiri only, hides that scale from Mir and halves the mode it reports. Lomiri renders 720x720
and Weston scales the picture up. Its size comes from the grid unit, 12, set by `lomiri-session`
in a copy of `Titan_2.yaml`, and `TitanShell.qml`. Frame time in the automated UI test went from
median 84 ms to 32 ms. That is only the fallback now: with a running GPU, Lomiri draws at 1440x1440
on `/dev/dri/renderD128`, and this driver scans out the buffers Panfrost renders into, as in
[`native-gpu`](../native-gpu/README.md).

Flips measure 14.6 ms apart, about 68.5 Hz, and the mode reports that rate. The stock panel driver has
a single mode, which it calls 60 Hz. While the panel is off no frame goes out, and a commit waits up
to `dark_frame_ms`, so that a client that animates does not draw as fast as the CPU allows.
`/sys/class/backlight/titan2-front/frames` counts the frames sent and the commits that sent none.

## Brightness and screen off

Measured on R89 without the user, by battery current under load: `brightness` 255 gives
-411 mA, 40 gives -238 mA, 0 gives -200 mA. DCS 0x51 has no effect on the current. Panel off
gives -193 mA and panel on -419 mA, with no errors in the log. The user has not yet confirmed
brightness or panel off by eye.

Read from stock sources and firmware, not measured here: the stock kernel and the bootloader
dim the front panel with the `DISP_PWM0` block at `0x1100e000`, not over DSI. The stock overlay on `mtk_leds` says
`compatible = "mediatek,pwm-leds"`, `led-mode = <5>`, `pwms = <&disp_pwm0 0 157538>`;
stock `leds-mtk-pwm` only calls `pwm_apply_state`, with at most 90% duty and 100 ms of
waiting before it lights up from zero; `bl2_ext` writes the same block in its
`leds_on()`. Stock Ubuntu Touch showed `lcd-backlight` under `mtk-leds` with a maximum
of 4095. The panel driver has a DCS 51 callback, but the front LED route does not reach
it, and the init table only ever sends `51 ff`. The panel driver and `bl2_ext`'s panel
power-up use GPIOs only, with no bias chip over I2C.

Here `brightness` runs from 0 to 255 and maps to the stock kernel's PWM setting: 6.35
kHz, 90% duty at most, and a minimum for any lit level. The driver only uses the block
if LK left it running, with its gates open and GPIO91 in its `DISP_PWM` mode. Otherwise,
or with `dcs_backlight=Y`, brightness uses DCS 51. Nothing is written at load, so the
screen keeps LK's level until the first write. `bringup` writes 230 of 255 at boot, about
81% duty; 255 is the stock 90% cap. The duty comes from the driver's formula, not from a measurement.

```sh
cd /sys/class/backlight/titan2-front
echo 128 > brightness      # max_brightness and actual_brightness are there too
echo 4 > bl_power          # LEDs only; 0 lights them again
echo off > panel           # as DPMS off, with no DRM master needed; "on" comes back
cat panel                  # on, display-off or sleeping
```

R87 and R89 build the backlight class as a module that nothing installs on the phone, so the
driver registers a class of that name with the same files. If the class already exists,
it stays loaded without a backlight device. `panel` is this driver's own addition.

DPMS off and `panel` turn the LEDs off and send DCS 28; a frame is never triggered until
DCS 29, because DSI0 waits for the panel's tearing signal and the panel may stop it. On
the way back the driver sends 29, the full window, one frame, and lights the LEDs last.
With `panel_sleep=Y` it adds 10 and 11. Stock only leaves sleep through its rails, reset
and full init, so waking with 11 alone comes from the DCS standard and is off by
default. No rail or reset line moves in any of this. A client that exits leaves the
screen lit with its last frame, as before; only DPMS turns it off. On unload the code
wakes the panel and restores LK's layer and brightness. The software path completed
on 2026-11-08 with Lomiri stopped; visual restoration of the LK image is not accepted.

## Limits

- It depends on LK having lit the panel on this boot. It has no suspend and owns no
  power, clock, PHY, GPIO or rail.
- It is a working screen, not an acceptance of the native display drivers. The
  Linux-owned chain in `native-mt6878-*` and `native-titan2-*` is a separate route.
  Its source refuses to adopt a domain that LK left on (-EOPNOTSUPP); this comes from
  reading the source and has not been run.
- Sending frames from the CPU polls the DSI status, so a commit blocks for up to
  one frame. Only one full frame at a time is supported; there is no partial update.
- `ansible/playbooks/native-session.yml` loads it at boot through `bringup`. The user saw
  autostart after a reboot on R87 and R89.
- `t2disp tile --go` and `t2disp kick --go` refuse to run while `titan2_lk_kms` is
  loaded, as both use the same DSI command queue.
