/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Multi-value mixer controls (SOC_SINGLE_MULTI_EXT) as the msm-5.4 ASoC
 * core reported them.
 *
 * The 6.12 ASoC core has no snd_soc_info_multi_ext(), so the files that
 * define their own SOC_SINGLE_MULTI_EXT() put xcount in .max and xmax in
 * .platform_max of a struct soc_mixer_control. snd_soc_info_volsw() then
 * reports one value (two for a stereo control) with a maximum of
 * min(xcount, xmax), and the 5.4 audio HALs fail every control they write
 * as an array: tinyalsa's mixer_ctl_set_array() refuses more values than
 * the control reports. "App Type Config" (num_app_types + 3 values per
 * application type) then never reaches msm_routing_put_app_type_cfg_control(),
 * so every stream falls back to app_type_cfg[0] ("App type not available,
 * fallback to default") with no bit width, and "Backend Device Channel Map",
 * "Playback Device Channel Map", "Device PP Params", "Audio Effect",
 * "App Type Gain", "Voip Tx Mute", "Voip Rx Gain" and "Display Port RX
 * DEVICE IDX" are cut to one value.
 *
 * With CONFIG_AUDIO_QGKI (the 5.4 HAL ABI) the info callback below reports
 * what msm-5.4 snd_soc_info_multi_ext() did: xcount values in [0, xmax],
 * a boolean when xmax is 1 (unless the name ends in " Volume"). Without it
 * the controls keep the snd_soc_info_volsw() behaviour of the base tree.
 */

#ifndef __MSM_SOC_MULTI_EXT_H__
#define __MSM_SOC_MULTI_EXT_H__

#include <linux/kconfig.h>
#include <linux/string.h>
#include <sound/control.h>
#include <sound/soc.h>

#if IS_ENABLED(CONFIG_AUDIO_QGKI)
static inline int msm_soc_info_multi_ext(struct snd_kcontrol *kcontrol,
					 struct snd_ctl_elem_info *uinfo)
{
	struct soc_mixer_control *mc =
		(struct soc_mixer_control *)kcontrol->private_value;
	/* SOC_SINGLE_MULTI_EXT(): .max = xcount, .platform_max = xmax */
	int platform_max = mc->platform_max;

	if (platform_max == 1 && !strnstr(kcontrol->id.name, " Volume", 30))
		uinfo->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	else
		uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;

	uinfo->count = mc->max;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = platform_max;
	return 0;
}
#define MSM_SOC_INFO_MULTI_EXT	msm_soc_info_multi_ext
#else
#define MSM_SOC_INFO_MULTI_EXT	snd_soc_info_volsw
#endif /* CONFIG_AUDIO_QGKI */

#endif /* __MSM_SOC_MULTI_EXT_H__ */
