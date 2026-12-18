# Mainline Linux Kernel Upstream Patch Series

This directory holds **9 self-contained, mainline-ready Linux kernel patch series** (19 patches total) extracted from our Unihertz Titan 2 (`MediaTek MT6878`) native Linux 7.2 bring-up.

Every patch here has been stripped of Titan 2 board-specific workarounds (hardcoded DT paths, device-serial guards, `new_device` wrappers, and custom sysfs attributes), carries verified mainline `Fixes:` tags on every bugfix patch, and has been verified with:

- `git apply --check` (clean apply, zero fuzz on Linux 7.2; all bugs and new-driver gaps confirmed still open in `torvalds/linux v7.4-rc7` — series `01`, `02`, `06`, and `07` apply verbatim to `v7.4-rc7`, while `03` and `04` apply via `git am -3` after 1-line surrounding context changes)
- `scripts/checkpatch.pl --strict` (**0 errors, 0 warnings, 0 checks** across all 19 patches)
- `ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- make W=1` (**0 compiler warnings** across all 10 ARM64 `.o` targets, including `CONFIG_PM=n`)
- Real `dt-doc-validate` + `dt-mk-schema` + `dtc` + `dt-validate` on all four DT schemas (`sh366100`, `cst9217`, `mt6685-rtc`, `ocp81375`) and their compiled example DTBs

---

## Submission Strategy (Recommended Order)

Linux kernel maintainers prioritize clean, small bugfixes first before reviewing new drivers. Sending the five surgical bugfix series first establishes a track record on `lore.kernel.org`, followed by the two hardware-enablement series:

| Order | Directory | Patches | Target Subsystem & Maintainers | Summary |
| --- | --- | --- | --- | --- |
| **1** | [`series/07-spmi-mtk-pmif-fixes/`](series/07-spmi-mtk-pmif-fixes/) | 3 | `linux-mediatek@lists.infradead.org`, Stephen Boyd, AngeloGioacchino Del Regno | **Critical MediaTek SPMI 2.0 fixes (live in `v7.4-rc7`):** fix `bit / 7` hard-IRQ infinite loop (`bit / 8`), initialize `arb->chan` before `spmi_controller_add()`, store allocated `pmif_bus *` pointers so `remove`/probe-error actually unwinds controllers, IRQs, and clocks |
| **2** | [`series/01-rmi4-fixes/`](series/01-rmi4-fixes/) | 4 | `linux-input@vger.kernel.org`, Dmitry Torokhov | RMI4 I2C `u16` length truncation, stale page cache on I2C error, runtime resume error propagation + regulator balance, F12 `control20` bounds check |
| **3** | [`series/02-cpufreq-mediatek-hw/`](series/02-cpufreq-mediatek-hw/) | 2 | `linux-pm@vger.kernel.org`, Viresh Kumar, Rafael Wysocki | `iounmap`/`release_mem_region` leak on probe error + negative `-1` LUT OOB read in `mtk_cpufreq_get_cpu_power()` and MMIO resource span validation |
| **4** | [`series/03-usb-typec-tcpm/`](series/03-usb-typec-tcpm/) | 1 | `linux-usb@vger.kernel.org`, Badhri Jagan Sridharan, Heikki Krogerus, Greg KH | Propagate `tcpc->init()` failure out of `tcpm_register_port()` instead of registering an uninitialized port |
| **5** | [`series/04-drm-mediatek-dsi/`](series/04-drm-mediatek-dsi/) | 1 | `dri-devel@lists.freedesktop.org`, `linux-mediatek@lists.infradead.org`, Chun-Kuang Hu, AngeloGioacchino Del Regno | Propagate `phy_power_on()` error, unwind `dsi->refcount` on invalid format, and bail out of `mtk_dsi_bridge_atomic_pre_enable()` on power-on failure |
| **6** | [`series/05-power-supply-sh366100/`](series/05-power-supply-sh366100/) | 2 | `linux-pm@vger.kernel.org`, Sebastian Reichel + `devicetree@vger.kernel.org` (Rob Herring, Krzysztof Kozlowski, Conor Dooley) | **New mainline driver:** SinoWealth SH366100 I2C battery fuel gauge (`sinowealth,sh366100.yaml` + `sh366100_battery.c`), verified on Titan 2 and `dt-validate` |
| **7** | [`series/06-input-hynitron-cst9217/`](series/06-input-hynitron-cst9217/) | 2 | `linux-input@vger.kernel.org`, Dmitry Torokhov + `devicetree@vger.kernel.org` | **Mainline driver extension:** Add Hynitron CST9217 2-finger I2C touchscreen (`hynitron,cst9217`) to `trivial-touch.yaml` and existing `hynitron_cstxxx.c`, verified with `dt-validate` |
| **8** | [`series/08-rtc-mt6685/`](series/08-rtc-mt6685/) | 2 | `linux-rtc@vger.kernel.org`, Alexandre Belloni + `linux-mediatek@lists.infradead.org` + `devicetree@vger.kernel.org` | **New mainline driver:** MediaTek MT6685 SPMI PMIC RTC (`mediatek,mt6685-rtc.yaml` + `rtc-mt6685.c`) with `regmap-spmi`, calendar time, hardware alarm preserving upper NVMEM bits, and wakeup IRQ |
| **9** | [`series/09-leds-ocp81375/`](series/09-leds-ocp81375/) | 2 | `linux-leds@vger.kernel.org`, Lee Jones, Pavel Machek + `devicetree@vger.kernel.org` | **New mainline driver:** Orient Chip OCP81375 dual-channel I2C torch LED driver (`ocs,ocp81375.yaml` + `leds-ocp81375.c`) with `regmap-i2c`, `led-max-microamp` scaling, and optional HWEN GPIO power gating |

