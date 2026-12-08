CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -std=gnu11
LDFLAGS ?= -shared -Wl,-soname,msm_drm_drv_video.so
LDLIBS ?= -lpthread -ldl

TARGET = msm_drm_drv_video.so
SRCS = vaapi_driver.c iris3_v4l2.c vk_blit.c synth_h264.c synth_hevc.c synth_vp9.c synth_av1.c vpp_neon.c
OBJS = $(SRCS:.c=.o)

.PHONY: all clean install

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

%.o: %.c vaapi_driver.h iris3_v4l2.h vk_blit.h bitstream.h
	$(CC) $(CFLAGS) -c -o $@ $<

install: $(TARGET)
	install -m 0755 $(TARGET) /usr/lib/aarch64-linux-gnu/dri/$(TARGET)

clean:
	rm -f $(OBJS) $(TARGET)
