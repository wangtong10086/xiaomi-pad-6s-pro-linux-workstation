#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <linux/dma-buf.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>

#ifndef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
struct dma_buf_export_sync_file {
    uint32_t flags;
    int32_t fd;
};
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE _IOWR('b', 2, struct dma_buf_export_sync_file)
#endif

#define SHENG_EXPORT __attribute__((visibility("default")))
#define SHENG_HIDDEN_USED __attribute__((visibility("hidden"), used))

typedef int (*real_ioctl_fn)(int, unsigned long, ...);
typedef void (*real_wl_proxy_destroy_fn)(void *);
typedef const char *(*real_wl_proxy_get_class_fn)(void *);
typedef void (*sheng_wl_surface_destroy_cb_t)(void *wl_surf);

static _Atomic(real_ioctl_fn) g_real_ioctl = NULL;
static _Atomic(void *) g_wl_client_lib = NULL;
static _Atomic(real_wl_proxy_destroy_fn) g_real_wl_proxy_destroy = NULL;
static _Atomic(real_wl_proxy_get_class_fn) g_real_wl_proxy_get_class = NULL;

SHENG_HIDDEN_USED _Atomic(void *) sheng_real_wl_proxy_marshal_flags = NULL;
SHENG_HIDDEN_USED _Atomic(sheng_wl_surface_destroy_cb_t) sheng_wl_surface_destroy_cb = NULL;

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

/*
 * Resolve symbols from libwayland-client.so.0 even when a process (such as fcitx5)
 * loads libwayland-client via a dlopen(..., RTLD_LOCAL) plugin, where RTLD_NEXT
 * cannot see local-scope DSOs.
 */
static void *resolve_wl_client_sym(const char *name) {
    void *sym = dlsym(RTLD_NEXT, name);
    if (sym) {
        return sym;
    }
    void *lib = atomic_load_explicit(&g_wl_client_lib, memory_order_acquire);
    if (!lib) {
        lib = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_NOLOAD);
        if (!lib) {
            lib = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
        }
        if (lib) {
            atomic_store_explicit(&g_wl_client_lib, lib, memory_order_release);
        }
    }
    return lib ? dlsym(lib, name) : NULL;
}

static real_wl_proxy_destroy_fn resolve_wl_proxy_destroy(void) {
    real_wl_proxy_destroy_fn fn = atomic_load_explicit(&g_real_wl_proxy_destroy, memory_order_acquire);
    if (!fn) {
        fn = (real_wl_proxy_destroy_fn)resolve_wl_client_sym("wl_proxy_destroy");
        if (fn) {
            atomic_store_explicit(&g_real_wl_proxy_destroy, fn, memory_order_release);
        }
    }
    return fn;
}

static real_wl_proxy_get_class_fn resolve_wl_proxy_get_class(void) {
    real_wl_proxy_get_class_fn fn = atomic_load_explicit(&g_real_wl_proxy_get_class, memory_order_acquire);
    if (!fn) {
        fn = (real_wl_proxy_get_class_fn)resolve_wl_client_sym("wl_proxy_get_class");
        if (fn) {
            atomic_store_explicit(&g_real_wl_proxy_get_class, fn, memory_order_release);
        }
    }
    return fn;
}

/*
 * Allows libVkLayer_sheng_drm.so (loaded via RTLD_LOCAL by the Vulkan loader)
 * to register a pre-destroy barrier for wl_surface objects. Qt 6.8's
 * QWaylandWindow::reset() can destroy a popup's wl_surface before destroying
 * the associated VkSwapchainKHR/VkSurfaceKHR; notifying WSI before sending
 * WL_SURFACE_DESTROY prevents in-flight vkQueuePresentKHR threads from sending
 * wl_surface_frame/attach/commit to a destroyed or recycled object ID.
 */
SHENG_EXPORT void sheng_register_wl_surface_destroy_cb(sheng_wl_surface_destroy_cb_t cb) {
    atomic_store_explicit(&sheng_wl_surface_destroy_cb, cb, memory_order_release);
}

static void sheng_maybe_notify_wl_surface_destroy(void *proxy) {
    if (!proxy) {
        return;
    }
    sheng_wl_surface_destroy_cb_t cb =
        atomic_load_explicit(&sheng_wl_surface_destroy_cb, memory_order_acquire);
    if (!cb) {
        return;
    }
    real_wl_proxy_get_class_fn get_class = resolve_wl_proxy_get_class();
    if (!get_class) {
        return;
    }
    const char *cls = get_class(proxy);
    if (cls && strcmp(cls, "wl_surface") == 0) {
        cb(proxy);
    }
}

