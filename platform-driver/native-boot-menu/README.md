# Titan 2 boot menu, recovery and the Android slot

A touch menu that the native kernel in `boot_a` shows on every power-on:

- **LINUX**: the native system. It also starts by itself after 3 seconds (tapping **LINUX**
  starts immediately; tapping **ANDROID** or **RECOVERY** cancels the countdown).
- **ANDROID**: stock Android from slot B, once. The next power-on or restart shows the menu again.
- **RECOVERY**: REBOOT, FASTBOOT, USB SHELL (the initramfs rescue shell on the USB serial port),
  SPLIT DISK and POWER OFF. No timeout on this page.

LK and Fastboot stay as they are. Nothing here flashes anything.

## How it fits together

`/init` of the R89 initramfs brings the fast Cortex-A78 cores (`cpu4..7`) online, initializes the
USB gadget, loads the display and touch modules, runs `selector.py`, then executes `fast_early.py`
(packed as `/r89/early.py`).

| File | Role |
| --- | --- |
| `graphics/titan2_boot_menu.c` | `menu-display`: DRM dumb buffer and evdev touch, no libraries. Partial countdown-strip redraw + `STARTING LINUX...` feedback. Exit status is the choice. |
| `selector.py` | Runs `menu-display` on the big A78 cores, polls USB serial commands, falls back to `menu.py` if the display fails. |
| `fast_early.py` | Fast single-process PID1 storage/rootfs handoff (~0.31 s measured vs 44.6 s for the legacy R53 audit harness): verifies serial, R89 release, SHA-256 of all 10 storage modules from held FDs, protects all 80 UFS devices RO=1, verifies GPT+ext4 superblock, replays dirty journal only when needed, restores 8-core affinity, and `switch_root`s into `systemd`. |
| `recovery.py` | Restart, Fastboot, power off, the rescue shell. Leaves request files for the two actions that need storage. |
| `slot_boot.py` | Switches the A/B slot in `misc` (BCAB block at 0x800, CRC over 28 bytes) and restarts. |
| `split_disk.py` | One-time split of the data partition, see below. |
| `android-return/t2init.c` | First program of `init_boot_b`: starts the stock init and makes slot A active again. |
| `build_cpio.py`, `build_boot_image.py` | Derive the initramfs from the exact R89 archive and wrap the kernel image (resolves `platform-driver/.cache` relative to the repository root). |

Two things only work after `early.py` has loaded the storage modules, so the menu just leaves a
request in `/run` and `early.py` acts on it before any filesystem is mounted:
`/run/titan2-android-request` and `/run/titan2-split-request`. No other process may run at that
point (`early.py` checks that it is alone), so there is no progress screen during the slot switch.

The same two requests can be made from the owner's computer during the menu, with the exact lines
`titan2-android-yes` and `titan2-split-disk-yes` on the gadget's serial port.

## Rules learned on the phone

- **The panel is in command mode.** The KMS driver sends one frame per commit. The menu must
  present after every redraw (`DRM_IOCTL_MODE_DIRTYFB`); drawing into the mapped buffer alone
  changes nothing on the glass. A screenshot of the framebuffer does not prove what the panel shows:
  use `/sys/class/backlight/titan2-front/frames` or eyes.
- **Draw in ordinary memory.** Single pixel stores into the scanout buffer took about 2.5 s per
  frame; the menu draws into a shadow buffer and copies rows.
- **Build the kernel from R89's own configuration** (plus `fw_devlink=permissive`), with
  `ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-`. Every prebuilt module is for the 52-bit VA/PA
  layout. A 48-bit kernel boots, but the GPU driver fails on it and Lomiri falls back to the CPU.
  `build_cpio.py` pins the configuration that was actually built and refuses another layout.
- **`fastboot set_active a` leaves slot A unconfirmed** with its tries counting down. Write the
  state with `slot_boot._active_candidate(current, 0)` instead: A priority 15, 7 tries, successful.
- Android marks its slot successful and would keep it; `t2init` undoes that on every Android boot.

## The disk split

Stock Android needs its own data partition. `split_disk.py` shrinks the Linux ext4 to 300 GiB and
turns the unused crash-dump partition into Android's `userdata`:

| GPT entry | before | after |
| --- | --- | --- |
| 75 | `userdata`, ext4, 465.8 GiB | `linuxdata`, ext4, 300 GiB |
| 76 | `mrdump`, 256 MiB | `userdata`, empty, about 166 GiB |

The entry count, every GUID and all other entries stay byte-identical. Order: verify both tables
against a pinned hash, `e2fsck -f -p`, `resize2fs`, `e2fsck -f -n`, check the superblock, clear the
head of the new partition, write the backup table, then the primary, read back, restart. The
patched `filesystem.py` accepts exactly the two layouts of partition 75.

It ran on the reviewed phone on 2026-11-17 and is irreversible there. The pinned table hash makes
it refuse any other disk and a second run.

## Android on slot B

Not automated here; done once by hand on 2026-11-17 and recorded for the next reader:

- `system_a` inside `super` was an old Ubuntu Touch ext4, which is why stock looped every 22 s.
  The verified stock `system.img` was written into free space of `super` and slot 1 metadata
  rebuilt so that `system_b` points at it; the other `*_b` share slot A's stock extents.
- Seventeen firmware partitions of slot B (modem, tee, gz and so on) were copied from slot A.
- Files in `protect2:/md` and `protect1:/tee` that an earlier system wrote without a
  `security.selinux` label were relabelled from their directory. Without that Android's modem
  file service gets EACCES and the modem never comes up.

## Tests

```sh
python3 -I -B -m unittest discover -s platform-driver/native-boot-menu/tests
gcc -DMENU_TEST -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -I/usr/include/libdrm \
  platform-driver/native-boot-menu/graphics/titan2_boot_menu.c -o /tmp/boot_menu_test && /tmp/boot_menu_test
gcc -DT2_TEST -std=c11 -O2 -Wall -Wextra -Werror \
  platform-driver/native-boot-menu/android-return/t2init.c -o /tmp/t2init_test && /tmp/t2init_test
```

The builders and some tests read the local R89 artifacts and the phone's saved partition tables
under `platform-driver/.cache`; those tests skip where the files are absent.

## Not done

- The touch buttons of the recovery page were never pressed on the phone by anyone; the split and
  the Android start were first exercised through the serial commands.
- `android_boot.py` and `lz4dec.c` remain in source history for the abandoned kexec route and are no
  longer packed into the initramfs.