### What stays out-of-tree (not in `upstream/`)

- `titan2-lk-kms` / `titan2-rear-kms`: rely on LK's pre-initialized display pipeline rather than full Linux-owned CCF/DSI/panel bring-up.
- Custom sysfs `sleep` toggles on `titan2-keyboard`, `titan2-trackpad`, `titan2-rmi-i2c`, `titan2-rear-touch`: out-of-tree workaround because R89 has `CONFIG_PM_SLEEP=n`; mainline uses standard `dev_pm_ops` / `input_dev->close()`.
- Device-serial safety guards and stock `new_device` bindings.

---

## Mandatory Pre-Send Checklist

Before mailing any series to LKML:

1. **Verify Developer Certificate of Origin (DCO) headers:**
   All 19 patches carry `Signed-off-by: Nikita Pushkarev <nikita79194106849@gmail.com>` matching the author identity.
2. **Rebase onto the target maintainer's current `-next` tree** (do not send against an old release if surrounding context shifted — `01`, `02`, `06`, `07` already apply verbatim to `v7.4-rc7`; `03` and `04` need `git am -3`):
   - `07-spmi-mtk-pmif-fixes`: `https://git.kernel.org/pub/scm/linux/kernel/git/sboyd/spmi.git` (`spmi-next`)
   - `01-rmi4-fixes`, `06-input-hynitron-cst9217`: `https://git.kernel.org/pub/scm/linux/kernel/git/dtor/input.git` (`next`)
   - `02-cpufreq-mediatek-hw`: `https://git.kernel.org/pub/scm/linux/kernel/git/vireshk/pm.git` (`cpufreq/arm/linux-next`)
   - `03-usb-typec-tcpm`: `https://git.kernel.org/pub/scm/linux/kernel/git/gregkh/usb.git` (`usb-next`)
   - `04-drm-mediatek-dsi`: `https://gitlab.freedesktop.org/drm/misc/kernel.git` (`drm-misc-next`) or `mediatek-drm/next`
   - `05-power-supply-sh366100`: `https://git.kernel.org/pub/scm/linux/kernel/git/sre/linux-power-supply.git` (`for-next`)
   - `08-rtc-mt6685`: `https://git.kernel.org/pub/scm/linux/kernel/git/abelloni/linux.git` (`rtc-next`)
   - `09-leds-ocp81375`: `https://git.kernel.org/pub/scm/linux/kernel/git/lee/leds.git` (`for-leds-next`)
3. **Verify `Fixes:` tags** (already populated from `torvalds/linux` commit history for all 11 bugfix patches in `01`–`04` and `07`).
4. **DT bindings (`05` and `06`)** already passed `dt-doc-validate`, `dt-mk-schema`, `dtc`, and `dt-validate 2026.12` on compiled example DTBs; re-run `make ARCH=arm64 dt_binding_check` after rebasing onto `-next`:
   ```sh
   make ARCH=arm64 dt_binding_check DT_SCHEMA_FILES=sinowealth,sh366100.yaml
   make ARCH=arm64 dt_binding_check DT_SCHEMA_FILES=trivial-touch.yaml
   ```
5. **Re-run local verification:**
   ```sh
   ./upstream/verify-upstream.sh                          # offline mbox/YAML/header audit
   ./upstream/verify-upstream.sh --linux /path/to/linux   # + git apply --check & checkpatch.pl --strict
   ./upstream/verify-upstream.sh --linux /path/to/linux --compile  # + Docker ARM64 W=1 build
   ```

---

## Sending with `git send-email` (or `b4`)

