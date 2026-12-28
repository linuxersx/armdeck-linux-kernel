// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal MT6785 speaker card: AFE DL1 FE -> I2S3 BE -> two AW883xx
 * smart PAs on I2C6 (0x34/0x35).
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <linux/pm_runtime.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/pinctrl/consumer.h>
#include <sound/soc.h>
#include <sound/soc-card.h>
#include <sound/soc-dai.h>
#include <sound/control.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/tlv.h>
#include "../common/mtk-base-afe.h"
#include "../../codecs/mt6359.h"
#include "../mt8183/mt8183-afe-common.h"
#include "../mt8183/mt8183-afe-clk.h"
#include "../mt8183/mt8183-reg.h"

SND_SOC_DAILINK_DEFS(playback1,
	DAILINK_COMP_ARRAY(COMP_CPU("DL1")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_PLATFORM("11210000.clock-controller:audio-controller")));

SND_SOC_DAILINK_DEFS(speaker,
	DAILINK_COMP_ARRAY(COMP_CPU("I2S3")),
	DAILINK_COMP_ARRAY(COMP_CODEC("aw88166.0-0034", "aw88166-aif"),
			   COMP_CODEC("aw88166.0-0035", "aw88166-aif")),
	DAILINK_COMP_ARRAY(COMP_PLATFORM("11210000.clock-controller:audio-controller")));

SND_SOC_DAILINK_DEFS(capture1,
	DAILINK_COMP_ARRAY(COMP_CPU("UL1")),
	DAILINK_COMP_ARRAY(COMP_DUMMY()),
	DAILINK_COMP_ARRAY(COMP_PLATFORM("11210000.clock-controller:audio-controller")));

SND_SOC_DAILINK_DEFS(mt6359_codec,
	DAILINK_COMP_ARRAY(COMP_CPU("ADDA")),
	DAILINK_COMP_ARRAY(COMP_CODEC("mt6359-sound", "mt6359-snd-codec-aif1")),
	DAILINK_COMP_ARRAY(COMP_PLATFORM("11210000.clock-controller:audio-controller")));

static struct gpio_desc *mt6785_spk_en_gpio;
static struct gpio_desc *mt6785_spk2_en_gpio;


static unsigned int spk_mode = 1;
module_param(spk_mode, uint, 0644);
MODULE_PARM_DESC(spk_mode, "0=keep high, 1=stock pulse, 2=keep low");

static unsigned int full_power = 1;
module_param(full_power, uint, 0644);

static unsigned int afe_pad_top = 0x39;
module_param(afe_pad_top, uint, 0644);

static unsigned int hp_enable;
module_param(hp_enable, uint, 0644);
MODULE_PARM_DESC(hp_enable, "1=use HP L/R Ext Spk Amp path, 0=LINEOUT L");

static void mt6785_ext_spk_pulse(struct gpio_desc *g)
{
	if (!g)
		return;
	gpiod_set_value(g, 0); udelay(5);
	gpiod_set_value(g, 1); udelay(5);
	gpiod_set_value(g, 0); udelay(5);
	gpiod_set_value(g, 1); udelay(5);
}

static void mt6785_ext_spk_set(int on)
{
	if (!on) {
		if (mt6785_spk_en_gpio)
			gpiod_set_value(mt6785_spk_en_gpio, 0);
		if (mt6785_spk2_en_gpio)
			gpiod_set_value(mt6785_spk2_en_gpio, 0);
		return;
	}
	if (spk_mode == 0) {
		if (mt6785_spk_en_gpio)
			gpiod_set_value(mt6785_spk_en_gpio, 1);
		if (mt6785_spk2_en_gpio)
			gpiod_set_value(mt6785_spk2_en_gpio, 1);
	} else if (spk_mode == 1) {
		mt6785_ext_spk_pulse(mt6785_spk_en_gpio);
		mt6785_ext_spk_pulse(mt6785_spk2_en_gpio);
	} else {
		if (mt6785_spk_en_gpio)
			gpiod_set_value(mt6785_spk_en_gpio, 0);
		if (mt6785_spk2_en_gpio)
			gpiod_set_value(mt6785_spk2_en_gpio, 0);
	}
}

/*
 * Stock MT6785 I2S3 MCLK = rate * 128 (docs/25).  Do not raise this:
 * both AW88166 PAs fail PLL lock with 256x and stay silent.
 */
static unsigned int spk_mult = 128;
module_param(spk_mult, uint, 0644);

