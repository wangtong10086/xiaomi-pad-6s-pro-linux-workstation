#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <linux/dma-buf.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/ioctl.h>

#ifndef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
struct dma_buf_export_sync_file {
    uint32_t flags;
    int32_t fd;
};
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE _IOWR('b', 2, struct dma_buf_export_sync_file)
#endif

#define SHENG_EXPORT __attribute__((visibility("default")))

typedef int (*real_ioctl_fn)(int, unsigned long, ...);

static _Atomic(real_ioctl_fn) g_real_ioctl = NULL;

static real_ioctl_fn resolve_ioctl(void) {
    real_ioctl_fn fn = atomic_load_explicit(&g_real_ioctl, memory_order_acquire);
    if (!fn) {
        fn = (real_ioctl_fn)dlsym(RTLD_NEXT, "ioctl");
        if (fn) {
            atomic_store_explicit(&g_real_ioctl, fn, memory_order_release);
        }
    }
    return fn;
}

__attribute__((constructor))
static void sheng_drm_sync_fix_init(void) {
    (void)resolve_ioctl();
}

static inline int handle_export_sync_enotty(int ret, unsigned long request, void *arg) {
    if (ret == -1 && errno == ENOTTY && request == DMA_BUF_IOCTL_EXPORT_SYNC_FILE && arg != NULL) {
        struct dma_buf_export_sync_file *sync_req = (struct dma_buf_export_sync_file *)arg;
        sync_req->fd = -1;
        errno = 0;
        return 0;
    }
    return ret;
}

/*
 * Kernel 5.15.167 lacks DMA_BUF_IOCTL_EXPORT_SYNC_FILE (ENOTTY), and Mesa 25.0.7
 * libgallium skips close(dmabuf_fd) on ENOTTY, leaking 2 dmabuf fds per frame in
 * every Wayland/EGL/Zink client (crashing Chrome's GPU process after ~196s with
 * EMFILE and forcing permanent --use-gl=disabled software fallback).
 *
 * Returning fd = -1 (already-signaled sync_file) ONLY when the kernel returns
 * ENOTTY lets libgallium take its normal cleanup path while preserving native
 * kernel sync_file behavior on newer kernels.
 */
SHENG_EXPORT int ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    real_ioctl_fn fn = resolve_ioctl();
    if (!fn) {
        errno = ENOSYS;
        return -1;
    }

    int ret = fn(fd, request, arg);
    if (__builtin_expect(request == DMA_BUF_IOCTL_EXPORT_SYNC_FILE, 0)) {
        return handle_export_sync_enotty(ret, request, arg);
    }
    return ret;
}

/*
 * libdrm's drmIoctl is a pure EINTR/EAGAIN retry wrapper around ioctl().
 * Implementing it directly on top of the cached libc ioctl avoids repeated
 * dlsym(RTLD_NEXT, "drmIoctl") lookups in processes that dlopen libdrm with
 * RTLD_LOCAL (such as Chrome's ANGLE/EGL GPU process).
 */
SHENG_EXPORT int drmIoctl(int fd, unsigned long request, void *arg) {
    real_ioctl_fn io_fn = resolve_ioctl();
    if (!io_fn) {
        errno = ENOSYS;
        return -1;
    }

    int ret;
    do {
        ret = io_fn(fd, request, arg);
    } while (ret == -1 && (errno == EINTR || errno == EAGAIN));

    if (__builtin_expect(request == DMA_BUF_IOCTL_EXPORT_SYNC_FILE, 0)) {
        return handle_export_sync_enotty(ret, request, arg);
    }
    return ret;
}
