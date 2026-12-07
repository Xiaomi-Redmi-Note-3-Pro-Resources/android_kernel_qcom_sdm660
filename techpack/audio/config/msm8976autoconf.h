/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * msm8976 builds only what boots the ADSP: its sensors run there.
 * Keep in step with msm8976auto.conf.
 */
#define CONFIG_MSM_QDSP6_APRV2_RPMSG 1
#define CONFIG_MSM_ADSP_LOADER 1
