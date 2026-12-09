#
# Copyright (C) 2025-2026 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from xiaomi sm8550-common
include device/xiaomi/sm8550-common/BoardConfigCommon.mk

# Inherit from sheng proprietary vendor makefile
-include vendor/xiaomi/sheng/BoardConfigVendor.mk

DEVICE_PATH := device/xiaomi/sheng

# Display & Density (Tablet DPI 340)
TARGET_SCREEN_DENSITY := 340

# Kernel & DTB/DTBO configuration using prebuilt GKI 5.15
KERNEL_PATH := device/xiaomi/sheng-kernel
TARGET_NO_KERNEL_OVERRIDE := true
TARGET_PREBUILT_KERNEL := $(KERNEL_PATH)/Image
TARGET_KERNEL_VERSION := 5.15
TARGET_KERNEL_SOURCE := device/xiaomi/sheng-kernel/kernel-headers
TARGET_KERNEL_CONFIG :=
TARGET_KERNEL_EXT_MODULE_ROOT :=
TARGET_KERNEL_EXT_MODULES :=
BOARD_USES_QCOM_MERGE_DTBS_SCRIPT := false
TARGET_NEEDS_DTBOIMAGE := false

BOARD_PREBUILT_DTBOIMAGE := $(KERNEL_PATH)/dtbs/dtbo.img
BOARD_PREBUILT_DTBIMAGE_DIR := $(KERNEL_PATH)/dtbs

PRODUCT_COPY_FILES += \
    $(TARGET_PREBUILT_KERNEL):kernel

# Kernel modules
BOARD_VENDOR_RAMDISK_KERNEL_MODULES_LOAD := $(strip $(shell cat $(KERNEL_PATH)/vendor_ramdisk/modules.load 2>/dev/null))
BOARD_VENDOR_RAMDISK_RECOVERY_KERNEL_MODULES_LOAD := $(strip $(shell cat $(KERNEL_PATH)/vendor_ramdisk/modules.load.recovery 2>/dev/null))
BOOT_KERNEL_MODULES := $(BOARD_VENDOR_RAMDISK_RECOVERY_KERNEL_MODULES_LOAD)

# Partition sizing matching verified Xiaomi Pad 6S Pro (sheng) hardware layout
BOARD_BOOTIMAGE_PARTITION_SIZE := 201326592
BOARD_INIT_BOOT_IMAGE_PARTITION_SIZE := 8388608
BOARD_VENDOR_BOOTIMAGE_PARTITION_SIZE := 100663296
BOARD_DTBOIMG_PARTITION_SIZE := 25165824
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 104857600
BOARD_SUPER_PARTITION_SIZE := 11811160064
BOARD_XIAOMI_DYNAMIC_PARTITIONS_SIZE := 11806965760

# Gunyah Hypervisor EL2 Bootconfig for Android Virtualization Framework (AVF)
BOARD_BOOTCONFIG += \
    androidboot.hypervisor.version=gunyah \
    androidboot.hypervisor.vm.supported=1

# Broken build rules for prebuilts
BUILD_BROKEN_DUP_RULES := true
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true

# OTA assert
TARGET_OTA_ASSERT_DEVICE := sheng

# Properties
TARGET_ODM_PROP += $(DEVICE_PATH)/properties/odm.prop
TARGET_SYSTEM_PROP += $(DEVICE_PATH)/properties/system.prop
TARGET_VENDOR_PROP += $(DEVICE_PATH)/properties/vendor.prop

# SEPolicy
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/private
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy/vendor
