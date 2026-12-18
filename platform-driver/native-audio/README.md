# Sound on native Linux

Sound on the Titan 2 runs on the R89 kernel with no flash and no Android: ALSA and ASoC are modules built from the
kernel's own sources, and MediaTek's drivers for the MT6878 audio block and the MT6369 codec are ported from their 6.1
tree. No audio DSP or SCP runs. The earpiece and the main microphone work at the level of the hardware. A phone call has
its sound route. The speaker amp has a driver, `snd-soc-t2-fs19`, and calls can use the loudspeaker. A person has not yet
confirmed hearing it.

## What runs

- `kernel/` builds twelve modules. `build.sh` copies the SDK's `sound/` and the vendor drivers into one tree with one
  overlay header, because this kernel has no module versioning and a struct mismatch between modules would go unnoticed.
  `port.py` makes the API edits and the phone's changes, each with its reason.
- `t2_aud_power.c` adds an empty power domain to the audio block before its driver binds, because R89's provider has no
  audio slot. LK leaves the block powered and clocked. The code checks that and stops if a boot ever differs, because a
  read of a block with its power or clock off can hang the bus.
- `t2-mt6369-pmif.c` is the codec's register path: PMIF software channel 2 under the kernel controller's own lock, the
  one `titan2-power-key` also takes. Writes are limited to the codec's registers and pads on the MT6369, and to the audio
  clock register on the MT6685, because these PMICs also carry system rails. A failure after a request has gone out stops
  all further access until the module is reloaded. The vibration motor's switch lives here too, as the LED class device
  `vibrator` that Lomiri's haptics service looks for, with a hard limit of 10 seconds per pulse.
- `owner/titan2-modem-audio` follows the calls from `titan2-modem-phone`. While a call can carry sound it sets the mixer
  route, opens the `Hostless_Speech` streams that keep that route powered and tells the modem to start speech. It is a
  separate program so that a fault here cannot stop anyone dialling. It also keeps reading `/dev/ccci_aud`, which shares
  a queue with system messages.

## What it took

- The modem accepts speech with `opendsp=0` and no parameter blob, and uses its own defaults. Stock runs enhancement on
  the SCP instead, which does not run here. Measured: acknowledgements in 70 ms and 10 ms, and a far-end voice captured
  from `PCM_1_CAP_CH1` into memory, with the pauses of speech in it, on a call to the operator's free help line.
- Linux 7.2 refuses to open a front end with no connected back end, with `EINVAL` and only one message per boot, so the
  mixer route goes first. Stock's front end `Playback_1` is memif `DL0`, not `DL1`.
- A second probe in one boot hung the phone and it rebooted by itself: the driver's own suspend writes `AUDIO_TOP_CON4 =
  0x3fff`, and its probe reads the whole block. `t2_aud_power.c` now opens those gates first, but `audio-load` still
  loads only once per boot, and unloading has not been made safe.
- The source tree differs from what ships on this phone. `AFE_PCM1_INTF_CON1` takes stock's values, read from stock's
  module.
- `CONFIG_MT6685_AUDCLK` must stay defined for the codec, or its calls for the 26 MHz clock compile away silently.

## The speaker amp

`kernel/amp/` holds the driver for the amp at I2C6 `0x34` and `amp-test`, which tries the speaker by hand. Measured on the
phone, step by step:

- Step 4: the I2S clocks and pads are right.
- Step 5: the speaker's resistance reads 6838 mOhm.
- Step 6: chip status `0x0042`, and a 1 kHz tone played to the speaker was seen by the phone's own microphone.
- Step 7: on a call on the speaker route the far end's voice reached the amp. Status `66`, `refused` 0.

No person has confirmed hearing it. Volume steps measure 0.094 dB. `audio-load` loads the module with `amp_enable=1
start_volume=896 max_volume=896`.

New and not yet tried on the phone: the speaker button in a call and the switch of route in the middle of one
(`SetSpeaker` in `titan2-modem-phone`, the follow in `titan2-modem-audio`); the media route that `titan2-modem-audio`
sets at start and after every call; the PipeWire sink `titan2_speaker`, with WirePlumber's device monitors off; and the
ringtone and message sound of `titan2-phone`. The sink needs `wireplumber` and `pulseaudio-utils` from apt.

## Building and installing

```sh
platform-driver/native-audio/kernel/build.sh platform-driver/.cache/vendor-sources/device-modules ~/.cache/titan2-native/audio
ansible/bin/titan2-native-apt --inventory INVENTORY ansible/playbooks/native-apt.yml -e '{"native_apt_install": ["alsa-utils"]}'
ansible-playbook -i INVENTORY ansible/playbooks/native-audio.yml
```

`build.sh` prints the archive's hash, which goes in the role's `native_audio_modules_sha256`.

## Measured and not done

Measured on the phone: MT6369 id `0x69`, MTKAIF calibration chose phase 3 on both lines, no refused PMIC writes and no
power key errors. A 1 kHz tone played to the earpiece showed in the main microphone's recording at 1002 Hz, which
proves both directions through the codec with no one at the phone.

Not done: the second microphone, headsets, the speech parameter blob and Bluetooth audio. The bridge to PipeWire for media
is written but has not run on the phone. The call gains are first guesses.
