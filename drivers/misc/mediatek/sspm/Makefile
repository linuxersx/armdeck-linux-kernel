# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_MTK_TINYSYS_SSPM_SUPPORT) += sspm.o

sspm-y := v1/sspm_helper.o v1/sspm_irq.o v1/sspm_sysfs.o \
	  v1/sspm_reservedmem.o v1/sspm_plt.o v1/sspm_mbox.o \
	  v1/sspm_ipi_mbox.o v1/sspm_logger_impl.o v1/sspm_timesync.o \
	  v1/sspm_excep.o mt6785/sspm_emi_mpu.o mt6785/sspm_ipi_timeout_cb.o

ccflags-y += -I$(srctree)/drivers/misc/mediatek/sspm \
	     -I$(srctree)/drivers/misc/mediatek/sspm/v1 \
	     -I$(srctree)/drivers/misc/mediatek/sspm/mt6785 \
	     -I$(srctree)/drivers/misc/mediatek/sspm/include
