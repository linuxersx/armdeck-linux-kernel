// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 ArmDeck
//
// Mediatek ALSA SoC AFE platform driver for 8183
//
// Copyright (c) 2018 MediaTek Inc.
// Author: KaiChieh Chuang <kaichieh.chuang@mediatek.com>

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>

#include "mt8183-afe-common.h"
#include "mt8183-afe-clk.h"
#include "mt8183-interconnection.h"
#include "mt8183-reg.h"
#include "../common/mtk-afe-platform-driver.h"
#include "../common/mtk-afe-fe-dai.h"

int rate_x2 = 0;
module_param(rate_x2, int, 0644);
int irq_x2 = 0;
module_param(irq_x2, int, 0644);

enum {
	MTK_AFE_RATE_8K = 0,
	MTK_AFE_RATE_11K = 1,
	MTK_AFE_RATE_12K = 2,
	MTK_AFE_RATE_384K = 3,
	MTK_AFE_RATE_16K = 4,
	MTK_AFE_RATE_22K = 5,
	MTK_AFE_RATE_24K = 6,
	MTK_AFE_RATE_130K = 7,
	MTK_AFE_RATE_32K = 8,
	MTK_AFE_RATE_44K = 9,
	MTK_AFE_RATE_48K = 10,
	MTK_AFE_RATE_88K = 11,
	MTK_AFE_RATE_96K = 12,
	MTK_AFE_RATE_176K = 13,
	MTK_AFE_RATE_192K = 14,
	MTK_AFE_RATE_260K = 15,
};

enum {
	MTK_AFE_DAI_MEMIF_RATE_8K = 0,
	MTK_AFE_DAI_MEMIF_RATE_16K = 1,
	MTK_AFE_DAI_MEMIF_RATE_32K = 2,
	MTK_AFE_DAI_MEMIF_RATE_48K = 3,
};

enum {
	MTK_AFE_PCM_RATE_8K = 0,
	MTK_AFE_PCM_RATE_16K = 1,
	MTK_AFE_PCM_RATE_32K = 2,
	MTK_AFE_PCM_RATE_48K = 3,
};

unsigned int mt8183_general_rate_transform(struct device *dev,
					   unsigned int rate)
{
	switch (rate) {
	case 8000:
		return MTK_AFE_RATE_8K;
	case 11025:
		return MTK_AFE_RATE_11K;
	case 12000:
		return MTK_AFE_RATE_12K;
	case 16000:
		return MTK_AFE_RATE_16K;
	case 22050:
		return MTK_AFE_RATE_22K;
	case 24000:
		return MTK_AFE_RATE_24K;
	case 32000:
		return MTK_AFE_RATE_32K;
	case 44100:
		return MTK_AFE_RATE_44K;
	case 48000:
		return MTK_AFE_RATE_48K;
	case 88200:
		return MTK_AFE_RATE_88K;
	case 96000:
		return MTK_AFE_RATE_96K;
	case 130000:
		return MTK_AFE_RATE_130K;
	case 176400:
		return MTK_AFE_RATE_176K;
	case 192000:
		return MTK_AFE_RATE_192K;
	case 260000:
		return MTK_AFE_RATE_260K;
	default:
		dev_warn(dev, "%s(), rate %u invalid, use %d!!!\n",
			 __func__, rate, MTK_AFE_RATE_48K);
		return MTK_AFE_RATE_48K;
	}
}

static unsigned int dai_memif_rate_transform(struct device *dev,
					     unsigned int rate)
{
	switch (rate) {
	case 8000:
		return MTK_AFE_DAI_MEMIF_RATE_8K;
	case 16000:
		return MTK_AFE_DAI_MEMIF_RATE_16K;
	case 32000:
		return MTK_AFE_DAI_MEMIF_RATE_32K;
	case 48000:
		return MTK_AFE_DAI_MEMIF_RATE_48K;
	default:
		dev_warn(dev, "%s(), rate %u invalid, use %d!!!\n",
			 __func__, rate, MTK_AFE_DAI_MEMIF_RATE_16K);
		return MTK_AFE_DAI_MEMIF_RATE_16K;
	}
}

unsigned int mt8183_rate_transform(struct device *dev,
				   unsigned int rate, int aud_blk)
{
	switch (aud_blk) {
	case MT8183_MEMIF_MOD_DAI:
		return dai_memif_rate_transform(dev, rate);
	default:
		return mt8183_general_rate_transform(dev, rate);
	}
}

static const struct snd_pcm_hardware mt8183_afe_hardware = {
	.info = SNDRV_PCM_INFO_MMAP |
		SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_MMAP_VALID,
	.formats = SNDRV_PCM_FMTBIT_S16_LE |
		   SNDRV_PCM_FMTBIT_S24_LE |
		   SNDRV_PCM_FMTBIT_S32_LE,
	.period_bytes_min = 256,
	.period_bytes_max = 4 * 48 * 1024,
	.periods_min = 2,
	.periods_max = 256,
	.buffer_bytes_max = 8 * 48 * 1024,
	.fifo_size = 0,
};

static int mt8183_memif_fs(struct snd_pcm_substream *substream,
			   unsigned int rate)
{
	if (rate_x2)
		rate *= 2;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_component *component =
		snd_soc_rtdcom_lookup(rtd, AFE_PCM_NAME);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);
	int id = snd_soc_rtd_to_cpu(rtd, 0)->id;

	return mt8183_rate_transform(afe->dev, rate, id);
}

/*
 * MT6785 memif rate codes differ from the MT8183 general table: DL1_MODE
 * is a 4-bit field where 0/1/2/3 map to 8k/16k/32k/48k (stock
 * mt6785_rate_transform).  Using the MT8183 table writes 10 for 48k and
 * makes the DL1 DMA run at a completely wrong rate.
 */
static unsigned int mt6785_memif_rate_transform(struct device *dev,
						unsigned int rate)
{
	switch (rate) {
	case 8000:
		return 0;
	case 16000:
		return 1;
	case 32000:
		return 2;
	case 48000:
		return 3;
	default:
		dev_warn(dev, "%s(), unsupported rate %u\n", __func__, rate);
		return 3;
	}
}

