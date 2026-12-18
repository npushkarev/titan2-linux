# Unihertz Titan 2 · Native Linux 7.2 (Ubuntu 24.04 ARM64)

[English](README.md) | **Русский**

Нативный **Linux 7.2** (`7.2.0-native-t2-vt-no-binder-native-front-r91`, с сохранённым рядом R89) с основной **Ubuntu 24.04.5 LTS ARM64** на **Unihertz Titan 2** (`MediaTek MT6878` / Dimensity 7300), графикой на **Mali-G615** (Panthor + Mesa 26.3), **нативным ядерным `cpufreq` (`schedutil`), `hwmon` и `thermal_zone`**, оболочкой **Lomiri / Weston**, **двумя экранами** (передний 1440×1440 + задний OLED CO5300 410×502) и сенсорной двойной загрузкой со стоковым Android (слот B) через [`native-boot-menu`](platform-driver/native-boot-menu/README.md) — **без Halium и Android-прослоек** в Linux-сессии.

Вся настройка, сборка модулей и развёртывание ведутся через **Ansible**; драйверы подсистем, демоны и host-тесты находятся в `platform-driver/`.

- Карта архитектуры, разделов и слоёв: [`docs/architecture.md`](docs/architecture.md)
- Разработка и настройка Linux-хоста: [`platform-driver/NATIVE-DEVELOPMENT.md`](platform-driver/NATIVE-DEVELOPMENT.md), [`platform-driver/LINUX-HOST.md`](platform-driver/LINUX-HOST.md)
- Безопасность и границы NVRAM: [`SECURITY.md`](SECURITY.md) · Правила контрибуции: [`CONTRIBUTING.md`](CONTRIBUTING.md)
- Подготовленные патчи для mainline-ядра Linux (9 серий, 19 патчей с `Fixes:`-тегами, проверены `checkpatch --strict`, `dt-validate` и ARM64 `W=1`): [`upstream/README.md`](upstream/README.md)

---

## Состояние железа и системы (ядро R91 · 18 декабря 2026)

Слова используются строго: **подтверждено** — проверено глазами/руками владельца на реальном телефоне; **измерено** — программно считано на живом Titan 2 (`MT6878`). Скриншот фреймбуфера не считается подтверждением картинки на command-mode панелях.

