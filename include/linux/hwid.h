// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2021 XiaoMi, Inc.
 * Copyright (C) 2022 The LineageOS Project
 */

#ifndef __HWID_H__
#define __HWID_H__

#include <linux/types.h>

#define MAX_PRODUCT_SIZE            16
#define MAX_REVIRSION_SIZE          8
#define MAX_COUNTRY_SIZE            8

#define HARDWARE_PROJECT_UNKNOWN    0
#define HARDWARE_PROJECT_J18        1
#define HARDWARE_PROJECT_K1         2
#define HARDWARE_PROJECT_K2         3
#define HARDWARE_PROJECT_K11        4
#define HARDWARE_PROJECT_K1A        5
#define HARDWARE_PROJECT_K9         6
#define HARDWARE_PROJECT_K8         7
#define HARDWARE_PROJECT_K3S        8
#define HARDWARE_PROJECT_J18S       9
#define HARDWARE_PROJECT_K9D        10
#define HARDWARE_PROJECT_K9B        11
#define HARDWARE_PROJECT_K9E        12
#define HARDWARE_PROJECT_L9         13

#define HW_MAJOR_VERSION_SHIFT      16
#define HW_MINOR_VERSION_SHIFT      0
#define HW_COUNTRY_VERSION_SHIFT    20
#define HW_BUILD_VERSION_SHIFT      16
#define HW_MAJOR_VERSION_MASK       0xFFFF0000
#define HW_MINOR_VERSION_MASK       0x0000FFFF
#define HW_COUNTRY_VERSION_MASK     0xFFF00000
#define HW_BUILD_VERSION_MASK       0x000F0000

#define SMEM_ID_VENDOR1             135
#define ADCDEV_MAJOR                0
#define ADCDEV_MINOR                200
#define XIAOMI_ADC_MODULE           "xiaomi_adc_module"
#define XIAOMI_ADC_DEVICE           "xiaomi_adc_device"
#define XIAOMI_ADC_CLASS            "xiaomi_adc_class"

typedef enum {
	CountryCN = 0x00,
	CountryGlobal = 0x01,
	CountryIndia = 0x02,
	CountryJapan = 0x03,
	INVALID = 0x04,
	CountryIDMax = 0x7FFFFFFF
} CountryType;

typedef enum {
	CHIPINFO_ID_UNKNOWN = 0x00,
	CHIPINFO_ID_MAX = 0x7FFFFFFF
} ChipInfoIdType;

typedef enum {
	PROJECT_ID_UNKNOWN = 0x00,
	PROJECT_ID_MAX = 0x7FFFFFFF
} ProjectInfoType;

/*
 * Target project and hardware version, as the Xiaomi bootloader stores
 * them in SMEM (SMEM_ID_VENDOR1).
 */
struct project_info {
	ChipInfoIdType chiptype;		/* chip identification type */
	uint32_t pro_r1;			/* resistance of the project */
	uint32_t pr_min_adc;			/* min adc value of the project resistance */
	uint32_t pr_max_adc;			/* max adc value of the project resistance */
	ProjectInfoType project;		/* Xiaomi project id */
	char productname[MAX_PRODUCT_SIZE];	/* product name */
	uint32_t hw_r1;				/* resistance of the hwid */
	uint32_t hr_min_adc;			/* min adc value of the hwid resistance */
	uint32_t hr_max_adc;			/* max adc value of the hwid resistance */
	char hw_level[MAX_REVIRSION_SIZE];	/* hardware revision */
	char hw_country[MAX_COUNTRY_SIZE];	/* hardware country */
	uint32_t hw_id;				/* hardware id */
	uint8_t  ddr_id;			/* ddr id */
	uint32_t reserved1;			/* reserved */
	uint32_t reserved2;			/* reserved */
};

const char *product_name_get(void);
uint32_t get_hw_version_platform(void);
uint32_t get_hw_id_value(void);
uint32_t get_hw_country_version(void);
uint32_t get_hw_version_major(void);
uint32_t get_hw_version_minor(void);
uint32_t get_hw_version_build(void);
uint32_t get_hw_project_adc(void);
uint32_t get_hw_build_adc(void);

#endif /* __HWID_H__ */
