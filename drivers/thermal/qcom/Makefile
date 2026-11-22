# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -I$(srctree)
obj-$(CONFIG_QCOM_TSENS)	+= qcom_tsens.o

qcom_tsens-y			+= tsens.o tsens-v2.o tsens-v1.o tsens-v0_1.o \
				   tsens-8960.o
obj-$(CONFIG_QCOM_SPMI_ADC_TM5)	+= qcom-spmi-adc-tm5.o
obj-$(CONFIG_QCOM_SPMI_TEMP_ALARM)	+= qcom-spmi-temp-alarm.o
obj-$(CONFIG_QCOM_LMH)		+= lmh.o
obj-$(CONFIG_QTI_THERMAL_LIMITS_DCVS)	+= msm_lmh_dcvs.o
obj-$(CONFIG_QTI_THERMAL_VENDOR_HOOK)	+= qti_thermal_vendor_hooks.o
obj-$(CONFIG_QTI_QMI_SENSOR)	+= qti_qmi_sensor.o
qti_qmi_sensor-y		+= qmi_sensors.o thermal_sensor_service_v01.o
obj-$(CONFIG_QTI_QMI_COOLING_DEVICE)	+= qti_qmi_cdev.o
qti_qmi_cdev-y			+= qmi_cooling.o thermal_mitigation_device_service_v01.o
obj-$(CONFIG_QTI_CPU_HOTPLUG_COOLING_DEVICE)	+= cpu_hotplug.o
obj-$(CONFIG_QTI_CPU_VOLTAGE_COOLING_DEVICE)	+= cpu_voltage_cooling.o
obj-$(CONFIG_QTI_BCL_PMIC5)	+= bcl_pmic5.o
obj-$(CONFIG_QTI_BCL_SOC_DRIVER)	+= bcl_soc.o
obj-$(CONFIG_QTI_CPU_PAUSE_COOLING_DEVICE)	+= thermal_pause.o
obj-$(CONFIG_QTI_POLICY_ENGINE_SENSOR)	+= policy_engine.o
obj-$(CONFIG_QTI_SDPM_CLOCK_MONITOR)	+= sdpm_clk.o
obj-$(CONFIG_QTI_DDR_COOLING_DEVICE)	+= ddr_cdev.o