static int mt6785_speaker_hw_params(struct snd_pcm_substream *substream,
				    struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	dev_info(cpu_dai->dev, "BE hw_params name=%s rate=%d fmt=%d",
		 cpu_dai->name, params_rate(params), params_format(params));

	/* AFE runtime PM is not pulled in by the FE path on this platform. */
	ret = pm_runtime_get_sync(cpu_dai->dev);
	if (ret < 0)
		dev_warn(cpu_dai->dev, "AFE runtime resume failed: %d\n", ret);

	/*
	 * The MCLK widget is powered up by the dapm_sync() below, and
	 * mt8183_mck_enable() programs the APLL12 divider with
	 * i2s_priv->mclk_rate.  That value is only filled in by the CPU DAI
	 * hw_params, which runs *after* this BE callback.  Set it first,
	 * otherwise clk_set_rate(div, 0) selects the maximum divider (/256)
	 * and the I2S MCLK ends up at 768 kHz.
	 */
	ret = snd_soc_dai_set_sysclk(cpu_dai, 0, params_rate(params) * spk_mult,
				     SND_SOC_CLOCK_OUT);
	if (ret)
		dev_warn(cpu_dai->dev,
			 "set_sysclk(%u) failed: %d\n",
			 params_rate(params) * spk_mult, ret);

	/*
	 * Enable BCLK and MCLK here.  The I2S3_HD_Mux control selected in
	 * late_probe drives the HD/APLL supply and AFE_I2S_CON3 bit12;
	 * do not clear that bit afterwards.
	 */
	snd_soc_dapm_force_enable_pin(cpu_dai->component->dapm,
				      "I2S3_MCLK_EN");
	snd_soc_dapm_force_enable_pin(cpu_dai->component->dapm,
				      "I2S3_EN");
	ret = snd_soc_dapm_sync(cpu_dai->component->dapm);
	if (ret)
		return ret;

	/*
	 * stock HAL turns these mixer controls on:
	 *   I2S3_CH1 DL1_CH1
	 *   I2S3_CH2 DL1_CH2
	 * Program the AFE connection matrix directly as there is no
	 * userspace mixer in this minimal initramfs.
	 */
	/* AFE_CONN0/1 are programmed by the I2S3_CHx mixer controls
	 * enabled in late_probe; do not poke them manually. */

	snd_soc_dapm_force_enable_pin(cpu_dai->component->dapm, "I2S3");
	snd_soc_dapm_sync(cpu_dai->component->dapm);
	mt6785_ext_spk_set(1);
	return 0;
}

static void mt6785_speaker_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	mt6785_ext_spk_set(0);

	/*
	 * Release the forced DAPM pins so the next stream re-runs the
	 * PRE_PMU handler and reprograms the APLL12 divider for its rate.
	 */
	snd_soc_dapm_disable_pin(cpu_dai->component->dapm, "I2S3");
	snd_soc_dapm_disable_pin(cpu_dai->component->dapm, "I2S3_EN");
	snd_soc_dapm_disable_pin(cpu_dai->component->dapm, "I2S3_MCLK_EN");
	snd_soc_dapm_sync(cpu_dai->component->dapm);
}

static const struct snd_soc_ops mt6785_speaker_ops = {
	.hw_params = mt6785_speaker_hw_params,
	.shutdown = mt6785_speaker_shutdown,
};

static unsigned int dac0 = 0x11;
static unsigned int dac1 = 0x3;
module_param(dac0, uint, 0644);
module_param(dac1, uint, 0644);

static int mt6785_playback_hw_params(struct snd_pcm_substream *substream,
				    struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cpu_dai->component);
	int ret, wret, rret;

	dev_info(cpu_dai->dev, "FE hw_params rate=%d fmt=%d",
		 params_rate(params), params_format(params));

	/* Force a real suspend/resume cycle: the AFE is left active but off
	 * after probe because the probe resume used bypass_reg_ctl. */
	pm_runtime_put_sync(cpu_dai->dev);
	ret = pm_runtime_get_sync(cpu_dai->dev);
	if (ret < 0)
		dev_warn(cpu_dai->dev, "AFE runtime resume failed: %d\n", ret);

	if (afe && afe->regmap) {
		regcache_cache_only(afe->regmap, false);
		regcache_sync(afe->regmap);
		regmap_update_bits(afe->regmap, 0x10, 0x1, 0x1);
	}

	wret = snd_soc_component_update_bits(cpu_dai->component, 0x10, 0x3, 0x3);
	snd_soc_component_update_bits(cpu_dai->component, 0x4c, 0x3, 0x3);
	rret = snd_soc_component_read(cpu_dai->component, 0x10);
	dev_info(cpu_dai->dev, "FE hw cpu=%s comp=%s pm=%d write=%d read=%d val=0x%x",
		 cpu_dai->name, cpu_dai->component->name, ret, wret, rret, rret);

	return 0;
}

static int mt6785_playback_trigger(struct snd_pcm_substream *substream,
				   int cmd)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	int cur;

	if (cmd != SNDRV_PCM_TRIGGER_START)
		return 0;

	/*
	 * The standard FE trigger does not enable the DL1 memif on this
	 * platform.  Only OR the enable bits (dac1 defaults to 0x3); the
	 * format/rate bits come from mtk_afe_fe_hw_params().
	 *
	 * 不能整寄存器写 AFE_DAC_CON0：UL1/VUL12 录音的 enable 位是同一
	 * 寄存器的 bit31，直接 write(dac0) 会把正在进行的录音 DMA 关掉
	 * （arecord 报 EIO）。用 update_bits 只置位 DL1/AFE_ON，不动其他
	 * memif（尤其是 Capture_1）的使能位。
	 */
	snd_soc_component_update_bits(cpu_dai->component, AFE_DAC_CON0,
				      dac0, dac0);
	cur = snd_soc_component_read(cpu_dai->component, AFE_DAC_CON1);
	if (cur >= 0)
		snd_soc_component_update_bits(cpu_dai->component, AFE_DAC_CON1,
					      dac1, dac1);
	return 0;
}

