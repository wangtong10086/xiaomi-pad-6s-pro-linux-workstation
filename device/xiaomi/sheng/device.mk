#
# Copyright (C) 2025-2026 The LineageOS Project
#
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from xiaomi sm8550-common
$(call inherit-product, device/xiaomi/sm8550-common/common.mk)

# Inherit from the proprietary version
$(call inherit-product, vendor/xiaomi/sheng/sheng-vendor.mk)

# Android Virtualization Framework (AVF)
$(call inherit-product, packages/modules/Virtualization/build/apex/product_packages.mk)

# AVF & Terminal
PRODUCT_PACKAGES += \
    com.android.virt

PRODUCT_HOST_PACKAGES += \
    crosvm

PRODUCT_COPY_FILES += \
    packages/modules/Virtualization/build/apex/permissions/features_com.android.virt.xml:$(TARGET_COPY_OUT_SYSTEM)/etc/permissions/android.software.virtualization_framework.xml


PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/audio/mixer_paths_kalama_mtp.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_kalama/mixer_paths_kalama_mtp.xml \
    $(LOCAL_PATH)/configs/audio/resourcemanager_kalama_mtp.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio/sku_kalama/resourcemanager_kalama_mtp.xml

# IFAAService
PRODUCT_PACKAGES += \
    IFAAService

# Keylayout
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/keylayout/NVTCapacitiveTouchScreen.idc:$(TARGET_COPY_OUT_ODM)/usr/idc/NVTCapacitiveTouchScreen.idc \
    $(LOCAL_PATH)/configs/keylayout/NVTCapacitivePenP81c.idc:$(TARGET_COPY_OUT_ODM)/usr/idc/NVTCapacitivePenP81c.idc \
    $(LOCAL_PATH)/configs/keylayout/NVTCapacitivePenM80p.idc:$(TARGET_COPY_OUT_ODM)/usr/idc/NVTCapacitivePenM80p.idc \
    $(LOCAL_PATH)/configs/keylayout/Vendor_15d9_Product_00a3.idc:$(TARGET_COPY_OUT_SYSTEM)/usr/idc/Vendor_15d9_Product_00a3.idc \
    $(LOCAL_PATH)/configs/keylayout/Vendor_15d9_Product_00a4.idc:$(TARGET_COPY_OUT_SYSTEM)/usr/idc/Vendor_15d9_Product_00a4.idc \
    $(LOCAL_PATH)/configs/keylayout/Vendor_15d9_Product_00a3.kl:$(TARGET_COPY_OUT_SYSTEM)/usr/keylayout/Vendor_15d9_Product_00a3.kl \
    $(LOCAL_PATH)/configs/keylayout/Vendor_15d9_Product_00a4.kl:$(TARGET_COPY_OUT_SYSTEM)/usr/keylayout/Vendor_15d9_Product_00a4.kl \
    $(LOCAL_PATH)/configs/keylayout/Vendor_15d9_Product_00a3.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/Vendor_15d9_Product_00a3.kl \
    $(LOCAL_PATH)/configs/keylayout/Vendor_15d9_Product_00a3.kl:$(TARGET_COPY_OUT_ODM)/usr/keylayout/Vendor_15d9_Product_00a3.kl

# Overlay
PRODUCT_PACKAGES += \
    FrameworkResOverlaySheng \
    NfcOverlaySheng \
    SettingsOverlaySheng \
    SettingsProviderResSheng \
    SystemUIOverlaySheng \
    WifiResSheng

PRODUCT_PACKAGE_OVERLAYS += \
    $(LOCAL_PATH)/overlay

# Pen
PRODUCT_PACKAGES += \
    XiaomiPen

# Permission
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/tablet_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/tablet_core_hardware.xml

# Peripheral Manager
PRODUCT_PACKAGES += \
    XiaomiPeripheralManager

# Recovery
$(call soong_config_set_bool,recovery,target_recovery_uses_qti_drm,true)

# Rootdir
PRODUCT_PACKAGES += \
    init.device.rc \
    preseed_magisk_modules.sh \
    apply_privacy_policy.sh


# Sheng External Display, Linux Workstation Helpers & Overlays
PRODUCT_PACKAGES += \
    ShengExtDisplay \
    ShengBookmarksOverlay \
    sheng-winp-hotkey \
    sheng_extdisplay_helper \
    sheng_sysctrl_helper

# Optional Xiaomi Proprietary Apps (auto-detected when staged locally)
ifneq ($(wildcard packages/apps/MIUISuperMarket/Android.bp),)
PRODUCT_PACKAGES += \
    MIUISuperMarket \
    privapp-permissions-xiaomi-market.xml
endif

ifneq ($(wildcard packages/apps/TouchService/Android.bp),)
PRODUCT_PACKAGES += \
    TouchService \
    privapp-permissions-touchservice.xml \
    stylus_page_key_bw_config.json \
    stylus_palm_reject_config.json
endif

# External Display 4-Mode Controller Daemon, Universal Dock Quirk DB & DP Link Stability Guard
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/extdisplay/dpfix/sheng-dp-guard.sh:$(TARGET_COPY_OUT_SYSTEM)/etc/sheng/sheng-dp-guard.sh \
    $(LOCAL_PATH)/extdisplay/dpfix/dock_quirks.conf:$(TARGET_COPY_OUT_SYSTEM)/etc/sheng/dock_quirks.conf \
    $(LOCAL_PATH)/extdisplay/dpfix/sheng-dock-ctl:$(TARGET_COPY_OUT_SYSTEM)/bin/sheng-dock-ctl \
    $(LOCAL_PATH)/extdisplay/daemon/sheng-extdisplay-daemon.sh:$(TARGET_COPY_OUT_SYSTEM)/etc/sheng/sheng-extdisplay-daemon.sh \
    $(LOCAL_PATH)/extdisplay/daemon/sheng-wireless-adb.sh:$(TARGET_COPY_OUT_SYSTEM)/etc/sheng/sheng-wireless-adb.sh

# Magisk & Vector Preseed Staging (FEAT-07)
PRESEED_SRC_DIR := $(LOCAL_PATH)/preseed/staged
PRESEED_FILES := $(shell find $(PRESEED_SRC_DIR) -type f 2>/dev/null)
PRODUCT_COPY_FILES += \
    $(foreach f,$(PRESEED_FILES),$(f):$(subst $(PRESEED_SRC_DIR),$(TARGET_COPY_OUT_SYSTEM)/etc/magisk_preseed,$(if $(filter %.apk,$(f)),$(f).preseed,$(f))))

# Properties
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/properties/odm_CN.prop:$(TARGET_COPY_OUT_ODM)/etc/odm_CN.prop \
    $(LOCAL_PATH)/properties/odm_GL.prop:$(TARGET_COPY_OUT_ODM)/etc/odm_GL.prop

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH)


