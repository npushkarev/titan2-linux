# Titan 2: architecture of the current system

Unihertz Titan 2 (`MediaTek MT6878`) that starts either native Linux or
stock Android from a touch menu. This page is the map: what runs where, who owns which
partition, and how a change reaches the phone. State as of 2026-12-18.

Words used with one meaning here: **measured** means read from the phone by a tool,
**confirmed** means the owner saw or used it. A framebuffer screenshot is neither for the panel.

## Boot chain

```text
power on
  └─ preloader, LK (stock, untouched; Fastboot stays available)
       ├─ slot A active (the normal case)
       │    └─ boot_a: native kernel R91 + initramfs (pre-systemd boot ~11.4 s measured; R89 backup retained)
       │         ├─ /init: bring A78 cores online, USB gadget (serial + network), display, touch
       │         ├─ selector.py → menu-display: LINUX · ANDROID · RECOVERY (3 s → LINUX)
       │         ├─ fast_early.py (/r89/early.py, ~0.31 s): verified storage modules, RO=1 on 78 other partitions, GPT & ext4 checks
       │         │    ├─ request "android": misc → slot B, restart
       │         │    ├─ request "split":   one-time disk split, restart
       │         │    └─ otherwise: mount linuxdata, hand PID 1 to Ubuntu's systemd
       │         └─ any failure: hold, with a rescue shell on the USB serial port
       └─ slot B active (for one boot)
            └─ boot_b, vendor_boot_b, init_boot_b: stock Android V01.00.10
                 └─ t2init (first program of init_boot_b): starts the stock init and
                    writes slot A back as active, so the next power-on shows the menu
```

Nothing in this chain replaces LK. "Custom recovery" is the RECOVERY page of the menu:
restart, Fastboot, a USB rescue shell, the disk split, power off. Sources and the rules learned
on the phone: [`native-boot-menu`](../platform-driver/native-boot-menu/README.md).

## Storage

UFS LUN `sdc`, 77 GPT entries. Only these matter to the design:

| Partition | Owner | Notes |
| --- | --- | --- |
| `misc` | LK; written by `slot_boot.py` and `t2init` | A/B block at 0x800, CRC over 28 bytes |
| `boot_a` | Linux | kernel + initramfs with the menu; the only partition a Linux update flashes |
| `boot_b`, `vendor_boot_b`, `init_boot_b`, `vbmeta*_b` | Android | stock, except `t2init` in `init_boot_b` |
| firmware pairs (`modem`, `tee`, `gz`, `scp`, ...) | both | slot B was made byte-identical to slot A |
| `super` | Android | slot 0 metadata untouched; slot 1 maps `system_b` to a stock image in free space and shares the other stock extents |
| `linuxdata` (75) | Linux | ext4, 300 GiB, Ubuntu's root |
| `userdata` (76) | Android | about 166 GiB, formatted by Android |
| `nvdata`, `nvcfg`, `protect1`, `protect2`, `persist` | the modem, through either system | read-only under Linux; Linux keeps its writes in an overlay |

Rules that follow: Linux never mounts Android's `userdata`; nothing writes the modem's NVRAM
partitions; files there need their `security.selinux` label or Android's modem will not start.
Backups of every partition changed so far live under `platform-driver/.cache`, outside Git.

## Linux system

Ubuntu 24.04 ARM64, systemd as PID 1, kernel `7.2.0-native-t2-vt-no-binder-native-front-r91`
built on R89's 52-bit VA/PA/MTE layout with `CONFIG_CPU_FREQ` (`schedutil`), `CONFIG_THERMAL`,
`CONFIG_HWMON`, `CONFIG_POWER_SUPPLY_HWMON`, `CONFIG_IIO_KFIFO_BUF=y`, `CONFIG_LEDS_CLASS_FLASH=y`,
`CONFIG_USB_ROLE_SWITCH=y`, `CONFIG_TYPEC=m`, and `CONFIG_NFC=m` (78 modules staged side-by-side
with R89). Hardware support is mostly loadable modules and user-space services started at boot,
each with a directory under `platform-driver/` and an Ansible role.

