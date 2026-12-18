# Developing from a Linux PC

The tools in `ansible/bin` and `mcp` run on Ubuntu 24.04/26.04 x86_64 as well as on macOS.
The phone is plugged into the PC by USB. Run everything as your normal user (not root).

## One-time setup

- **USB network link.** Ubuntu Desktop leaves wired/USB Ethernet interfaces unmanaged in
  `/usr/lib/NetworkManager/conf.d/10-globally-managed-devices.conf`, so first allow NetworkManager
  to manage USB gadget interfaces (`cdc_ether`/`cdc_ncm`/`rndis_host`), then add a link-local
  (`169.254.0.0/16`) profile:

  ```sh
  sudo tee /etc/NetworkManager/conf.d/90-titan2-usb.conf >/dev/null <<'EOF'
  [device-titan2-usb]
  match-device=driver:cdc_ether;driver:cdc_ncm;driver:rndis_host
  managed=1
  EOF
  sudo nmcli general reload conf
  sudo tee /etc/udev/rules.d/77-titan2-usb-no-mm.rules >/dev/null <<'EOF'
  ACTION!="add|change|move|bind", GOTO="titan2_mm_ignore_end"
  SUBSYSTEMS=="usb", ATTRS{idVendor}=="1d6b", ATTRS{idProduct}=="0104", ATTRS{serial}=="TITAN2*", ENV{ID_MM_DEVICE_IGNORE}="1"
  LABEL="titan2_mm_ignore_end"
  EOF
  sudo udevadm control --reload-rules
  sudo nmcli connection add type ethernet con-name titan2-usb ifname '*' \
    match.driver "cdc_ncm,cdc_ether,rndis_host" connection.autoconnect-priority 10 \
    ipv4.method link-local ipv6.method disabled
  ```

  `match.driver` takes a comma-separated list of drivers. Check it with
  `nmcli -f connection.id,match.driver connection show titan2-usb`. The inventory tool
  picks the interface that has a 169.254 address and answers SSH, so a second USB
  Ethernet adapter is not confused with the phone.
- **Serial console.** `sudo usermod -aG dialout "$USER"`, then log in again. The phone's
  port is `/dev/ttyACM*`; `titan2-native-acm-menu` finds it by the USB serial number in
  `/sys/bus/usb/devices`. Never open a `ttyACM*` port by glob: another phone may be
  attached.
- **Everything above in one go, plus the builder.** `platform-driver/linux-host-setup.sh`, run as yourself; it asks
  for the sudo password. It installs `qemu-user-static`, which registers arm64 emulation at every boot, so the
  project's arm64 builder image runs here unchanged and builds the same modules as on the Mac. It rebuilds that image,
  `telefon-native-arm64-kernel-builder:20261107-r4`, from
  `platform-driver/native-builder/Dockerfile`, unpacks the R89 SDK into the volume
  `titan2-sdk-7.2.0-native-t2-vt-no-binder-native-front-r89` from the kernel's `sdk.tar.gz`, and builds one module as
  a test. Running it again is safe.

## Per boot of the phone

`~/.config/titan2-native` holds the phone's SSH key and pinned host key (outside Git).
The inventory pins the boot id, so regenerate it after each phone reboot:

```sh
python3 -I -B ansible/bin/titan2-native-inventory
```

If the phone is on the same Wi-Fi network (`titan2-wifi-ssh`), the USB run also refreshes
`~/.config/titan2-native/wifi-vars.json`, and you can generate the inventory directly over Wi-Fi:

```sh
python3 -I -B ansible/bin/titan2-native-inventory --wifi
```

For full `make validate` on a Linux host, `device-tree-compiler` (`dtc`) is required and installed
by `platform-driver/linux-host-setup.sh`.

The pinned module archives live in `~/.cache/titan2-native`.

## Tools

Ansible is found on `PATH` (`~/.local/bin`), `adb` likewise. macOS keeps its Homebrew
fallbacks.

Build scripts run the builder as your own user, so on Linux the modules they write belong to you, not to root.
