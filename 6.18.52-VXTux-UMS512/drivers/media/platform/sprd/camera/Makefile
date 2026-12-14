# SPDX-License-Identifier: GPL-2.0
#
# sprd_camera.ko: Unisoc DCAM/ISP 2.6 driver (sharkl5pro = UMS512), ported
# from the GPL 5.4 vendor modules tree (sprd/common/camera/core/isp2.6).
# 6.18 port notes: src/cam_buf.c (ION -> dma-buf), src/cam_ioctl.c (no
# secure-camera iommu bypass). cam_ioctl.c, dcam_hw.c and isp_hw.c are
# #included by cam_core.c / cam_hw_if.c, so they are not objects here.

obj-$(CONFIG_SPRD_CAMERA_ISP26) += sprd_camera.o

ISP := isp2.6
ADPT := $(ISP)/adpt/sharkl5pro

cam-src := $(filter-out $(ISP)/src/cam_ioctl.c, \
		$(patsubst $(src)/%,%,$(wildcard $(src)/$(ISP)/src/*.c))) \
	   $(patsubst $(src)/%,%,$(wildcard $(src)/$(ADPT)/block/*.c)) \
	   $(ADPT)/cam_hw_if.c $(ADPT)/dcam_int.c $(ADPT)/isp_int.c \
	   $(patsubst $(src)/%,%,$(wildcard $(src)/$(ISP)/test/*.c))
# compat (HAL 32-bit) tidak dibangun: compat_alloc_user_space() hilang sejak 5.9

sprd_camera-y := $(patsubst %.c,%.o,$(cam-src) $(cam-src-y))

ccflags-y += -DPROJ_SHARKL5PRO
ccflags-y += -include $(src)/$(ISP)/inc/cam_compat618.h
ccflags-y += -I$(src)/common -I$(src)/interface
ccflags-y += -I$(src)/$(ISP)/inc -I$(src)/$(ADPT)/inc -I$(src)/$(ISP)/test
ccflags-y += -I$(srctree)/drivers/media/platform/sprd/sensors/sprd_sensor
ccflags-y += -I$(srctree)/drivers/media/platform/sprd/sensors/sprd_sensor/csi2/sprd/receiver_r3p0
# flash_drv.h: salinan vendor (common/), versi drivers/sprd/flash bentrok dengan sprd_img.h
# vendor code: keep warnings from turning into errors while it is being ported
ccflags-y += -Wno-error -Wno-unused-function -Wno-unused-variable