static int memif_fs_override = -1;
module_param(memif_fs_override, int, 0644);

static int mt6785_memif_fs(struct snd_pcm_substream *substream,
			   unsigned int rate)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_component *component =
		snd_soc_rtdcom_lookup(rtd, AFE_PCM_NAME);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);

	if (memif_fs_override >= 0)
		return memif_fs_override;

	return mt6785_memif_rate_transform(afe->dev, rate);
}

static int mt8183_irq_fs(struct snd_pcm_substream *substream, unsigned int rate)
{
	if (irq_x2)
		rate *= 2;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_component *component =
		snd_soc_rtdcom_lookup(rtd, AFE_PCM_NAME);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(component);

	return mt8183_general_rate_transform(afe->dev, rate);
}

#define MTK_PCM_RATES (SNDRV_PCM_RATE_8000_48000 |\
		       SNDRV_PCM_RATE_88200 |\
		       SNDRV_PCM_RATE_96000 |\
		       SNDRV_PCM_RATE_176400 |\
		       SNDRV_PCM_RATE_192000)

#define MTK_PCM_DAI_RATES (SNDRV_PCM_RATE_8000 |\
			   SNDRV_PCM_RATE_16000 |\
			   SNDRV_PCM_RATE_32000 |\
			   SNDRV_PCM_RATE_48000)

#define MTK_PCM_FORMATS (SNDRV_PCM_FMTBIT_S16_LE |\
			 SNDRV_PCM_FMTBIT_S24_LE |\
			 SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver mt8183_memif_dai_driver[] = {
	/* FE DAIs: memory intefaces to CPU */
	{
		.name = "DL1",
		.id = MT8183_MEMIF_DL1,
		.playback = {
			.stream_name = "DL1",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "DL2",
		.id = MT8183_MEMIF_DL2,
		.playback = {
			.stream_name = "DL2",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "DL3",
		.id = MT8183_MEMIF_DL3,
		.playback = {
			.stream_name = "DL3",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "UL1",
		.id = MT8183_MEMIF_VUL12,
		.capture = {
			.stream_name = "UL1",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "UL2",
		.id = MT8183_MEMIF_AWB,
		.capture = {
			.stream_name = "UL2",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "UL3",
		.id = MT8183_MEMIF_VUL2,
		.capture = {
			.stream_name = "UL3",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "UL4",
		.id = MT8183_MEMIF_AWB2,
		.capture = {
			.stream_name = "UL4",
			.channels_min = 1,
			.channels_max = 2,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "UL_MONO_1",
		.id = MT8183_MEMIF_MOD_DAI,
		.capture = {
			.stream_name = "UL_MONO_1",
			.channels_min = 1,
			.channels_max = 1,
			.rates = MTK_PCM_DAI_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
	{
		.name = "HDMI",
		.id = MT8183_MEMIF_HDMI,
		.playback = {
			.stream_name = "HDMI",
			.channels_min = 2,
			.channels_max = 8,
			.rates = MTK_PCM_RATES,
			.formats = MTK_PCM_FORMATS,
		},
		.ops = &mtk_afe_fe_ops,
	},
};

/* dma widget & routes*/
static const struct snd_kcontrol_new memif_ul1_ch1_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH1", AFE_CONN21,
				    I_ADDA_UL_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I2S0_CH1", AFE_CONN21,
				    I_I2S0_CH1, 1, 0),
};

static const struct snd_kcontrol_new memif_ul1_ch2_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH2", AFE_CONN22,
				    I_ADDA_UL_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I2S0_CH2", AFE_CONN21,
				    I_I2S0_CH2, 1, 0),
};

static const struct snd_kcontrol_new memif_ul2_ch1_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH1", AFE_CONN5,
				    I_ADDA_UL_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL1_CH1", AFE_CONN5,
				    I_DL1_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL2_CH1", AFE_CONN5,
				    I_DL2_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL3_CH1", AFE_CONN5,
				    I_DL3_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I2S2_CH1", AFE_CONN5,
				    I_I2S2_CH1, 1, 0),
};

static const struct snd_kcontrol_new memif_ul2_ch2_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH2", AFE_CONN6,
				    I_ADDA_UL_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL1_CH2", AFE_CONN6,
				    I_DL1_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL2_CH2", AFE_CONN6,
				    I_DL2_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("DL3_CH2", AFE_CONN6,
				    I_DL3_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I2S2_CH2", AFE_CONN6,
				    I_I2S2_CH2, 1, 0),
};

static const struct snd_kcontrol_new memif_ul3_ch1_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH1", AFE_CONN32,
				    I_ADDA_UL_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I2S2_CH1", AFE_CONN32,
				    I_I2S2_CH1, 1, 0),
};

static const struct snd_kcontrol_new memif_ul3_ch2_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH2", AFE_CONN33,
				    I_ADDA_UL_CH2, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("I2S2_CH2", AFE_CONN33,
				    I_I2S2_CH2, 1, 0),
};

static const struct snd_kcontrol_new memif_ul4_ch1_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH1", AFE_CONN38,
				    I_ADDA_UL_CH1, 1, 0),
};

static const struct snd_kcontrol_new memif_ul4_ch2_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH2", AFE_CONN39,
				    I_ADDA_UL_CH2, 1, 0),
};

static const struct snd_kcontrol_new memif_ul_mono_1_mix[] = {
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH1", AFE_CONN12,
				    I_ADDA_UL_CH1, 1, 0),
	SOC_DAPM_SINGLE_AUTODISABLE("ADDA_UL_CH2", AFE_CONN12,
				    I_ADDA_UL_CH2, 1, 0),
};

