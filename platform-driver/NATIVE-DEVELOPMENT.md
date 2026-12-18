# Developing on native R89

Development baseline checked on 2026-11-05 (superseded by live R91 on 2026-12-18 with R89 preserved side-by-side).

R89 is the running native Linux 7.2 development baseline on Titan 2, in `boot_a`. Ubuntu
runs as the primary system, with systemd as PID 1 and an ext4 root on the phone's internal
storage. Work reaches the phone over USB SSH. A loadable module is built on the Mac and
loaded on the running kernel with no flash.

## Where it stands

**Local validation.** `make validate` passed on 2026-11-06 on a copy of only the tracked files
of this work, before it was committed.

**Remote Git and CI.** The last commit with a recorded pipeline is `c46a7d9` on
`codex/titan2-native-linux-r45`: success. It holds R87, not this page.

**Phone, measured without the user:**

- 8 CPUs online from boot, 4 A55 (`0xd05`) and 4 A78 (`0xd41`). Dependent-ADD clock at the
  clocks the firmware leaves: CPU0 to CPU3 2000 MHz, CPU4 to CPU7 1400 MHz.
- A78 run up to 2500 MHz under `titan2-thermald` with `--demand`: MCUPM obeyed PERF1 at
  2500000 kHz with ENABLE1 still 0, measured at 2502-2521 MHz on CPU4 to CPU7. An all-core load
  for 165 s held 73-78 C. LVTS readings agree with MCUPM's per-CPU temperatures.
- `systemd-analyze` 57.7 s, 50.7 s of it kernel and initramfs, against 2 min 22 s on R87. Bringup and
  Lomiri no longer wait for SSH, so they take about 3 s of the 7 s of user space. `/proc/sys/kernel/tainted` is
  4096. No failed units. Lomiri, bringup, upower and the USB console are active.
- Brightness through `DISP_PWM0`, by battery current under load: 255 -411 mA, 40 -238 mA,
  0 -200 mA. DCS 0x51 has no effect on the current. Panel off -193 mA, panel on -419 mA,
  with no errors in the log. Brightness at boot is 230 of 255, about 81% duty; 255 is the stock
  90% cap.
- The trackpad interrupt count went from 0 to 1497 during three swipes once VTP was on.
- Lomiri and Weston draw on the Mali-G615 through Panthor and Mesa 26.3 at 1440x1440, grid unit 24:
  see [`native-gpu`](native-gpu/README.md), and so do apps. In motion 96-98% of frames are one 14.6 ms
  period apart, and a key press in the terminal reaches the start of a frame in 36 ms, from Weston's
  timeline and the driver's frame counter. Without the GPU the session falls
  back to software rendering at half size, where the median frame in the older UI test was 32 ms.
- The panel shows the battery percentage. The time zone is Europe/Moscow.
- The modem starts by itself at boot with no Android: see [`native-modem`](native-modem/README.md). It
  reaches READY in under a second, reads the SIM, registers on the network about a minute after the radio
  comes on and carries IPv4 data. Its NVRAM partitions stay read-only and its writes stay in a private
  overlay. The network indicator gets signal and operator from `titan2-modem-ofono`. Calls connect in both
  directions through `titan2-modem-phone` and the Phone app. An SMS arrives and shows. Sound runs from modules with
  no flash: see [`native-audio`](native-audio/README.md). A two-way conversation has not been confirmed by a person yet,
  and the loudspeaker amp has a driver (a tone reached the phone's own microphone and a call's voice reached the amp), but no person has confirmed hearing it. A sent one
  reached the network, which refused it with cause 38 while the operator was limiting the SIM.

- Wi-Fi runs from modules with no flash: see [`native-connectivity`](native-connectivity/README.md). At boot
  `titan2-native-connectivity.service` loads them and switches Wi-Fi on, and NetworkManager, which runs the Wi-Fi station only,
  joins the saved networks: HTTPS 200 over `wlan0` after a reboot, with mobile data behind it as the second route. A person has
  not confirmed it on the screen. On mobile data alone NetworkManager reports no connection, as it cannot manage the modem's links.
- Bluetooth runs at boot as well: the vendor driver bridged to a virtual controller, with the NVRAM record's address, and
  BlueZ powered; a scan sees nearby devices. No pairing has been tried.