static int mt6785_playback_startup(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;

	/*
	 * The AW88166 I2S receiver takes 24-bit samples (bits 23:0 of
	 * the 32-bit slot).  Expose S24_LE so PipeWire/PulseAudio and
	 * every normal player convert to the right layout automatically.
	 */
	return snd_pcm_hw_constraint_mask64(runtime,
			SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FMTBIT_S24_LE);
}

static const struct snd_soc_ops mt6785_playback_ops = {
	.startup = mt6785_playback_startup,
	.hw_params = mt6785_playback_hw_params,
	.trigger = mt6785_playback_trigger,
};

static int mt6785_aw88395_mic_init(struct snd_soc_pcm_runtime *rtd);
static int mt6785_airmini_mtkaif_calibration(struct snd_soc_pcm_runtime *rtd,
					     struct snd_soc_component *codec);

/*
 * KPA：MTKAIF 引脚（GPIO189-194）平时保持 GPIO 输入，避免占用
 * MT6359 PMIC 中断所在的 GPIO193（与 Air Mini 相同的引脚复用冲突）；
 * 仅在 Capture PCM 打开期间切到 AUD 功能，关闭后恢复 GPIO 输入。
 */
static struct pinctrl *mt6785_kpa_mtkaif_pinctrl;
static struct pinctrl_state *mt6785_kpa_mtkaif_on;
static struct pinctrl_state *mt6785_kpa_mtkaif_off;

static int mt6785_capture_startup(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	ret = snd_pcm_hw_constraint_mask64(runtime,
			SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FMTBIT_S16_LE);
	if (ret < 0)
		return ret;

	if (!IS_ERR_OR_NULL(mt6785_kpa_mtkaif_pinctrl) &&
	    !IS_ERR_OR_NULL(mt6785_kpa_mtkaif_on)) {
		ret = pinctrl_select_state(mt6785_kpa_mtkaif_pinctrl,
					   mt6785_kpa_mtkaif_on);
		if (ret)
			dev_warn(cpu_dai->dev,
				 "KPA MTKAIF pinctrl on failed: %d\n", ret);
	}

	ret = pm_runtime_get_sync(cpu_dai->dev);
	if (ret < 0)
		dev_warn(cpu_dai->dev,
			 "AFE capture startup resume failed: %d\n", ret);
	return 0;
}

static int mt6785_capture_hw_params(struct snd_pcm_substream *substream,
				    struct snd_pcm_hw_params *params)
{
	return 0;
}

static void mt6785_capture_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	if (!IS_ERR_OR_NULL(mt6785_kpa_mtkaif_pinctrl) &&
	    !IS_ERR_OR_NULL(mt6785_kpa_mtkaif_off)) {
		ret = pinctrl_select_state(mt6785_kpa_mtkaif_pinctrl,
					   mt6785_kpa_mtkaif_off);
		if (ret)
			dev_warn(cpu_dai->dev,
				 "KPA MTKAIF pinctrl off failed: %d\n", ret);
	}

	pm_runtime_put(cpu_dai->dev);
}

static const struct snd_soc_ops mt6785_capture_ops = {
	.startup = mt6785_capture_startup,
	.hw_params = mt6785_capture_hw_params,
	.shutdown = mt6785_capture_shutdown,
};

static struct snd_soc_dai_link mt6785_aw88395_dai_links[] = {
	{
		.name = "Playback_1",
		.stream_name = "Playback_1",
		.trigger = { SND_SOC_DPCM_TRIGGER_PRE,
			     SND_SOC_DPCM_TRIGGER_PRE },
		.dynamic = 1,
		.playback_only = 1,
		.ops = &mt6785_playback_ops,
		SND_SOC_DAILINK_REG(playback1),
	},
	{
		.name = "Speaker",
		.stream_name = "Speaker_Playback",
		.no_pcm = 1,
		.ignore_suspend = 1,
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_CBC_CFC,
		.ops = &mt6785_speaker_ops,
		SND_SOC_DAILINK_REG(speaker),
	},
	{
		.name = "Capture_1",
		.stream_name = "Capture_1",
		.trigger = { SND_SOC_DPCM_TRIGGER_PRE,
			     SND_SOC_DPCM_TRIGGER_PRE },
		.dynamic = 1,
		.capture_only = 1,
		.ops = &mt6785_capture_ops,
		SND_SOC_DAILINK_REG(capture1),
	},
	{
		.name = "MT6359 Codec",
		.stream_name = "MT6359 Codec",
		.no_pcm = 1,
		.ignore_suspend = 1,
		.init = mt6785_aw88395_mic_init,
		SND_SOC_DAILINK_REG(mt6359_codec),
	},
};

static const struct snd_soc_dapm_widget mt6785_aw88395_widgets[] = {
	SND_SOC_DAPM_SPK("Speakers", NULL),
};

static const struct snd_soc_dapm_route mt6785_aw88395_routes[] = {
	{ "I2S3_CH1", NULL, "DL1" },
	{ "I2S3_CH2", NULL, "DL1" },
	{ "Speakers", NULL, "L DAC Output" },
	{ "Speakers", NULL, "R DAC Output" },
};

static const DECLARE_TLV_DB_SCALE(mt6785_master_tlv, -6400, 6, 0);

