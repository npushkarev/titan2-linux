# NFC on native Linux

`owner/titan2-nfc` reads NFC tags on R89 with no kernel NFC stack and no module. The ST21NFC controller
(hardware 04, ST21NFCD; firmware 13.04.98.81) speaks plain NCI 2.0 on I2C address 0x08 of `11c20000.i2c`, the
front touch's bus. Its VEN is GPIO11 and its IRQ is GPIO2. The tool reaches them through `/dev/i2c-N` and the GPIO
character device, and it waits for the IRQ on rising-edge events.

```
sudo titan2-nfc info                       # NCI version, hardware and firmware
sudo titan2-nfc poll [--seconds N] [--uid] [--summary]
```

`poll` waits for one tag, 20 s by default. It prints the tag's technology, protocol and UID length, then its NDEF
records:

- URI and text records in full, with control characters escaped;
- media and external records by type and size only, because the Wi-Fi tag type holds a password.

`--uid` adds the UID. `--summary` prints record types and sizes only. NDEF is read from Type 2 tags (NTAG,
Ultralight) through the frame interface and from Type 4 tags through the ISO-DEP interface. A Type 4 tag gets
exactly one SELECT of the NDEF application. A payment card refuses it, and nothing else is sent to the card.

## What a run does

Each run follows stock's HAL (AOSP `hardware/st/nfc`, `st21nfc/hal_wrapper.cc`, saved in
`.cache/native-st21nfc-hal-source-audit-r1`):

1. Powers the controller with stock's VEN pulses: 0 for 20 ms, 1 for 11 ms, 0 for 20 ms, 1.
2. Sends CORE_RESET (reset configuration) and CORE_INIT.
3. Switches NFC mode on (`2F 02 02 02 01`). The controller restarts here. While it does, the IRQ reads high and the
   controller sends only idle bytes (0x7E), so the tool waits in 5 ms steps.
4. Sends CORE_INIT again.
5. After `poll` only, maps ISO-DEP to its interface and polls NFC-A, B, F and V, with no listen mode.
6. Deactivates, switches NFC mode off as the HAL does on close, and drops VEN low again.

It sends no firmware, no CORE_SET_CONFIG and no other vendor command. Nothing runs at boot. VEN stays low, the way
the native boot leaves it, except while the tool runs.

The adapter driver `titan2-i2c-dev` runs this bus FIFO-only and refuses any message over 16 bytes. The controller
keeps its place between reads, so a long packet is read in 16-byte pieces. Every packet the tool sends fits one
message, including the 13-byte SELECT.

## Why not the kernel NFC stack

R89 has `CONFIG_NFC` off. `net/nfc`, `nci` and `virtual_ncidev` could be built from the SDK tree, as cfg80211 and
Bluetooth were. Nothing would use them, though: Ubuntu 24.04 has no neard, and libnfc does not talk to the kernel
stack. The kernel transport in `../native-st21nfc-nci-transport` remains unregistered.

## Install and check

```
ansible-playbook -i ~/.config/titan2-native/inventory.json ansible/playbooks/native-nfc.yml
ansible-playbook ... -e native_nfc_poll_seconds=20   # with a tag held to the back of the phone
```

The role checks four things: the device, that `titan2-i2c-dev` runs the bus, that no kernel client owns 0x08, and
that VEN is low. It then installs the tool as `/usr/local/sbin/titan2-nfc`, starts and stops the controller, and
checks that VEN is low again. Host tests: `python3 -B -m unittest discover -s platform-driver/native-nfc/owner -p
'test_*.py'`.

## Status, 2026-11-07

Measured on the phone:

- `info` reports NCI 2.0 with manufacturer 02;
- a 5 s and a 9 s poll with no tag ended in "no tag" with no error notification;
- GPIO2 and GPIO11 are back in their earlier state after every run.

A tag has not been read yet: that needs a tag or card at the back of the phone. Card emulation, peer-to-peer,
NFC-V and FeliCa reading, and any service are not implemented.
