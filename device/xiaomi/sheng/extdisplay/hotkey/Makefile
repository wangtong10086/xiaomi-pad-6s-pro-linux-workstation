AOSP_ROOT ?= $(abspath $(CURDIR)/../../../../..)
CLANG_DIR ?= $(AOSP_ROOT)/prebuilts/clang/host/linux-x86/clang-r574158
CLANG_RES_INC := $(firstword $(wildcard $(CLANG_DIR)/lib/clang/*/include))
BUILD_DIR ?= $(CURDIR)/out

CC := $(CLANG_DIR)/bin/clang
STRIP := $(CLANG_DIR)/bin/llvm-strip

OUT_SOONG := $(AOSP_ROOT)/out/soong/.intermediates
OUT_SYS_LIB64 := $(AOSP_ROOT)/out/target/product/sheng/system/lib64

CRT_BEGIN := $(OUT_SOONG)/bionic/libc/crtbegin_dynamic/android_arm64_armv8-2a-dotprod_kryo/crtbegin_dynamic.o
CRT_END := $(OUT_SOONG)/bionic/libc/crtend_android/android_arm64_armv8-2a-dotprod_kryo/crtend_android.o
LIBC_SO := $(OUT_SOONG)/bionic/libc/libc/android_arm64_armv8-2a-dotprod_kryo_shared/libc.so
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

CFLAGS := $(TARGET_FLAGS) -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $(BIONIC_INCS)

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
	$(LIBC_SO) \
	$(LIBRT_A)

TARGET := $(BUILD_DIR)/sheng-winp-hotkey
OBJ := $(BUILD_DIR)/sheng_winp_hotkey.o

.PHONY: all clean

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(OBJ): sheng_winp_hotkey.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJ)
	$(CC) $(LDFLAGS) $(CRT_BEGIN) $(OBJ) $(LDLIBS) $(CRT_END) -o $@
	$(STRIP) --strip-unneeded $@

clean:
	rm -rf $(BUILD_DIR)/sheng_winp_hotkey.o $(TARGET)
