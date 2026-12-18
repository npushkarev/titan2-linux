#!/usr/bin/env python3
"""Ports a copy of MediaTek's audio sources from their 6.1 tree to Linux 7.2 for the Titan 2. The first part closes
ASoC API gaps. The second holds what this phone needs: see the comments there."""
import pathlib, re, sys
root = pathlib.Path(sys.argv[1])
def rd(p): return p.read_text(errors='surrogateescape')
def wr(p, s): p.write_text(s, errors='surrogateescape')
files = list(root.glob('sound/soc/mediatek/common/*.[ch]')) + list(root.glob('sound/soc/mediatek/mt6878/*.[ch]')) + list(root.glob('sound/soc/codecs/mt6369*.[ch]'))
for p in files:
    s = o = rd(p)
    s = s.replace('&component->dapm', 'component->dapm')
    s = s.replace('component->dapm.card', 'snd_soc_dapm_to_card(component->dapm)')
    s = s.replace('&rtd->card->dapm', 'snd_soc_card_to_dapm(rtd->card)')
    s = s.replace('dapm->card', 'snd_soc_dapm_to_card(dapm)')
    s = re.sub(r'\.pcm_construct(\s*)=', r'.pcm_new\1=', s)
    s = re.sub(r'\.pcm_destruct(\s*)=', r'.pcm_free\1=', s)
    s = s.replace('SND_SOC_DAIFMT_CBS_CFS', 'SND_SOC_DAIFMT_CBC_CFC').replace('SND_SOC_DAIFMT_CBM_CFM', 'SND_SOC_DAIFMT_CBP_CFP')
    s = s.replace('dai->playback_widget', 'snd_soc_dai_get_widget_playback(dai)').replace('dai->capture_widget', 'snd_soc_dai_get_widget_capture(dai)')
    s = re.sub(r'struct\s+bin_attribute\s*\*\s*(\w+)\s*,', r'const struct bin_attribute *\1,', s)
    s = re.sub(r'static struct bin_attribute \*(\w+)\[\]', r'static const struct bin_attribute *const \1[]', s)
    s = s.replace('MODULE_IMPORT_NS(DMA_BUF)', 'MODULE_IMPORT_NS("DMA_BUF")')
    if s != o: wr(p, s)
# dai links: dpcm_playback / dpcm_capture are gone; a single-direction link says so with *_only
p = root / 'sound/soc/mediatek/mt6878/mt6878-mt6369.c'
s = rd(p)
def link(m):
    b = m.group(0)
    pb = re.search(r'\.dpcm_playback\s*=\s*1\s*,\n', b)
    cp = re.search(r'\.dpcm_capture\s*=\s*1\s*,\n', b)
    b2 = re.sub(r'[ \t]*\.dpcm_(playback|capture)\s*=\s*1\s*,\n', '', b)
    if pb and not cp:
        b2 = b2.rstrip()[:-1].rstrip() + '\n\t\t.playback_only = 1,\n\t}'
    elif cp and not pb:
        b2 = b2.rstrip()[:-1].rstrip() + '\n\t\t.capture_only = 1,\n\t}'
    return b2
s = re.sub(r'\{\s*\n\s*\.name\s*=.*?\n\t\}', link, s, flags=re.S)
s = re.sub(r'[ \t]*\w*(?:\.|->)dpcm_(playback|capture)\s*=\s*\d\s*;\n', '', s)
wr(p, s)
# copy_user -> copy with iov_iter
p = root / 'sound/soc/mediatek/common/mtk-afe-platform-driver.c'
s = rd(p)
s = s.replace('''			  void __user *buf, unsigned long bytes)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	int is_playback''', '''			  struct iov_iter *iter, unsigned long bytes)
{
	void __user *buf = iter_iov_addr(iter);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	int is_playback''')
wr(p, s)
for rel in ('sound/soc/mediatek/common/mtk-afe-platform-driver.h',):
    p = root / rel
    s = rd(p)
    s = re.sub(r'int mtk_afe_pcm_copy_user\(([^;]*?)void __user \*buf,', r'int mtk_afe_pcm_copy_user(\1struct iov_iter *iter,', s, flags=re.S)
    wr(p, s)