static int mt6785_master_get(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct snd_kcontrol *l;

	l = snd_soc_card_get_kcontrol(card, "L PCM Playback Volume");
	if (l && l->get)
		return l->get(l, ucontrol);
	return 0;
}

static int mt6785_master_put(struct snd_kcontrol *kcontrol,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct snd_kcontrol *l, *r;
	int changed = 0;

	l = snd_soc_card_get_kcontrol(card, "L PCM Playback Volume");
	r = snd_soc_card_get_kcontrol(card, "R PCM Playback Volume");
	if (l && l->put)
		changed |= l->put(l, ucontrol);
	if (r && r->put)
		changed |= r->put(r, ucontrol);

	return changed;
}

static const struct snd_kcontrol_new mt6785_master_control = {
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
	.name = "Master",
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
		  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
	.info = snd_soc_info_volsw,
	.get = mt6785_master_get,
	.put = mt6785_master_put,
	.private_value = SOC_SINGLE_VALUE(0, 0, 0, 1023, 0, 0),
	.tlv.p = mt6785_master_tlv,
};

static int mt6785_aw88395_late_probe(struct snd_soc_card *card)
{
	static const char *const conn_controls[] = {
		"I2S3_CH1 DL1_CH1",
		"I2S3_CH2 DL1_CH2",
		"UL1_CH1 ADDA_UL_CH1",
		"UL1_CH2 ADDA_UL_CH2",
	};
	struct snd_ctl_elem_value value;
	struct snd_kcontrol *kctl;
	int i;

	for (i = 0; i < ARRAY_SIZE(conn_controls); i++) {
		kctl = snd_soc_card_get_kcontrol(card, conn_controls[i]);
		if (!kctl || !kctl->put) {
			dev_warn(card->dev, "missing kcontrol %s\n",
				 conn_controls[i]);
			continue;
		}
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 1;
		kctl->put(kctl, &value);
		dev_info(card->dev, "enabled kcontrol %s\n",
			 conn_controls[i]);
	}

	/* stock I2S3_HD_ON path */
	kctl = snd_soc_card_get_kcontrol(card, "I2S3_HD_Mux");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 1; /* Low_Jitter */
		kctl->put(kctl, &value);
		dev_info(card->dev, "enabled kcontrol I2S3_HD_Mux=Low_Jitter\n");
	}

	snd_soc_add_card_controls(card, &mt6785_master_control, 1);

	return 0;
}

static struct snd_soc_codec_conf mt6785_codec_conf[] = {
	{ .dlc = { .name = "aw88166.0-0034", .dai_name = "aw88166-aif" },
	  .name_prefix = "L" },
	{ .dlc = { .name = "aw88166.0-0035", .dai_name = "aw88166-aif" },
	  .name_prefix = "R" },
};

static struct snd_soc_card mt6785_aw88395_card = {
	.name = "Konkr Pocket Advance Speaker",
	.owner = THIS_MODULE,
	.dai_link = mt6785_aw88395_dai_links,
	.num_links = ARRAY_SIZE(mt6785_aw88395_dai_links),
	.dapm_widgets = mt6785_aw88395_widgets,
	.num_dapm_widgets = ARRAY_SIZE(mt6785_aw88395_widgets),
	.dapm_routes = mt6785_aw88395_routes,
	.num_dapm_routes = ARRAY_SIZE(mt6785_aw88395_routes),
	.codec_conf = mt6785_codec_conf,
	.num_configs = ARRAY_SIZE(mt6785_codec_conf),
	.late_probe = mt6785_aw88395_late_probe,
};

static int mt6785_mt6359_probe(struct platform_device *pdev);

static void mt6785_kpa_mtkaif_pinctrl_init(struct device *afe_dev)
{
	struct pinctrl *pctl;
	struct pinctrl_state *on, *off;

	pctl = devm_pinctrl_get(afe_dev);
	if (IS_ERR(pctl)) {
		dev_warn(afe_dev, "KPA: pinctrl get failed: %ld\n",
			 PTR_ERR(pctl));
		return;
	}
	on = pinctrl_lookup_state(pctl, "mtkaif-on");
	if (IS_ERR(on)) {
		dev_warn(afe_dev, "KPA: missing mtkaif-on state: %ld\n",
			 PTR_ERR(on));
		return;
	}
	off = pinctrl_lookup_state(pctl, "mtkaif-off");
	if (IS_ERR(off)) {
		dev_warn(afe_dev, "KPA: missing mtkaif-off state: %ld\n",
			 PTR_ERR(off));
		return;
	}
	mt6785_kpa_mtkaif_pinctrl = pctl;
	mt6785_kpa_mtkaif_on = on;
	mt6785_kpa_mtkaif_off = off;
}

