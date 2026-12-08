AOSP_ROOT ?= $(abspath $(CURDIR)/../../../../..)
JDK_DIR ?= $(AOSP_ROOT)/prebuilts/jdk/jdk21/linux-x86
JAVAC := $(JDK_DIR)/bin/javac
D8 := $(AOSP_ROOT)/out/host/linux-x86/bin/d8

OUT_SOONG := $(AOSP_ROOT)/out/soong/.intermediates
FRAMEWORK_JAR := $(OUT_SOONG)/frameworks/base/framework/android_common/turbine-combined/framework.jar
CORE_SYSTEM_MODULES := $(OUT_SOONG)/libcore/core-all-system-modules/android_common/system
EXT_JAR := $(OUT_SOONG)/frameworks/base/ext/android_common/turbine-combined/ext.jar

BUILD_DIR ?= $(CURDIR)/out
CLASSES_DIR := $(BUILD_DIR)/classes
TARGET ?= $(BUILD_DIR)/sheng_extdisplay_helper.jar

SRCS := $(wildcard src/com/xiaomi/sheng/extdisplay/helper/*.java)

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS)
	@rm -rf $(CLASSES_DIR)
	@mkdir -p $(CLASSES_DIR) $(dir $(TARGET))
	$(JAVAC) \
		-source 17 \
		-target 17 \
		-XDstringConcat=inline \
		--system=$(CORE_SYSTEM_MODULES) \
		-encoding UTF-8 \
		-Xlint:all,-deprecation,-rawtypes,-unchecked,-serial,-options,-classfile \
		-classpath $(EXT_JAR):$(FRAMEWORK_JAR) \
		-d $(CLASSES_DIR) \
		$(SRCS)
	$(D8) --min-api 35 --output $(TARGET) $$(find $(CLASSES_DIR) -name '*.class')
	@ls -la $(TARGET)

clean:
	rm -rf $(BUILD_DIR) $(TARGET)