p = root / 'sound/soc/mediatek/mt6878/mt6878-afe-pcm.c'
s = rd(p)
s = s.replace('.copy_user = mtk_afe_pcm_copy_user', '.copy = mtk_afe_pcm_copy_user')
s = re.sub(r'static int mt6878_afe_pcm_dev_remove\(struct platform_device \*pdev\)', 'static void mt6878_afe_pcm_dev_remove(struct platform_device *pdev)', s)
wr(p, s)
# spk amp: DSP IPI paths are not part of this set; i2c probe lost its id argument
p = root / 'sound/soc/mediatek/common/mtk-sp-spk-amp.c'
s = rd(p)
s = re.sub(r'int mtk_spk_send_ipi_buf_to_dsp\(.*?EXPORT_SYMBOL\(mtk_spk_recv_ipi_buf_from_dsp\);', '', s, flags=re.S)
s = re.sub(r'static int mtk_spk_i2c_probe\(struct i2c_client \*client,\s*const struct i2c_device_id \*id\)', 'static int mtk_spk_i2c_probe(struct i2c_client *client)', s)
wr(p, s)
# gpio_set_debounce is gone; the same stub port.py uses for of_gpio.h
p = root / 'sound/soc/codecs/mt6369-accdet.c'
s = rd(p)
s = re.sub(r'gpio_set_debounce\(([^,]+),\s*([^;]+)\);', r'gpiod_set_debounce(gpio_to_desc(\1), \2);', s)
wr(p, s)
p = root / 'sound/soc/codecs/mt6369-accdet.c'
s = rd(p)
s = re.sub(r'class_create\(THIS_MODULE,\s*', 'class_create(', s)
s = re.sub(r'static int mt6369_accdet_remove\(struct platform_device \*pdev\)(\s*)\{(.*?)return 0;\s*\}', r'static void mt6369_accdet_remove(struct platform_device *pdev)\1{\2}', s, flags=re.S)
wr(p, s)
p = root / 'sound/soc/mediatek/mt6878/mt6878-afe-pcm.c'
s = rd(p)
s = re.sub(r'(static void mt6878_afe_pcm_dev_remove\(struct platform_device \*pdev\)\s*\{.*?)return 0;\s*\}', r'\1}', s, count=1, flags=re.S)
wr(p, s)
p = root / 'sound/soc/mediatek/common/mtk-sp-spk-amp.c'
s = rd(p)
s = s.replace('static int mtk_spk_i2c_probe(struct i2c_client *client)\n{', 'static int mtk_spk_i2c_probe(struct i2c_client *client)\n{\n\tconst struct i2c_device_id *id = i2c_client_get_device_id(client);')
wr(p, s)


def sub(rel, pattern, replacement, count=0, flags=0):
    p = root / rel
    s = rd(p)
    new, n = re.subn(pattern, replacement, s, count=count, flags=flags)
    if not n:
        raise SystemExit('no match in %s: %s' % (rel, pattern))
    wr(p, new)


AFE = 'sound/soc/mediatek/mt6878/mt6878-afe-pcm.c'
MACHINE = 'sound/soc/mediatek/mt6878/mt6878-mt6369.c'
PCM = 'sound/soc/mediatek/mt6878/mt6878-dai-pcm.c'
PLATFORM = 'sound/soc/mediatek/common/mtk-afe-platform-driver.c'

# R89's power domain provider leaves the audio slot empty, so a driver bound to this device would wait forever. The same
# answer as the modem's: a domain of our own, added before the driver registers.
sub(AFE, r'module_platform_driver\(mt6878_afe_pcm_driver\);', """int t2_aud_power_attach(void);
void t2_aud_power_detach(void);

static int __init t2_afe_init(void)
{
	int ret = t2_aud_power_attach();

	if (ret)
		return ret;
	ret = platform_driver_register(&mt6878_afe_pcm_driver);
	if (ret)
		t2_aud_power_detach();
	return ret;
}

static void __exit t2_afe_exit(void)
{
	platform_driver_unregister(&mt6878_afe_pcm_driver);
	t2_aud_power_detach();
}

module_init(t2_afe_init);
module_exit(t2_afe_exit);""")

# The source differs from what ships on this phone: stock's module writes the rate into CON1. Read from its
# mtk_dai_pcm_hw_params, at 0x18310 in snd-soc-mt6878-afe.ko.
sub(PCM, r'pcm_con1 \|= SLAVE << PCM1_1X_EN_DOMAIN_SFT;\s*pcm_con1 \|= PCM1_SLAVE_1x_EN << PCM1_1X_EN_MODE_SFT;',
    """switch (rate) {
		case 48000:
			pcm_con1 = 0x280000;
			break;
		case 32000:
			pcm_con1 = 0x200000;
			break;
		case 16000:
			pcm_con1 = 0x100000;
			break;
		default:
			pcm_con1 = 0;
			break;
		}""")