static int mt6785_aw88395_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card = &mt6785_aw88395_card;
	struct device_node *np = pdev->dev.of_node;
	struct device_node *spk;
	const char *name;
	int i;

	if (of_device_is_compatible(np, "mediatek,mt6785-mt6359-sound"))
		return mt6785_mt6359_probe(pdev);

	card->dev = &pdev->dev;

	if (!of_property_read_string(np, "model", &name))
		card->name = name;

	/*
	 * Resolve the actual I2C bus/address names from the sound node's
	 * speaker-codec phandles.  The ASoC component name is
	 * "<i2c-driver>.<bus>-<addr>", and the adapter number depends on
	 * probe order (Air Mini and Konkr use the same I2C6 wiring but may
	 * enumerate it as bus 0 or 6).
	 */
	spk = of_get_child_by_name(np, "mediatek,speaker-codec");
	if (spk) {
		int ncodecs = of_count_phandle_with_args(spk, "sound-dai", NULL);

		/* Air Mini has a single MT6660; Konkr has two AW88166. */
		if (ncodecs == 1) {
			mt6785_aw88395_dai_links[1].num_codecs = 1;
			mt6785_aw88395_card.num_configs = 1;
		}

		for (i = 0; i < ARRAY_SIZE(mt6785_codec_conf); i++) {
			struct device_node *codec_np;
			struct i2c_client *client;
			const char *drv_name;
			const char *codec_name;

			codec_np = of_parse_phandle(spk, "sound-dai", i);
			if (!codec_np)
				break;

			client = of_find_i2c_device_by_node(codec_np);
			of_node_put(codec_np);
			if (!client)
				continue;

			drv_name = client->dev.driver ?
				   client->dev.driver->name : client->name;
			codec_name = devm_kasprintf(&pdev->dev, GFP_KERNEL,
						    "%s.%s", drv_name,
						    dev_name(&client->dev));
			if (codec_name) {
				mt6785_aw88395_dai_links[1].codecs[i].name =
					codec_name;
				mt6785_codec_conf[i].dlc.name = codec_name;
			}
			put_device(&client->dev);
		}
		of_node_put(spk);
	}

	/*
	 * Keep the AFE runtime-active while ASoC instantiates the card.  DAPM
	 * does register reads during registration; if the AFE is already
	 * suspended and cache-only those reads fail with -EBUSY.
	 */
	{
		struct device *afe_dev;
		int ret;

		afe_dev = bus_find_device_by_name(&platform_bus_type, NULL,
				"11210000.clock-controller:audio-controller");
		if (!afe_dev)
			return -EPROBE_DEFER;
		if (!device_is_bound(afe_dev)) {
			put_device(afe_dev);
			return -EPROBE_DEFER;
		}
		mt6785_kpa_mtkaif_pinctrl_init(afe_dev);
		pm_runtime_get_sync(afe_dev);

		ret = devm_snd_soc_register_card(&pdev->dev, card);

		if (afe_dev) {
			pm_runtime_put(afe_dev);
			put_device(afe_dev);
		}
		if (ret) {
			dev_info(&pdev->dev,
				 "card register failed %d, deferring (codec module not ready?)\n",
				 ret);
			return -EPROBE_DEFER;
		}
		return ret;
	}
}

/* ---- Air Mini: official MT6359 ADDA -> LINEOUT/HP -> external amp ---- */

static int mt6785_mt6359_spk_amp_event(struct snd_soc_dapm_widget *w,
				       struct snd_kcontrol *kcontrol, int event)
{
	switch (event) {
	case SND_SOC_DAPM_POST_PMU:
		mt6785_ext_spk_set(1);
		break;
	case SND_SOC_DAPM_PRE_PMD:
		mt6785_ext_spk_set(0);
		break;
	default:
		break;
	}
	return 0;
}

static const struct snd_soc_dapm_widget mt6785_mt6359_widgets[] = {
	SND_SOC_DAPM_SPK("Ext_Speaker_Amp", mt6785_mt6359_spk_amp_event),
};

static const struct snd_soc_dapm_route mt6785_mt6359_routes[] = {
	{ "Ext_Speaker_Amp", NULL, "LINEOUT L" },
	{ "Ext_Speaker_Amp", NULL, "Headphone L Ext Spk Amp" },
	{ "Ext_Speaker_Amp", NULL, "Headphone R Ext Spk Amp" },
};

static const struct snd_kcontrol_new mt6785_mt6359_controls[] = {
	SOC_DAPM_PIN_SWITCH("Ext_Speaker_Amp"),
};

static int mt6785_airmini_mtkaif_calibration(struct snd_soc_pcm_runtime *rtd,
					     struct snd_soc_component *codec)
{
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(cpu);
	struct mt8183_afe_private *afe_priv = afe->platform_priv;
	struct regmap *topckgen;
	int phase, counter, i;
	unsigned int monitor;
	int test_done[3], cycle[3], prev_cycle[3];
	int chosen[3] = { -1, -1, -1 };
	bool ok = true;

	topckgen = syscon_regmap_lookup_by_compatible("mediatek,mt6785-topckgen");
	if (IS_ERR(topckgen)) {
		dev_warn(rtd->dev, "topckgen lookup failed: %ld\n",
			 PTR_ERR(topckgen));
		mt6359_set_mtkaif_calibration_phase(codec, 3, 3, 3);
		for (i = 0; i < 3; i++) {
			afe_priv->mtkaif_chosen_phase[i] = 3;
			afe_priv->mtkaif_phase_cycle[i] = 0;
		}
		return 0;
	}

	mt6359_mtkaif_calibration_enable(codec);
	/* protocol 2 clock phase 2 pads during loopback calibration */
	regmap_update_bits(afe->regmap, AFE_AUD_PAD_TOP, 0xff, 0x38);
	regmap_update_bits(afe->regmap, AFE_AUD_PAD_TOP, 0xff, 0x39);
	/* synchronizer pulse test type */
	regmap_update_bits(topckgen, 0x32c, 0xffff, 0x4);

