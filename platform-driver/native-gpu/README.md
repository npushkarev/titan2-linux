# Mali-G615 on the Titan 2

Lomiri and Weston draw on the GPU on R89, with no flash. `Mesa 26.3` and the Panthor kernel driver
run as modules and files on the root file system, so a boot image never changes for this.

## How the GPU gets power

The AP owns no MFG clock, PLL, power domain or rail on this SoC. The GPUEB firmware that the
bootloader starts owns them, and `titan2-gpueb.ko` asks it for everything by IPI on the gpufreq
channel: shared status at `0x7fe70000`, then `CMD_POWER_CONTROL`, then OPP commands. Panthor then binds
to a device that module adds.

`ansible/roles/titan2_native_session/files/gpu-up` loads, in this order and after `titan2-lk-kms`,
which must stay `card0`: `gpu-sched`, `drm_exec`, `drm_gpuvm`, `titan2-gpueb stage=2 keep=1`,
`titan2-panthor`. R89 did not select the three helpers, so `module/` builds them too. It takes 44 ms.

`module/` holds the Linux 7.2 Panthor sources with these files of our own:

- `titan2-gpueb.c`: the firmware client above.
- `t2_devfreq.c`: stands in for `panthor_devfreq.c`. R89 has no devfreq, so it measures load the same
  way and asks `titan2-gpueb` for an OPP.
- `t2_fw.c`, `t2_fw_shim.h`: read the firmware from a file, because R89 has `CONFIG_FW_LOADER` off.
- `panthor_hw.c`: takes the shader mask from the firmware, as `kbase` does.

## What is not in Git

`native_gpu_dir` in the session role, `~/.cache/titan2-native/gpu`, must hold exactly these two files,
which the role checks by SHA-256 before installing:

- `mali_csffw-arch11.8.bin`: `arm/mali/arch11.8/mali_csffw.bin` from linux-firmware.
- `mesa-26.3-titan2.tar.gz`: Mesa 26.3.0-rc3 built by `mesa/deps.sh` and `mesa/build.sh` in an Ubuntu
  24.04 arm64 container. Ubuntu's Mesa 25.2 does not know this GPU. A rebuild has new timestamps and so
  a new hash: pass it with `-e native_gpu_mesa_sha256=...`. The build needs
  `-Dlegacy-wayland=bind-wayland-display`. Mir 2.14 gives clients hardware buffers only through
  `EGL_WL_bind_wayland_display`, and without it every app silently draws with llvmpipe into shared
  memory.

Without these files the role installs no GPU files and Lomiri draws with the CPU. A file with another
hash stops the role before it changes the phone.

## Choosing CPU or GPU

`start-lomiri` draws with the GPU when `/dev/dri/renderD128` and Mesa are present, otherwise with the
CPU at half size. An empty file at `/etc/titan2-native/no-gpu` keeps the GPU off from the next boot.
The ordinary `native-lomiri.yml` run removes that marker and disables diagnostic tracing.
For an explicit software test or a trace, run it with `-e native_lomiri_software=true` or
`-e native_lomiri_weston_trace=true`. The trace records Weston and its children's DRM ioctls and
memory mappings in `~t2-lomiri/.local/state/titan2-lomiri-r81/weston-strace.*`, outside Weston's
private `/tmp`; keep captures outside Git. `-e native_lomiri_stop=true` stops only the graphical
session, so that a display module or a standalone KMS test can run safely. `native-screen-tool.yml`
installs `titan2-screen`, `flip-bench.py` and `phone-test.sh` in
`/usr/local/libexec/titan2-native/`. Starting the session again, including after a renderer
switch, returns to the lock screen; restore the normal GPU session afterwards without those variables.

## Frequency and heat

The firmware's working table has 36 OPPs, from OPP 0 at 1047 MHz and 725 mV to OPP 35 at 265 MHz and
525 mV. Its signed table reaches 1300 MHz, but this chip's working table stops at 1047 MHz. There is
no stack table: `fstack` follows `fgpu`.

`t2_devfreq.c` raises the frequency at once to what the load needs and lowers it a step at a time.
When Panthor suspends between frames, it drops to OPP 35 and stops ticking. Above 85 C the highest
allowed frequency falls by one step a second, and above 95 C it goes to OPP 35. It reads the
temperature the firmware publishes. The limit has not been seen working under real heat: the UI does
not warm the GPU past 44 C.

`/sys/module/titan2_gpueb/parameters/opp` holds an OPP for measuring, and `-1` hands it back.

## Mir straight on the screen

Weston is one more compositor in the path. With `mir:gbm-kms` for display, `mir:egl-generic` for
rendering and console provider `none`, Mir comes up on `card0` and uses the GPU, but qtmir then segfaults
in `PlatformScreen::makeCurrent`. Removing Weston needs a patched qtmir.

## Not done

- No power-off while idle. The firmware's MFG power stays on after `keep=1`, at OPP 35 and with the
  GPU suspended by Panthor. Powering it off on runtime suspend is the next step for battery. Any
  register access to the GPU with its power off hangs that CPU, as `rd32` showed elsewhere.
- OpenGL ES 3.1 only. Mesa has no Vulkan driver in this build.

## Measurements

On R89 with Weston GL, nested Mir and Lomiri at 1440x1440, from `weston-debug timeline` with
`tools/frame-stats.py` and `tools/lat-stats.py`. The user reported the interface noticeably faster on
2026-11-06. The firmware's frequency moved during window animations, between 265 and 349 MHz.

| Setting | Frames at one period | Median gap | Key press to flip event |
|---|---|---|---|
| repaint window 15 ms, OPP 35 to 0 | 32-37% | 29.1 ms | |
| repaint window 7 ms, governor | 98% | 14.6 ms | 55.7 ms |
| repaint window 7 ms, OPP 0 | | | 52.3 ms |

The next table is from `titan2-lk-kms`'s frame counter with `tools/flip-bench.py`, which works with any
compositor, so its numbers do not compare with those above. Its key test types into the terminal.
`flip-bench.py keys 96` extends the sample count, reports every timeout and exits nonzero if a frame
did not arrive. `flip-bench.py wake 3` performs three short Power-key off/on cycles and reports the
time to panel illumination and keyboard enablement. Start it with the screen on; it leaves the screen
on. This is injected input timing, not a person's physical-key acceptance or real system suspend.

| Setting | Key press to frame start, median | Longest gap in motion | Terminal launch |
|---|---|---|---|
| Apps on llvmpipe | 69 ms | 96 ms | 0.95-1.11 s |
| Apps on the GPU | 36 ms | 54 ms | 0.85 s |

- The flip period is 14.6 ms, about 68.5 Hz. The stock driver's mode said 60 Hz, and `titan2-lk-kms`
  now reports the measured rate.
- GPU frequency barely matters for this UI. Going from 265 to 1047 MHz takes 3 ms off key latency. A78
  at a fixed 2500 MHz takes off nothing.
- Lomiri commits about 1.5 ms after a flip, so a repaint window that closes earlier skips every other
  frame. That was the cause of the 29 ms frames.
- Of the time from key press to commit, about 10 ms is the terminal's own bulk update timer. The rest
  is the terminal's and Lomiri's render threads. Qt's own `Frame rendered` time stays near 28 ms even
  at the full frame rate, so it does not measure what the screen shows.
