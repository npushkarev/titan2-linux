# Modem on native Linux

The Titan 2's modem runs on the native kernel with no Android, Halium or vendor daemon. On the phone it
reaches READY, reads the SIM, registers on the network and carries IPv4 data. Calls connect in both directions and
can be answered and ended. Their sound is in [`native-audio`](../native-audio/README.md). An SMS arrives and shows. Sending one
reached the network, which refused it with cause 38 while the operator was limiting the SIM, so a sent message has not
yet been seen to arrive. R89 has no IPv6.

## What runs

LK loads and checks the modem firmware on every boot, as on stock. The kernel side is MediaTek's CCCI
stack as modules, ported to Linux 7.2. `owner/titan2-modem-owner` does the work of Android's `ccci_mdinit`,
`ccci_fsd` and `ccci_rpcd`:

- It sets the boot data and the shared memory control headers, and starts the modem. It keeps the monitor
  device open, because closing it stops the modem.
- It answers the modem's file service. Files come from the real NVRAM partitions, mounted read-only with no
  journal replay. Whatever the modem writes goes to `/var/lib/titan2-modem/overlay`, a private copy-on-write
  layer. No partition changes.
- It copies the RF tables the modem asks for from the `modem` partition of the slot LK loaded.
- It turns the radio on and makes the slot with a card the primary SIM.

`titan2-modem-data` asks the modem for a data call over its MIPC control port and sets up the interface it
names, with a default route and DNS through systemd-resolved. It takes the APN from `/etc/titan2-modem/apn`,
then from the modem's own table. The call goes down when the program stops, and systemd starts it again when
the network drops it.

`titan2-modem-ofono` shows the modem to Lomiri. Its network indicator reads signal, operator and SIM state from
oFono's bus interface, and oFono has no driver for this modem without Android. This serves the part of that
interface the indicator uses, from a short AT session every 10 seconds. It offers no IMEI, IMSI or ICCID.
It also answers in NetworkManager's place, because that service stays masked on this phone and the indicator
marks the panel with a no-connection icon without it. The real service takes the name back when Wi-Fi arrives.
Every user of the AT port takes `/run/titan2-modem/at.lock`, because two readers would take each other's answers.

`titan2-modem-phone` is the client the modem talks to about calls, SMS and USSD, on a MIPC channel of its own
(`/dev/ttyCMIPC2`). The modem asks a registered client before it lets an incoming call ring and hands it each
received SMS, as it does stock's `libmtkmipc-ril.so`. With no client a caller gets no answer and messages wait in
the network. It serves the session on the system bus as `org.titan2.Phone`, and only `t2-lomiri` and root may call
it. Numbers and text go to the session and to `/var/lib/titan2-modem/sms` until the session has them. The log holds
states and counts. The modem's AT port stays silent about all of this. This program also sets the system clock from
the network's time, because the phone has no working RTC and every boot starts with an old time.

`phone/titan2-phone --session` runs in the desktop session. It shows each call as a decision on the screen, keeps
messages and the call list in the user's own database (`~/.local/share/titan2-phone`) and shows new messages. With
no option the same program is the Phone app, and `--messages` opens it on the messages page. A code that ends in `#`
goes to the operator as USSD and the answer shows in the app. The app needs two packages:

```sh
ansible/bin/titan2-native-apt --inventory INVENTORY ansible/playbooks/native-apt.yml \
  -e '{"native_apt_install": ["python3-pyqt5.qtquick", "python3-dbus.mainloop.pyqt5"]}'
```

`titan2-modem-at` runs a short AT session with an allowlist. It cannot send a command that reads or changes
IMEI, IMSI, ICCID, EID or the phone number, and shows values only for allowlisted answers.

## Rules

- Nothing writes to `nvdata`, `nvcfg`, `nvram`, `proinfo`, `protect1`, `protect2`, `para` or the modem's
  partitions. Stock saves the crystal trim to `para`; here that request is answered and ignored.
- The role keeps a recovery copy of those partitions in `/var/lib/titan2-modem/recovery`, on the phone only.
- The owner's log holds operations, path classes, sizes and results. It never holds file contents, and no
  switch changes that. Names under `NVD_IMEI` stay out of it too. `--verbose` adds one line per request.
- The kernel side stays quiet too: the driver's raw port and memory dumps are off, and its debug files and the
  kernel log are for root only. A line nobody reads on the closed AT port is dropped, not kept.

## Install

The built modules and the stock files for the modem's `R:` drive are not in Git. Make them once on the Mac:

    platform-driver/native-modem/kernel/build.sh VENDOR_TREE ~/.cache/titan2-native/modem
    platform-driver/native-modem/tools/vendor-files.sh vendor_a.img ~/.cache/titan2-native/modem

`VENDOR_TREE` is the vendor `device-modules` source. `vendor_a.img` comes from the phone:
`tools/super-partition.py vendor_a /var/tmp/vendor_a.img` copies it out of `super`. Both scripts print a hash;
the role's defaults pin them.

    ansible-playbook -i "$HOME/.config/titan2-native/inventory.json" ansible/playbooks/native-modem.yml

The modem starts with the next boot. `journalctl -u titan2-modem` shows its states, and
`/sys/kernel/ccci/boot` shows `md1:4` at READY. A second start in one boot does not work yet, so restarting
the unit needs a reboot. If a start leaves the phone hung, the next boot keeps the modem off once.

## What it took

Each of these stopped the modem or its data at one step, in this order:

1. R89 has no clock provider for the CCIF doorbell block, so the driver's access flag stayed off. Writes
   vanished, the interrupt was never acknowledged and it fired about a million times a second. The gates are
   open, so the driver's free-running clock mode is the fix.
2. The modem reads two GPIOs to tell its RF variant. A failed lookup answers `0x0f0f0f0f`, and the modem
   asserts in `mml1_rf_error_check.c`.
3. It then asks the AP to copy RF tables out of the `md1drdi` section and waits (RPC op `0x4014`).
4. NVRAM reads use a compact file operation, `0x1026`, that public notes on older chips do not list.
   When it fails, the modem resets the LID it was reading and asserts in `lid_error_handle.c`.

5. A data call needs the stack that holds the SIM: the same mask `AT+ESIMMAP` reports. The wrong stack answers
   with a refusal that looks like a network cause. Stock also registers the APN first (MIPC `0x0113`).

The modem's own trace, `Z:/nv_boot_trace` in the overlay, names the file and error behind an NVRAM failure.

A network with an unpaid or inactive plan still gives a data call, an address and DNS, then answers every
HTTP request with a redirect to its account page and drops ping. Check that before debugging the data path.

## Provenance

The code here is written for this phone. The vendor kernel source defines the frames and ioctls. Reply shapes
were checked against this phone's own stock `ccci_mdinit` and `ccci_rpcd`, read with Ghidra for
interoperability, and against two public GPL projects: `itsvic-dev/ccci-fsd` and
`MT6895-Mainline/mtk-ccci-userspace`. Comments in the second one cite a leaked MediaTek modem source. That
source was not opened, and no code was copied from either project.
