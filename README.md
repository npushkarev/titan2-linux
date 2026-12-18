# Unihertz Titan 2 · Native Linux 7.2 (Ubuntu 24.04 ARM64)

**English** | [Русский](README.ru.md)

Native **Linux 7.2** (`7.2.0-native-t2-vt-no-binder-native-front-r91`, with R89 preserved side-by-side) running mainstream **Ubuntu 24.04.5 LTS ARM64** on the **Unihertz Titan 2** (`MediaTek MT6878` / Dimensity 7300), with **Mali-G615 GPU acceleration** (Panthor + Mesa 26.3), **native kernel `cpufreq` (`schedutil`), `hwmon`, and `thermal_zone`**, **Lomiri / Weston** desktop shell, **dual-display support** (1440×1440 front panel + 410×502 CO5300 rear OLED), and **touch dual-boot** with stock Android (slot B) via [`native-boot-menu`](platform-driver/native-boot-menu/README.md) — **zero Halium or Android container layers** in the Linux session.

All phone configuration, module builds, and service deployments are automated through **Ansible**; subsystem drivers, daemons, and host tests live under `platform-driver/`.

- Architecture, partition map, and boot chain: [`docs/architecture.md`](docs/architecture.md)
- Development workflow and Linux host setup: [`platform-driver/NATIVE-DEVELOPMENT.md`](platform-driver/NATIVE-DEVELOPMENT.md), [`platform-driver/LINUX-HOST.md`](platform-driver/LINUX-HOST.md)
- Safety & NVRAM boundaries: [`SECURITY.md`](SECURITY.md) · Contribution guide: [`CONTRIBUTING.md`](CONTRIBUTING.md)
- Mainline Linux kernel upstream patch series (9 series, 19 `checkpatch --strict`, `dt-validate`, and ARM64 `W=1` verified patches with mainline `Fixes:` tags): [`upstream/README.md`](upstream/README.md)

---

## Hardware & Subsystem Status (Kernel R91 · 2026-12-18)

Words are used strictly: **confirmed** means visually/physically verified by the device owner on hardware; **measured** means read back programmatically on a live Titan 2 (`MT6878`); framebuffer captures are never treated as panel confirmation because both panels run in command mode.