| Layer | What runs | Source | State |
| --- | --- | --- | --- |
| Display | `titan2-lk-kms` on the pipeline LK leaves running; command mode with GICv3 `DSI0` `FRAME_DONE`/`CMD_DONE` hardware IRQ (`use_irq=1`) | `native-lk-display` | confirmed; `titan2-dsi0` IRQ `1:1` with frames (`timeouts=0`) measured |
| GPU | Panthor + Mesa on the Mali-G615 with GPUEB runtime idle power-off (250 ms autosuspend), OPP bounds checks, and real clock reporting (`fast_rate` / `panthor_devfreq_get_freq()`) | `native-gpu`, `native-gpu.yml` | confirmed fast; idle power-off + cold wake measured (0 errors); devfreq clock build verified for R89 |
| Session | Weston, nested Lomiri, pinned to the A78 cores | role `titan2_native_lomiri` | confirmed |
| Input | touch (`13-0067` RMI4 F01 sleep), AW9523B keyboard (`14-0058` `sleep`), keyboard-surface trackpad (`17-0020` RMI4 F01 sleep), `titan2-touch-rail` sharing PMIF/SPMI `cap2->lock` concurrently with `titan2-power-key`, power and volume keys | `native-keyboard-dev` | **confirmed by owner (2026-12-18)** including display-off input sleep/wake; `sleep` `0↔1` cycles on all three input controllers and concurrent SPMI locking (`65,272` polls, `0` errors) measured |
| Screen power, backlight, IR | `screen-powerd` (SCP `titan2-als` auto-brightness, smart saved/daylight-off keyboard backlight, `org.titan2.Phone` + `titan2-proximity` call ear-blanking, programmable side key `gpio_key-func` EV_KEY 250, automatic `front-touch`/`trackpad`/`keyboard` sleep on display-off while keeping `titan2-rear-touch` uninhibited), `titan2-pwm` (keyboard light, IR with remove-vs-open-FD MMIO UAF guard + universal 3-tab Lomiri `titan2-ir` remote app for 8 TV brands & 2 AC protocols) | `native-screen-power`, `native-pwm` | screen & display-off input sleep/wake confirmed; ALS auto-brightness (`3978 lux → 237/255`), zero-idle SCP return, ASan/UBSan D-Bus tests (5/5), and IR (`1 of 1 wave sent` across 10 protocols, `checkpatch` 0/0) measured |
| Hardware RTC | `titan2-mt6685-rtc-dev` (MT6685 SPMI SID 9, `/dev/rtc0` time + hardware alarm `/sys/class/rtc/rtc0/wakealarm` preserving upper NVMEM bits) + `titan2-native-rtc.service` | `native-rtc`, role `titan2_native_rtc` | measured: HWCID `0x8530`, ticks real UTC seconds (`hwclock`), `alarmtimer` pinned & `+3 s` `wakealarm` fired (`drift=0`, `refused=0`, `checkpatch` 0/0) |
| Hardware sensors (SCP) | `titan2-scp-sensors-dev` (MT6878 RISC-V `scp_a` via ATF SMC + `MBOX1` SensorHub v2.0 → 9 Linux IIO devices: `accel`, `gyro`, `magn`, `als`, `proximity`, `gravity`, `linear-accel`, `rotvec`, `step-counter`, with native `kfifo` `INDIO_BUFFER_SOFTWARE` streaming & 5–100 Hz `sampling_frequency` + `iio-sensor-proxy`) | `native-sensors`, role `titan2_native_sensors` | measured (live & cold boot): 20 SCP sensors discovered, all 9 IIO devices + live 50 Hz `/dev/iio:device0` binary kfifo stream verified, auto-idle deep sleep, `checkpatch` 0/0 |
| CPU clocks and heat | `titan2-thermal-dev` kernel LVTS + MCUPM driver: `cpufreq` (`titan2-mcupm`, `schedutil` across `policy0` A55 `450–2000 MHz` & `policy4` A78 `400–2500 MHz`), `hwmon` (`titan2_lvts` 19 sensors + `titan2_soc`), `thermal_zone` (`titan2-soc` `step_wise`, plus `titan2-charger` & `consys` zones) + `titan2-thermald` writing thermal ceilings to `scaling_max_freq` with **zero `/dev/mem` access** + `titan2-power` app | `native-thermal`, role `titan2_native_session`, role `titan2_native_power` | measured on R91: `schedutil` scales A78 live `400 ↔ 2500 MHz` (`>4,100` transitions in 60 s), 4 `hwmon` devices (`titan2_lvts` 19 ch, `titan2_soc`, `battery`, `titan2_charger`), 3 `thermal_zone`s, zero `/dev/mem` FDs in `titan2-thermald`, `checkpatch` 0/0 |
| Charging & USB-C | `titan2-mt6375-charger-dev` kernel `power_supply` (`/sys/class/power_supply/titan2-charger`, MT6375@`0x34` + chunked `<=8 B` PIO + active-low `mt-eint 15` IRQ) + lightweight `titan2-chargerd` + `titan2-typec` (TCPC/USB-PD Sink `0x4e`, SC8541 telemetry `0x6f`, automatic ET7480 `0x42` + MT6369 ALSA headset route) + `titan2-gauge-dev` (SH366100) + `titan2-status` CLI | `native-charger`, `native-typec`, `native-keyboard-dev/fuel-gauge`, role `titan2_native_power` | measured: `/sys/class/power_supply/titan2-charger` live in UPower (`ONLINE=1`, `VBUS 5.09 V / 288 mA`, `mt-eint 15` IRQ with `0` storm, `checkpatch` 0/0), UPower `19.76 Wh` / `22.35 Wh` (`89.8%`, `26` cycles); physical 9 V PD / analog Type-C headset test pending |
| Rear display & touch | `titan2-rear-kms` on LK's OVL3/MUTEX3/DSI1 CO5300 410×502 pipeline (`/dev/dri/card2`, GICv3 `DSI1` `FRAME_DONE`/`CMD_DONE` IRQ `titan2-dsi1`, `dark_frame_ms=100`), `titan2-rear-touch-dev` Hynitron CST92xx on I2C2 `0x5a` (`/dev/input/event6`, `sleep` sysfs, isolated from Lomiri), 4-page `titan2-rear-ui` (LVTS CPU temp, Call/SMS/charger/low-battery alerts, Night DND `23:00–07:00`, VBUS W, battery health/cycles, ALS) | `native-rear-display`, `native-rear-touch`, role `titan2_native_rear` | **rear OLED picture & CST92xx rear touch confirmed by owner (2026-12-18)**; `titan2-dsi1` GICv3 361 IRQ (`timeouts=0`), `dark_frame_ms=100`, `titan2-rear-ui` dark wakeups `0.70 → 0.20/s` (−71%), CST92xx `sleep` `0↔1`, and Night DND / alert tests (13/13) measured |
| Flashlight & haptics | `titan2-ocp81375-torch-dev` kernel LED driver (`/sys/class/leds/titan2:torch`, OCP81375 at `0x63` + HWEN GPIO 72, torch-only capped at `64`, 600 s kernel auto-shutoff) + `titan2-torch` CLI; MT6369 VIBR motor (`/sys/class/leds/vibrator`, driven by `hfd-service`) | `native-torch`, roles `titan2_native_power`, `titan2_native_audio` | measured: `devid=0x3a`, `/sys/class/leds/titan2:torch` live on/off smoke (`brightness 8 → 0`, HWEN GPIO 72 low, `checkpatch` 0/0), D-Bus `vibrate` duration write |
| Modem | `titan2-modem`, `titan2-modem-data` (`Event.wait`), `titan2-modem-audio` (`NameOwnerChanged` + `60 s` idle watchdog), `titan2-modem-ofono` (adaptive `60 s` dark / `10 s` active polling + D-Bus display wake), `titan2-modem-phone` & `titan2-phone --session` (on-demand expire/ring timers + `120 s` idle refresh) | `native-modem` | calls and SMS in confirmed; `titan2-phone --session` dark wakeups `0.80 → 0.05/s` (−94%), `modem-audio`/`modem-phone` `~0.0–0.15/s`, `60 s` dark / `10 s` active oFono transitions measured on live `ttyC0`; data works (operator limits SIM) |
| Audio | Call audio, PipeWire speaker (`titan2_speaker`, vol 0.70), main microphone (`titan2_mic` on `Capture_3` `hw:0,15`, mixer enabled in `audio-load` at boot), Bluetooth audio (`libspa-0.2-bluetooth` A2DP/HFP in WirePlumber) | `native-audio`, role `titan2_native_audio` | measured: 0 boot `Capture_3` errors, PipeWire 1 kHz speaker → mic acoustic loopback >200× SNR, BlueZ SPA loaded; live voice call / BT headphones not confirmed by owner |
| Wi-Fi, Bluetooth | vendor modules bridged to NetworkManager and BlueZ (`wifi-ssh` event-driven via `ip -4 -o monitor addr`, `titan2-bt-bridge` `write_all` + clean FD teardown) + R89 `rfcomm.ko` (with TTY) & `bnep.ko` profiles | `native-connectivity`, `native-bt-profiles`, role `titan2_native_bt_profiles` | Wi-Fi join confirmed; `wifi-ssh` `0.0–0.05/s` (zero restart loops), Bluetooth HCI (`0.05/s`) + RFCOMM/BNEP measured (0 BlueZ RFCOMM errors on cold boot) |
| NFC | `titan2-st21nfc-dev` kernel driver (`/dev/st21nfc`, I2C `13-0008`, DT `reset-gpios`/`irq-gpios` with rising-edge `mt-eint 2` IRQ, VEN held low when closed) + `titan2-nfc` CLI & Lomiri `titan2-nfc-app` GUI | `native-nfc`, role `titan2_native_nfc` | measured: NCI 2.0 (`fw 13.04.98.81`) over kernel `/dev/st21nfc`, `mt-eint 2 Edge titan2-st21nfc` IRQ firing, VEN low after exit, `checkpatch` 0/0; no physical tag read yet |
| Containers, tools | Docker, Claude Code, terminal | roles `titan2_native_docker`, `_claude` | measured |