# A hostless link has no memif, and its CPU DAI id is past the end of that array.
sub(PLATFORM, r'(snd_pcm_uframes_t mtk_afe_pcm_pointer\(.*?struct mtk_base_afe \*afe = snd_soc_component_get_drvdata\(component\);\n)',
    r"""\1	if (asoc_rtd_to_cpu(rtd, 0)->id >= afe->memif_size)
		return 0;
""", count=1, flags=re.S)

# The codec's parent is t2-mt6369-pmif. Nothing provides its AUXADC channel or efuse, and it does not need them: both
# serve only the headphone DC trim, marked as done here. The earpiece starts at -10 dB, not at the +8 dB of index 0.
CODEC = 'sound/soc/codecs/mt6369.c'
sub(CODEC, r'/\* get auxadc channel \*/.*?(\tif \(!bypass_vant18\) \{)',
    r'''priv->hpofs_cal_auxadc = ERR_PTR(-ENODEV);
	priv->hp_efuse = NULL;

\1''', count=1, flags=re.S)
sub(CODEC, r'(priv->dev = &pdev->dev;\n)', r'''\1	priv->dc_trim.calibrated = true;
	priv->ana_gain[AUDIO_ANALOG_VOLUME_HSOUTL] = DL_GAIN_N_10DB;
''', count=1)

# The speaker amp. Its codec, amp/t2-fs19.c, reports this type once it is registered, and only then does
# mtk_spk_update_info() rename the I2SOUT4 and I2SIN4 links to what the machine driver looks for in the device tree. A
# failed amp leaves them on their dummy codec, and the earpiece does not notice. The name is stock's, from its machine
# module.
sub('sound/soc/mediatek/common/mtk-sp-spk-amp.h', r'(\tMTK_SPK_MEDIATEK_RT5512,\n)', r'\1\tMTK_SPK_FSM_FS19XX,\n',
    count=1)
sub(MACHINE, r'(MTK_SPK_GOODIX_TFA98XX_STR)\};', r'\1,\n\t\t\t\t\t\t  "MTK_SPK_FSM_FS19XX"};', count=1)

# I2S to the amp runs from APLL2, and nothing in this kernel provides it: the driver's clocks are NULL, so its calls for
# them do nothing, unlike the writes it makes to its own block. The register work is in amp/t2_aud_apll2.c. A return
# from mt6878_apll2_enable() is ignored by its caller, so a refused clock means a stream that does not move, not a hang.
AFE_CLK = 'sound/soc/mediatek/mt6878/mt6878-afe-clk.c'
sub(AFE_CLK, r'(static DEFINE_MUTEX\(mutex_request_dram\);\n)', r'''\1
int t2_apll2_on(struct regmap *top, struct regmap *apmixed);
void t2_apll2_off(struct regmap *top, struct regmap *apmixed);
void t2_mck_on(struct regmap *top);
void t2_mck_off(struct regmap *top);
''', count=1)
sub(AFE_CLK, r'(int mt6878_apll2_enable\(struct mtk_base_afe \*afe\)\n\{\n\tstruct mt6878_afe_private \*afe_priv = afe->platform_priv;\n\tint ret;\n)',
    r'''\1
	ret = t2_apll2_on(afe_priv->topckgen, afe_priv->apmixed);
	if (ret)
		return ret;
''', count=1)
sub(AFE_CLK, r'(void mt6878_apll2_disable\(struct mtk_base_afe \*afe\)\n\{.*?apll2_mux_setting\(afe, false\);\n)',
    r'\1\tt2_apll2_off(afe_priv->topckgen, afe_priv->apmixed);\n', count=1, flags=re.S)
sub(AFE_CLK, r'(\t/\* select apll \*/\n)', r'''	if (mck_id == MT6878_I2SIN1_MCK && apll == MT6878_APLL2)
		t2_mck_on(afe_priv->topckgen);

\1''', count=1)
sub(AFE_CLK, r'(\tif \(m_sel_id >= 0\)\n\t\tclk_disable_unprepare\(afe_priv->clk\[m_sel_id\]\);\n)', r'''\1	if (mck_id == MT6878_I2SIN1_MCK)
		t2_mck_off(afe_priv->topckgen);
''', count=1)

# Stock's module has no trigger in these ops: only the DAPM supply turns the I2S blocks on and off. With this source's
# trigger BCK stops at the stream's stop, before the amp gets its mute, and the amp then waits for its off state with no
# clock, which stock never asks of it.
sub('sound/soc/mediatek/mt6878/mt6878-dai-i2s.c', r'(\.set_sysclk = mtk_dai_i2s_set_sysclk,\n)\t\.trigger = mtk_dai_etdm_trigger,\n',
    r'\1', count=1)