- NFC: `sudo titan2-nfc poll` reads one tag through the ST21NFC controller on demand, from userspace over i2c-dev
  and the GPIO character device, with stock HAL's start sequence (`native-nfc/README.md`). The controller starts
  and polls; no tag has been read yet.

**Phone, confirmed by the user:** front touch; physical keyboard letters; digits and symbols
through the alt key; swipes on the keyboard surface moving the cursor as arrow keys; a Recent
tap opening the app spread; a fn tap opening the app drawer; the interface noticeably faster
on R89, and noticeably faster again on the GPU; the power key turning the screen off and on; the
password unlocking the lock screen; the volume keys together taking a screenshot; the battery icon in
a screenshot; autostart after a reboot on R87 and R89.

**No user confirmation recorded:** half-size rendering, the A78 clock, the battery percentage, and
the frame rate as a number. The brightness slider and panel off have passed only the automatic test.

**Does not work or does not exist:** a heard loudspeaker and sound outside calls (the sink and the route are new and untested), the Cellular data
switch in the network indicator, which stays off and cannot be pressed, while data runs anyway, camera, GPS, sensors, fingerprint, NFC, rear display and rear touch,
sleep/suspend, charging control and the status of charging beyond
the gauge current sign (inferred), CPU frequency scaling and thermal protection in the kernel
(`CONFIG_CPU_FREQ`, `CONFIG_THERMAL`, `CONFIG_CPU_IDLE` off). `titan2-thermald` handles CPU
clocks and heat from user space instead.

Input, battery and screen are still development modules, and LK lights the panel: this is not
the Linux-owned display chain. None of the 40 subsystems has full acceptance. RTC, cold boot,
storage error recovery and USB link stability are not accepted either. Compilation and
software checks are not hardware acceptance, and physical display and input acceptance needs
the user.

## The flow

Run these on the Mac from the repository root, with the cable attached and the Mac
awake. `titan2-native-apt` and `titan2-native-console` use the Homebrew Ansible path
written in them.

```sh
export ANSIBLE_CONFIG=$PWD/ansible/ansible.cfg
inventory=~/.config/titan2-native/inventory.json

# 1. Write the inventory for the boot the phone is running now.
ansible/bin/titan2-native-inventory

# 2. Set the clock. After boot it holds only the last saved time, which TLS can refuse.
ansible-playbook -i "$inventory" ansible/playbooks/native-clock.yml

# 3. Refresh package lists and install packages through the Mac relay.
ansible/bin/titan2-native-apt --inventory "$inventory" ansible/playbooks/native-apt.yml \
    -e '{"native_apt_install": ["evtest"]}'

# 4. Build one module on the Mac, upload it and load it.
ansible-playbook -i "$inventory" ansible/playbooks/native-module.yml \
    -e native_module_source=$PWD/platform-driver/native-lk-display \
    -e native_module_file=titan2-lk-kms.ko -e native_module_action=load

# 5. Build every module and install the session that starts at boot.
ansible-playbook -i "$inventory" ansible/playbooks/native-session.yml
```

`titan2-native-inventory` needs the SSH key and pinned host key in
`~/.config/titan2-native`, outside Git. Its inventory has a short identity guard:
serial, kernel release, boot id, PID 1 and root. Run it again after a reboot. Exit
status 3 means no phone answered. The older 118 KB strict identity guard refuses once
any module is kept loaded or a CPU is online, so do not use it for this work.

`native-module.yml` takes `native_module_action`: `build` (default), `load` or
`unload`, and `native_module_params` for `insmod`. It uploads to
`/var/lib/titan2-native-dev/<release>/work/<module>`. It prints the module's description,
what the kernel logged and whether the kernel is tainted. Read those before keeping a
module loaded. Confirm actual device behavior and unload where supported. For a short
diagnostic marker, add `-e native_module_log_pattern=T2LKDMA` (or another extended regular
expression); the extra `dmesg | grep -E` runs immediately after the module action, before
Wi-Fi messages displace the record. Keep captures containing addresses outside Git.

## Modules are built on the Mac