static const struct snd_soc_dapm_widget mt8183_memif_widgets[] = {
	/* memif */
	SND_SOC_DAPM_MIXER("UL1_CH1", SND_SOC_NOPM, 0, 0,
			   memif_ul1_ch1_mix, ARRAY_SIZE(memif_ul1_ch1_mix)),
	SND_SOC_DAPM_MIXER("UL1_CH2", SND_SOC_NOPM, 0, 0,
			   memif_ul1_ch2_mix, ARRAY_SIZE(memif_ul1_ch2_mix)),

	SND_SOC_DAPM_MIXER("UL2_CH1", SND_SOC_NOPM, 0, 0,
			   memif_ul2_ch1_mix, ARRAY_SIZE(memif_ul2_ch1_mix)),
	SND_SOC_DAPM_MIXER("UL2_CH2", SND_SOC_NOPM, 0, 0,
			   memif_ul2_ch2_mix, ARRAY_SIZE(memif_ul2_ch2_mix)),

	SND_SOC_DAPM_MIXER("UL3_CH1", SND_SOC_NOPM, 0, 0,
			   memif_ul3_ch1_mix, ARRAY_SIZE(memif_ul3_ch1_mix)),
	SND_SOC_DAPM_MIXER("UL3_CH2", SND_SOC_NOPM, 0, 0,
			   memif_ul3_ch2_mix, ARRAY_SIZE(memif_ul3_ch2_mix)),

	SND_SOC_DAPM_MIXER("UL4_CH1", SND_SOC_NOPM, 0, 0,
			   memif_ul4_ch1_mix, ARRAY_SIZE(memif_ul4_ch1_mix)),
	SND_SOC_DAPM_MIXER("UL4_CH2", SND_SOC_NOPM, 0, 0,
			   memif_ul4_ch2_mix, ARRAY_SIZE(memif_ul4_ch2_mix)),

	SND_SOC_DAPM_MIXER("UL_MONO_1_CH1", SND_SOC_NOPM, 0, 0,
			   memif_ul_mono_1_mix,
			   ARRAY_SIZE(memif_ul_mono_1_mix)),
};

static const struct snd_soc_dapm_route mt8183_memif_routes[] = {
	/* capture */
	{"UL1", NULL, "UL1_CH1"},
	{"UL1", NULL, "UL1_CH2"},
	{"UL1_CH1", "ADDA_UL_CH1", "ADDA Capture"},
	{"UL1_CH2", "ADDA_UL_CH2", "ADDA Capture"},
	{"UL1_CH1", "I2S0_CH1", "I2S0"},
	{"UL1_CH2", "I2S0_CH2", "I2S0"},

	{"UL2", NULL, "UL2_CH1"},
	{"UL2", NULL, "UL2_CH2"},
	{"UL2_CH1", "ADDA_UL_CH1", "ADDA Capture"},
	{"UL2_CH2", "ADDA_UL_CH2", "ADDA Capture"},
	{"UL2_CH1", "I2S2_CH1", "I2S2"},
	{"UL2_CH2", "I2S2_CH2", "I2S2"},

	{"UL3", NULL, "UL3_CH1"},
	{"UL3", NULL, "UL3_CH2"},
	{"UL3_CH1", "ADDA_UL_CH1", "ADDA Capture"},
	{"UL3_CH2", "ADDA_UL_CH2", "ADDA Capture"},
	{"UL3_CH1", "I2S2_CH1", "I2S2"},
	{"UL3_CH2", "I2S2_CH2", "I2S2"},

	{"UL4", NULL, "UL4_CH1"},
	{"UL4", NULL, "UL4_CH2"},
	{"UL4_CH1", "ADDA_UL_CH1", "ADDA Capture"},
	{"UL4_CH2", "ADDA_UL_CH2", "ADDA Capture"},

	{"UL_MONO_1", NULL, "UL_MONO_1_CH1"},
	{"UL_MONO_1_CH1", "ADDA_UL_CH1", "ADDA Capture"},
	{"UL_MONO_1_CH1", "ADDA_UL_CH2", "ADDA Capture"},
};

static const struct snd_soc_component_driver mt8183_afe_pcm_dai_component = {
	.name = "mt8183-afe-pcm-dai",
};

#define MT8183_MEMIF_BASE(_id, _en_reg, _fs_reg, _mono_reg)    \
	[MT8183_MEMIF_##_id] = { \
		.name = #_id,				\
		.id = MT8183_MEMIF_##_id,		\
		.reg_ofs_base = AFE_##_id##_BASE,	\
		.reg_ofs_cur = AFE_##_id##_CUR,		\
		.reg_ofs_end = AFE_##_id##_END,		\
		.reg_ofs_base_msb = AFE_##_id##_BASE_MSB,	\
		.reg_ofs_cur_msb = AFE_##_id##_CUR_MSB,		\
		.reg_ofs_end_msb = AFE_##_id##_END_MSB,		\
		.fs_reg = (_fs_reg),			\
		.fs_shift = _id##_MODE_SFT,		\
		.fs_maskbit = _id##_MODE_MASK,		\
		.mono_reg = (_mono_reg),		\
		.mono_shift = _id##_DATA_SFT,		\
		.enable_reg = (_en_reg),		\
		.enable_shift = _id##_ON_SFT,		\
		.hd_reg = AFE_MEMIF_HD_MODE,		\
		.hd_align_reg = AFE_MEMIF_HDALIGN,	\
		.hd_shift = _id##_HD_SFT,		\
		.hd_align_mshift = _id##_HD_ALIGN_SFT,	\
		.agent_disable_reg = -1,		\
		.agent_disable_shift = -1,		\
		.msb_reg = -1,				\
		.msb_shift = -1,			\
	}

#define MT8183_MEMIF(_id, _fs_reg, _mono_reg) \
		MT8183_MEMIF_BASE(_id, AFE_DAC_CON1, _fs_reg, _mono_reg)

/* For convenience with macros: missing register fields */
#define MOD_DAI_DATA_SFT	-1
#define HDMI_MODE_SFT		-1
#define HDMI_MODE_MASK		-1
#define HDMI_DATA_SFT		-1
#define HDMI_ON_SFT		-1