| Subsystem | Implementation | Status |
| --- | --- | --- |
| **Bootloader & Dual-Boot** | [`native-boot-menu`](platform-driver/native-boot-menu/README.md): touch menu `LINUX` (3 s) / `ANDROID` / `RECOVERY` + `fast_early.py` (same R89 ABI) | **Measured:** `11.45 s` boot to `systemd` (down from `68.10 s`), `early.py` `0.31 s` (down from `44.57 s`), 78 non-Linux partitions forced `RO=1`, 14/14 cold-boot services |
| **Front Display & Screen Power** | [`native-lk-display`](platform-driver/native-lk-display/README.md) (`titan2-lk-kms`, 1440×1440 command mode on LK pipeline with GICv3 `DSI0` `FRAME_DONE`/`CMD_DONE` hardware IRQ) + [`screen-powerd`](platform-driver/native-screen-power/README.md): SCP ALS auto-brightness, smart keyboard backlight, call ear-blanking, programmable side key (`gpio_key-func`), automatic input sleep on display-off (while keeping rear touch uninhibited) | **Display & display-off input sleep/wake confirmed by owner (2026-12-18);** `titan2-dsi0` GICv3 IRQ (`1:1` frame completion, `timeouts=0`), ALS auto-brightness (`3978 lux → 237/255`), SCP idle sleep, smart keyboard backlight, automatic input sleep (`front-touch`/`trackpad`/`keyboard` → `sleep=1`, `rear-touch` `inhibited=0`), and ASan+UBSan D-Bus tests (5/5) **measured** |
| **GPU (Mali-G615)** | [`native-gpu`](platform-driver/native-gpu/README.md): Panthor + `/opt/mesa-26.3` + GPUEB runtime idle power-off (250 ms autosuspend) + real OPP clock reporting in DRM `fdinfo` (`fast_rate` / `panthor_devfreq_get_freq()`) | **Confirmed fast by owner;** runtime idle power-off & cold wake (`0` errors) and R89 devfreq/OPP bounds build **measured** |
| **Input & Keys** | [`native-keyboard-dev`](platform-driver/native-keyboard-dev/README.md): front touch (`13-0067`, RMI4 F01 Sensor Sleep, cold-boot initramfs module swap in `bringup`), physical QWERTY keyboard (`14-0058`, AW9523B `sleep`), keyboard-surface trackpad (`17-0020`, RMI4 F01 Sensor Sleep), side/power/volume keys, `titan2-touch-rail` sharing PMIF/SPMI `cap2->lock` concurrently with `titan2-power-key` | **Typing, touch, keys, and display-off input sleep/wake confirmed by owner (2026-12-18);** `sleep` `0↔1` cycles on all three input controllers and concurrent SPMI locking (`65,272` polls, `0` errors) **measured** |
| **Rear OLED & Rear Touch** | [`native-rear-display`](platform-driver/native-rear-display/README.md) (`titan2-rear-kms`, CO5300 410×502 with GICv3 `DSI1` `FRAME_DONE`/`CMD_DONE` hardware IRQ, `dark_frame_ms=100`, 4-page `titan2-rear-ui` with live LVTS CPU temp, Call/SMS/charger/low-battery alerts, Night DND `23:00–07:00`, VBUS W + ALS + battery health) + [`native-rear-touch`](platform-driver/native-rear-touch/README.md) (`CST92xx` `17-005a` `/dev/input/event6`, `sleep` sysfs + Night DND sleep) | **Rear OLED picture & CST92xx rear touch confirmed by owner (2026-12-18);** `titan2-dsi1` GICv3 361 IRQ (`timeouts=0`), `dark_frame_ms=100`, `titan2-rear-ui` dark wakeups `0.70 → 0.20/s` (−71%), CST92xx `sleep` `0↔1`, and Night DND / alert tests (13/13) **measured** |
| **Cellular Modem** | [`native-modem`](platform-driver/native-modem/README.md): read-only NVRAM, automatic SIM slot selection (`CFUN=4 → ESIMMAP → CFUN=1`), adaptive `titan2-modem-ofono` (`60 s` dark / `10 s` active + D-Bus screen wake), event-driven `titan2-modem-audio` (`NameOwnerChanged`, `60 s` idle watchdog), on-demand timers in `titan2-modem-phone` & `titan2-phone --session`, `Event.wait` in `titan2-modem-data`, voice calls, SMS, mobile data (`ccmni1`/`ccmni2`) | **Calls & incoming SMS confirmed by owner;** cold-boot SIM/network registration, `titan2-phone --session` dark wakeups `0.80 → 0.05/s` (−94%), `modem-audio`/`modem-phone` `~0.0–0.15/s`, and `60 s` dark / `10 s` active oFono polling **measured** |
| **Hardware Sensors (SCP)** | [`native-sensors`](platform-driver/native-sensors/README.md): MT6878 RISC-V `scp_a` via ATF SMC + `MBOX1` SensorHub v2.0 → 9 Linux IIO devices (`accel`, `gyro`, `magn`, `als`, `proximity`, `gravity`, `linear-accel`, `rotvec`, `step-counter`), self-contained `kfifo` IIO streaming buffers (`INDIO_BUFFER_SOFTWARE`), configurable `sampling_frequency` (5–100 Hz) + `iio-sensor-proxy` | **Measured (live & cold boot):** 20 SCP sensors discovered, live reads across all 9 IIO devices (`gravity` `9.81 m/s²`, unit quaternion `rotvec`), 50 Hz binary `/dev/iio:device0` kfifo stream (`4` frames in `60.0 ms`), auto-idle deep sleep after 5 s, `checkpatch` 0/0 |
| **Charging, USB-C & Gauge** | [`native-charger`](platform-driver/native-charger/README.md) (`titan2-mt6375-charger-dev` kernel `power_supply` + ADC + active-low EINT 15 IRQ + lightweight `titan2-chargerd` TCPC/PD/headset bridge) + [`native-typec`](platform-driver/native-typec/README.md) (`titan2-typec`) + `titan2-gauge-dev` (SH366100, `ktime_get_boottime`, `devm_mutex_init`): MT6375 charger, TCPC/USB-PD Sink up to 9 V / 2 A, SC8541 telemetry, automatic ET7480 + ALSA headset sync, full UPower Wh/health/cycles | **Measured:** `/sys/class/power_supply/titan2-charger` live (`ONLINE=1`, `VBUS 5.09 V / 288 mA`, `2600 mA / 4450 mV`, `mt-eint 15` IRQ with `0` storm), UPower `19.76 Wh` / `22.35 Wh` (`89.8%`, `26` cycles), C+Python tests (`checkpatch` 0/0); 9 V PD charger & analog Type-C headset await physical check |
| **CPU Clocks & Thermals** | [`native-thermal`](platform-driver/native-thermal/kernel/titan2-thermal.c) (`titan2-thermal-dev` kernel LVTS + MCUPM driver: native `cpufreq` `titan2-mcupm` with `schedutil` on `policy0` A55 `450–2000 MHz` & `policy4` A78 `400–2500 MHz`, `hwmon` `titan2_lvts` 19 sensors + `titan2_soc`, `thermal_zone` `titan2-soc` `step_wise` + `titan2-thermald` writing `scaling_max_freq` ceilings with **zero `/dev/mem` access**) + `titan2-power` app | **Measured on live R91:** `schedutil` scales A78 live `400 ↔ 2500 MHz` (`>4,100` transitions in 60 s), 4 `hwmon` devices (`titan2_lvts` 19 ch, `titan2_soc`, `battery`, `titan2_charger`), 3 `thermal_zone`s (`titan2-soc`, `titan2-charger`, `consys`), zero `/dev/mem` FDs in `titan2-thermald`, `checkpatch` 0/0; `titan2-power` UI awaits visual check |
| **Hardware RTC** | [`native-rtc`](platform-driver/native-rtc/README.md): `titan2-mt6685-rtc-dev` (MT6685 SPMI SID 9, `/dev/rtc0` time + hardware alarm `/sys/class/rtc/rtc0/wakealarm` preserving upper NVMEM bits) | **Measured (live & cold boot):** `HWCID=0x8530`, real UTC `hwclock` tick & sync (`drift=0`), alarmtimer bound & `+3 s` `wakealarm` fired (`refused=0`, `checkpatch` 0/0) |
| **Wi-Fi & Bluetooth** | [`native-connectivity`](platform-driver/native-connectivity/README.md) (event-driven `wifi-ssh` via `ip -4 -o monitor addr`, `titan2-bt-bridge` `write_all` + clean FD teardown) + [`native-bt-profiles`](platform-driver/native-bt-profiles/README.md) (`rfcomm.ko` with TTY + `bnep.ko`) | **Wi-Fi confirmed by owner;** `wifi-ssh` `0.0–0.05/s` (zero restart loops), Bluetooth HCI (`0.05/s`) + RFCOMM/BNEP (`0` BlueZ RFCOMM errors) **measured** |
| **Audio (PipeWire)** | [`native-audio`](platform-driver/native-audio/README.md): `titan2_speaker` (70%), `titan2_mic` (`hw:0,15`), `libspa-0.2-bluetooth` (A2DP/HFP) | **Measured:** 1 kHz acoustic loopback `>200× SNR`, `0` boot `Capture_3` errors; voice call & BT headset await owner check |
| **IR, NFC, Torch, Haptics** | [`native-pwm`](platform-driver/native-pwm/README.md) (`ir` CLI + universal `titan2-ir` Lomiri app: 8 TV brands incl. NECext Hisense, Philips RC5/RC5X, Panasonic Kaseikyo, Toshiba; Coolix/Midea & Gree split AC; remove-vs-open-FD MMIO UAF guard), [`native-nfc`](platform-driver/native-nfc/README.md) (`titan2-st21nfc-dev` kernel `/dev/st21nfc` + rising-edge `mt-eint 2` IRQ + `titan2-nfc` / `titan2-nfc-app`), [`native-torch`](platform-driver/native-torch/titan2-ocp81375-torch.c) (`titan2-ocp81375-torch-dev` kernel `/sys/class/leds/titan2:torch` + 600 s auto-shutoff), MT6369 VIBR (`hfd-service`) | **Measured** (`1 of 1 wave sent` across all 10 IR protocols, zero-warning QML, NCI 2.0 `fw 13.04.98.81` over kernel `/dev/st21nfc` + `mt-eint 2` IRQ with VEN low on exit, `/sys/class/leds/titan2:torch` live on/off smoke, `checkpatch` 0/0); physical IR/tag check awaits owner |
| **OS, Containers & Host Link** | Ubuntu 24.04.5 LTS ARM64 (`systemd 255`, `OpenSSH 9.6`, `Python 3.12`), [`native-docker`](platform-driver/native-docker/README.md), `titan2-status` (LVTS temp/clocks, `Input:` sleep, kernel charger/NFC/torch), USB ECM & Wi-Fi SSH, Linux host ModemManager fix ([`linux-host-setup.sh`](platform-driver/linux-host-setup.sh)) | **Measured:** `0` failed systemd units (16/16 active), `dpkg --audit` clean, `0` `checkpatch.pl --strict` errors/warnings/checks across all 33 active native kernel drivers, stable Linux USB SSH via `77-titan2-usb-no-mm.rules` |