`ansible/bin/titan2-native-build` builds one module in Docker, in the project's arm64 builder
image, against the SDK of the phone's kernel. The image exists only in this Mac's Docker, built
from private Dockerfiles under `platform-driver/.cache`; another machine must set
`TITAN2_NATIVE_BUILDER_IMAGE`, and pass `-e native_builder_image=...` to `native-session.yml` and
`native-lomiri.yml`, which build the heat guard and the half-size library with it. A module takes
0.8 s against 7.4 s on the phone, and the output was checked byte-identical for
`titan2-touch-rail`. The SDK lives in the Docker
volume `titan2-sdk-<release>`, because its headers need a case-sensitive file system. The
first build for a release creates that volume from the archive in
`TITAN2_NATIVE_SDK_ARCHIVE`. The archive comes from the kernel build and stays outside Git.

`native-sdk.yml` still installs the same archive on the phone, for a build there. It compiles
a smoke module and loads nothing.

## What starts at boot

`native-session.yml` builds the modules in `native_session_modules`, uploads them, installs
the programs and units, and links the units for the running boot target and for
`titan2-native.target`.

**Boot target.** The R89 initramfs writes `titan2-native.target` under `/run/systemd/system`
and starts systemd with `--unit=titan2-native.target`. The name no longer changes with the
kernel, as `native-rNN.target` did; R87 still boots `native-r87.target`. The target wants only
udev, the USB network, SSH and user sessions. Anything else must be linked in
`/etc/systemd/system/titan2-native.target.wants/`, and `systemctl enable` for
`multi-user.target` does nothing. The units here use `DefaultDependencies=no`, as default
dependencies would pull `sysinit.target` and `basic.target` into this small boot.

**Bringup.** `titan2-native-bringup.service` runs `bringup` once per boot, and
`titan2-native-lomiri.service` then starts Lomiri. Before it loads anything, `bringup` creates
`/var/lib/titan2-native/bringup-pending`. A timer removes the file 90 s after the modules are
up, and an orderly stop removes it too. If it is still there at boot, the last bringup hung or
panicked, so this boot removes it and skips the modules once, which keeps SSH reachable.
It runs beside the SSH unit, not after it: with no USB cable that unit's wait for its address would
hold the screen back. It waits only for the keyboard's phantom row to end, 2.2 s after the reset, and
moves the interrupts of the GPU, the disk and the keyboard and touch I2C buses to the A78 cores. The
two lines behind the pin controller cannot move, and the modem's and the sound's stay on CPU0.

**Touch rail.** MT6369 VTP is off from the bootloader (enable `00`, vosel `04`).
`native-keyboard-dev/touch-rail/titan2-touch-rail.c` writes the PMIC directly through PMIF at
every boot: VOSEL 9 (2.8 V, not measured with a meter) and the enable bit. The device tree
names only the front touch as consumer. The direct write remains because the built-in SPMI
driver refuses writes. Without the rail, the front touch and the keyboard surface answer on
I2C but see no fingers.

**Digits and symbols.** They are the XKB layout `titan2`, not a table in the driver.
`native-keyboard-dev/keyboard/xkb-symbols-titan2` is installed as `/etc/xkb/symbols/titan2`, and
`lomiri-session` sets `MIR_SERVER_KEYMAP=titan2`. The alt key reaches the third level; the
layout file describes how.

**Swipes.** The keyboard surface sends arrow keys from inside `native-keyboard-dev/trackpad/module`,
as this kernel has no uinput. Its input device reports those keys and nothing else, so libinput
can never take it for a pointer.

**Battery.** The packaged `upower.service` stays masked from the old install hold, so
`titan2-native-upower.service` starts `upowerd` instead. The charging status comes from the sign
of the gauge current, which is inferred.

