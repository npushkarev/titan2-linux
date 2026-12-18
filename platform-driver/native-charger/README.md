# Charging under native Linux

The bootloader leaves the MT6375 charger enabled with a 500 mA input limit. A running phone
draws more than that, so on a cable the battery slowly drained: on 2026-11-19 it ran flat after
two days on a computer's port.

`titan2-chargerd` gives the chip the limits stock Android gives it on this phone and turns on
the chip's own end-of-charge termination. It writes four registers and nothing else:

| Register | Bootloader | Daemon |
| --- | --- | --- |
| input limit (0x22) | 500 mA | 1200 mA on a computer port or unknown adapter, 1500 mA CDP, 2000 mA wall charger |
| charge current (0x26) | 500 mA | the same figures |
| charge voltage (0x25) | 4350 mV | 4450 mV |
| end of charge (0x28) | termination off | termination on, 150 mA |

Outside 2 to 45 C by the gauge, with an unreadable temperature, or with no cable it goes back to
the bootloader's limits. Charge enable, the power path, OTG, the watchdog and the safety timer
are never written.

The charger sits on I2C5 (`11280000.i2c`, address 0x34). `titan2-i2c-dev` has that controller in
its table, `bringup` binds it, and the module copy in the boot image must be the same build,
because the boot menu loads it first.

Measured on the phone on 2026-11-19, computer port, screen on: battery current went from
+117 mA to +897 mA when the limits were applied; the chip reported fast charge throughout.
Not measured: a wall charger, a full charge to termination, behaviour when hot.

```sh
python3 -B platform-driver/native-charger/test_chargerd.py
ansible-playbook -i INVENTORY ansible/playbooks/native-power.yml
titan2-chargerd --status     # on the phone, writes nothing
```