| Подсистема | Реализация | Статус |
| --- | --- | --- |
| **Загрузчик и dual-boot** | [`native-boot-menu`](platform-driver/native-boot-menu/README.md): сенсорное меню `LINUX` (3 с) / `ANDROID` / `RECOVERY` + `fast_early.py` с тем же ABI R89 | **Измерено:** старт до `systemd` `11,45 с` (было `68,10 с`), `early.py` `0,31 с` (было `44,57 с`), 78 прочих разделов `RO=1`, 14/14 сервисов на холодной загрузке |
| **Передний экран и питание экрана** | [`native-lk-display`](platform-driver/native-lk-display/README.md) (`titan2-lk-kms`, 1440×1440, command mode, конвейер LK + аппаратное GICv3 IRQ `DSI0` `FRAME_DONE`/`CMD_DONE`) + [`screen-powerd`](platform-driver/native-screen-power/README.md): автояркость по SCP ALS, умная подсветка клавиатуры, гашение у уха при звонке, программируемая боковая кнопка `gpio_key-func`, автоматический сон контроллеров ввода при выключении экрана (без блокировки заднего тача) | **Экран и сон/пробуждение ввода подтверждены владельцем (18.12.2026);** `titan2-dsi0` GICv3 IRQ (`1:1` с кадрами, `timeouts=0`), автояркость (`3978 lux → 237/255`), возврат SCP в сон, сон ввода (`front-touch`/`trackpad`/`keyboard` → `sleep=1`, `rear-touch` `inhibited=0`) и ASan+UBSan D-Bus тесты (5/5) **измерены** |
| **GPU Mali-G615** | [`native-gpu`](platform-driver/native-gpu/README.md): Panthor + `/opt/mesa-26.3` + runtime-отключение MFG через GPUEB (250 мс автосон) + реальные частоты OPP в DRM `fdinfo` (`fast_rate` / `panthor_devfreq_get_freq()`) | **Подтверждено (быстро);** автосон/пробуждение (`0` ошибок) и R89-сборка с devfreq/OPP-проверками **измерены** |
| **Ввод и кнопки** | [`native-keyboard-dev`](platform-driver/native-keyboard-dev/README.md): передний touch (`13-0067`, RMI4 F01 Sensor Sleep, автозамена initramfs-модуля в `bringup`), QWERTY-клавиатура (`14-0058`, AW9523B `sleep`), трекпад на клавишах (`17-0020`, RMI4 F01 Sensor Sleep), боковые кнопки, питание/громкость, `titan2-touch-rail` на общем PMIF/SPMI `cap2->lock` с `titan2-power-key` | **Печать, тач, кнопки и сон/пробуждение при выключении экрана подтверждены владельцем (18.12.2026);** циклы `sleep` `0↔1` на всех трёх контроллерах и параллельный SPMI lock (`65 272` опроса, `0` ошибок) **измерены** |
| **Задний OLED и задний тач** | [`native-rear-display`](platform-driver/native-rear-display/README.md) (`titan2-rear-kms`, CO5300 410×502 + аппаратное GICv3 IRQ `DSI1` `FRAME_DONE`/`CMD_DONE`, `dark_frame_ms=100`, 4-страничный `titan2-rear-ui` с живой температурой CPU LVTS, автопробуждением на звонки/SMS/зарядку/разряд, ночным DND `23:00–07:00`, VBUS Вт + ALS + ресурс батареи) + [`native-rear-touch`](platform-driver/native-rear-touch/README.md) (`CST92xx` `17-005a` `/dev/input/event6`, `sleep` sysfs + ночной сон) | **Картинка на заднем OLED и задний тач CST92xx подтверждены владельцем (18.12.2026);** `titan2-dsi1` GICv3 361 IRQ (`timeouts=0`), `dark_frame_ms=100`, пробуждения `titan2-rear-ui` в темноте `0,70 → 0,20/с` (−71%), CST92xx `sleep` `0↔1` и тесты ночного DND/событий (13/13) **измерены** |
| **Связь (модем)** | [`native-modem`](platform-driver/native-modem/README.md): NVRAM только на чтение, автопоиск слота SIM (`CFUN=4 → ESIMMAP → CFUN=1`), адаптивный `titan2-modem-ofono` (`60 с` в темноте / `10 с` при активном экране + D-Bus wake), событийный `titan2-modem-audio` (`NameOwnerChanged`, watchdog `60 с`), таймеры по требованию в `titan2-modem-phone` и `titan2-phone --session`, `Event.wait` в `titan2-modem-data`, звонки, SMS, данные (`ccmni1`/`ccmni2`) | **Звонки и входящие SMS подтверждены;** холодная загрузка (`SIM=ready`), пробуждения `titan2-phone --session` снижены `0,80 → 0,05/с` (−94%), `modem-audio`/`modem-phone` `~0,0–0,15/с`, переключение опроса oFono `60 с / 10 с` **измерены** |
| **Аппаратные датчики (SCP)** | [`native-sensors`](platform-driver/native-sensors/README.md): RISC-V `scp_a` через ATF SMC + `MBOX1` SensorHub v2.0 → 9 IIO-устройств (`accel`, `gyro`, `magn`, `als`, `proximity`, `gravity`, `linear-accel`, `rotvec`, `step-counter`), встроенные потоковые `kfifo` IIO-буферы (`INDIO_BUFFER_SOFTWARE`), настраиваемая `sampling_frequency` (5–100 Гц) + `iio-sensor-proxy` | **Измерено (live и холодная загрузка):** 20 датчиков SCP, живые показания всех 9 IIO (`gravity` `9,81 м/с²`, единичный кватернион `rotvec`), бинарный поток 50 Гц по `/dev/iio:device0` (`4` кадра за `60,0 мс`), автосон через 5 с простоя, `checkpatch` 0/0 |
| **Зарядка, USB-C и gauge** | [`native-charger`](platform-driver/native-charger/README.md) (ядерный драйвер `titan2-mt6375-charger-dev`: `power_supply` + ADC + EINT 15 IRQ + лёгкий `titan2-chargerd` для TCPC/PD/гарнитуры) + [`native-typec`](platform-driver/native-typec/README.md) (`titan2-typec`) + `titan2-gauge-dev` (SH366100, `ktime_get_boottime`, `devm_mutex_init`): MT6375, TCPC/PD Sink до 9 В / 2 А, SC8541, авто-переключение ET7480 + ALSA наушников, полная телеметрия UPower (`Wh`, ресурс, циклы) | **Измерено:** `/sys/class/power_supply/titan2-charger` работает (`ONLINE=1`, `VBUS 5,09 В / 288 мА`, `2600 мА / 4450 мВ`, `mt-eint 15` IRQ без шторма), UPower `19,76 Wh` / `22,35 Wh` (`89,8%`, `26` циклов), C+Python тесты (`checkpatch` 0/0); PD-блок 9 В и аналоговая Type-C гарнитура ждут физической проверки |
| **Частоты CPU и тепло** | [`native-thermal`](platform-driver/native-thermal/kernel/titan2-thermal.c) (ядерный драйвер `titan2-thermal-dev`: нативный `cpufreq` `titan2-mcupm` со `schedutil` на `policy0` A55 `450–2000 МГц` и `policy4` A78 `400–2500 МГц`, `hwmon` `titan2_lvts` 19 датчиков + `titan2_soc`, `thermal_zone` `titan2-soc` `step_wise` + `titan2-thermald`, задающий потолки `scaling_max_freq` **без `/dev/mem`**) + приложение `titan2-power` | **Измерено на живом R91:** `schedutil` динамически масштабирует A78 `400 ↔ 2500 МГц` (`>4100` переключений за 60 с), 4 устройства `hwmon` (`titan2_lvts` 19 каналов, `titan2_soc`, `battery`, `titan2_charger`), 3 зоны `thermal_zone` (`titan2-soc`, `titan2-charger`, `consys`), 0 дескрипторов `/dev/mem` у `titan2-thermald`, `checkpatch` 0/0; UI `titan2-power` ждёт визуальной проверки |
| **Аппаратные часы RTC** | [`native-rtc`](platform-driver/native-rtc/README.md): `titan2-mt6685-rtc-dev` (MT6685 SPMI SID 9, `/dev/rtc0` время + аппаратный будильник `/sys/class/rtc/rtc0/wakealarm` с сохранением старших NVMEM-битов) | **Измерено (live и холодная загрузка):** `HWCID=0x8530`, `hwclock` идёт и синхронизируется (`drift=0`), подключён к `alarmtimer`, сработал `+3 с` `wakealarm` (`refused=0`, `checkpatch` 0/0) |
| **Wi-Fi и Bluetooth** | [`native-connectivity`](platform-driver/native-connectivity/README.md) (событийный `wifi-ssh` на `ip -4 -o monitor addr`, `titan2-bt-bridge` с `write_all` и чистым закрытием fd) + [`native-bt-profiles`](platform-driver/native-bt-profiles/README.md) (`rfcomm.ko` с TTY + `bnep.ko`) | **Wi-Fi подтверждён;** `wifi-ssh` `0,0–0,05/с` (без циклов перезапуска), Bluetooth HCI (`0,05/с`) и RFCOMM/BNEP (`0` ошибок RFCOMM в `bluetoothd`) **измерены** |
| **Звук (PipeWire)** | [`native-audio`](platform-driver/native-audio/README.md): динамик `titan2_speaker` (70%), микрофон `titan2_mic` (`hw:0,15`), `libspa-0.2-bluetooth` (A2DP/HFP) | **Измерено:** акустический loopback 1 кГц `>200× SNR`, `0` ошибок `Capture_3` на старте; разговор/BT-гарнитура ждут проверки человеком |
| **ИК, NFC, фонарик, вибро** | [`native-pwm`](platform-driver/native-pwm/README.md) (CLI `ir` + универсальный ИК-пульт `titan2-ir` для Lomiri: 8 марок ТВ, кондиционеры Coolix/Midea и Gree, защита от MMIO UAF), [`native-nfc`](platform-driver/native-nfc/README.md) (ядерный драйвер `titan2-st21nfc-dev` `/dev/st21nfc` + rising-edge IRQ `mt-eint 2` + `titan2-nfc` / `titan2-nfc-app`), [`native-torch`](platform-driver/native-torch/titan2-ocp81375-torch.c) (ядерный LED-драйвер `titan2-ocp81375-torch-dev` `/sys/class/leds/titan2:torch` + автоотключение 600 с), MT6369 VIBR (`hfd-service`) | **Измерено** (`1 of 1 wave sent` по всем 10 ИК-протоколам, чистая загрузка QML, NCI 2.0 `fw 13.04.98.81` через ядерный `/dev/st21nfc` + IRQ `mt-eint 2` и VEN=0 после выхода, live-smoke `/sys/class/leds/titan2:torch`, `checkpatch` 0/0); физическая проверка на ТВ/кондиционере и NFC-метках ждёт пользователя |
| **ОС, контейнеры и USB-хост** | Ubuntu 24.04.5 LTS ARM64 (`systemd 255`, `OpenSSH 9.6`, `Python 3.12`), [`native-docker`](platform-driver/native-docker/README.md), `titan2-status` (температура/частоты LVTS, состояния сна `Input:`, ядерные зарядка/NFC/фонарик), USB ECM и Wi-Fi SSH, фикс ModemManager для Linux-хоста ([`linux-host-setup.sh`](platform-driver/linux-host-setup.sh)) | **Измерено:** `0` упавших юнитов systemd (16/16 активны), `dpkg --audit` пуст, `0` ошибок/предупреждений `checkpatch.pl --strict` во всех 33 активных нативных драйверах ядра, стабильный USB SSH на Linux-хосте с `77-titan2-usb-no-mm.rules` |