Not present: sleep, camera, GPS, fingerprint, FM radio (no `mt6635_fm_*` firmware or 3.5 mm antenna
jack), USB host/OTG (`CONFIG_USB` is off; `CONFIG_USB_ROLE_SWITCH=y` and `typec.ko` are enabled in
R91), DRAM frequency scaling (the DVFSRC controller at `0x1c00f000` is uninitialized; memory stays
at the rate LK leaves).

### Hardware without a full native driver, updated 2026-12-16

From the live device tree and hardware register reads on Unihertz Titan 2.

| Hardware | Where | What it needs first |
| --- | --- | --- |
| Low-power states of the SoC | SPM, PSCI idle states in the DT | CPU idle through PSCI was tried (image r50): every state is entered, but the screen-off current rose from 231 to 303 mA, because the blocks LK left on (and unstarted DVFSRC / GPUEB `keep=1`) keep their power requests. Needs real clock and power-domain ownership per block. |
| Sleep (suspend) | kernel | The same, plus `PM_SLEEP`: eleven of the project's own kernel options exclude it, and all modules would be rebuilt. |
| USB host / OTG | MTU3 / xHCI (`CONFIG_USB=n` in R89) | MT6375 TCPC (0x4e on I2C5) and USB-PD Sink now work via `titan2-typec`; host mode requires a new kernel with `CONFIG_USB` / `CONFIG_USB_ROLE_SWITCH`. |
| Fast charging (2:1 pump) | SC8541 charge pump at `0x6f` on I2C11 (`DEVID=0x66`, read-only telemetry live) | High-voltage PPS PD contract and thermal/OVP loop before enabling 2:1 pump; MT6375 buck already covers up to 9 V / 2 A (18 W). |
| Cameras | three sensors on I2C3, I2C7, I2C8 | IOMMU and the camera pipeline; none of it exists natively. |
| Fingerprint | FocalTech (`focaltech,focaltech_fp`, IRQ GPIO 18) with TEE | TEE client stack and SPI/FocalTech driver. |
| GPS | `gps@18c00000` | The closed positioning daemon. |
| FM radio | ConnInfra FM DSP | No `mt6635_fm_*` firmware blobs exist on the device and Titan 2 has no 3.5 mm antenna jack; unavailable. |
| Headset switch | `ET7480` at `0x42` on I2C6 (`11c20000.i2c`, DT node `typec_headset@3e` has `reg = <0x42>`, `DEVID=0x59`) | Driven by `titan2-typec headset`, `titan2-hw-ctl headset audio|usb` (switches ET7480 + MT6369 ALSA headphone route), and automatic `Ra/Ra` switching in `titan2-chargerd`; needs physical analog Type-C headset confirmation. |
| DRAM frequency | DVFSRC (`0x1c00f000`, uninitialized) | Real interconnect/regulator consumers before `MTK_SIP_DVFSRC_START` releases the boot high-OPP lock. |

