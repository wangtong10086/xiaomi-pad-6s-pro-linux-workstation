BUILD_DIR ?= /tmp/sheng_build_io/bwrap
CC ?= gcc
PKG_CONFIG ?= pkg-config

SRCS = \
	bubblewrap.c \
	bind-mount.c \
	network.c \
	utils.c \
	chroot_realpath.c \
	safe_openat.c

OBJS = $(patsubst %.c,$(BUILD_DIR)/%.o,$(SRCS))
TARGET = $(BUILD_DIR)/sheng-bwrap

SEL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libselinux libcap 2>/dev/null)
SEL_LIBS := $(shell $(PKG_CONFIG) --libs libselinux libcap 2>/dev/null)
ifeq ($(strip $(SEL_LIBS)),)
SEL_LIBS := -lselinux -lcap
endif

CFLAGS ?= -O2 -g
CFLAGS += -I. -D_GNU_SOURCE -Wall -Wextra -Werror=shadow -Werror=return-type -Werror=implicit-function-declaration $(SEL_CFLAGS)
LDFLAGS += $(SEL_LIBS)

.PHONY: all clean

all: $(TARGET)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: %.c config.h bind-mount.h network.h utils.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $@ $(LDFLAGS)

clean:
	rm -rf $(BUILD_DIR)
