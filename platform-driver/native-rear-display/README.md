# Native Rear OLED Display Driver (`titan2-rear-kms`) & UI (`titan2-rear-ui`)

Native Linux 7.2 DRM/KMS driver for the Titan 2 rear CO5300 410×502 AMOLED on
the bootloader's active `OVL3 -> MUTEX3 -> DSI1` pipeline, completely separate
from the front screen (`OVL0 -> MUTEX0 -> DSI0` on `card0`).

## Hardware path (verified on Unihertz Titan 2)

- `OVL3_2L`: `0x14005000` (410×502, `CG0` bit 3)
- `MUTEX3`: `0x14001080` (`MUTEX3_MOD0 = 0x043f0008`, OVL3 → DSI1)
- `DSI1`: `0x1401b000` (1-lane command mode, `CG0` bit 25, `CG1` bit 1, `MIPI_TX1` `0x11e10000`)
- Panel: CO5300 OLED with column offset `+44` (`0x2a: 0x002c..0x01c5`, `0x2b: 0x0000..0x01f5`)
- Brightness & power: CO5300 `DCS 0x51 <0..255>`, `DCS 0x28`/`0x29`, optional `DCS 0x10`/`0x11`
- Sysfs controls: `/sys/devices/platform/titan2-rear-kms/{brightness,max_brightness,panel,frames}`
- DRM device: `/dev/dri/card1` (front Lomiri explicitly pins `--drm-device=card0`)

## Rear screen daemon (`titan2-rear-ui`)

`titan2-rear-ui` renders a live clock, date, battery percentage, charging current/power,
and USB-C status directly to `/dev/dri/card1` using DRM dumb buffers, listens for taps
on `titan2-rear-touch` to wake/cycle pages (Clock / Power / Test pattern), and cleanly
puts the rear OLED to sleep (`panel=off`) after inactivity to save battery.