## Android system

Stock V01.00.10 on slot B, with its own data partition. The only change to it is `t2init`.
Verified boot shows the unlocked-bootloader warning; that is expected. USB debugging is the
owner's choice. Android is not managed by Ansible.

## How a change reaches the phone

```text
PC (this repository)                         phone
  Ansible playbook ── USB network, SSH ─────▶ running Linux: files, units, modules
  kernel/initramfs build ─ Fastboot ────────▶ boot_a only, after a readback and with r(N-1) kept
  USB serial ───────────────────────────────▶ menu commands, rescue shell, fixed console menu
```

- Ordinary work is an Ansible role plus a `native-*.yml` playbook. Every play checks the serial.
- A module is built in the pinned builder image and loaded on the running kernel; no flash.
- A new `boot_a` image is built by `native-boot-menu/build_cpio.py` and `build_boot_image.py`
  from the exact R89 archive. The builder pins the kernel configuration and refuses another
  layout, because the prebuilt modules only fit R89's.
- Return paths, in order of reach: the menu's RECOVERY page; the fixed menu on the USB console
  of the running system; Fastboot by keys with the previous image on the PC.

## Boundaries

- One device. Guards on serial, partition table hash and filesystem geometry are deliberate.
- No identity data (IMEI, IMSI, ICCID, numbers, message text) in logs, reports or Git.
- Firmware, backups, build trees and captures stay in `platform-driver/.cache`.
- Local validation, remote Git and CI, and acceptance on the phone are reported separately.