**Heat guard and CPU clock.** The kernel has no `CONFIG_THERMAL` or `CONFIG_CPU_FREQ`, so
`native-thermal/titan2-thermald.c` does this from user space, as `titan2-thermald.service`. It
reads the LVTS sensors the firmware leaves running and asks MCUPM for a clock through the domain
PERF registers in `/dev/mem`; MCUPM owns voltage and PLLs. The unit runs `--a78-max 2500000
--demand`, which lets the A78 reach 2500 MHz and drops a CPU cluster to its idle clock after 2 s
without work. From the source: clocks step down from 80 C on the hottest sensor and also on battery
temperature and voltage, the guard starts a power-off at 110 C, and with no trusted reading or
after it stops it asks for A78 1400 MHz and A55 1500 MHz. `native-thermal/test-thermald.c` runs the
real binary against a stand-in for `/dev/mem` on Linux, and `make validate` does not run it. No
heat-driven clock step or power-off on the phone is recorded. A thread watches the input devices and
wakes the loop on a key or a touch, because a resting A78 otherwise stays at 800 MHz until the next
100 ms tick: a job of 30 ms on a busy core took 51-94 ms right after a pause and a key, and takes
30-31 ms now. A job that starts with no input still waits for the tick. The thread keeps nothing it
reads.

**GPU or half-size rendering.** `start-lomiri` chooses at each start. With `/dev/dri/renderD128` and
Mesa present, Weston uses `--renderer=gl` and Lomiri draws at 1440x1440 with grid unit 24: see
[`native-gpu`](native-gpu/README.md). Otherwise `titan2_native_lomiri/files/titan2-half-size.c`, built
on the Mac and preloaded into Lomiri only, hides Weston's `scale=2` from Mir and halves the mode it
reports, so Lomiri renders 720x720 with grid unit 12 and Weston scales the picture up. `lomiri-session`
also gives Weston and Lomiri `CPUAffinity=4-7`, and `start-lomiri` gives it to the rest of the session,
because an A55 takes about five times as long as an A78 over the same loop. Use `taskset -c 0-7 make -j8`
for one long job on all the cores. The stock panel driver has a single 60 Hz mode, and flips here run at
about 68.5 Hz.

**Memory, measured but left alone.** 64 KB anonymous pages gave about 3% on a large Python import and
nothing on clang and nvim, so they stay off. Memory reads reach 11.4 GB/s on one A78 and only 12.3 GB/s on
four, and copies 5.8 and 5.3 GB/s, so something outside the cores sets the limit. The DRAM rate is not known.

**Docker.** See [`native-docker`](native-docker/README.md): it runs on R89 with no flash, starts on the first use of its
socket, and has no outbound network on the default bridge.

**Back key.** The keyboard's Back key sends Esc, which the terminal and its programs need, and the Lomiri toolkit's
back actions take no key. `native-lomiri.yml` adds `shortcut: "Esc"` to them in the packaged `PageStack.qml` and
`AdaptivePageLayout.qml`, enabled only when there is a page to go back to, so a terminal keeps its Esc. An update of
`qml-module-lomiri-components` undoes this until the next run. `native-keyboard-dev/back-key` has the two tests for
`qmltestrunner`, with `QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software`; they pass on the phone. A person has not
pressed the key yet.

**Terminal exit.** `native-terminal/README.md` has the exact Ubuntu Noble source,
package build and installation flow for the `ColorSchemeManager` singleton lifetime fix. It keeps
the process-wide manager C++-owned instead of letting each QML engine delete it. A three-engine
lifecycle test runs in the package builder and on the phone. A full isolated terminal under
`memcheck` exited through the Titan Key input-device path with status 0 and no invalid memory access;
this does not claim to fix unrelated Qt or Mesa warnings. `native-screen-tool.yml` can run an
isolated terminal under GDB or a direct diagnostic launcher such as Valgrind. Its full debug
capture includes the kernel log, journal, display/input metadata and frame timeline. It does not
record raw key events or add terminal-input logging, but journals, process metadata and diagnostic
output can still contain sensitive runtime data. Keep the complete capture root-only and outside Git.
The synthetic `type` command holds keys for 80 ms: 10 ms presses lost
input, so do not treat them as a physical keyboard latency measurement. Digits and printed
symbols use the real `RALT` combinations; unsupported characters are refused. `Tab` is `Ctrl+I`,
and tabs are switched by touch because PageUp/PageDown are not in the keyboard matrix. Normal
application diagnostics use `user@5010.service` with `APP_ID` and journal output, not a system
transient unit and a shared root-owned log. The stress set wakes and unlocks the user session,
verifies `TitanKey inhibited=0`, and restores inactivity timeouts when it finishes.

