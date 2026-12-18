# MT6685 hardware RTC on native Linux (R89)

`titan2-mt6685-rtc-dev.ko` registers the Titan 2's MT6685 hardware Real-Time Clock (SPMI SID 9,
RTC base `0x0580`) as a standard Linux RTC device (`/dev/rtc0`) on the running R89 kernel
with no firmware flash.

## How it works

- Shares `cap2->lock` on `/soc/spmi@1cc04000` (`titan2-cap2-vusb-prepowered-ram`), using the
  same PMIF software channel 2 protocol and sticky fault-stop guard as `t2-mt6369-pmif` and
  `titan2-power-key`.
- Strictly limits writes to:
  - `0x0516` (`SCK_TOP_CKPDN_CON0_L_CLR`) bits 4..5 only (RTC `mclk` and `32k` gates),
  - `0x0588..0x0589` (`RTC_BBPU` reload),
  - `0x0592..0x059f` (`RTC_TC_SEC..RTC_TC_YEA`),
  - `0x05c2..0x05c3` (`RTC_WRTGR`).
- Never touches PMIC regulators, DCXO clocks, alarms, or power-off registers.

## Testing and building

```sh
make -C platform-driver/native-rtc test
ansible/bin/titan2-native-build platform-driver/native-rtc \
  ~/.cache/titan2-native/7.2.0-native-t2-vt-no-binder-native-front-r89/titan2-mt6685-rtc-dev.ko
ansible-playbook -i ~/.config/titan2-native/inventory.json ansible/playbooks/native-rtc.yml
```