**Не работает / требует закрытых стеков или дальнейших работ по ядру:** глубокий сон (`PM_SLEEP`, реальные PSCI idle-состояния с владением доменами питания), камеры (IOMMU + ISP), GPS, отпечаток пальца (`FocalTech` + TEE), FM-радио (на устройстве нет прошивки `mt6635_fm_*` и разъёма 3,5 мм), USB host/OTG (`CONFIG_USB=n`; `CONFIG_USB_ROLE_SWITCH=y` и `typec.ko` уже включены в R91), эмуляция карт NFC, быстрая зарядка 2:1 (помпа `SC8541`), масштабирование частот DRAM (`DVFSRC`), полностью Linux-owned цепочка дисплея без LK.

---

## Активные нативные драйверы и демоны (`platform-driver/`)

Все рабочие компоненты нативного Linux 7.2 (R91/R89) собраны в `platform-driver/`:

| Подсистема | Каталоги | Назначение |
| --- | --- | --- |
| Загрузка и dual-boot | [`platform-driver/native-boot-menu`](platform-driver/native-boot-menu/README.md) | Сенсорное меню, `fast_early.py`, `t2init` (возврат в слот A), сборка `boot_a` |
| Передний экран и питание | [`platform-driver/native-lk-display`](platform-driver/native-lk-display/README.md), [`platform-driver/native-screen-power`](platform-driver/native-screen-power/README.md) | `titan2-lk-kms` + `screen-powerd` (ALS, proximity, подсветка, сон ввода) |
| Задний экран и тач | [`platform-driver/native-rear-display`](platform-driver/native-rear-display/README.md), [`platform-driver/native-rear-touch`](platform-driver/native-rear-touch/README.md) | `titan2-rear-kms` (CO5300 OLED), `titan2-rear-ui`, `titan2-rear-touch-dev` (CST92xx) |
| GPU | [`platform-driver/native-gpu`](platform-driver/native-gpu/README.md) | `titan2-panthor` + `titan2-gpueb` (runtime PM и реальные частоты OPP) |
| Ввод и кнопки | [`platform-driver/native-keyboard-dev`](platform-driver/native-keyboard-dev/README.md) | Клавиатура AW9523B, передний тач и трекпад RMI4, `titan2-touch-rail`, fuel gauge, кнопки |
| Сенсоры и RTC | [`platform-driver/native-sensors`](platform-driver/native-sensors/README.md), [`platform-driver/native-rtc`](platform-driver/native-rtc/README.md) | `titan2-scp-sensors-dev` (RISC-V SCP IIO) + `titan2-mt6685-rtc-dev` (SPMI RTC) |
| Питание и тепло | [`platform-driver/native-thermal`](platform-driver/native-thermal/titan2-thermald.c), [`platform-driver/native-charger`](platform-driver/native-charger/README.md), [`platform-driver/native-typec`](platform-driver/native-typec/README.md) | `titan2-thermald`, `titan2-chargerd` (MT6375/SC8541), `titan2-typec` (TCPC/PD Sink/ET7480) |
| Модем и звук | [`platform-driver/native-modem`](platform-driver/native-modem/README.md), [`platform-driver/native-audio`](platform-driver/native-audio/README.md) | `titan2-modem`, `titan2-modem-ofono`, звонки/SMS/данные, PipeWire |
| Сеть и Bluetooth | [`platform-driver/native-connectivity`](platform-driver/native-connectivity/README.md), [`platform-driver/native-bt-profiles`](platform-driver/native-bt-profiles/README.md) | Мост Wi-Fi/BT + модули `rfcomm.ko` и `bnep.ko` под R89 |
| Периферия и контейнеры | [`platform-driver/native-pwm`](platform-driver/native-pwm/README.md), [`platform-driver/native-nfc`](platform-driver/native-nfc/README.md), [`platform-driver/native-torch`](platform-driver/native-torch/titan2-ocp81375-torch.c), [`platform-driver/native-docker`](platform-driver/native-docker/README.md) | ИК-передатчик и подсветка клавиш, ядерный драйвер ST21NFC, LED-фонарик OCP81375, Docker |