`native-screen-tool/full-logging.conf` keeps a complete journal, including kernel messages, across
reboots. It is capped at 256 MiB and retained for at most 14 days. The diagnostics playbook rotates
before `journalctl --verify`, so an actively written file is not mistaken for a damaged archive. An
explicit `native_screen_journal_quarantine=true` with an absolute `native_screen_journal_evidence`
path preserves any failed archived file in a root-only quarantine and fetches it outside Git; it
never deletes or quarantines an active journal. The collector also includes the previous boot and
kernel warnings when available.

For the on-device terminal stress set, start an ordinary terminal through `native-screen-tool.yml`
with `native_screen_terminal_debug=true`, `native_screen_debug_unit=titan2-terminal-acceptance` and
`native_screen_debug_launcher_override=[]`. Then run the same playbook with
`native_screen_terminal_test=true` and that unit name. `terminal-test.sh` checks exact hashes of
known long input and 100000 lines of output, punctuation, shell completion, terminal tabs and 96
key-to-frame samples, then exits the ordinary shell. It records a Weston timeline and screenshots
in a private result directory. Test results are exit statuses, hashes and timings; screenshots may
show terminal contents, so the complete result directory stays root-only and outside Git. The
terminal must be running the installed QML library and have one initial shell. Re-running requires
a fresh terminal and result directory.

**Claude Code.** `ansible/playbooks/native-claude.yml` installs Claude Code from npm's Linux ARM64 package,
pinned by hash and unpacked on the Mac, and the owner's `claude-pult` launcher with its settings. It logs
nothing in: the owner signs in with `claude`, and the gateway key is copied only with
`-e native_claude_pult_key=true`, on the owner's word. Both need internet on the phone.

**sudo in the terminal.** The owner chose `sudo` with a password. The boot mounts the root `nosuid`, so
`start-lomiri` remounts it `suid` and clears `NoNewPrivileges` and `RestrictSUIDSGID` for the session
until the next reboot. `native-lomiri.yml` installs `/etc/sudoers.d/titan2-session`. The password is
set by hand with `passwd t2-lomiri` in the root console and never goes through Git or Ansible.

**Power key, volume keys and screen power.** `titan2-power-key.ko` polls the key on the PMIC, and the
kernel's own `gpio_keys.ko` drives the volume keys. Bringup loads both as optional. `screen-powerd`
turns the screen off and on with the power key and after inactivity, and carries the brightness slider
and the lock: see [`native-power-key`](native-power-key/README.md) and
[`native-screen-power`](native-screen-power/README.md). There is no real suspend.

**Battery percentage and time zone.** `native-lomiri.yml` installs `99-titan2.gschema.override`,
which shows the percentage in the panel, and sets the time zone from `native_timezone`,
Europe/Moscow.

**Brightness.** See [`native-lk-display`](native-lk-display/README.md).

## Traps

- **`/run` is noexec.** The initramfs mounts `/run` as a 128 MiB `tmpfs` with `noexec`, so a
  script or program copied there fails with `Permission denied`. Run a script with `bash`, or
  keep it in `/var/tmp`.
- **Rollback images and `/lib/modules/<release>`.** R87 and older hold the next boot in RAM
  when `/lib/modules/<their release>` or `/usr/lib/modules/<their release>` exists on the root.
  R89 allows its own. Do not run `make modules_install` or `depmod` for an older release. Modules
  stay under `/var/lib/titan2-native-dev` and load with `insmod` and a full path, as `bringup`
  and `native-module.yml` do.
- **`modules-load.d`.** R87 masks `systemd-modules-load.service` and `modprobe@.service`. R89
  does not, but nothing here relies on them, and `bringup` is what loads modules at boot.
- **Held packages.** The initramfs of R87 and older pins six rootfs binaries by hash and refuses
  to boot when one changes. R89 only requires the programs to exist. `native-apt.yml` holds
  `systemd`, `udev`, `iproute2`, `python3.12`, `python3.12-minimal` and `openssh-server` on the
  older kernels, and on them compares the hashes after every install. An upgrade of these
  packages takes the R87 and R84 rollback images away, so it needs
  `-e native_apt_release_holds=true` on purpose.