Always do a `--dry-run` first and inspect the exact `To:` / `Cc:` headers.

### Series 01 — RMI4 I2C & F12 fixes
```sh
git send-email --dry-run \
  --to="Dmitry Torokhov <dmitry.torokhov@gmail.com>" \
  --cc="linux-input@vger.kernel.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/01-rmi4-fixes/*.patch
```

### Series 02 — MediaTek cpufreq-hw leak & LUT/MMIO bounds
```sh
git send-email --dry-run \
  --to="Viresh Kumar <viresh.kumar@linaro.org>" \
  --to="Rafael J. Wysocki <rafael@kernel.org>" \
  --cc="linux-pm@vger.kernel.org" \
  --cc="linux-mediatek@lists.infradead.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/02-cpufreq-mediatek-hw/*.patch
```

### Series 03 — USB Type-C TCPM init error propagation
```sh
git send-email --dry-run \
  --to="Badhri Jagan Sridharan <badhri@google.com>" \
  --to="Heikki Krogerus <heikki.krogerus@linux.intel.com>" \
  --to="Greg Kroah-Hartman <gregkh@linuxfoundation.org>" \
  --cc="linux-usb@vger.kernel.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/03-usb-typec-tcpm/*.patch
```

### Series 04 — MediaTek DRM DSI phy_power_on & refcount unwind
```sh
git send-email --dry-run \
  --to="Chun-Kuang Hu <chunkuang.hu@kernel.org>" \
  --to="Philipp Zabel <p.zabel@pengutronix.de>" \
  --cc="AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>" \
  --cc="Matthias Brugger <matthias.bgg@gmail.com>" \
  --cc="dri-devel@lists.freedesktop.org" \
  --cc="linux-mediatek@lists.infradead.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/04-drm-mediatek-dsi/*.patch
```

### Series 05 — SinoWealth SH366100 fuel gauge driver
```sh
git send-email --dry-run \
  --to="Sebastian Reichel <sre@kernel.org>" \
  --to="Rob Herring <robh@kernel.org>" \
  --to="Krzysztof Kozlowski <krzk+dt@kernel.org>" \
  --to="Conor Dooley <conor+dt@kernel.org>" \
  --cc="linux-pm@vger.kernel.org" \
  --cc="devicetree@vger.kernel.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/05-power-supply-sh366100/*.patch
```

### Series 06 — Hynitron CST9217 touchscreen support
```sh
git send-email --dry-run \
  --to="Dmitry Torokhov <dmitry.torokhov@gmail.com>" \
  --to="Rob Herring <robh@kernel.org>" \
  --to="Krzysztof Kozlowski <krzk+dt@kernel.org>" \
  --to="Conor Dooley <conor+dt@kernel.org>" \
  --cc="linux-input@vger.kernel.org" \
  --cc="devicetree@vger.kernel.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/06-input-hynitron-cst9217/*.patch
```

### Series 07 — MediaTek SPMI PMIF RCS IRQ, channel init order & bus cleanup
```sh
git send-email --dry-run \
  --to="Stephen Boyd <sboyd@kernel.org>" \
  --to="AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>" \
  --cc="Matthias Brugger <matthias.bgg@gmail.com>" \
  --cc="Hsin-Hsiung Wang <hsin-hsiung.wang@mediatek.com>" \
  --cc="linux-mediatek@lists.infradead.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/07-spmi-mtk-pmif-fixes/*.patch
```

### Series 08 — MediaTek MT6685 SPMI PMIC RTC driver
```sh
git send-email --dry-run \
  --to="Alexandre Belloni <alexandre.belloni@bootlin.com>" \
  --to="Rob Herring <robh@kernel.org>" \
  --to="Krzysztof Kozlowski <krzk+dt@kernel.org>" \
  --to="Conor Dooley <conor+dt@kernel.org>" \
  --cc="linux-rtc@vger.kernel.org" \
  --cc="linux-mediatek@lists.infradead.org" \
  --cc="devicetree@vger.kernel.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/08-rtc-mt6685/*.patch
```

### Series 09 — Orient Chip OCP81375 I2C torch LED driver
```sh
git send-email --dry-run \
  --to="Lee Jones <lee@kernel.org>" \
  --to="Pavel Machek <pavel@kernel.org>" \
  --to="Rob Herring <robh@kernel.org>" \
  --to="Krzysztof Kozlowski <krzk+dt@kernel.org>" \
  --to="Conor Dooley <conor+dt@kernel.org>" \
  --cc="linux-leds@vger.kernel.org" \
  --cc="devicetree@vger.kernel.org" \
  --cc="linux-kernel@vger.kernel.org" \
  upstream/series/09-leds-ocp81375/*.patch
```