/* For convenience with macros: register name differences */
#define AFE_VUL12_BASE		AFE_VUL_D2_BASE
#define AFE_VUL12_CUR		AFE_VUL_D2_CUR
#define AFE_VUL12_END		AFE_VUL_D2_END
#define AFE_VUL12_BASE_MSB	AFE_VUL_D2_BASE_MSB
#define AFE_VUL12_CUR_MSB	AFE_VUL_D2_CUR_MSB
#define AFE_VUL12_END_MSB	AFE_VUL_D2_END_MSB
#define AWB2_HD_ALIGN_SFT	AWB2_ALIGN_SFT
#define VUL12_DATA_SFT		VUL12_MONO_SFT
#define AFE_HDMI_BASE		AFE_HDMI_OUT_BASE
#define AFE_HDMI_CUR		AFE_HDMI_OUT_CUR
#define AFE_HDMI_END		AFE_HDMI_OUT_END
#define AFE_HDMI_BASE_MSB	AFE_HDMI_OUT_BASE_MSB
#define AFE_HDMI_CUR_MSB	AFE_HDMI_OUT_CUR_MSB
#define AFE_HDMI_END_MSB	AFE_HDMI_OUT_END_MSB

static const struct mtk_base_memif_data memif_data[MT8183_MEMIF_NUM] = {
	/*
	 * MT6785 stock DL1 layout (recovered from the stock ELF memif_data
	 * table at 0xffffff8008fedaa0, entry 0):
	 *   base/cur/end = 0x54/0x5c/0x64, msb = 0x50/0x58/0x60
	 *   fs = 0x4c bit24..27, mono = 0x4c bit8
	 *   enable = AFE_DAC_CON0 (0x10) bit4
	 * The MT8183 defaults are different and make DL1 point at the
	 * stock I2S3_CON (0x40) window.
	 */
	[MT8183_MEMIF_DL1] = {
		.name = "DL1",
		.id = MT8183_MEMIF_DL1,
		.reg_ofs_base = 0x54,
		.reg_ofs_cur = 0x5c,
		.reg_ofs_end = 0x64,
		.reg_ofs_base_msb = 0x50,
		.reg_ofs_cur_msb = 0x58,
		.reg_ofs_end_msb = 0x60,
		.fs_reg = 0x4c,
		.fs_shift = 24,
		.fs_maskbit = 0xf,
		.mono_reg = 0x4c,
		.mono_shift = 8,
		.mono_invert = 0,
		.quad_ch_reg = 0,
		.quad_ch_mask = 0,
		.quad_ch_shift = 0,
		.int_odd_flag_reg = -1,
		.int_odd_flag_shift = -1,
		.enable_reg = 0x10,
		.enable_shift = 4,
		.hd_reg = -1,
		.hd_shift = -1,
		.hd_align_reg = 0,
		.hd_align_mshift = 0,
		.msb_reg = -1,
		.msb_shift = -1,
		.msb_end_reg = 0,
		.msb_end_shift = 0,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
		.ch_num_reg = 0x4c,
		.ch_num_shift = 12,
		.ch_num_maskbit = 0x7,
	},
	MT8183_MEMIF(DL2, AFE_DAC_CON1, AFE_DAC_CON1),
	MT8183_MEMIF(DL3, AFE_DAC_CON2, AFE_DAC_CON1),
	MT8183_MEMIF(VUL2, AFE_DAC_CON2, AFE_DAC_CON2),
	MT8183_MEMIF(AWB, AFE_DAC_CON1, AFE_DAC_CON1),
	MT8183_MEMIF(AWB2, AFE_DAC_CON2, AFE_DAC_CON2),
	/*
	 * MT6785 stock VUL12（AFE_VUL12_CON0 0x374）：
	 * MT6785 stock VUL12 (AFE_VUL12_CON0 0x374):
	 *   base/cur/end = 0x37c/0x384/0x38c
	 *   msb = 0x378/0x380/0x388
	 *   fs = 0x374 bit24..27，mono = 0x374 bit8，
	 *   fs = 0x374 bit24..27, mono = 0x374 bit8,
	 *   4ch = 0x374 bit11，hd = 0x374 bit0..1，halign = bit4
	 *   4ch = 0x374 bit11, hd = 0x374 bit0..1, halign = bit4
	 *   enable = AFE_DAC_CON0 (0x10) bit31
	 * 注意 0x84/0x8c/0x94/0x9c 是 DL3 播放 memif，不是 VUL12；
	 * Note 0x84/0x8c/0x94/0x9c are DL3 playback memifs, not VUL12;
	 * 用错布局会导致录音 DMA 全 0。
	 * using the wrong layout makes recording DMA all zeros.
	 */
	[MT8183_MEMIF_VUL12] = {
		.name = "VUL12",
		.id = MT8183_MEMIF_VUL12,
		.reg_ofs_base = 0x37c,
		.reg_ofs_cur = 0x384,
		.reg_ofs_end = 0x38c,
		.reg_ofs_base_msb = 0x378,
		.reg_ofs_cur_msb = 0x380,
		.reg_ofs_end_msb = 0x388,
		.fs_reg = 0x374,
		.fs_shift = 24,
		.fs_maskbit = 0xf,
		.mono_reg = 0x374,
		.mono_shift = 8,
		.mono_invert = 0,
		.quad_ch_reg = 0x374,
		.quad_ch_mask = 0x1,
		.quad_ch_shift = 11,
		.int_odd_flag_reg = -1,
		.int_odd_flag_shift = -1,
		.enable_reg = 0x10,
		.enable_shift = 31,
		.hd_reg = 0x374,
		.hd_shift = 0,
		.hd_align_reg = 0x374,
		.hd_align_mshift = 4,
		.msb_reg = -1,
		.msb_shift = -1,
		.msb_end_reg = 0,
		.msb_end_shift = 0,
		.agent_disable_reg = -1,
		.agent_disable_shift = -1,
	},
	MT8183_MEMIF(MOD_DAI, AFE_DAC_CON1, -1),
	/* enable control in tdm for sync start */
	MT8183_MEMIF_BASE(HDMI, -1, -1, -1),
};