---

## Быстрый старт и настройка (Ansible)

Требуются Linux или macOS хост, Git, Python 3, Ansible Core 2.21+, Docker (для сборки out-of-tree модулей ядра под точную конфигурацию R89), `device-tree-compiler` (`dtc` для полного `make validate`) и `fastboot` (только для отдельной прошивки `boot_a`).

```sh
# 1. Локальный аудит, C (ASan+UBSan) и Python тесты, проверка upstream-серий и синтаксиса Ansible:
make validate

# 2. Настройка USB-сети на Linux-хосте (исключает перехват ModemManager):
#    См. platform-driver/LINUX-HOST.md и platform-driver/linux-host-setup.sh

# 3. Подключение к телефону в нативном Linux (генерирует локальный inventory вне Git):
./ansible/bin/titan2-native-inventory

# 4. Примеры плейбуков для нативного Linux R89:
make native-power          # «Питание и железо», titan2-chargerd, titan2-typec, фонарик, гарнитура
make native-sensors        # MT6878 SCP SensorHub → 9 IIO-устройств + kfifo + iio-sensor-proxy
make native-rtc            # Аппаратные часы MT6685 (/dev/rtc0)
make native-rear           # Задний OLED CO5300 + задний тач CST92xx + titan2-rear-ui
make native-audio          # PipeWire (динамик, микрофон, Bluetooth SPA)
make native-bt-profiles    # Модули Bluetooth RFCOMM (с TTY) и BNEP
make native-gpu            # Mali-G615 Panthor + GPUEB runtime idle power-off
make native-pwm            # Подсветка клавиатуры, ИК-передатчик и приложение «ИК-пульт»
make native-nfc            # ST21NFC NCI 2.0 и приложение «NFC-сканер»
make native-apt-upgrade    # Безопасное обновление пакетов Ubuntu (без трогания ядра/initramfs)
make native-maintenance    # Очистка /var/tmp, правка PAM, очистка ярлыков Lomiri
```

