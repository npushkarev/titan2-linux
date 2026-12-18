# Native Bluetooth RFCOMM and BNEP Profile Modules for Titan 2

Builds `rfcomm.ko` (with `CONFIG_BT_RFCOMM_TTY=y` for `/dev/rfcomm*` serial TTYs and
HFP/HSP/SPP sockets) and `bnep.ko` (Bluetooth PAN networking with multicast and protocol
filters) directly from the pinned R89 kernel SDK volume without modifying the kernel or
the reviewed `connectivity-modules` archive.

All Bluetooth MAC format specifiers (`%pM`, `%pMR`, `%pm`) are scrubbed to `%p` before
compilation, verified against `strings -a`, and checked for zero `panic()` imports.

## Build & Deployment

```sh
platform-driver/native-bt-profiles/build.sh
make native-bt-profiles
```