- **Keep the Mac awake, with the lid open.** Closed-lid sleep takes the USB network down, and
  `caffeinate` does not prevent it. The phone keeps running. On R87 one cable reconnect restored
  the link on the same boot, and the inventory stayed valid. The `f_ecm` resume fix is not in
  R89.
- **The Samsung phone's serial port is not the Titan.** A Samsung phone is sometimes
  attached to this Mac and also appears as `/dev/cu.usbmodem*`. Never pick a port with
  a glob. Resolve it from the USB serial number, as `titan2-native-acm-menu` does.
- **Modules belong to one kernel.** vermagic is exact, so a module built for R87 does
  not load on R89. Rebuild it against the running kernel's SDK.

## What needs a new kernel

A new loadable driver or a change confined to an existing module can usually be
tested on the running kernel, provided its dependencies and required kernel
interfaces already exist. Built-in driver changes, new exported kernel interfaces,
kernel configuration changes, and boot-time Device Tree changes require a new kernel
or boot candidate. Do not attempt to unload storage drivers serving the active root.

## Writing a new kernel to the phone

Flashing is a separate operation, as `AGENTS.md` says, and no playbook does it. The kernel
producer and the flash tool stay private, under `platform-driver/.cache`. Before a write:

1. `native-preflash-check.yml` reads the state and changes nothing.
2. `native-readback-boot-partitions.yml -e readback_capture=/absolute/private/path` hashes
   `boot_a`, `vendor_boot_a`, `dtbo_a`, `boot_b` and `vendor_boot_b`. The hashes must match what
   you expect.
3. `native-fastboot-handoff.yml -e handoff_name=rNN-to-rMM -e handoff_confirmed=true` restarts
   into Fastboot once and writes no partition. A durable directory makes a second run under the
   same name refuse. If Fastboot does not appear, ask the user what is on the screen.

On 2026-11-05 at 18:07 UTC R89 (boot image `eddd3132ff74337b...`) was written to `boot_a` only,
after a software handoff to Fastboot from R87, the first since R61, with those five hashes read
back first and matching. It booted on the first try. Rollback images: R87 `f5ca2d120d6f295f...`,
R84 `41980ab6a6b306f4...`.

## Console and APT

`ansible/bin/titan2-native-console` refreshes the inventory, sets the clock and opens
a root shell over USB SSH with the APT relay. `--extra` opens a second shell without a
second relay. The Desktop launchers use it.

`/dev/ttyGS0` runs a fixed rescue menu with no shell and no login, installed by
`native-usb-console.yml`. `ansible/bin/titan2-native-acm-menu status` sends it one word from
the Mac; the others are `net`, `fastboot` and `reboot`.

Keep the main console window open when using its APT relay. With the current
configuration, ordinary commands such as `apt-get update` need no proxy flags. Closing
the main session also closes its relay. `titan2-native-apt` opens its own relay for
one playbook. Do not run it while the main console is open: both use phone port 18082.
Close the console first, or run `apt-get` inside it. An `--extra` console does not
conflict. The relay is not proof of independent Wi-Fi or mobile networking.

Phone configuration, package installation, service changes and module test
installation belong in repeatable Ansible tasks. Verify the inventory device
before changes. If certificate or repository-date checks fail, inspect the
phone's clock and relay first; correct time through Ansible rather than
weakening HTTPS or repository authentication.

Preserve existing recovery images and attempt guards. Do not retry an uncertain
hardware operation automatically. Keep build outputs, device captures and
credentials outside Git, and record local checks, CI, runtime tests and physical
acceptance separately.

## Earlier baselines

R87 ran from 2026-11-05 until R89. CPU1 to CPU3
measured 1000 MHz on it with CPU0 at 2000 MHz; the cause was never found, and it is gone on R89,
where these CPUs start at boot.

On 2026-11-04 the running baseline was R84. Its SDK path,
`/var/lib/titan2-native-dev/r84-sdk-r1/sdk`, does not match R87. On R84 an inert test
module compiled on the phone in about 5.8 seconds and passed one load and unload, the
KEY_TAB driver compiled in about 6.2 seconds, and one side key press and release was
confirmed by the user. These results stay with R84. No physical side key press is recorded
on R87 or R89.