	for (i = 0; i < 3; i++) {
		afe_priv->mtkaif_chosen_phase[i] = -1;
		afe_priv->mtkaif_phase_cycle[i] = 0;
	}

	for (phase = 0; phase <= 42 && ok; phase++) {
		mt6359_set_mtkaif_calibration_phase(codec, phase, phase, phase);
		regmap_update_bits(topckgen, 0x32c, 0x1, 0x1);

		for (i = 0; i < 3; i++) {
			test_done[i] = 0;
			cycle[i] = -1;
		}
		counter = 0;
		while (!(test_done[0] & test_done[1] & test_done[2])) {
			regmap_read(topckgen, 0x330, &monitor);
			for (i = 0; i < 3; i++) {
				test_done[i] = (monitor >> (28 + i)) & 0x1;
				if (test_done[i])
					cycle[i] = (monitor >> (i * 4)) & 0xf;
			}
			if (++counter > 10000) {
				dev_err(rtd->dev,
					"MTKAIF calib timeout phase %d mon 0x%x\n",
					phase, monitor);
				ok = false;
				break;
			}
		}

		if (phase == 0)
			for (i = 0; i < 3; i++)
				prev_cycle[i] = cycle[i];

		for (i = 0; i < 3; i++)
			if (cycle[i] != prev_cycle[i] && chosen[i] < 0) {
				chosen[i] = phase - 1;
				afe_priv->mtkaif_chosen_phase[i] = phase - 1;
				afe_priv->mtkaif_phase_cycle[i] = prev_cycle[i];
			}

		regmap_update_bits(topckgen, 0x32c, 0x1, 0x0);

		if (chosen[0] >= 0 && chosen[1] >= 0 && chosen[2] >= 0)
			break;
	}

	mt6359_set_mtkaif_calibration_phase(codec,
		chosen[0] < 0 ? 0 : chosen[0],
		chosen[1] < 0 ? 0 : chosen[1],
		chosen[2] < 0 ? 0 : chosen[2]);
	/* disable rx fifo before handing pad to the runtime path */
	regmap_update_bits(afe->regmap, AFE_AUD_PAD_TOP, 0xff, 0x38);
	mt6359_mtkaif_calibration_disable(codec);
	dev_info(rtd->dev,
		 "AIRMINI MTKAIF calib ok=%d phases %d/%d/%d cycles %d/%d/%d\n",
		 ok, chosen[0], chosen[1], chosen[2],
		 afe_priv->mtkaif_phase_cycle[0],
		 afe_priv->mtkaif_phase_cycle[1],
		 afe_priv->mtkaif_phase_cycle[2]);
	return 0;
}

static int mt6785_aw88395_mic_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_component *cmpnt = snd_soc_rtd_to_codec(rtd, 0)->component;
	struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(cpu);
	struct mt8183_afe_private *afe_priv = afe->platform_priv;
	int r;

	r = mt8183_apll2_enable(afe);
	dev_info(rtd->dev, "KPA APLL2 enable ret %d\n", r);
	/*
	 * Capture 方向是 codec AIF1TX -> AFE ADDA RX，必须与 codec 端
	 * 使用同一个 MTKAIF 协议，否则 AFE RX 收不到数据、录音全为 0。
	 */
	afe_priv->mtkaif_protocol = MT8183_MTKAIF_PROTOCOL_2_CLK_P2;
	mt6359_set_mtkaif_protocol(cmpnt, MT6359_MTKAIF_PROTOCOL_2_CLK_P2);
	mt6785_airmini_mtkaif_calibration(rtd, cmpnt);
	return 0;
}

static int mt6785_mt6359_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_component *cmpnt = snd_soc_rtd_to_codec(rtd, 0)->component;
	struct snd_soc_card *card = rtd->card;
	struct snd_ctl_elem_value value;
	struct snd_kcontrol *kctl;

	{
		struct snd_soc_dai *cpu = snd_soc_rtd_to_cpu(rtd, 0);
		struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(cpu);
		struct mt8183_afe_private *afe_priv = afe->platform_priv;
		int r = mt8183_apll2_enable(afe);

		/*
		 * Capture 方向是 codec AIF1TX -> AFE ADDA RX，必须与 codec 端
		 * 使用同一个 MTKAIF 协议；否则 AFE RX 按默认 PROTOCOL_1 收不到
		 * 数据，录音全为 0。
		 */
		afe_priv->mtkaif_protocol = MT8183_MTKAIF_PROTOCOL_2_CLK_P2;
		dev_info(card->dev, "APLL2 enable ret %d\n", r);
	}
	mt6359_set_mtkaif_protocol(cmpnt, MT6359_MTKAIF_PROTOCOL_2_CLK_P2);
	mt6785_airmini_mtkaif_calibration(rtd, cmpnt);

	/*
	 * Android's audio HAL turns on the external amp switch and sets the
	 * analog gains.  The minimal initramfs has no mixer, so do the same
	 * from the kernel side.
	 */
	kctl = snd_soc_card_get_kcontrol(card, "Ext_Speaker_Amp Switch");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 1;
		kctl->put(kctl, &value);
		dev_info(card->dev, "Ext_Speaker_Amp Switch = on\n");
	}

	kctl = snd_soc_card_get_kcontrol(card, "DAC In Mux");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.enumerated.item[0] = 0; /* Normal Path */
		kctl->put(kctl, &value);
	}
	/* Stock speaker path: HPL/HPR Mux = Audio Playback (2).
	 * LOL Mux stays Open; LINEOUT is not used for the speakers. */
	kctl = snd_soc_card_get_kcontrol(card, "HP Mux");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.enumerated.item[0] = 2; /* Audio Playback */
		kctl->put(kctl, &value);
	}
	kctl = snd_soc_card_get_kcontrol(card, "LOL Mux");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.enumerated.item[0] = 0; /* Open */
		kctl->put(kctl, &value);
	}
	kctl = snd_soc_card_get_kcontrol(card, "Lineout Volume");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 0x12;
		value.value.integer.value[1] = 0x12;
		kctl->put(kctl, &value);
	}
	kctl = snd_soc_card_get_kcontrol(card, "Headset Volume");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 0x12;
		value.value.integer.value[1] = 0x12;
		kctl->put(kctl, &value);
	}
	return 0;
}


