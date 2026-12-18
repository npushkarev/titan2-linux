# Screen power

`daemon/screen-powerd.c` does what repowerd does for Lomiri on a phone. Ubuntu's repowerd is built
without its timers and expects `lomiri-system-compositor`, so this daemon owns
`com.canonical.Unity.Screen` and `com.lomiri.Repowerd` and switches the panel through `titan2-lk-kms`.

- **Power key:** a press wakes, a release turns off, and a 2 s hold asks Lomiri for its power dialog.
- **Inactivity:** it dims at Lomiri's `dim-timeout`, 45 s, and turns off at `activity-timeout`, 60 s.
- **While off:** every input device except the power and volume keys is inhibited, and no frame goes
  to the panel. This is not suspend: `CONFIG_SUSPEND` is off in R89, so the CPUs stay up.
- **Brightness:** the slider in Lomiri's indicator works through this daemon. When `titan2-pwm`
  provides `titan2::kbd_backlight`, the keyboard light follows the panel: 255 on, 0 off.
- **Lock screen:** Lomiri locks on every off and asks for the password of `t2-lomiri`. There is no
  `/etc/pam.d/lightdm`, so it falls to `/etc/pam.d/other` and `pam_unix`.

The service passes `--key-proven` because a person saw the real key work on this phone. Without that
argument, inactivity does nothing until the key has delivered a press since the daemon started. Run
`bash phone-test.sh key` after any change to the power key module or the kernel, and take the argument
out if it fails. While off, a key that stops working wakes the screen. When the daemon stops,
`ExecStopPost` runs `screen-on`, which lights the panel and lets the input devices go.

## Tests

- `daemon/test/run.sh SYSROOT [sanitize]`: the real binary and real `dbus-daemon` with the phone's bus
  policy, in the arm64 builder image. It shows logic and the bus interface, not the kernel.
- `test-module/phone-test.sh`: on the phone with `titan2-screen-test.ko` as its keys, no person. It
  ends with Lomiri's power dialog open, which a person must cancel by touch, because a key could
  choose Power off. `SKIP_HOLD=1` leaves that step out.
- `test-module/phone-test.sh key`: the real key, with a person.

The normal and sanitized host scenarios passed on 2026-11-07, including the keyboard light at startup and
its transitions with the screen. The phone test passed with no failures on 2026-11-06 and again on
2026-11-07, both with `SKIP_HOLD=1`; the latter included keyboard-light off/on and full brightness
restoration at 255. The user then confirmed by eye that the real key turns the screen off and on and
that the password unlocks. Screen-off current was not measured: the USB charger supplied the load during
the test.
