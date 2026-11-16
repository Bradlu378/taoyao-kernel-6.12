# SPDX-License-Identifier: GPL-2.0

ccflags-y += -I$(src)

obj-$(CONFIG_QCOM_BWMON) += bwmon.o

obj-$(CONFIG_QCOM_DCVS_FP) += dcvs_fp.o

obj-$(CONFIG_QCOM_MEMLAT) += memlat.o

obj-$(CONFIG_QCOM_DCVS) += qcom-dcvs.o
qcom-dcvs-objs += dcvs.o dcvs_epss.o dcvs_icc.o trace-dcvs.o

obj-$(CONFIG_QCOM_PMU_LIB) += qcom-pmu-lib.o
qcom-pmu-lib-objs += pmu_lib.o

# taoyao: built in; the modules above call into it (taoyao_perf_compat.h)
obj-$(CONFIG_TAOYAO_PERF_COMPAT) += taoyao_perf_compat.o
