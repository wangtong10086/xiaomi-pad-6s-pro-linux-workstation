AOSP_ROOT ?= $(abspath $(CURDIR)/../../../../..)
CLANG_DIR ?= $(AOSP_ROOT)/prebuilts/clang/host/linux-x86/clang-r574158
CLANG_RES_INC := $(firstword $(wildcard $(CLANG_DIR)/lib/clang/*/include))
BUILD_DIR ?= $(CURDIR)/out

CC := $(CLANG_DIR)/bin/clang
CXX := $(CLANG_DIR)/bin/clang++
STRIP := $(CLANG_DIR)/bin/llvm-strip

OUT_SOONG := $(AOSP_ROOT)/out/soong/.intermediates
OUT_SYS_LIB64 := $(AOSP_ROOT)/out/target/product/sheng/system/lib64

CRT_BEGIN := $(OUT_SOONG)/bionic/libc/crtbegin_dynamic/android_arm64_armv8-2a-dotprod_kryo/crtbegin_dynamic.o
CRT_END := $(OUT_SOONG)/bionic/libc/crtend_android/android_arm64_armv8-2a-dotprod_kryo/crtend_android.o
LIBC_SO := $(OUT_SOONG)/bionic/libc/libc/android_arm64_armv8-2a-dotprod_kryo_shared/libc.so
LIBM_SO := $(OUT_SOONG)/bionic/libm/libm/android_arm64_armv8-2a-dotprod_kryo_shared/libm.so
LIBDL_SO := $(OUT_SOONG)/bionic/libdl/libdl/android_arm64_armv8-2a-dotprod_kryo_shared/libdl.so
LIBRT_A := $(firstword $(wildcard $(CLANG_DIR)/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a))

TARGET_FLAGS := --target=aarch64-linux-android35 -march=armv8.2-a+dotprod -fPIE

BIONIC_INCS := \
	-nostdinc \
	-isystem $(AOSP_ROOT)/bionic/libc/include \
	-isystem $(AOSP_ROOT)/bionic/libc/kernel/uapi \
	-isystem $(AOSP_ROOT)/bionic/libc/kernel/uapi/asm-arm64 \
	-isystem $(AOSP_ROOT)/bionic/libc/kernel/android/scsi \
	-isystem $(AOSP_ROOT)/bionic/libc/kernel/android/uapi \
	-isystem $(CLANG_RES_INC)

LIBCXX_INCS := \
	-nostdinc++ \
	-isystem $(AOSP_ROOT)/external/libcxx/include \
	-isystem $(AOSP_ROOT)/external/libcxxabi/include

HIDL_INCS := \
	-I$(AOSP_ROOT)/system/libhidl/base/include \
	-I$(AOSP_ROOT)/system/libhidl/transport/include \
	-I$(AOSP_ROOT)/system/libhwbinder/include \
	-I$(AOSP_ROOT)/system/core/libutils/include \
	-I$(AOSP_ROOT)/system/core/libcutils/include \
	-I$(AOSP_ROOT)/system/core/libsystem/include \
	-I$(AOSP_ROOT)/system/core/include \
	-I$(AOSP_ROOT)/system/logging/liblog/include \
	-I$(AOSP_ROOT)/system/libbase/include \
	-I$(AOSP_ROOT)/system/libfmq/base \
	-I$(OUT_SOONG)/system/libhidl/transport/base/1.0/android.hidl.base@1.0_genc++_headers/gen \
	-I$(OUT_SOONG)/system/libhidl/transport/manager/1.0/android.hidl.manager@1.0_genc++_headers/gen \
	-I$(OUT_SOONG)/system/libhidl/transport/manager/1.1/android.hidl.manager@1.1_genc++_headers/gen \
	-I$(OUT_SOONG)/system/libhidl/transport/manager/1.2/android.hidl.manager@1.2_genc++_headers/gen

COMMON_CFLAGS := $(TARGET_FLAGS) -O2 -Wall -Wextra -Werror -D_GNU_SOURCE
CFLAGS := $(COMMON_CFLAGS) $(BIONIC_INCS)
CXXFLAGS := $(COMMON_CFLAGS) -std=c++17 -fno-exceptions -fno-rtti $(LIBCXX_INCS) $(BIONIC_INCS) $(HIDL_INCS)

LDFLAGS := \
	$(TARGET_FLAGS) \
	-fuse-ld=lld \
	-nostdlib \
	-pie \
	-Wl,--dynamic-linker=/system/bin/linker64 \
	-Wl,--gc-sections \
	-Wl,--as-needed \
	-Wl,-rpath-link,$(OUT_SYS_LIB64)

LDLIBS := \
	$(OUT_SYS_LIB64)/libhidlbase.so \
	$(OUT_SYS_LIB64)/libutils.so \
	$(OUT_SYS_LIB64)/libc++.so \
	$(LIBM_SO) \
	$(LIBDL_SO) \
	$(LIBC_SO) \
	$(LIBRT_A)

TARGET := $(BUILD_DIR)/sheng-kbd-keepalive
OBJS := $(BUILD_DIR)/sheng_kbd_keepalive.o $(BUILD_DIR)/sheng_kbd_midevauth.o

.PHONY: all clean install

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/sheng_kbd_keepalive.o: sheng_kbd_keepalive.c sheng_kbd_midevauth.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/sheng_kbd_midevauth.o: sheng_kbd_midevauth.cpp sheng_kbd_midevauth.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $(CRT_BEGIN) $(OBJS) $(LDLIBS) $(CRT_END) -o $@
	$(STRIP) --strip-unneeded $@

install: $(TARGET)
	install -d /usr/local/bin
	install -m 0755 $(TARGET) /usr/local/bin/sheng-kbd-keepalive

clean:
	rm -rf $(BUILD_DIR)