static void mt6785_mt6359_apply_mixer(struct snd_soc_card *card)
{
	static const char *const int_ctls[] = {
		"ADDA_DL_CH1 DL1_CH1",
		"ADDA_DL_CH2 DL1_CH1",
		"ADDA_DL_CH2 DL1_CH2",
		"UL1_CH1 ADDA_UL_CH1",
		"UL1_CH2 ADDA_UL_CH2",
		"Ext_Speaker_Amp Switch",
	};
	struct snd_ctl_elem_value value;
	struct snd_kcontrol *kctl;
	int i;

	for (i = 0; i < ARRAY_SIZE(int_ctls); i++) {
		kctl = snd_soc_card_get_kcontrol(card, int_ctls[i]);
		if (!kctl || !kctl->put)
			continue;
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 1;
		kctl->put(kctl, &value);
	}

	kctl = snd_soc_card_get_kcontrol(card, "DAC In Mux");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.enumerated.item[0] = 0;
		kctl->put(kctl, &value);
	}
	/* Stock speaker path: HPL/HPR Mux = Audio Playback (2). */
	kctl = snd_soc_card_get_kcontrol(card, "HP Mux");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.enumerated.item[0] = 2; /* Audio Playback */
		kctl->put(kctl, &value);
	}
	kctl = snd_soc_card_get_kcontrol(card, "LOL Mux");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.enumerated.item[0] = 0; /* Open */
		kctl->put(kctl, &value);
	}
	kctl = snd_soc_card_get_kcontrol(card, "Lineout Volume");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 0x12;
		value.value.integer.value[1] = 0x12;
		kctl->put(kctl, &value);
	}
	kctl = snd_soc_card_get_kcontrol(card, "Headset Volume");
	if (kctl && kctl->put) {
		memset(&value, 0, sizeof(value));
		value.value.integer.value[0] = 0x12;
		value.value.integer.value[1] = 0x12;
		kctl->put(kctl, &value);
	}
	dev_info(card->dev, "AIRMINI mixer applied\n");
}

static int mt6785_mt6359_fe_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cpu_dai->component);
	int ret;

	/*
	 * Air Mini's MT6359/MTKAIF path only handles 16-bit samples; S24/S32
	 * play as loud noise.  Konkr (AW88166 over I2S3) is a different card
	 * and keeps its S24_LE constraint.
	 */
	ret = snd_pcm_hw_constraint_mask64(substream->runtime,
					   SNDRV_PCM_HW_PARAM_FORMAT,
					   SNDRV_PCM_FMTBIT_S16_LE);
	if (ret < 0)
		return ret;

	/* Hold the AFE power domain for the whole stream. */
	ret = pm_runtime_get_sync(cpu_dai->dev);
	if (ret < 0)
		dev_warn(cpu_dai->dev, "AFE startup resume failed: %d\n", ret);
	return 0;
}

static void mt6785_mt6359_fe_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	pm_runtime_put(cpu_dai->dev);
}

static int mt6785_mt6359_fe_hw_params(struct snd_pcm_substream *substream,
				      struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(cpu_dai->component);
	int ret;

	return 0;
}

static const struct snd_soc_ops mt6785_mt6359_fe_ops = {
	.startup = mt6785_mt6359_fe_startup,
	.shutdown = mt6785_mt6359_fe_shutdown,
	.hw_params = mt6785_mt6359_fe_hw_params,
};

static struct snd_soc_dai_link mt6785_mt6359_dai_links[] = {
	{
		.name = "Playback_1",
		.stream_name = "Playback_1",
		.trigger = { SND_SOC_DPCM_TRIGGER_PRE,
			     SND_SOC_DPCM_TRIGGER_PRE },
		.dynamic = 1,
		.playback_only = 1,
		.ops = &mt6785_mt6359_fe_ops,
		SND_SOC_DAILINK_REG(playback1),
	},
	{
		.name = "Capture_1",
		.stream_name = "Capture_1",
		.trigger = { SND_SOC_DPCM_TRIGGER_PRE,
			     SND_SOC_DPCM_TRIGGER_PRE },
		.dynamic = 1,
		.capture_only = 1,
		.ops = &mt6785_mt6359_fe_ops,
		SND_SOC_DAILINK_REG(capture1),
	},
	{
		.name = "Primary Codec",
		.stream_name = "Primary Codec",
		.no_pcm = 1,
		.ignore_suspend = 1,
		.init = mt6785_mt6359_init,
		SND_SOC_DAILINK_REG(mt6359_codec),
	},
};