### Адаптация под любой Unihertz Titan 2

Все плейбуки Ansible и out-of-tree драйверы проверяют префикс серийника Unihertz Titan 2 (`TITAN2*`), чтобы не затронуть постороннее устройство. При желании можно закрепить конкретный серийник через переменную окружения `TITAN2_DEVICE_SERIAL=<ваш-серийник>` (для скриптов) или параметр модуля `expected_serial=<ваш-серийник>`:

1. Настройте SSH-ключи и локальный inventory (`~/.config/titan2-native/inventory.json`, генерируется через `./ansible/bin/titan2-native-inventory`, либо локальный inventory на базе [`ansible/inventory/example.yml`](ansible/inventory/example.yml)).
2. Модули ядра собирайте под точную конфигурацию запущенного ядра (`ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-`, [`ansible/bin/titan2-native-build`](ansible/bin/titan2-native-build), [`platform-driver/LINUX-HOST.md`](platform-driver/LINUX-HOST.md)): готовые драйверы (включая GPU) привязаны к 52-bit VA/PA раскладке.
3. Прошивка `boot_a` — отдельная ручная операция: всегда сначала снимайте полный readback разделов (`ansible/playbooks/native-readback-boot-partitions.yml`) и храните резервную копию рабочего образа в локальном `platform-driver/.cache`.

---

## Границы безопасности, проверка и лицензия

- **Защита данных и модема:** ничего не пишет в разделы NVRAM модема (`nvdata`, `nvcfg`, `protect1`, `protect2`, `persist` — `RO=1`); Linux никогда не монтирует Android `userdata`; IMEI, IMSI, ICCID, EID, номера телефонов, тексты SMS, ключи и пароли не попадают в логи и Git. Подробнее в [`SECURITY.md`](SECURITY.md).
- **Локальные артефакты вне Git:** прошивки, полные бэкапы разделов, кэши сборок и локальный inventory хранятся в `platform-driver/.cache` и `~/.config/titan2-native/` и исключены в [`.gitignore`](.gitignore).
- **Проверка и CI:** [`tests/repo-audit.py`](tests/repo-audit.py), [`.github/workflows/validate.yml`](.github/workflows/validate.yml) и `make validate`. Локальная проверка, удалённый Git/CI и физическая приёмка на телефоне всегда отчитываются раздельно.
- **Лицензия:** код распространяется по лицензии **GPL-2.0-only** — см. [`LICENSE`](LICENSE).
