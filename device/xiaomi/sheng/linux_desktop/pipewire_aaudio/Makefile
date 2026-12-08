BUILD_DIR ?= /tmp/sheng_build_io/pipewire_aaudio
CC ?= gcc
PKG_CONFIG ?= pkg-config

PW_CFLAGS := $(shell $(PKG_CONFIG) --cflags libpipewire-0.3)
PW_LIBS := $(shell $(PKG_CONFIG) --libs libpipewire-0.3)

CFLAGS ?= -O3 -std=gnu11 -Wall -Wextra -Werror $(PW_CFLAGS)
LDFLAGS ?= $(PW_LIBS) -lm -lpthread

TARGET := $(BUILD_DIR)/sheng-pw-bridge
SRCS := sheng_pw_bridge.c
OBJS := $(BUILD_DIR)/sheng_pw_bridge.o

.PHONY: all clean install

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/sheng_pw_bridge.o: $(SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

install: $(TARGET)
	install -d /usr/local/bin
	install -m 0755 $(TARGET) /usr/local/bin/sheng-pw-bridge

clean:
	rm -rf $(BUILD_DIR)