static struct snd_soc_card *mt6785_mt6359_mixer_card;

static void mt6785_mt6359_mixer_work(struct work_struct *work)
{
	if (mt6785_mt6359_mixer_card)
		mt6785_mt6359_apply_mixer(mt6785_mt6359_mixer_card);
}

static DECLARE_DELAYED_WORK(mt6785_mt6359_mixer_wq, mt6785_mt6359_mixer_work);

/*
 * late_probe() runs on the successful (possibly deferred) bind, but before
 * snd_soc_dapm_new_widgets().  Defer the actual mux/switch writes to a work
 * item so they happen after the DAPM graph exists and outside any PCM lock.
 */
static int mt6785_mt6359_late_probe(struct snd_soc_card *card)
{
	mt6785_mt6359_mixer_card = card;
	schedule_delayed_work(&mt6785_mt6359_mixer_wq, msecs_to_jiffies(300));
	return 0;
}

static struct snd_soc_card mt6785_mt6359_card = {
	.name = "AYANEO Pocket Air Mini Speaker",
	.owner = THIS_MODULE,
	.dai_link = mt6785_mt6359_dai_links,
	.num_links = ARRAY_SIZE(mt6785_mt6359_dai_links),
	.dapm_widgets = mt6785_mt6359_widgets,
	.num_dapm_widgets = ARRAY_SIZE(mt6785_mt6359_widgets),
	.dapm_routes = mt6785_mt6359_routes,
	.num_dapm_routes = ARRAY_SIZE(mt6785_mt6359_routes),
	.controls = mt6785_mt6359_controls,
	.num_controls = ARRAY_SIZE(mt6785_mt6359_controls),
	.late_probe = mt6785_mt6359_late_probe,
};

static int mt6785_mt6359_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card = &mt6785_mt6359_card;
	struct device_node *np = pdev->dev.of_node;
	struct device_node *spk_np;
	struct device *afe_dev;
	const char *name;
	int ret;

	card->dev = &pdev->dev;
	if (!of_property_read_string(np, "model", &name))
		card->name = name;

	spk_np = of_find_compatible_node(NULL, NULL, "mediatek,ext_spk_control");
	if (spk_np) {
		mt6785_spk_en_gpio = devm_fwnode_gpiod_get(&pdev->dev,
				of_fwnode_handle(spk_np), "spk,spk_en",
				GPIOD_OUT_LOW, "ext-spk-en");
		if (IS_ERR(mt6785_spk_en_gpio)) {
			dev_warn(&pdev->dev, "missing spk,spk_en: %ld\n",
				 PTR_ERR(mt6785_spk_en_gpio));
			mt6785_spk_en_gpio = NULL;
		}
		mt6785_spk2_en_gpio = devm_fwnode_gpiod_get(&pdev->dev,
				of_fwnode_handle(spk_np), "spk,spk2_en",
				GPIOD_OUT_LOW, "ext-spk2-en");
		if (IS_ERR(mt6785_spk2_en_gpio)) {
			dev_warn(&pdev->dev, "missing spk,spk2_en: %ld\n",
				 PTR_ERR(mt6785_spk2_en_gpio));
			mt6785_spk2_en_gpio = NULL;
		}
		of_node_put(spk_np);
	}

	afe_dev = bus_find_device_by_name(&platform_bus_type, NULL,
			"11210000.clock-controller:audio-controller");
	if (!afe_dev)
		return -EPROBE_DEFER;
	/*
	 * The AFE and the sound card are both platform devices and async
	 * probing lets them run concurrently.  Registering the card before the
	 * AFE has finished binding makes the ADDA sub-DAI DAPM routes miss
	 * from the graph (DL1 -> ADDA_DL_CHn), so the BE path is never found.
	 * Wait for the AFE bind to complete.
	 */
	if (!device_is_bound(afe_dev)) {
		put_device(afe_dev);
		return -EPROBE_DEFER;
	}

	pm_runtime_get_sync(afe_dev);

	ret = devm_snd_soc_register_card(&pdev->dev, card);

	if (afe_dev) {
		pm_runtime_put(afe_dev);
		put_device(afe_dev);
	}
	return ret;
}

static const struct of_device_id mt6785_aw88395_of_match[] = {
	{ .compatible = "mediatek,mt6785-aw88395-sound" },
	{ .compatible = "mediatek,mt6785-mt6359-sound" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6785_aw88395_of_match);

static struct platform_driver mt6785_aw88395_driver = {
	.driver = {
		.name = "mt6785-aw88395",
		.of_match_table = mt6785_aw88395_of_match,
	},
	.probe = mt6785_aw88395_probe,
};
module_platform_driver(mt6785_aw88395_driver);

MODULE_DESCRIPTION("MT6785 AW883xx speaker sound card");
MODULE_LICENSE("GPL v2");