**Not implemented / requires closed vendor stacks or further kernel work:** deep suspend (`PM_SLEEP` and real PSCI idle with per-block clock/power-domain ownership), cameras (IOMMU + ISP), GPS, fingerprint (`FocalTech` + TEE), FM radio (no `mt6635_fm_*` firmware or 3.5 mm jack), USB host/OTG (`CONFIG_USB=n`; `CONFIG_USB_ROLE_SWITCH=y` & `typec.ko` ready in R91), NFC card emulation, 2:1 charge pump fast charging (`SC8541`), `DVFSRC` DRAM frequency scaling, and a 100% Linux-owned display clock/DSI bring-up without LK handoff.

---

## Active Native Drivers & Daemons (`platform-driver/` Map)

All **live R91/R89 native Linux 7.2 production components** are organized under `platform-driver/`:

| Area | Directory | Purpose |
| --- | --- | --- |
| Boot & dual-boot | [`platform-driver/native-boot-menu`](platform-driver/native-boot-menu/README.md) | Touch boot menu, `fast_early.py`, `t2init` Android slot return, `boot_a` builder |
| Front display & power | [`platform-driver/native-lk-display`](platform-driver/native-lk-display/README.md), [`platform-driver/native-screen-power`](platform-driver/native-screen-power/README.md) | `titan2-lk-kms` DRM driver + `screen-powerd` (ALS, proximity, backlight, input sleep) |
| Rear display & touch | [`platform-driver/native-rear-display`](platform-driver/native-rear-display/README.md), [`platform-driver/native-rear-touch`](platform-driver/native-rear-touch/README.md) | `titan2-rear-kms` (CO5300 OLED), `titan2-rear-ui`, `titan2-rear-touch-dev` (CST92xx) |
| GPU | [`platform-driver/native-gpu`](platform-driver/native-gpu/README.md) | `titan2-panthor` + `titan2-gpueb` runtime PM & OPP frequency reporting |
| Input & keys | [`platform-driver/native-keyboard-dev`](platform-driver/native-keyboard-dev/README.md) | AW9523B keyboard, Synaptics RMI4 front touch & trackpad, `titan2-touch-rail`, fuel gauge, keys |
| Sensors & RTC | [`platform-driver/native-sensors`](platform-driver/native-sensors/README.md), [`platform-driver/native-rtc`](platform-driver/native-rtc/README.md) | `titan2-scp-sensors-dev` (RISC-V SCP IIO) + `titan2-mt6685-rtc-dev` (SPMI RTC) |
| Power & thermals | [`platform-driver/native-thermal`](platform-driver/native-thermal/titan2-thermald.c), [`platform-driver/native-charger`](platform-driver/native-charger/README.md), [`platform-driver/native-typec`](platform-driver/native-typec/README.md) | `titan2-thermald`, `titan2-chargerd` (MT6375/SC8541), `titan2-typec` (TCPC/PD Sink/ET7480) |
| Cellular & audio | [`platform-driver/native-modem`](platform-driver/native-modem/README.md), [`platform-driver/native-audio`](platform-driver/native-audio/README.md) | `titan2-modem`, `titan2-modem-ofono`, voice/SMS/data services, PipeWire audio |
| Connectivity & BT | [`platform-driver/native-connectivity`](platform-driver/native-connectivity/README.md), [`platform-driver/native-bt-profiles`](platform-driver/native-bt-profiles/README.md) | Wi-Fi/BT bridge + R89 `rfcomm.ko` & `bnep.ko` |
| Peripherals & tools | [`platform-driver/native-pwm`](platform-driver/native-pwm/README.md), [`platform-driver/native-nfc`](platform-driver/native-nfc/README.md), [`platform-driver/native-torch`](platform-driver/native-torch/titan2-ocp81375-torch.c), [`platform-driver/native-docker`](platform-driver/native-docker/README.md) | IR transmitter & keyboard backlight, ST21NFC kernel driver & app, OCP81375 torch LED, Docker |