SHENG_EXPORT void wl_proxy_destroy(void *proxy) {
    sheng_maybe_notify_wl_surface_destroy(proxy);
    real_wl_proxy_destroy_fn fn = resolve_wl_proxy_destroy();
    if (fn) {
        fn(proxy);
    }
}

#if defined(__aarch64__)
SHENG_HIDDEN_USED void *sheng_wl_marshal_flags_slow(void *proxy, uint32_t opcode,
                                                    const void *interface, uint32_t flags) {
    void *fn = atomic_load_explicit(&sheng_real_wl_proxy_marshal_flags, memory_order_acquire);
    if (!fn) {
        fn = resolve_wl_client_sym("wl_proxy_marshal_flags");
        if (fn) {
            atomic_store_explicit(&sheng_real_wl_proxy_marshal_flags, fn, memory_order_release);
        }
    }
    /* WL_MARSHAL_FLAG_DESTROY == 1, WL_SURFACE_DESTROY == opcode 0, interface == NULL */
    if ((flags & 1u) != 0 && opcode == 0 && interface == NULL && proxy != NULL) {
        sheng_maybe_notify_wl_surface_destroy(proxy);
    }
    return fn;
}

/*
 * ABI-exact variadic trampoline for wl_proxy_marshal_flags on AArch64.
 * Fast path (non-destroy calls) does not touch stack or argument registers
 * and tail-branches directly to libwayland-client's wl_proxy_marshal_flags.
 */
__asm__(
    ".text\n"
    ".align 4\n"
    ".global wl_proxy_marshal_flags\n"
    ".type wl_proxy_marshal_flags, %function\n"
    "wl_proxy_marshal_flags:\n"
    "    bti c\n"
    "    adrp x17, sheng_real_wl_proxy_marshal_flags\n"
    "    add  x17, x17, :lo12:sheng_real_wl_proxy_marshal_flags\n"
    "    ldar x16, [x17]\n"
    "    cbz  x16, .Lsheng_wpmf_slow\n"
    "    tbz  w4, #0, .Lsheng_wpmf_tail\n"
    "    cbnz w1, .Lsheng_wpmf_tail\n"
    "    cbnz x2, .Lsheng_wpmf_tail\n"
    "    cbz  x0, .Lsheng_wpmf_tail\n"
    "    adrp x17, sheng_wl_surface_destroy_cb\n"
    "    add  x17, x17, :lo12:sheng_wl_surface_destroy_cb\n"
    "    ldar x17, [x17]\n"
    "    cbz  x17, .Lsheng_wpmf_tail\n"
    ".Lsheng_wpmf_slow:\n"
    "    stp  x29, x30, [sp, #-208]!\n"
    "    mov  x29, sp\n"
    "    stp  x0, x1, [sp, #16]\n"
    "    stp  x2, x3, [sp, #32]\n"
    "    stp  x4, x5, [sp, #48]\n"
    "    stp  x6, x7, [sp, #64]\n"
    "    stp  q0, q1, [sp, #80]\n"
    "    stp  q2, q3, [sp, #112]\n"
    "    stp  q4, q5, [sp, #144]\n"
    "    stp  q6, q7, [sp, #176]\n"
    "    mov  w3, w4\n"
    "    bl   sheng_wl_marshal_flags_slow\n"
    "    mov  x16, x0\n"
    "    ldp  q6, q7, [sp, #176]\n"
    "    ldp  q4, q5, [sp, #144]\n"
    "    ldp  q2, q3, [sp, #112]\n"
    "    ldp  q0, q1, [sp, #80]\n"
    "    ldp  x6, x7, [sp, #64]\n"
    "    ldp  x4, x5, [sp, #48]\n"
    "    ldp  x2, x3, [sp, #32]\n"
    "    ldp  x0, x1, [sp, #16]\n"
    "    ldp  x29, x30, [sp], #208\n"
    "    cbz  x16, .Lsheng_wpmf_null\n"
    ".Lsheng_wpmf_tail:\n"
    "    br   x16\n"
    ".Lsheng_wpmf_null:\n"
    "    mov  x0, #0\n"
    "    ret\n"
    ".size wl_proxy_marshal_flags, .-wl_proxy_marshal_flags\n"
);
#endif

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
