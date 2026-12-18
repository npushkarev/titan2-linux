# USB-C Type-C Controller, USB-PD Sink, ADC, SC8541 & ET7480 (`titan2-typec`)

`titan2-typec` talks directly to the phone's USB-C and power peripherals over the
native I2C adapters on R89 (keeping all transactions within `titan2-i2c-dev`'s
16-byte PIO FIFO limit):

- **MT6375 TCPC** (`0x4e` on I2C5, `11280000.i2c`, VID `0x29cf`, PID `0x6375`):
  CC1/CC2 orientation, Rp current advertisement (Default / 1.5 A / 3.0 A),
  `Ra/Ra` analog audio accessory detection, VBUS detect, vendor low-Iq hygiene
  (`SYSCTRL1=0xB8`, clearing `BLEED_DISC_EN`, enabling `VBUSDISCHG_OPT`), and
  safe USB-PD Sink Fixed PDO negotiation (up to 9 V / 2 A = 18 W, keeping
  `USB Communications Capable` and `No USB Suspend` set and never issuing a
  Hard Reset that would interrupt an active USB host link).
- **MT6375 ADC** (`0x34` on I2C5): safe oneshot readings of `VBUS`, `IBUS`,
  `VSYS`, `VBAT`, `IBAT`, `PDVBUS`, `TEMPJC`, `CC1/CC2`, and `SBU1/SBU2`.
- **SC8541 2:1 charge pump** (`0x6f` on I2C11, `11d71000.i2c`, DEVID `0x66`):
  read-only status and protection telemetry (remains in standby unless a future
  validated PPS fast-charge controller enables it).
- **ET7480 Type-C analog headset mux** (`0x42` on I2C6, `11c20000.i2c`, DEVID
  `0x59`; DT node `typec_headset@3e` carries `reg = <0x42>`): inspects and
  switches D+/D-/SBU routing between USB and analog headset while refusing to
  cut an active VBUS USB link unless `--force` is specified.

## Usage

```sh
titan2-typec status
titan2-typec init-lowpower
titan2-typec pd-negotiate --max-mv 9000
titan2-typec headset status
titan2-typec headset auto
```

## Offline tests

```sh
python3 -B -m unittest discover -s platform-driver/native-typec -p 'test_*.py' -v
```