---

## Quick Start & Deployment (Ansible)

Requirements: Linux or macOS host, Git, Python 3, Ansible Core 2.21+, Docker (for building out-of-tree R89 ARM64 kernel modules), `device-tree-compiler` (`dtc`, for full `make validate`), and `fastboot` (only for separate `boot_a` flashing).

```sh
# 1. Local privacy/link audit, C (ASan+UBSan) & Python tests, upstream check, and Ansible syntax:
make validate

# 2. Configure Linux host USB networking (prevents ModemManager from hijacking USB ECM):
#    See platform-driver/LINUX-HOST.md and platform-driver/linux-host-setup.sh

# 3. Discover the attached Titan 2 and generate local inventory (kept outside Git):
./ansible/bin/titan2-native-inventory

# 4. Deploy individual subsystems via Ansible:
make native-power          # titan2-chargerd, titan2-typec, torch, headset mux, power app
make native-sensors        # MT6878 SCP SensorHub → 9 IIO devices + kfifo streaming + iio-sensor-proxy
make native-rtc            # MT6685 hardware RTC (/dev/rtc0)
make native-rear           # CO5300 rear OLED + CST92xx rear touch + titan2-rear-ui
make native-audio          # PipeWire (speaker, mic, Bluetooth SPA)
make native-bt-profiles    # Bluetooth RFCOMM (with TTY) and BNEP modules
make native-gpu            # Mali-G615 Panthor + GPUEB runtime idle power-off
make native-pwm            # Keyboard backlight, IR transmitter & IR remote app
make native-nfc            # ST21NFC NCI 2.0 & NFC scanner app
make native-apt-upgrade    # Safe Ubuntu package upgrade (holds kernel/initramfs)
make native-maintenance    # /var/tmp cleanup, PAM, Lomiri drawer maintenance
```

