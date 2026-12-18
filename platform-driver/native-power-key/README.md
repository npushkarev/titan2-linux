# Power key

`titan2-power-key.ko` reports `KEY_POWER` from the MT6363 PMIC by polling TOPSTATUS bit 1, about 19
times a second. The bit is clear while pressed. The running kernel's SPMI controller refuses writes
and leaves this register off its read list, so the module reads it on the controller's software
channel under the controller's own lock, and it can only send a read. It depends on the layout of the
controller's private struct, and checks that layout at load.

Load it after `titan2-touch-rail` has gone, as `bringup` does. That module uses the same channel
without the lock, and overlap can latch the kernel's permanent fault for the boot.

A person's two presses counted on 2026-11-06, with no read errors. A tap shorter than about 52 ms can
be missed, and a polled key cannot wake a suspended phone. A long hold can make the PMIC act by itself
with no notice to Linux. Its time and action have not been measured.

`screen-powerd` owns the key: a udev rule hides it from libinput and logind, and
`titan2-power-key.conf` tells logind to ignore it as a second guard.
