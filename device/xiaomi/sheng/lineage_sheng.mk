#
# Copyright (C) 2025-2026 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from those products. Most specific first.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base.mk)

# Inherit from sheng device
$(call inherit-product, device/xiaomi/sheng/device.mk)

# Inherit from LineageOS tablet configuration
$(call inherit-product, vendor/lineage/config/common_full_tablet.mk)

PRODUCT_DEVICE := sheng
PRODUCT_NAME := lineage_sheng
PRODUCT_BRAND := Xiaomi
PRODUCT_MODEL := 24018RPACC
PRODUCT_MANUFACTURER := Xiaomi

PRODUCT_GMS_CLIENTID_BASE := android-xiaomi

# Optional MindTheGapps-16.0 Integration (auto-detected when vendor/gapps is present)
ifneq ($(wildcard vendor/gapps/arm64/arm64-vendor.mk),)
PRODUCT_SOONG_NAMESPACES += vendor/gapps/arm64 vendor/gapps/common
$(call inherit-product-if-exists, vendor/gapps/arm64/arm64-vendor.mk)
endif

# Magisk Manager APK is installed as a user app via /system/etc/magisk_preseed/Magisk.apk.preseed
# (00-install-magisk-apk.sh); never ship in /product/app as a system app (Magisk refuses FLAG_SYSTEM).

# Build fingerprint matching HyperOS 2.0 release
PRODUCT_BUILD_PROP_OVERRIDES += \
    BuildFingerprint=Xiaomi/sheng/sheng:15/AQ3A.240810.002/OS2.0.211.0.VNXCNXM:user/release-keys

# Sheng Audio Properties (6-speaker Cirrus Logic CS35L43 Smart PA, Forte ACDB, tablet profile)
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.audio.debug.pa.num=6 \
    ro.vendor.audio.pad.no.modem=true \
    ro.vendor.audio.forte.focus.view=true \
    ro.vendor.audio.spatializer.support.speaker=true
