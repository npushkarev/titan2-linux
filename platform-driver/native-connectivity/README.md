# Connectivity on native Linux

Wi-Fi, Bluetooth and GPS on the Titan 2 share one block, the MT6878's connsys, with a MT6637 radio chip behind it. This
directory holds what is needed to bring it up on the R89 kernel, with no flash and no Android.

- `probe/` is a kernel module that powers the block in stages and reads it, to learn what the hardware does before any
  driver depends on it.
- `kernel/` ports the vendor modules (`t2-conn-plat`, connadp, connfem, conninfra) and has the build around them.
- `owner/` holds the host programs and their tests: `titan2-bt-bridge` and `titan2-wifi-nvram`.

## Building

```sh
platform-driver/native-connectivity/kernel/build.sh platform-driver/.cache/vendor-sources OUTPUT_DIR
platform-driver/native-connectivity/kernel/config.sh OUTPUT_DIR
```

`build.sh` builds the modules from the vendor source. `config.sh` extracts the small firmware-side files the drivers read
from `/lib/firmware` out of the stock vendor partition. Built files stay out of Git.

## Running it on the phone

`ansible/playbooks/native-connectivity.yml` (role `titan2_native_connectivity`) installs the configuration files, loads
the modules in order and never unloads them: conninfra and the drivers after it cannot be removed, so a reboot is the
only way back. It checks that loading writes nothing to the PMIC.

```sh
P=ansible/playbooks/native-connectivity.yml; I=~/.config/titan2-native/inventory.json
ansible-playbook -i $I $P -e native_connectivity_stage=all              # every module, radios off
ansible-playbook -i $I $P -e native_connectivity_stage=all \
    -e native_connectivity_wifi_power=on -e native_connectivity_power_confirmed=true   # Wi-Fi on, on the owner's yes
ansible-playbook -i $I $P -e native_connectivity_stage=all -e native_connectivity_networkmanager=true
TITAN2_WIFI_SSID=... TITAN2_WIFI_PSK=... ansible-playbook -i $I $P -e native_connectivity_stage=all \
    -e native_connectivity_wifi_network=true                            # one WPA2 network, from the environment
ansible-playbook -i $I $P -e native_connectivity_stage=all -e native_connectivity_boot=true
```

The module archive is outside Git, pinned by sha256 in the role. Wi-Fi switches on only after a pre-calibration, and
conninfra starts one when both Bluetooth and Wi-Fi have registered, so Bluetooth's driver is loaded first even for
Wi-Fi. Powering on pushes the NVRAM record from the modem's read-only nvdata mount (`owner/titan2-wifi-nvram`), then
writes "1" to `/dev/wmtWifi`.

NetworkManager runs the Wi-Fi station only (`99-titan2-networkmanager.conf`), from its own unit with no default
dependencies; the packaged units stay masked. `titan2-modem-ofono` answers in NetworkManager's place only while the
real one neither runs nor starts at boot. NetworkManager cannot manage the modem's raw IP ccmni links, so on mobile
data alone it reports no connection although data runs.

At boot `titan2-native-connectivity.service` runs `connectivity-load`, which does the same once per boot behind
`/var/lib/titan2-connectivity/load-pending`: if a boot hangs in there, the next one skips it.

## Status

Measured on the phone on 2026-11-07, R89, with no flash:

- All 13 modules load with 0 PMIC writes: cfg80211 out of tree with the `ml_priv` union, Bluetooth's core, `hci_vhci`,
  `bt_drv_6878`, `wmt_chrdev_wifi_connac2` and `wlan_drv_gen4m_6878`.
- Powering on ran the pre-calibration (`ret=0` in 5 s), and `wlan0` appeared at once. 37 PMIC writes, all on the
  allow list, 0 refused. Firmware `t-neptune-main-soc7_0-2104-RAYAS_SOC7_0_E1_ASIC_MT6637`, its MCU patch loaded by LK.
- A scan found 15 networks, 11 at 2.4 GHz and 4 at 5 GHz. Through NetworkManager the phone joined a WPA2 network:
  DHCP, the default route on `wlan0` (metric 600, mobile data 700 behind it), DNS, ping and HTTPS 200 over `wlan0`.
- No oops or warning, the modem and the screen kept working.

Two faults of the first port, found by the first power-on and fixed:

- `pre_cal_mode=1` had been added to `conninfra.cfg`. In conninfra_core.c 1 is `PRE_CAL_ALL_DISABLED`, and gen4m will
  not switch Wi-Fi on before a pre-calibration: "1" on `/dev/wmtWifi` timed out after 10 s and nothing was powered.
  The file is stock's again.
- Without `CONFIG_PM_SLEEP`, `wakeup_source_register()` returns NULL, and conninfra's `osal_wake_lock_count()` read
  `->active` from it: conninfra's core thread oopsed at the start of the first power-on, before any PMIC write.
  `compat/t2-conn-compat.h` now gives every vendor module a zeroed source instead. conninfra.ko of the pinned archive
  was rebuilt against the R89 SDK with that header; the other twelve modules are the build of 2026-11-06.

The boot path, measured on 2026-11-07: after a reboot `connectivity-load` had Wi-Fi up 6 s after the session started,
NetworkManager joined the saved network by itself, HTTPS gave 200 over `wlan0`, the screen came up, no unit failed, and
the pending file went after a minute. A reboot keeps CONN's power domain: the first reboot with Wi-Fi on found
`CONN_PWR_CON c200000d`, and t2-conn-plat refused to load. `connectivity-stop` now switches Wi-Fi off at shutdown, and the
next boot found `02000012`, off. For a crash, t2-conn-plat's `power_down_left_on`, which `connectivity-load` sets, powers
down what the last boot left on, protections first, or refuses; it has not run yet, because the CONN left on had gone off
by itself before it was needed.

One boot that day, with Wi-Fi's units in it and CONN left on, showed a black screen with Weston and Lomiri running, and a
session restart did not bring the picture back; three boots after it were fine, one of them with these units started
after the session as they are now. Its cause is not known. Weston logs `DRM_IOCTL_MODE_CREATE_DUMB failed: Cannot
allocate memory` about three times a second in every boot, good ones too: the 32 MiB default CMA pool cannot hold another
1440x1440 scanout buffer, and that alone does not blank the screen.

Bluetooth, measured on 2026-11-07 (`-e native_connectivity_bluetooth=true`): `titan2-native-bluetooth.service` runs
`owner/titan2-bt-bridge --bdaddr-from` the modem's read-only nvdata mount. The bridge resets the controller, gives it the
address of the `APCFG/APRDEB/BT_Addr` record with MediaTek's vendor command 0xFC1A, as stock's `btmtk_buffer_mode_set_addr`
does, checks that it survives an HCI Reset, and prints none of it. The controller lists Synchronization Train on extended
feature page 2 but answers Read Synchronization Train Parameters (0x0c77) with Unknown HCI Command, which left hci0 down,
so the bridge clears that bit in the answer to Read Local Extended Features for page 2. `titan2-native-bluetoothd.service`
runs BlueZ (the packaged unit stays masked), and the desktop user joins the `bluetooth` group that BlueZ's D-Bus policy
wants, from its next session. Measured: HCI 14, LMP 14, manufacturer 70, hci0 up and running, BlueZ powered, 10 to 12
devices seen in a 10 s scan. Linux logs that reading local codecs fails (-95); that is a warning. No pairing has been tried.

Not done or not confirmed: no person has paired a device. GPS is untouched. No person has confirmed Wi-Fi on the phone's own screen yet. There is no suspend or thermal path
for the radios. A cold boot with these units has not been tried; neither has a cold boot of R89 at all.