#define MT8183_AFE_IRQ_BASE(_id, _fs_reg, _fs_shift, _fs_maskbit)	\
	[MT8183_IRQ_##_id] = {	\
		.id = MT8183_IRQ_##_id,			\
		.irq_cnt_reg = AFE_IRQ_MCU_CNT##_id,	\
		.irq_cnt_shift = 0,			\
		.irq_cnt_maskbit = 0x3ffff,		\
		.irq_fs_reg = _fs_reg,			\
		.irq_fs_shift = _fs_shift,		\
		.irq_fs_maskbit = _fs_maskbit,		\
		.irq_en_reg = AFE_IRQ_MCU_CON0,		\
		.irq_en_shift = IRQ##_id##_MCU_ON_SFT,	\
		.irq_clr_reg = AFE_IRQ_MCU_CLR,		\
		.irq_clr_shift = IRQ##_id##_MCU_CLR_SFT,	\
	}

#define MT8183_AFE_IRQ(_id) \
	MT8183_AFE_IRQ_BASE(_id, AFE_IRQ_MCU_CON1 + _id / 8 * 4,	\
			    IRQ##_id##_MCU_MODE_SFT,	\
			    IRQ##_id##_MCU_MODE_MASK)

#define MT8183_AFE_IRQ_NOFS(_id) MT8183_AFE_IRQ_BASE(_id, -1, -1, -1)

static const struct mtk_base_irq_data irq_data[MT8183_IRQ_NUM] = {
	MT8183_AFE_IRQ(0),
	MT8183_AFE_IRQ(1),
	MT8183_AFE_IRQ(2),
	MT8183_AFE_IRQ(3),
	MT8183_AFE_IRQ(4),
	MT8183_AFE_IRQ(5),
	MT8183_AFE_IRQ(6),
	MT8183_AFE_IRQ(7),
	MT8183_AFE_IRQ_NOFS(8),
	MT8183_AFE_IRQ(11),
	MT8183_AFE_IRQ(12),
};

static bool mt8183_is_volatile_reg(struct device *dev, unsigned int reg)
{
	return true;
}

static const struct regmap_config mt8183_afe_regmap_config = {
	.reg_bits = 32,
	.reg_stride = 4,
	.val_bits = 32,

	.volatile_reg = mt8183_is_volatile_reg,

	.max_register = AFE_MAX_REGISTER,
	.num_reg_defaults_raw = AFE_MAX_REGISTER,

	.cache_type = REGCACHE_FLAT,
};

static irqreturn_t mt8183_afe_irq_handler(int irq_id, void *dev)
{
	struct mtk_base_afe *afe = dev;
	struct mtk_base_afe_irq *irq;
	unsigned int status;
	unsigned int status_mcu;
	unsigned int mcu_en;
	int ret;
	int i;
	irqreturn_t irq_ret = IRQ_HANDLED;

	/* get irq that is sent to MCU */
	regmap_read(afe->regmap, AFE_IRQ_MCU_EN, &mcu_en);

	ret = regmap_read(afe->regmap, AFE_IRQ_MCU_STATUS, &status);
	/* only care IRQ which is sent to MCU */
	status_mcu = status & mcu_en & AFE_IRQ_STATUS_BITS;

	if (ret || status_mcu == 0) {
		dev_err(afe->dev, "%s(), irq status err, ret %d, status 0x%x, mcu_en 0x%x\n",
			__func__, ret, status, mcu_en);

		irq_ret = IRQ_NONE;
		goto err_irq;
	}

	for (i = 0; i < MT8183_MEMIF_NUM; i++) {
		struct mtk_base_afe_memif *memif = &afe->memif[i];

		if (!memif->substream)
			continue;

		if (memif->irq_usage < 0)
			continue;

		irq = &afe->irqs[memif->irq_usage];

		if (status_mcu & (1 << irq->irq_data->irq_en_shift))
			snd_pcm_period_elapsed(memif->substream);
	}

err_irq:
	/* clear irq */
	regmap_write(afe->regmap,
		     AFE_IRQ_MCU_CLR,
		     status_mcu);

	return irq_ret;
}

static int mt8183_afe_runtime_suspend(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt8183_afe_private *afe_priv = afe->platform_priv;
	unsigned int value;
	int ret;

	/* Never power down while a PCM stream is in use: genpd can call
	 * this while the AFE regmap is needed by hw_params/trigger. */
	if (afe->active_streams)
		return 0;

	if (!afe->regmap || afe_priv->pm_runtime_bypass_reg_ctl)
		goto skip_regmap;

	/* disable AFE */
	regmap_update_bits(afe->regmap, AFE_DAC_CON0, AFE_ON_MASK_SFT, 0x0);

	ret = regmap_read_poll_timeout(afe->regmap,
				       AFE_DAC_MON,
				       value,
				       (value & AFE_ON_RETM_MASK_SFT) == 0,
				       20,
				       1 * 1000 * 1000);
	if (ret)
		dev_warn(afe->dev, "%s(), ret %d\n", __func__, ret);

	/* make sure all irq status are cleared, twice intended */
	regmap_update_bits(afe->regmap, AFE_IRQ_MCU_CLR, 0xffff, 0xffff);
	regmap_update_bits(afe->regmap, AFE_IRQ_MCU_CLR, 0xffff, 0xffff);

	/* cache only */
	regcache_cache_only(afe->regmap, true);
	regcache_mark_dirty(afe->regmap);

skip_regmap:
	return mt8183_afe_disable_clock(afe);
}

static int mt8183_afe_runtime_resume(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt8183_afe_private *afe_priv = afe->platform_priv;
	int ret;

	ret = mt8183_afe_enable_clock(afe);
	if (ret)
		return ret;

	if (!afe->regmap || afe_priv->pm_runtime_bypass_reg_ctl)
		goto skip_regmap;

	regcache_cache_only(afe->regmap, false);
	regcache_sync(afe->regmap);

	/* enable audio sys DCM for power saving */
	regmap_update_bits(afe->regmap, AUDIO_TOP_CON0, 0x1 << 29, 0x1 << 29);

	/* force cpu use 8_24 format when writing 32bit data */
	regmap_update_bits(afe->regmap, AFE_MEMIF_MSB,
			   CPU_HD_ALIGN_MASK_SFT, 0 << CPU_HD_ALIGN_SFT);

	/* set all output port to 24bit */
	regmap_write(afe->regmap, AFE_CONN_24BIT, 0xffffffff);
	regmap_write(afe->regmap, AFE_CONN_24BIT_1, 0xffffffff);

	/* enable AFE */
	regmap_update_bits(afe->regmap, AFE_DAC_CON0, 0x1, 0x1);

skip_regmap:
	return 0;
}

/* AFE registers actually touched by the MT8183/MT6785 AFE and machine
 * drivers.  Snapshot only these instead of sweeping 0..AFE_MAX_REGISTER:
 * the full sweep also reads undefined holes and ASRC blocks whose clocks
 * may be off and can wedge the bus on system suspend/resume. */
static const u16 mt8183_afe_suspend_regs[] = {
	0x0000, /* AUDIO_TOP_CON0 */
	0x0010, /* AFE_DAC_CON0 */
	0x0018, /* AFE_I2S_CON */
	0x0020, /* AFE_CONN0 */
	0x0024, /* AFE_CONN1 */
	0x002c, /* AFE_CONN3 */
	0x0030, /* AFE_CONN4 */
	0x0034, /* AFE_I2S_CON1 */
	0x0038, /* AFE_I2S_CON2 */
	0x0040, /* AFE_I2S_CON3 */
	0x004c, /* AFE_DAC_CON1 */
	0x005c, /* AFE_CONN5 */
	0x006c, /* AFE_CONN_24BIT */
	0x00bc, /* AFE_CONN6 */
	0x00cc, /* AFE_MEMIF_MSB */
	0x0108, /* AFE_ADDA_DL_SRC2_CON0 */
	0x010c, /* AFE_ADDA_DL_SRC2_CON1 */
	0x0114, /* AFE_ADDA_UL_SRC_CON0 */
	0x0120, /* AFE_ADDA_TOP_CON0 */
	0x0124, /* AFE_ADDA_UL_DL_CON0 */
	0x0260, /* AFE_ADDA_PREDIS_CON0 */
	0x0264, /* AFE_ADDA_PREDIS_CON1 */
	0x0290, /* AFE_ADDA_IIR_COEF_02_01 */
	0x0294, /* AFE_ADDA_IIR_COEF_04_03 */
	0x0298, /* AFE_ADDA_IIR_COEF_06_05 */
	0x029c, /* AFE_ADDA_IIR_COEF_08_07 */
	0x02a0, /* AFE_ADDA_IIR_COEF_10_09 */
	0x02e0, /* AFE_DAC_CON2 */
	0x02e4, /* AFE_IRQ_MCU_CON1 */
	0x02ec, /* AFE_DAC_MON */
	0x0350, /* AFE_VUL_D2_BASE */
	0x0358, /* AFE_VUL_D2_END */
	0x035c, /* AFE_VUL_D2_CUR */
	0x0370, /* AFE_HDMI_OUT_CON0 */
	0x0374, /* AFE_HDMI_OUT_BASE */
	0x0378, /* AFE_HDMI_OUT_CUR */
	0x037c, /* AFE_HDMI_OUT_END */
	0x0390, /* AFE_HDMI_CONN0 */
	0x03a0, /* AFE_IRQ_MCU_CON0 */
	0x03a4, /* AFE_IRQ_MCU_STATUS */
	0x03a8, /* AFE_IRQ_MCU_CLR */
	0x03b4, /* AFE_IRQ_MCU_EN */
	0x03f0, /* AFE_APLL1_TUNER_CFG */
	0x03f4, /* AFE_APLL2_TUNER_CFG */
	0x03f8, /* AFE_MEMIF_HD_MODE */
	0x03fc, /* AFE_MEMIF_HDALIGN */
	0x0408, /* AFE_CONN33 */
	0x0420, /* AFE_CONN7 */
	0x0438, /* AFE_CONN8 */
	0x044c, /* AFE_CONN12 */
	0x0460, /* AFE_CONN17 */
	0x0464, /* AFE_CONN18 */
	0x0470, /* AFE_CONN21 */
	0x0474, /* AFE_CONN22 */
	0x047c, /* AFE_CONN24 */
	0x04b8, /* AFE_CONN27 */
	0x04bc, /* AFE_CONN28 */
	0x04c0, /* AFE_CONN29 */
	0x04c4, /* AFE_CONN30 */
	0x04c8, /* AFE_CONN31 */
	0x04cc, /* AFE_CONN32 */
	0x0548, /* AFE_TDM_CON1 */
	0x054c, /* AFE_TDM_CON2 */
	0x0994, /* AFE_CONN_24BIT_1 */
	0x09ac, /* AFE_CONN38 */
	0x09c0, /* AFE_CONN39 */
	0x09f8, /* AFE_I2S_CON4 */
	0x0b80, /* AFE_VUL_D2_BASE_MSB */
	0x0b88, /* AFE_VUL_D2_END_MSB */
	0x0b8c, /* AFE_VUL_D2_CUR_MSB */
	0x0ba4, /* AFE_HDMI_OUT_BASE_MSB */
	0x0ba8, /* AFE_HDMI_OUT_CUR_MSB */
	0x0bac, /* AFE_HDMI_OUT_END_MSB */
	0x0c50, /* AFE_ADDA_DL_SDM_DCCOMP_CON */
	0x0dd0, /* AFE_HD_ENGEN_ENABLE */
	0x0e00, /* AFE_ADDA_MTKAIF_CFG0 */
	0x0e20, /* AFE_ADDA_MTKAIF_RX_CFG0 */
	0x0e28, /* AFE_ADDA_MTKAIF_RX_CFG2 */
	0x0e40, /* AFE_AUD_PAD_TOP */
};

static int mt8183_afe_system_suspend(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt8183_afe_private *afe_priv = afe->platform_priv;
	unsigned int i;
	u32 val;
	int ret;

	if (!afe->regmap || !afe_priv->suspend_regs)
		return 0;

	for (i = 0; i < ARRAY_SIZE(mt8183_afe_suspend_regs); i++) {
		unsigned int reg = mt8183_afe_suspend_regs[i];

		ret = regmap_read(afe->regmap, reg, &val);
		if (!ret)
			afe_priv->suspend_regs[reg / 4] = val;
	}
	dev_info(afe->dev, "AFE: saved registers for system suspend\n");
	return 0;
}

static int mt8183_afe_system_resume(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct mt8183_afe_private *afe_priv = afe->platform_priv;
	unsigned int i;
	u32 reg;
	int ret;

	if (!afe->regmap || !afe_priv->suspend_regs)
		return 0;

	/* The AUDIO power domain is powered off in deep suspend; restore the
	 * saved AFE configuration registers, then re-apply the always-on
	 * baseline bits (AFE_ON, DCM, 24-bit output and AFE_CONN_24BIT). */
	for (i = 0; i < ARRAY_SIZE(mt8183_afe_suspend_regs); i++) {
		unsigned int off = mt8183_afe_suspend_regs[i];
		u32 val = afe_priv->suspend_regs[off / 4];

		if (val)
			regmap_write(afe->regmap, off, val);
	}
	regmap_update_bits(afe->regmap, AUDIO_TOP_CON0, 1U << 29, 1U << 29);
	regmap_update_bits(afe->regmap, AFE_MEMIF_MSB,
			   CPU_HD_ALIGN_MASK_SFT, 0);
	regmap_write(afe->regmap, AFE_CONN_24BIT, 0xffffffff);
	regmap_write(afe->regmap, AFE_CONN_24BIT_1, 0xffffffff);
	regmap_update_bits(afe->regmap, AFE_DAC_CON0, AFE_ON_MASK_SFT,
			   AFE_ON_MASK_SFT);
	ret = regmap_read(afe->regmap, AFE_DAC_CON0, &reg);
	dev_info(afe->dev, "AFE: restored registers after resume, DAC_CON0=0x%x ret=%d\n",
		 reg, ret);
	return 0;
}

static int mt8183_dai_memif_register(struct mtk_base_afe *afe)
{
	struct mtk_base_afe_dai *dai;

	dai = devm_kzalloc_obj(afe->dev, *dai);
	if (!dai)
		return -ENOMEM;

	list_add(&dai->list, &afe->sub_dais);

	dai->dai_drivers = mt8183_memif_dai_driver;
	dai->num_dai_drivers = ARRAY_SIZE(mt8183_memif_dai_driver);

	dai->dapm_widgets = mt8183_memif_widgets;
	dai->num_dapm_widgets = ARRAY_SIZE(mt8183_memif_widgets);
	dai->dapm_routes = mt8183_memif_routes;
	dai->num_dapm_routes = ARRAY_SIZE(mt8183_memif_routes);
	return 0;
}

typedef int (*dai_register_cb)(struct mtk_base_afe *);
static const dai_register_cb dai_register_cbs[] = {
	mt8183_dai_adda_register,
	mt8183_dai_i2s_register,
	mt8183_dai_pcm_register,
	mt8183_dai_tdm_register,
	mt8183_dai_hostless_register,
	mt8183_dai_memif_register,
};

static int mt8183_afe_pcm_dev_probe(struct platform_device *pdev)
{
	struct mtk_base_afe *afe;
	struct mt8183_afe_private *afe_priv;
	struct device *dev = &pdev->dev;
	struct reset_control *rstc;
	int i, irq_id, ret;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(34));
	if (ret)
		return ret;

	afe = devm_kzalloc_obj(dev, *afe);
	if (!afe)
		return -ENOMEM;
	platform_set_drvdata(pdev, afe);

	afe->platform_priv = devm_kzalloc_obj(dev, *afe_priv);
	if (!afe->platform_priv)
		return -ENOMEM;

	afe_priv = afe->platform_priv;
	afe_priv->suspend_regs = devm_kcalloc(dev, AFE_MAX_REGISTER / 4 + 1,
					      sizeof(u32), GFP_KERNEL);
	if (!afe_priv->suspend_regs)
		return -ENOMEM;
	afe->dev = dev;

	ret = devm_of_reserved_mem_device_init(dev);
	if (ret) {
		dev_info(dev, "no reserved memory found, pre-allocating buffers instead\n");
		afe->preallocate_buffers = true;
	}

	/* initial audio related clock */
	ret = mt8183_init_clock(afe);
	if (ret)
		return ret;

	pm_runtime_enable(dev);
	/* Debug: never runtime-suspend the AFE, genpd stays on. */
	pm_runtime_forbid(dev);

	/* regmap init */
	afe->regmap = syscon_node_to_regmap(dev->parent->of_node);
	if (IS_ERR(afe->regmap)) {
		dev_err(dev, "could not get regmap from parent\n");
		ret = PTR_ERR(afe->regmap);
		goto err_pm_disable;
	}
	ret = regmap_attach_dev(dev, afe->regmap, &mt8183_afe_regmap_config);
	if (ret) {
		dev_warn(dev, "regmap_attach_dev fail, ret %d\n", ret);
		goto err_pm_disable;
	}

	rstc = devm_reset_control_get(dev, "audiosys");
	if (IS_ERR(rstc)) {
		ret = PTR_ERR(rstc);
		dev_err(dev, "could not get audiosys reset:%d\n", ret);
		goto err_pm_disable;
	}

	ret = reset_control_reset(rstc);
	if (ret) {
		dev_err(dev, "failed to trigger audio reset:%d\n", ret);
		goto err_pm_disable;
	}
	ret = reset_control_deassert(rstc);
	if (ret) {
		dev_err(dev, "failed to deassert audio reset:%d\n", ret);
		goto err_pm_disable;
	}

	/* enable clock for regcache get default value from hw */
	afe_priv->pm_runtime_bypass_reg_ctl = true;
	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		afe_priv->pm_runtime_bypass_reg_ctl = false;
		goto err_pm_disable;
	}

	ret = regmap_reinit_cache(afe->regmap, &mt8183_afe_regmap_config);
	pm_runtime_put_sync(dev);
	afe_priv->pm_runtime_bypass_reg_ctl = false;

	if (ret) {
		dev_err(dev, "regmap_reinit_cache fail, ret %d\n", ret);
		goto err_pm_disable;
	}

	/*
	 * AFE runtime PM 在 probe 阶段被 forbid 常开，且上面的首次 resume
	 * AFE runtime PM is forced on (forbidden) during probe, and the first resume above
	 * 走了 bypass_reg_ctl 分支，只开了时钟、没有配置硬件。这里补做
	 * took the bypass_reg_ctl branch, only enabling clocks without configuring hardware. Do the
	 * 寄存器初始化，否则第一次打开 PCM 时 AFE_ON 仍为 0，VUL12 DMA
	 * register initialization here, otherwise on first PCM open AFE_ON is still 0 and VUL12 DMA
	 * 不运行，arecord 会在 550ms 后超时。
	 * does not run, causing arecord to time out after 550ms.
	 */
	regmap_update_bits(afe->regmap, AUDIO_TOP_CON0,
			   0x1 << 29, 0x1 << 29);
	regmap_update_bits(afe->regmap, AFE_MEMIF_MSB,
			   CPU_HD_ALIGN_MASK_SFT, 0 << CPU_HD_ALIGN_SFT);
	regmap_write(afe->regmap, AFE_CONN_24BIT, 0xffffffff);
	regmap_write(afe->regmap, AFE_CONN_24BIT_1, 0xffffffff);
	regmap_update_bits(afe->regmap, AFE_DAC_CON0, 0x1, 0x1);

	/*
	 * Leave the cache online here.  The AFE is runtime-suspended by the
	 * pm_runtime_put_sync() above; a later runtime_suspend (bypass is now
	 * false) will switch the cache off cleanly.  Forcing cache-only while
	 * the regmap still has cache_bypass set triggers the regcache WARN and
	 * makes the machine driver's DAPM reads fail with -EBUSY during card
	 * registration.
	 */

	/* init memif */
	afe->memif_size = MT8183_MEMIF_NUM;
	afe->memif = devm_kzalloc_objs(dev, *afe->memif, afe->memif_size);
	if (!afe->memif) {
		ret = -ENOMEM;
		goto err_pm_disable;
	}

	for (i = 0; i < afe->memif_size; i++) {
		afe->memif[i].data = &memif_data[i];
		afe->memif[i].irq_usage = -1;
	}

	afe->memif[MT8183_MEMIF_HDMI].irq_usage = MT8183_IRQ_8;
	afe->memif[MT8183_MEMIF_HDMI].const_irq = 1;

	mutex_init(&afe->irq_alloc_lock);

	/* init memif */
	/* irq initialize */
	afe->irqs_size = MT8183_IRQ_NUM;
	afe->irqs = devm_kzalloc_objs(dev, *afe->irqs, afe->irqs_size);
	if (!afe->irqs) {
		ret = -ENOMEM;
		goto err_pm_disable;
	}

	for (i = 0; i < afe->irqs_size; i++)
		afe->irqs[i].irq_data = &irq_data[i];

	/* request irq */
	irq_id = platform_get_irq(pdev, 0);
	if (irq_id < 0) {
		ret = irq_id;
		goto err_pm_disable;
	}

	ret = devm_request_irq(dev, irq_id, mt8183_afe_irq_handler,
			       IRQF_TRIGGER_NONE, "asys-isr", (void *)afe);
	if (ret)
		goto err_pm_disable;

	/* init sub_dais */
	INIT_LIST_HEAD(&afe->sub_dais);

	for (i = 0; i < ARRAY_SIZE(dai_register_cbs); i++) {
		ret = dai_register_cbs[i](afe);
		if (ret) {
			dev_warn(dev, "dai register i %d fail, ret %d\n",
				 i, ret);
			goto err_pm_disable;
		}
	}

	/* init dai_driver and component_driver */
	ret = mtk_afe_combine_sub_dai(afe);
	if (ret) {
		dev_warn(dev, "mtk_afe_combine_sub_dai fail, ret %d\n", ret);
		goto err_pm_disable;
	}

	afe->mtk_afe_hardware = &mt8183_afe_hardware;
	afe->memif_fs = mt8183_memif_fs;
	afe->irq_fs = mt8183_irq_fs;

	afe->runtime_resume = mt8183_afe_runtime_resume;
	afe->runtime_suspend = mt8183_afe_runtime_suspend;

	/* register component */
	ret = devm_snd_soc_register_component(dev, &mtk_afe_pcm_platform,
					      NULL, 0);
	if (ret) {
		dev_warn(dev, "err_platform\n");
		goto err_pm_disable;
	}

	ret = devm_snd_soc_register_component(dev, &mt8183_afe_pcm_dai_component,
					      afe->dai_drivers,
					      afe->num_dai_drivers);
	if (ret) {
		dev_warn(dev, "err_dai_component\n");
		goto err_pm_disable;
	}

	return ret;

