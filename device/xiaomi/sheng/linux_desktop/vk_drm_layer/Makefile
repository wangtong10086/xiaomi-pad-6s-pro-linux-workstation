BUILD_DIR ?= /tmp/sheng_build_kwin/vk_drm_layer
DESTDIR ?=

CC ?= gcc
CFLAGS := -O2 -Wall -Wextra -Werror -fPIC -fvisibility=hidden -I$(BUILD_DIR)
LDFLAGS := -shared -Wl,-soname,libVkLayer_sheng_drm.so -lpthread -lwayland-client -ldl
SYNC_FIX_LDFLAGS := -shared -Wl,-soname,libShengDrmSyncFix.so -ldl

DMABUF_XML := /usr/share/wayland-protocols/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml
DMABUF_H := $(BUILD_DIR)/linux-dmabuf-unstable-v1-client-protocol.h
DMABUF_C := $(BUILD_DIR)/linux-dmabuf-unstable-v1-protocol.c

TARGET := $(BUILD_DIR)/libVkLayer_sheng_drm.so
SYNC_FIX_TARGET := $(BUILD_DIR)/libShengDrmSyncFix.so

.PHONY: all clean install

all: $(TARGET) $(SYNC_FIX_TARGET)

$(DMABUF_H): $(DMABUF_XML)
	@mkdir -p $(BUILD_DIR)
	wayland-scanner client-header $< $@

$(DMABUF_C): $(DMABUF_XML)
	@mkdir -p $(BUILD_DIR)
	wayland-scanner private-code $< $@

$(TARGET): sheng_drm_layer.c sheng_wayland_wsi.c sheng_wayland_wsi.h $(DMABUF_H) $(DMABUF_C)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) sheng_drm_layer.c sheng_wayland_wsi.c $(DMABUF_C) -o $@ $(LDFLAGS)

$(SYNC_FIX_TARGET): sheng_drm_sync_fix.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@ $(SYNC_FIX_LDFLAGS)

install: $(TARGET) $(SYNC_FIX_TARGET)
	install -d $(DESTDIR)/usr/local/lib $(DESTDIR)/etc/vulkan/implicit_layer.d
	install -m 0755 $(TARGET) $(DESTDIR)/usr/local/lib/libVkLayer_sheng_drm.so
	install -m 0755 $(SYNC_FIX_TARGET) $(DESTDIR)/usr/local/lib/libShengDrmSyncFix.so
	install -m 0644 sheng_drm.json $(DESTDIR)/etc/vulkan/implicit_layer.d/sheng_drm.json

clean:
	rm -rf $(BUILD_DIR)
