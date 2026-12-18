# Native MT6878 SCP SensorHub (Linux IIO) for Titan 2

Out-of-tree Linux 7.2 R89 kernel module (`titan2-scp-sensors-dev.ko`) that releases
MediaTek's MT6878 RISC-V SCP firmware (`scp_a`, preloaded by LK into TCM `0x1c400000`
and reserved DRAM `0xb8000000`) via the official ATF SIP SMC (`MTK_SIP_TINYSYS_SCP_CONTROL`,
`RESET_RELEASE`), communicates with SensorHub v2.0 over `MBOX1` (`0x1cbb0000`, GIC IRQ)
and non-secure shared DRAM (`0x8e000000`, parsed from live DT `scp-mem-tbl`), and exposes
five standard Linux IIO sensor devices (`INDIO_DIRECT_MODE`) for `iio-sensor-proxy`:

- `titan2-accel` (`sh3201_acc`, `IIO_ACCEL`, scale `0.001` m/s^2, mount matrix)
- `titan2-gyro` (`sh3201_gyro`, `IIO_ANGL_VEL`, scale `0.000001` rad/s)
- `titan2-magn` (`st480ms`, `IIO_MAGN`, scale `0.000010` Gauss)
- `titan2-als` (`stk3a5x_als`, `IIO_LIGHT`, scale `1.0` lux)
- `titan2-proximity` (`stk3a5x_ps`, `IIO_PROXIMITY`, near=100 / far=0, `nearlevel=50`)

Sensors activate lazily on demand and auto-disable after 5 s of inactivity so idle power
overhead is zero.

## Safety & Staged Bringup

- `stage=0`: read-only check of always-on non-secure `VLP_CKSYS`, `VLPCFG_REG`, and
  non-secure `SCP_SHARE_PA` (`0x8e000000`); never accesses TrustZone/DEVAPC-protected
  `scp_clkreg`, `scp_cfgreg_sec`, or EMI-MPU-protected `0xb8000000`.
- `stage=1`: ATF `RESOURCE_REQ(26M)` + non-secure `CORE0`/`MBOX1` read.
- `stage=2 keep=1`: boot/attach SCP, enumerate sensors, register IIO devices (guarded at
  boot by `/var/lib/titan2-sensors/load-pending`).

## Testing & Deployment

```sh
make -C platform-driver/native-sensors test
make native-sensors
```