err_pm_disable:
	pm_runtime_disable(dev);
	return ret;
}

static void mt8183_afe_pcm_dev_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;

	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		mt8183_afe_runtime_suspend(dev);
}

static const struct of_device_id mt8183_afe_pcm_dt_match[] = {
	{ .compatible = "mediatek,mt8183-audio", },
	{ .compatible = "mediatek,mt6785-sound", },
	{},
};
MODULE_DEVICE_TABLE(of, mt8183_afe_pcm_dt_match);

static const struct dev_pm_ops mt8183_afe_pm_ops = {
	RUNTIME_PM_OPS(mt8183_afe_runtime_suspend,
		       mt8183_afe_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(mt8183_afe_system_suspend,
				mt8183_afe_system_resume)
};

static struct platform_driver mt8183_afe_pcm_driver = {
	.driver = {
		   .name = "mt8183-audio",
		   .of_match_table = mt8183_afe_pcm_dt_match,
		   .pm = pm_ptr(&mt8183_afe_pm_ops),
	},
	.probe = mt8183_afe_pcm_dev_probe,
	.remove = mt8183_afe_pcm_dev_remove,
};

module_platform_driver(mt8183_afe_pcm_driver);

MODULE_DESCRIPTION("Mediatek ALSA SoC AFE platform driver for 8183");
MODULE_AUTHOR("KaiChieh Chuang <kaichieh.chuang@mediatek.com>");
MODULE_LICENSE("GPL v2");