### Adapting to Any Unihertz Titan 2

All Ansible playbooks and out-of-tree drivers verify the Unihertz Titan 2 device-tree serial prefix (`TITAN2*`) so updates cannot accidentally touch an unrelated phone. You can optionally pin a specific serial by setting `TITAN2_DEVICE_SERIAL=<your-serial>` (for host scripts) or `expected_serial=<your-serial>` (for kernel module loads):

1. Configure your SSH keys and local inventory (`~/.config/titan2-native/inventory.json`, generated by `./ansible/bin/titan2-native-inventory`, or a local ignored inventory based on [`ansible/inventory/example.yml`](ansible/inventory/example.yml)).
2. Build kernel modules strictly against the running kernel's exact configuration (`ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-`, [`ansible/bin/titan2-native-build`](ansible/bin/titan2-native-build), [`platform-driver/LINUX-HOST.md`](platform-driver/LINUX-HOST.md)): prebuilt modules (including GPU) depend on the 52-bit VA/PA layout.
3. Flashing `boot_a` is always a separate manual operation: take a complete readback backup first (`ansible/playbooks/native-readback-boot-partitions.yml`) and preserve the previous working image in local `platform-driver/.cache`.

---

## Repository Structure

- `ansible/` — Native Linux 7.2 Ansible roles (`titan2_native_*`), playbooks (`native-*.yml`), and inventory/build helpers (`ansible/bin/`).
- `platform-driver/` — 33 `checkpatch --strict` native Linux 7.2 kernel drivers, `native-boot-menu`, daemons, host C (ASan+UBSan) & Python tests, and docs ([`NATIVE-DEVELOPMENT.md`](platform-driver/NATIVE-DEVELOPMENT.md), [`LINUX-HOST.md`](platform-driver/LINUX-HOST.md)).
- `docs/` — [`architecture.md`](docs/architecture.md), [`keyboard.md`](docs/keyboard.md).
- [`upstream/`](upstream/README.md) — 9 mainline-ready Linux patch series (19 patches: `spmi-mtk-pmif`, RMI4, `mediatek-cpufreq-hw`, TCPM, `mtk_dsi` bugfixes + SH366100 fuel gauge, Hynitron CST9217 touch, MT6685 SPMI RTC, and OCP81375 I2C torch LED drivers), submission runbook, and `verify-upstream.sh`.
- [`tests/repo-audit.py`](tests/repo-audit.py), [`.gitignore`](.gitignore), [`.github/workflows/validate.yml`](.github/workflows/validate.yml), [`Makefile`](Makefile) — automated privacy/secret/binary/link guard, unit/sanitizer tests, and GitHub Actions CI.

---

## Safety Boundaries & Validation

- **Modem & Android isolation:** Nothing writes to modem NVRAM (`nvdata`, `nvcfg`, `protect1`, `protect2`, `persist` — `RO=1`); Linux never mounts Android `userdata`; IMEI, IMSI, ICCID, EID, phone numbers, SMS content, keys, and passwords never enter logs or Git. See [`SECURITY.md`](SECURITY.md).
- **Private artifacts stay outside Git:** Firmware backups, recovery images, proprietary blobs, build caches, and local inventories live in `platform-driver/.cache` and `~/.config/titan2-native/` and are excluded by `.gitignore`.
- **Validation layers:** Local checks (`make validate`), remote GitHub Actions CI, and live phone acceptance are always reported separately.

## License

This repository is licensed under **GPL-2.0-only** — see [`LICENSE`](LICENSE).
