#define _GNU_SOURCE
#include "sheng_wayland_wsi.h"

#include <dlfcn.h>
#include <drm/drm_fourcc.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "linux-dmabuf-unstable-v1-client-protocol.h"

#ifndef DRM_FORMAT_MOD_QCOM_COMPRESSED
#define DRM_FORMAT_MOD_QCOM_COMPRESSED 0x0500000000000001ULL
#endif

#define MAX_SWAPCHAIN_IMAGES 6
#define MAX_KWIN_MODS 16
#define MAX_CACHED_MOD_PAIRS 128

static int wsi_debug_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("SHENG_WSI_DEBUG");
        cached = (e && e[0] == '1') ? 1 : 0;
    }
    return cached;
}

static int wsi_dmabuf_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("SHENG_VK_DMABUF_WSI");
        cached = (e && e[0] == '0') ? 0 : 1;
    }
    return cached;
}

static int wsi_force_linear(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("SHENG_VK_DMABUF_LINEAR");
        cached = (e && e[0] == '1') ? 1 : 0;
    }
    return cached;
}

#define WDBG(fmt, ...) do { if (wsi_debug_enabled()) fprintf(stderr, "[sheng_wsi] " fmt "\n", ##__VA_ARGS__); } while (0)

typedef struct DmabufFmtMod {
    uint32_t fourcc;
    uint64_t mod;
} DmabufFmtMod;

/*
 * Per-wl_display cached zwp_linux_dmabuf_v1 global and supported modifier table.
 * Binding wl_registry once per wl_display avoids leaking server-side wl_registry
 * objects (wl_registry has no Wayland destructor request) and eliminates rapid
 * client object-ID recycling across popup/menu/resize swapchain churn.
 */
typedef struct ShengWlDisplayCache {
    struct wl_display *wl_dpy;
    int wl_fd;
    int refcount;
    bool in_list;
    bool invalid;
    bool probed;
    pthread_mutex_t probe_lock;

    struct wl_event_queue *wl_queue;
    struct wl_display *dpy_wrap;
    struct wl_registry *registry;
    struct zwp_linux_dmabuf_v1 *dmabuf;

    uint32_t fmt_mod_count;
    DmabufFmtMod fmt_mods[MAX_CACHED_MOD_PAIRS];

    struct ShengWlDisplayCache *next;
} ShengWlDisplayCache;

typedef struct WlSurfaceEntry {
    VkInstance instance;
    VkSurfaceKHR surface;
    struct wl_display *wl_dpy;
    struct wl_surface *wl_surf;
    ShengWlDisplayCache *dpy_cache;
    bool wl_surf_dead;
    struct WlSurfaceEntry *next;
} WlSurfaceEntry;

typedef struct SwapSlot {
    VkImage image;
    VkDeviceMemory mem;
    VkFence present_fence;
    struct wl_buffer *wl_buf;
    bool busy_by_compositor;
    bool acquired;
    bool fence_submitted;
    struct ShengWlSwapchain *owner;
} SwapSlot;

typedef struct ShengWlSwapchain {
    VkDevice device;
    VkSurfaceKHR vk_surface;
    ShengWsiDevFuncs dev_fn;
    VkQueue gfx_queue;

    struct wl_display *wl_dpy;
    struct wl_surface *wl_surf;
    ShengWlDisplayCache *dpy_cache;
    struct wl_event_queue *wl_queue;
    struct wl_surface *surf_wrap;

    uint32_t width;
    uint32_t height;
    uint32_t drm_fourcc;
    uint64_t chosen_mod;
    VkPresentModeKHR present_mode;

    uint32_t kwin_mod_count;
    uint64_t kwin_mods[MAX_KWIN_MODS];

    uint32_t image_count;
    SwapSlot slots[MAX_SWAPCHAIN_IMAGES];
    uint32_t last_acquired;

    struct wl_callback *frame_cb;
    bool frame_pending;
    bool retired;

    _Atomic int refcount;
    _Atomic bool retiring;
    _Atomic bool surface_dead;

    pthread_mutex_t lock;
    struct ShengWlSwapchain *next;
} ShengWlSwapchain;

/*
 * Lock discipline (never nested, deadlock-free by construction):
 *   - g_wsi_lock: short critical sections protecting g_surfaces & g_swapchains
 *   - g_dpy_cache_lock: short critical sections protecting g_display_caches & refcount
 *   - cache->probe_lock: one-time wl_display_roundtrip_queue per wl_display
 *   - sc->lock: per-swapchain Wayland queue/surface operations and teardown barrier
 */
static pthread_mutex_t g_wsi_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_dpy_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static ShengWlDisplayCache *g_display_caches = NULL;
static WlSurfaceEntry *g_surfaces = NULL;
static ShengWlSwapchain *g_swapchains = NULL;

typedef void (*sheng_wl_surface_destroy_cb_t)(void *wl_surf);
typedef void (*sheng_register_cb_fn_t)(sheng_wl_surface_destroy_cb_t cb);
static _Atomic bool g_wl_destroy_hook_registered = false;

static void sheng_wsi_notify_wl_surface_destroyed(void *wl_surf_ptr);

static void ensure_wl_destroy_hook_registered(void) {
    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&g_wl_destroy_hook_registered, &expected, true,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    sheng_register_cb_fn_t reg =
        (sheng_register_cb_fn_t)dlsym(RTLD_DEFAULT, "sheng_register_wl_surface_destroy_cb");
    if (reg) {
        reg(sheng_wsi_notify_wl_surface_destroyed);
        WDBG("registered pre-destroy wl_surface hook with libShengDrmSyncFix");
    }
}

__attribute__((destructor))
static void sheng_wsi_module_fini(void) {
    if (atomic_exchange_explicit(&g_wl_destroy_hook_registered, false, memory_order_acq_rel)) {
        sheng_register_cb_fn_t reg =
            (sheng_register_cb_fn_t)dlsym(RTLD_DEFAULT, "sheng_register_wl_surface_destroy_cb");
        if (reg) {
            reg(NULL);
        }
    }
}

static bool is_tracked_fourcc(uint32_t fmt) {
    switch (fmt) {
        case DRM_FORMAT_ARGB8888:
        case DRM_FORMAT_XRGB8888:
        case DRM_FORMAT_ABGR8888:
        case DRM_FORMAT_XBGR8888:
        case DRM_FORMAT_ABGR2101010:
        case DRM_FORMAT_XBGR2101010:
        case DRM_FORMAT_ARGB2101010:
        case DRM_FORMAT_XRGB2101010:
            return true;
        default:
            return false;
    }
}

static void on_dmabuf_format(void *data, struct zwp_linux_dmabuf_v1 *dmabuf, uint32_t format) {
    (void)data; (void)dmabuf; (void)format;
}

static void on_dmabuf_modifier(void *data, struct zwp_linux_dmabuf_v1 *dmabuf,
                               uint32_t format, uint32_t mod_hi, uint32_t mod_lo) {
    (void)dmabuf;
    ShengWlDisplayCache *cache = (ShengWlDisplayCache *)data;
    if (!is_tracked_fourcc(format)) return;
    uint64_t mod = ((uint64_t)mod_hi << 32) | (uint64_t)mod_lo;
    if (mod == DRM_FORMAT_MOD_INVALID) mod = DRM_FORMAT_MOD_LINEAR;
    for (uint32_t i = 0; i < cache->fmt_mod_count; i++) {
        if (cache->fmt_mods[i].fourcc == format && cache->fmt_mods[i].mod == mod) return;
    }
    if (cache->fmt_mod_count < MAX_CACHED_MOD_PAIRS) {
        cache->fmt_mods[cache->fmt_mod_count].fourcc = format;
        cache->fmt_mods[cache->fmt_mod_count].mod = mod;
        cache->fmt_mod_count++;
    }
}

static const struct zwp_linux_dmabuf_v1_listener kDmabufListener = {
    .format = on_dmabuf_format,
    .modifier = on_dmabuf_modifier,
};

static void on_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *interface, uint32_t version) {
    ShengWlDisplayCache *cache = (ShengWlDisplayCache *)data;
    if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0 && !cache->dmabuf) {
        uint32_t bind_ver = version >= 3 ? 3 : version;
        if (bind_ver >= 2) {
            cache->dmabuf = (struct zwp_linux_dmabuf_v1 *)wl_registry_bind(
                reg, name, &zwp_linux_dmabuf_v1_interface, bind_ver);
            if (cache->dmabuf) {
                zwp_linux_dmabuf_v1_add_listener(cache->dmabuf, &kDmabufListener, cache);
            }
        }
    }
}

static void on_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener kRegistryListener = {
    .global = on_registry_global,
    .global_remove = on_registry_remove,
};

static ShengWlDisplayCache *dpy_cache_acquire(struct wl_display *wl_dpy) {
    if (!wl_dpy) return NULL;
    int fd = wl_display_get_fd(wl_dpy);
    int dpy_err = wl_display_get_error(wl_dpy);

    pthread_mutex_lock(&g_dpy_cache_lock);
    ShengWlDisplayCache **pp = &g_display_caches;
    while (*pp) {
        ShengWlDisplayCache *e = *pp;
        if (e->wl_dpy == wl_dpy) {
            if (!e->invalid && e->wl_fd == fd && dpy_err == 0) {
                e->refcount++;
                pthread_mutex_unlock(&g_dpy_cache_lock);
                return e;
            }
            /* Stale entry (reconnected fd or errored display): unlink so fresh one is created */
            e->invalid = true;
            e->in_list = false;
            *pp = e->next;
            e->next = NULL;
            continue;
        }
        pp = &e->next;
    }

    ShengWlDisplayCache *fresh = (ShengWlDisplayCache *)calloc(1, sizeof(*fresh));
    if (!fresh) {
        pthread_mutex_unlock(&g_dpy_cache_lock);
        return NULL;
    }
    fresh->wl_dpy = wl_dpy;
    fresh->wl_fd = fd;
    fresh->refcount = 1;
    fresh->in_list = true;
    pthread_mutex_init(&fresh->probe_lock, NULL);
    fresh->next = g_display_caches;
    g_display_caches = fresh;
    pthread_mutex_unlock(&g_dpy_cache_lock);
    return fresh;
}

static void dpy_cache_unref(ShengWlDisplayCache *cache) {
    if (!cache) return;
    pthread_mutex_lock(&g_dpy_cache_lock);
    cache->refcount--;
    if (cache->refcount > 0) {
        pthread_mutex_unlock(&g_dpy_cache_lock);
        return;
    }
    if (cache->in_list) {
        ShengWlDisplayCache **pp = &g_display_caches;
        while (*pp) {
            if (*pp == cache) {
                *pp = cache->next;
                break;
            }
            pp = &(*pp)->next;
        }
        cache->in_list = false;
        cache->next = NULL;
    }
    pthread_mutex_unlock(&g_dpy_cache_lock);

    if (cache->dmabuf) zwp_linux_dmabuf_v1_destroy(cache->dmabuf);
    if (cache->registry) wl_registry_destroy(cache->registry);
    if (cache->dpy_wrap) wl_proxy_wrapper_destroy(cache->dpy_wrap);
    if (cache->wl_queue) wl_event_queue_destroy(cache->wl_queue);
    pthread_mutex_destroy(&cache->probe_lock);
    free(cache);
}

static bool dpy_cache_get_dmabuf_and_mods(ShengWlDisplayCache *cache,
                                          uint32_t drm_fourcc,
                                          struct wl_event_queue *target_queue,
                                          struct zwp_linux_dmabuf_v1 **dmabuf_wrap_out,
                                          uint64_t *mods_out,
                                          uint32_t *mod_cnt_out) {
    *dmabuf_wrap_out = NULL;
    *mod_cnt_out = 0;
    if (!cache || !cache->wl_dpy || !target_queue) return false;
    if (wl_display_get_error(cache->wl_dpy) != 0) return false;

    pthread_mutex_lock(&cache->probe_lock);
    if (wl_display_get_error(cache->wl_dpy) != 0) {
        pthread_mutex_unlock(&cache->probe_lock);
        return false;
    }
    if (!cache->probed) {
        cache->wl_queue = wl_display_create_queue(cache->wl_dpy);
        if (cache->wl_queue) {
            cache->dpy_wrap = (struct wl_display *)wl_proxy_create_wrapper(cache->wl_dpy);
            if (cache->dpy_wrap) {
                wl_proxy_set_queue((struct wl_proxy *)cache->dpy_wrap, cache->wl_queue);
                cache->registry = wl_display_get_registry(cache->dpy_wrap);
                if (cache->registry) {
                    wl_registry_add_listener(cache->registry, &kRegistryListener, cache);
                    if (wl_display_roundtrip_queue(cache->wl_dpy, cache->wl_queue) >= 0 && cache->dmabuf) {
                        /* Second roundtrip receives zwp_linux_dmabuf_v1 modifier events */
                        if (wl_display_roundtrip_queue(cache->wl_dpy, cache->wl_queue) < 0) {
                            zwp_linux_dmabuf_v1_destroy(cache->dmabuf);
                            cache->dmabuf = NULL;
                        }
                    }
                }
            }
        }
        cache->probed = true;
        WDBG("probed wl_display=%p dmabuf=%p cached_fmt_mods=%u",
             (void *)cache->wl_dpy, (void *)cache->dmabuf, cache->fmt_mod_count);
    }

    if (!cache->dmabuf || wl_display_get_error(cache->wl_dpy) != 0) {
        pthread_mutex_unlock(&cache->probe_lock);
        return false;
    }

    uint32_t cnt = 0;
    for (uint32_t i = 0; i < cache->fmt_mod_count && cnt < MAX_KWIN_MODS; i++) {
        if (cache->fmt_mods[i].fourcc == drm_fourcc) {
            mods_out[cnt++] = cache->fmt_mods[i].mod;
        }
    }
    *mod_cnt_out = cnt;

    struct zwp_linux_dmabuf_v1 *wrap =
        (struct zwp_linux_dmabuf_v1 *)wl_proxy_create_wrapper(cache->dmabuf);
    if (wrap) {
        wl_proxy_set_queue((struct wl_proxy *)wrap, target_queue);
        *dmabuf_wrap_out = wrap;
    }
    pthread_mutex_unlock(&cache->probe_lock);
    return wrap != NULL;
}

static void destroy_swapchain_impl(ShengWlSwapchain *sc) {
    if (!sc) return;
    if (sc->dev_fn.wait_fences) {
        /* Ensure GPU has finished using any swapchain images before freeing */
        for (uint32_t i = 0; i < sc->image_count; i++) {
            if (sc->slots[i].present_fence && sc->slots[i].fence_submitted) {
                sc->dev_fn.wait_fences(sc->device, 1, &sc->slots[i].present_fence, VK_TRUE, 500000000ULL);
                sc->slots[i].fence_submitted = false;
            }
        }
    }
    if (sc->frame_cb) {
        wl_callback_destroy(sc->frame_cb);
        sc->frame_cb = NULL;
    }
    for (uint32_t i = 0; i < sc->image_count; i++) {
        SwapSlot *s = &sc->slots[i];
        if (s->wl_buf) wl_buffer_destroy(s->wl_buf);
        if (s->present_fence) sc->dev_fn.destroy_fence(sc->device, s->present_fence, NULL);
        if (s->image) sc->dev_fn.destroy_image(sc->device, s->image, NULL);
        if (s->mem) sc->dev_fn.free_mem(sc->device, s->mem, NULL);
    }
    if (sc->surf_wrap) {
        wl_proxy_wrapper_destroy(sc->surf_wrap);
        sc->surf_wrap = NULL;
    }
    if (sc->wl_queue) {
        wl_event_queue_destroy(sc->wl_queue);
        sc->wl_queue = NULL;
    }
    if (sc->dpy_cache) {
        dpy_cache_unref(sc->dpy_cache);
        sc->dpy_cache = NULL;
    }
    pthread_mutex_destroy(&sc->lock);
    free(sc);
}

static ShengWlSwapchain *find_swapchain_ref(VkSwapchainKHR handle) {
    if (!handle) return NULL;
    ShengWlSwapchain *found = NULL;
    pthread_mutex_lock(&g_wsi_lock);
    for (ShengWlSwapchain *sc = g_swapchains; sc; sc = sc->next) {
        if ((VkSwapchainKHR)(uintptr_t)sc == handle) {
            atomic_fetch_add_explicit(&sc->refcount, 1, memory_order_relaxed);
            found = sc;
            break;
        }
    }
    pthread_mutex_unlock(&g_wsi_lock);
    return found;
}

static void swapchain_unref(ShengWlSwapchain *sc) {
    if (!sc) return;
    if (atomic_fetch_sub_explicit(&sc->refcount, 1, memory_order_acq_rel) == 1) {
        destroy_swapchain_impl(sc);
    }
}

/*
 * Synchronously retires a swapchain and detaches its wl_surface wrapper.
 * Acquiring sc->lock acts as a full barrier against any concurrent
 * acquire_next_image / queue_present call: once this returns, no thread can
 * issue wl_surface_frame / attach / damage_buffer / commit on sc->surf_wrap.
 */
static void retire_swapchain_and_detach_surface(ShengWlSwapchain *sc, bool surface_dead) {
    if (!sc) return;
    if (surface_dead) {
        atomic_store_explicit(&sc->surface_dead, true, memory_order_release);
    }
    atomic_store_explicit(&sc->retiring, true, memory_order_release);
    pthread_mutex_lock(&sc->lock);
    sc->retired = true;
    if (sc->frame_cb) {
        wl_callback_destroy(sc->frame_cb);
        sc->frame_cb = NULL;
    }
    sc->frame_pending = false;
    if (sc->surf_wrap) {
        wl_proxy_wrapper_destroy(sc->surf_wrap);
        sc->surf_wrap = NULL;
    }
    pthread_mutex_unlock(&sc->lock);
}

/*
 * Pre-destroy barrier invoked by libShengDrmSyncFix before forwarding
 * wl_surface_destroy() to libwayland-client.
 */
static void sheng_wsi_notify_wl_surface_destroyed(void *wl_surf_ptr) {
    struct wl_surface *wl_surf = (struct wl_surface *)wl_surf_ptr;
    if (!wl_surf) return;

    ShengWlSwapchain *stack_list[16];
    ShengWlSwapchain **to_retire = stack_list;
    size_t cap = 16;
    size_t cnt = 0;

    pthread_mutex_lock(&g_wsi_lock);
    for (WlSurfaceEntry *e = g_surfaces; e; e = e->next) {
        if (e->wl_surf == wl_surf) {
            e->wl_surf_dead = true;
            e->wl_surf = NULL;
        }
    }
    for (ShengWlSwapchain *sc = g_swapchains; sc; sc = sc->next) {
        if (sc->wl_surf == wl_surf) {
            atomic_store_explicit(&sc->surface_dead, true, memory_order_release);
            atomic_store_explicit(&sc->retiring, true, memory_order_release);
            if (cnt == cap) {
                size_t new_cap = cap * 2;
                ShengWlSwapchain **grown = (ShengWlSwapchain **)malloc(new_cap * sizeof(*grown));
                if (grown) {
                    memcpy(grown, to_retire, cnt * sizeof(*grown));
                    if (to_retire != stack_list) free(to_retire);
                    to_retire = grown;
                    cap = new_cap;
                }
            }
            if (cnt < cap) {
                atomic_fetch_add_explicit(&sc->refcount, 1, memory_order_relaxed);
                to_retire[cnt++] = sc;
            }
        }
    }
    pthread_mutex_unlock(&g_wsi_lock);

    for (size_t i = 0; i < cnt; i++) {
        WDBG("wl_surface=%p destroying -> retiring swapchain %p before WL_SURFACE_DESTROY",
             (void *)wl_surf, (void *)to_retire[i]);
        retire_swapchain_and_detach_surface(to_retire[i], true);
        swapchain_unref(to_retire[i]);
    }
    if (to_retire != stack_list) {
        free(to_retire);
    }
}

void sheng_wsi_register_surface(VkInstance instance, VkSurfaceKHR surface,
                                struct wl_display *display, struct wl_surface *wl_surf) {
    if (!surface) return;
    ensure_wl_destroy_hook_registered();

    bool dead = (!display || !wl_surf);
    ShengWlDisplayCache *dpy_cache = dead ? NULL : dpy_cache_acquire(display);
    WlSurfaceEntry *e = (WlSurfaceEntry *)calloc(1, sizeof(*e));
    if (!e) {
        dpy_cache_unref(dpy_cache);
        return;
    }
    e->instance = instance;
    e->surface = surface;
    e->wl_dpy = display;
    e->wl_surf = wl_surf;
    e->dpy_cache = dpy_cache;
    e->wl_surf_dead = dead;
    pthread_mutex_lock(&g_wsi_lock);
    e->next = g_surfaces;
    g_surfaces = e;
    pthread_mutex_unlock(&g_wsi_lock);
    WDBG("register wl_surface=%p wl_dpy=%p dead=%d -> VkSurface=%p",
         (void *)wl_surf, (void *)display, dead ? 1 : 0, (void *)surface);
}

void sheng_wsi_unregister_surface(VkSurfaceKHR surface) {
    if (!surface) return;

    WlSurfaceEntry *removed = NULL;
    ShengWlSwapchain *stack_list[16];
    ShengWlSwapchain **to_retire = stack_list;
    size_t cap = 16;
    size_t cnt = 0;

    pthread_mutex_lock(&g_wsi_lock);
    WlSurfaceEntry **pp = &g_surfaces;
    while (*pp) {
        if ((*pp)->surface == surface) {
            removed = *pp;
            *pp = removed->next;
            removed->next = NULL;
            break;
        }
        pp = &(*pp)->next;
    }
    for (ShengWlSwapchain *sc = g_swapchains; sc; sc = sc->next) {
        if (sc->vk_surface == surface) {
            atomic_store_explicit(&sc->surface_dead, true, memory_order_release);
            atomic_store_explicit(&sc->retiring, true, memory_order_release);
            if (cnt == cap) {
                size_t new_cap = cap * 2;
                ShengWlSwapchain **grown = (ShengWlSwapchain **)malloc(new_cap * sizeof(*grown));
                if (grown) {
                    memcpy(grown, to_retire, cnt * sizeof(*grown));
                    if (to_retire != stack_list) free(to_retire);
                    to_retire = grown;
                    cap = new_cap;
                }
            }
            if (cnt < cap) {
                atomic_fetch_add_explicit(&sc->refcount, 1, memory_order_relaxed);
                to_retire[cnt++] = sc;
            }
        }
    }
    pthread_mutex_unlock(&g_wsi_lock);

    for (size_t i = 0; i < cnt; i++) {
        retire_swapchain_and_detach_surface(to_retire[i], true);
        swapchain_unref(to_retire[i]);
    }
    if (to_retire != stack_list) {
        free(to_retire);
    }
    if (removed) {
        dpy_cache_unref(removed->dpy_cache);
        free(removed);
    }
}

void sheng_wsi_cleanup_instance(VkInstance instance) {
    WlSurfaceEntry *removed_list = NULL;
    pthread_mutex_lock(&g_wsi_lock);
    WlSurfaceEntry **pp = &g_surfaces;
    while (*pp) {
        if ((*pp)->instance == instance) {
            WlSurfaceEntry *v = *pp;
            *pp = v->next;
            v->next = removed_list;
            removed_list = v;
        } else {
            pp = &(*pp)->next;
        }
    }
    pthread_mutex_unlock(&g_wsi_lock);

    while (removed_list) {
        WlSurfaceEntry *next = removed_list->next;
        dpy_cache_unref(removed_list->dpy_cache);
        free(removed_list);
        removed_list = next;
    }
}

static bool lookup_wl_surface(VkSurfaceKHR surface,
                              struct wl_display **dpy_out,
                              struct wl_surface **surf_out,
                              bool *dead_out) {
    bool found = false;
    *dpy_out = NULL;
    *surf_out = NULL;
    *dead_out = false;
    pthread_mutex_lock(&g_wsi_lock);
    for (WlSurfaceEntry *e = g_surfaces; e; e = e->next) {
        if (e->surface == surface) {
            *dpy_out = e->wl_dpy;
            *surf_out = e->wl_surf;
            *dead_out = e->wl_surf_dead;
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_wsi_lock);
    return found;
}

static uint32_t vk_format_to_drm_fourcc(VkFormat fmt, VkCompositeAlphaFlagBitsKHR alpha) {
    bool opaque = (alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR);
    switch (fmt) {
        case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB:
            return opaque ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888;
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
            return opaque ? DRM_FORMAT_XBGR8888 : DRM_FORMAT_ABGR8888;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            return opaque ? DRM_FORMAT_XBGR2101010 : DRM_FORMAT_ABGR2101010;
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            return opaque ? DRM_FORMAT_XRGB2101010 : DRM_FORMAT_ARGB2101010;
        default:
            return 0;
    }
}

/* Thread-safe Wayland queue wait with bounded millisecond timeout */
static int wl_wait_queue_ms(struct wl_display *dpy, struct wl_event_queue *queue, int timeout_ms) {
    if (wl_display_get_error(dpy) != 0) return -1;
    while (wl_display_prepare_read_queue(dpy, queue) != 0) {
        if (wl_display_dispatch_queue_pending(dpy, queue) < 0) return -1;
        return 1;
    }
    if (wl_display_flush(dpy) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(dpy);
        return -1;
    }
    struct pollfd pfd;
    pfd.fd = wl_display_get_fd(dpy);
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr > 0) {
        if (wl_display_read_events(dpy) < 0) return -1;
        if (wl_display_dispatch_queue_pending(dpy, queue) < 0) return -1;
        return 1;
    }
    wl_display_cancel_read(dpy);
    if (pr < 0 && errno != EINTR) return -1;
    return 0;
}

static void on_buffer_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    SwapSlot *slot = (SwapSlot *)data;
    slot->busy_by_compositor = false;
}

static const struct wl_buffer_listener kBufferListener = {
    .release = on_buffer_release,
};

static void on_frame_done(void *data, struct wl_callback *cb, uint32_t callback_time) {
    (void)callback_time;
    ShengWlSwapchain *sc = (ShengWlSwapchain *)data;
    if (sc->frame_cb == cb) {
        sc->frame_cb = NULL;
    }
    wl_callback_destroy(cb);
    sc->frame_pending = false;
}

static const struct wl_callback_listener kFrameListener = {
    .done = on_frame_done,
};

static VkFormatFeatureFlags required_features_for_usage(VkImageUsageFlags usage) {
    VkFormatFeatureFlags f = 0;
    if (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) f |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) f |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (usage & VK_IMAGE_USAGE_STORAGE_BIT) f |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) f |= VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if (usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) f |= VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return f;
}

void sheng_wsi_cleanup_device(VkDevice device) {
    ShengWlSwapchain *to_free = NULL;
    pthread_mutex_lock(&g_wsi_lock);
    ShengWlSwapchain **pp = &g_swapchains;
    while (*pp) {
        if ((*pp)->device == device) {
            ShengWlSwapchain *v = *pp;
            *pp = v->next;
            v->next = to_free;
            atomic_store_explicit(&v->retiring, true, memory_order_release);
            to_free = v;
        } else {
            pp = &(*pp)->next;
        }
    }
    pthread_mutex_unlock(&g_wsi_lock);
    while (to_free) {
        ShengWlSwapchain *next = to_free->next;
        to_free->next = NULL;
        retire_swapchain_and_detach_surface(to_free, false);
        swapchain_unref(to_free);
        to_free = next;
    }
}

static const VkImageFormatListCreateInfo *find_format_list_ci(const void *pNext) {
    const VkBaseInStructure *cur = (const VkBaseInStructure *)pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            return (const VkImageFormatListCreateInfo *)cur;
        }
        cur = cur->pNext;
    }
    return NULL;
}

VkResult sheng_wsi_create_swapchain(const ShengWsiInstFuncs *inst_fn,
                                    const ShengWsiDevFuncs *dev_fn,
                                    const VkSwapchainCreateInfoKHR *pCreateInfo,
                                    const VkAllocationCallbacks *pAllocator,
                                    VkSwapchainKHR *pSwapchain) {
    if (!inst_fn || !dev_fn || !pCreateInfo || !pSwapchain) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!pCreateInfo->surface) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    struct wl_display *wl_dpy = NULL;
    struct wl_surface *wl_surf = NULL;
    bool surf_dead = false;
    bool tracked = lookup_wl_surface(pCreateInfo->surface, &wl_dpy, &wl_surf, &surf_dead);
    if (tracked && (surf_dead || !wl_surf || !wl_dpy || wl_display_get_error(wl_dpy) != 0)) {
        WDBG("create_swapchain on dead/errored surface %p -> VK_ERROR_SURFACE_LOST_KHR",
             (void *)pCreateInfo->surface);
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    if (!wsi_dmabuf_enabled() || !dev_fn->dmabuf_wsi_ready || !tracked) {
        return dev_fn->next_create_swapchain(dev_fn->device, pCreateInfo, pAllocator, pSwapchain);
    }

    uint32_t drm_fourcc = vk_format_to_drm_fourcc(pCreateInfo->imageFormat, pCreateInfo->compositeAlpha);
    if (drm_fourcc == 0 || pCreateInfo->imageExtent.width == 0 || pCreateInfo->imageExtent.height == 0) {
        return dev_fn->next_create_swapchain(dev_fn->device, pCreateInfo, pAllocator, pSwapchain);
    }

    ShengWlSwapchain *sc = (ShengWlSwapchain *)calloc(1, sizeof(*sc));
    if (!sc) return VK_ERROR_OUT_OF_HOST_MEMORY;
    pthread_mutex_init(&sc->lock, NULL);
    atomic_init(&sc->refcount, 1);
    atomic_init(&sc->retiring, false);
    atomic_init(&sc->surface_dead, false);
    sc->device = dev_fn->device;
    sc->vk_surface = pCreateInfo->surface;
    sc->dev_fn = *dev_fn;
    sc->wl_dpy = wl_dpy;
    sc->wl_surf = wl_surf;
    sc->width = pCreateInfo->imageExtent.width;
    sc->height = pCreateInfo->imageExtent.height;
    sc->drm_fourcc = drm_fourcc;
    sc->present_mode = pCreateInfo->presentMode;
    sc->dev_fn.get_device_queue(dev_fn->device, dev_fn->gfx_queue_family, 0, &sc->gfx_queue);

    struct zwp_linux_dmabuf_v1 *dmabuf_wrap = NULL;

    sc->dpy_cache = dpy_cache_acquire(wl_dpy);
    if (!sc->dpy_cache) goto fallback;
    sc->wl_queue = wl_display_create_queue(wl_dpy);
    if (!sc->wl_queue) goto fallback;

    if (!dpy_cache_get_dmabuf_and_mods(sc->dpy_cache, drm_fourcc, sc->wl_queue,
                                       &dmabuf_wrap, sc->kwin_mods, &sc->kwin_mod_count)) {
        if (wl_display_get_error(wl_dpy) != 0) {
            destroy_swapchain_impl(sc);
            return VK_ERROR_SURFACE_LOST_KHR;
        }
        goto fallback;
    }

    /* Intersect KWin advertised modifiers with Turnip supported single-plane modifiers */
    VkDrmFormatModifierPropertiesEXT tu_mods[16];
    VkDrmFormatModifierPropertiesListEXT ml;
    memset(&ml, 0, sizeof(ml));
    ml.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
    ml.drmFormatModifierCount = 16;
    ml.pDrmFormatModifierProperties = tu_mods;
    VkFormatProperties2 fp2;
    memset(&fp2, 0, sizeof(fp2));
    fp2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    fp2.pNext = &ml;
    inst_fn->get_fmt_props2(dev_fn->physical_device, pCreateInfo->imageFormat, &fp2);

    VkFormatFeatureFlags need_feat = required_features_for_usage(pCreateInfo->imageUsage);
    bool have_ubwc = false, have_linear = false;
    for (uint32_t t = 0; t < ml.drmFormatModifierCount && t < 16; t++) {
        if (tu_mods[t].drmFormatModifierPlaneCount != 1) continue;
        if ((tu_mods[t].drmFormatModifierTilingFeatures & need_feat) != need_feat) continue;
        uint64_t tm = tu_mods[t].drmFormatModifier;
        bool kwin_ok = (sc->kwin_mod_count == 0);
        for (uint32_t k = 0; k < sc->kwin_mod_count; k++) {
            if (sc->kwin_mods[k] == tm) { kwin_ok = true; break; }
        }
        if (!kwin_ok) continue;
        if (tm == DRM_FORMAT_MOD_QCOM_COMPRESSED) have_ubwc = true;
        else if (tm == DRM_FORMAT_MOD_LINEAR) have_linear = true;
    }

    uint64_t mod_list[2];
    uint32_t mod_cnt = 0;
    if (have_ubwc && !wsi_force_linear()) mod_list[mod_cnt++] = DRM_FORMAT_MOD_QCOM_COMPRESSED;
    if (have_linear) mod_list[mod_cnt++] = DRM_FORMAT_MOD_LINEAR;
    if (mod_cnt == 0) {
        WDBG("no common modifier for fmt=%d fourcc=%.4s usage=0x%x (kwin_mods=%u), fallback",
             pCreateInfo->imageFormat, (char *)&drm_fourcc, pCreateInfo->imageUsage, sc->kwin_mod_count);
        goto fallback;
    }

    VkPhysicalDeviceMemoryProperties mp;
    inst_fn->get_mem_props(dev_fn->physical_device, &mp);

    uint32_t img_cnt = pCreateInfo->minImageCount;
    if (img_cnt < 3) img_cnt = 3;
    if (img_cnt > 4) img_cnt = 4;
    if (img_cnt > MAX_SWAPCHAIN_IMAGES) img_cnt = MAX_SWAPCHAIN_IMAGES;
    sc->image_count = img_cnt;

    const VkImageFormatListCreateInfo *fmt_list = find_format_list_ci(pCreateInfo->pNext);

    for (uint32_t i = 0; i < img_cnt; i++) {
        SwapSlot *slot = &sc->slots[i];
        slot->owner = sc;

        VkImageFormatListCreateInfo fmt_list_copy;
        VkExternalMemoryImageCreateInfo ext_ii;
        memset(&ext_ii, 0, sizeof(ext_ii));
        ext_ii.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        ext_ii.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        if (fmt_list) {
            fmt_list_copy = *fmt_list;
            fmt_list_copy.pNext = NULL;
            ext_ii.pNext = &fmt_list_copy;
        }

        VkImageDrmFormatModifierListCreateInfoEXT mod_ci;
        memset(&mod_ci, 0, sizeof(mod_ci));
        mod_ci.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
        mod_ci.pNext = &ext_ii;
        mod_ci.drmFormatModifierCount = mod_cnt;
        mod_ci.pDrmFormatModifiers = mod_list;

        VkImageCreateInfo ii;
        memset(&ii, 0, sizeof(ii));
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.pNext = &mod_ci;
        if (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) {
            ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        }
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = pCreateInfo->imageFormat;
        ii.extent = (VkExtent3D){ sc->width, sc->height, 1 };
        ii.mipLevels = 1;
        ii.arrayLayers = pCreateInfo->imageArrayLayers ? pCreateInfo->imageArrayLayers : 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        ii.usage = pCreateInfo->imageUsage;
        ii.sharingMode = pCreateInfo->imageSharingMode;
        ii.queueFamilyIndexCount = pCreateInfo->queueFamilyIndexCount;
        ii.pQueueFamilyIndices = pCreateInfo->pQueueFamilyIndices;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (dev_fn->create_image(dev_fn->device, &ii, NULL, &slot->image) != VK_SUCCESS) {
            WDBG("vkCreateImage failed on slot %u, fallback", i);
            goto fallback;
        }

        VkMemoryRequirements req;
        dev_fn->get_image_mem_reqs(dev_fn->device, slot->image, &req);
        uint32_t mtype = UINT32_MAX;
        for (uint32_t m = 0; m < mp.memoryTypeCount; m++) {
            if ((req.memoryTypeBits & (1u << m)) &&
                (mp.memoryTypes[m].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                mtype = m;
                break;
            }
        }
        if (mtype == UINT32_MAX) {
            for (uint32_t m = 0; m < mp.memoryTypeCount; m++) {
                if (req.memoryTypeBits & (1u << m)) { mtype = m; break; }
            }
        }
        if (mtype == UINT32_MAX) goto fallback;

        VkExportMemoryAllocateInfo exp_ai;
        memset(&exp_ai, 0, sizeof(exp_ai));
        exp_ai.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exp_ai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkMemoryDedicatedAllocateInfo ded_ai;
        memset(&ded_ai, 0, sizeof(ded_ai));
        ded_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded_ai.pNext = &exp_ai;
        ded_ai.image = slot->image;

        VkMemoryAllocateInfo ai;
        memset(&ai, 0, sizeof(ai));
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.pNext = &ded_ai;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = mtype;

        if (dev_fn->alloc_mem(dev_fn->device, &ai, NULL, &slot->mem) != VK_SUCCESS) {
            WDBG("vkAllocateMemory failed on slot %u, fallback", i);
            goto fallback;
        }
        if (dev_fn->bind_image_mem(dev_fn->device, slot->image, slot->mem, 0) != VK_SUCCESS) {
            goto fallback;
        }

        VkImageDrmFormatModifierPropertiesEXT mod_props;
        memset(&mod_props, 0, sizeof(mod_props));
        mod_props.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
        if (dev_fn->get_img_drm_mod_props(dev_fn->device, slot->image, &mod_props) != VK_SUCCESS) {
            goto fallback;
        }
        sc->chosen_mod = mod_props.drmFormatModifier;

        VkImageSubresource sub;
        memset(&sub, 0, sizeof(sub));
        sub.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT;
        VkSubresourceLayout lay;
        memset(&lay, 0, sizeof(lay));
        dev_fn->get_img_subres_layout(dev_fn->device, slot->image, &sub, &lay);

        VkMemoryGetFdInfoKHR gfi;
        memset(&gfi, 0, sizeof(gfi));
        gfi.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        gfi.memory = slot->mem;
        gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int dmabuf_fd = -1;
        if (dev_fn->get_memory_fd(dev_fn->device, &gfi, &dmabuf_fd) != VK_SUCCESS || dmabuf_fd < 0) {
            WDBG("vkGetMemoryFdKHR failed on slot %u, fallback", i);
            goto fallback;
        }

        struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dmabuf_wrap);
        if (!params) {
            close(dmabuf_fd);
            goto fallback;
        }
        zwp_linux_buffer_params_v1_add(params, dmabuf_fd, 0,
                                       (uint32_t)lay.offset, (uint32_t)lay.rowPitch,
                                       (uint32_t)(sc->chosen_mod >> 32),
                                       (uint32_t)(sc->chosen_mod & 0xffffffffu));
        slot->wl_buf = zwp_linux_buffer_params_v1_create_immed(params, (int32_t)sc->width,
                                                               (int32_t)sc->height, drm_fourcc, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        close(dmabuf_fd);
        if (!slot->wl_buf) goto fallback;
        wl_buffer_add_listener(slot->wl_buf, &kBufferListener, slot);

        VkFenceCreateInfo fci;
        memset(&fci, 0, sizeof(fci));
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (dev_fn->create_fence(dev_fn->device, &fci, NULL, &slot->present_fence) != VK_SUCCESS) {
            goto fallback;
        }
    }

    wl_proxy_wrapper_destroy(dmabuf_wrap);
    dmabuf_wrap = NULL;

    /*
     * Atomically verify wl_surf is still alive, create surf_wrap, and publish sc
     * on g_swapchains under g_wsi_lock so sheng_wsi_notify_wl_surface_destroyed()
     * cannot race between wrapper creation and list insertion.
     */
    sc->last_acquired = img_cnt - 1;
    pthread_mutex_lock(&g_wsi_lock);
    bool surface_still_alive = false;
    for (WlSurfaceEntry *e = g_surfaces; e; e = e->next) {
        if (e->surface == pCreateInfo->surface && !e->wl_surf_dead && e->wl_surf == wl_surf) {
            surface_still_alive = true;
            break;
        }
    }
    if (!surface_still_alive || wl_display_get_error(wl_dpy) != 0) {
        pthread_mutex_unlock(&g_wsi_lock);
        WDBG("surface %p died during create_swapchain -> VK_ERROR_SURFACE_LOST_KHR",
             (void *)pCreateInfo->surface);
        destroy_swapchain_impl(sc);
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    sc->surf_wrap = (struct wl_surface *)wl_proxy_create_wrapper(wl_surf);
    if (!sc->surf_wrap) {
        pthread_mutex_unlock(&g_wsi_lock);
        goto fallback;
    }
    wl_proxy_set_queue((struct wl_proxy *)sc->surf_wrap, sc->wl_queue);
    sc->next = g_swapchains;
    g_swapchains = sc;
    pthread_mutex_unlock(&g_wsi_lock);

    if (pCreateInfo->oldSwapchain != VK_NULL_HANDLE) {
        ShengWlSwapchain *old = find_swapchain_ref(pCreateInfo->oldSwapchain);
        if (old) {
            retire_swapchain_and_detach_surface(old, false);
            swapchain_unref(old);
        }
    }

    *pSwapchain = (VkSwapchainKHR)(uintptr_t)sc;
    WDBG("created zero-copy dmabuf swapchain %p: %ux%u fourcc=%.4s mod=0x%llx imgs=%u mode=%d",
         (void *)sc, sc->width, sc->height, (char *)&drm_fourcc,
         (unsigned long long)sc->chosen_mod, img_cnt, sc->present_mode);
    return VK_SUCCESS;

fallback:
    if (dmabuf_wrap) {
        wl_proxy_wrapper_destroy(dmabuf_wrap);
    }
    destroy_swapchain_impl(sc);
    {
        struct wl_display *cur_dpy = NULL;
        struct wl_surface *cur_surf = NULL;
        bool cur_dead = false;
        if (!lookup_wl_surface(pCreateInfo->surface, &cur_dpy, &cur_surf, &cur_dead) ||
            cur_dead || !cur_surf || !cur_dpy || wl_display_get_error(cur_dpy) != 0) {
            WDBG("fallback aborted: surface %p dead/lost -> VK_ERROR_SURFACE_LOST_KHR",
                 (void *)pCreateInfo->surface);
            return VK_ERROR_SURFACE_LOST_KHR;
        }
    }
    return dev_fn->next_create_swapchain(dev_fn->device, pCreateInfo, pAllocator, pSwapchain);
}

bool sheng_wsi_destroy_swapchain(const ShengWsiDevFuncs *dev_fn,
                                 VkSwapchainKHR swapchain,
                                 const VkAllocationCallbacks *pAllocator) {
    (void)dev_fn; (void)pAllocator;
    if (!swapchain) return false;
    ShengWlSwapchain *victim = NULL;
    pthread_mutex_lock(&g_wsi_lock);
    ShengWlSwapchain **pp = &g_swapchains;
    while (*pp) {
        if ((VkSwapchainKHR)(uintptr_t)(*pp) == swapchain) {
            victim = *pp;
            *pp = victim->next;
            victim->next = NULL;
            atomic_store_explicit(&victim->retiring, true, memory_order_release);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_wsi_lock);
    if (!victim) return false;
    retire_swapchain_and_detach_surface(victim, false);
    swapchain_unref(victim);
    return true;
}

bool sheng_wsi_get_swapchain_images(VkSwapchainKHR swapchain,
                                    uint32_t *pSwapchainImageCount,
                                    VkImage *pSwapchainImages,
                                    VkResult *out_res) {
    ShengWlSwapchain *sc = find_swapchain_ref(swapchain);
    if (!sc) return false;
    if (!pSwapchainImageCount) {
        swapchain_unref(sc);
        *out_res = VK_ERROR_INITIALIZATION_FAILED;
        return true;
    }
    if (!pSwapchainImages) {
        *pSwapchainImageCount = sc->image_count;
        swapchain_unref(sc);
        *out_res = VK_SUCCESS;
        return true;
    }
    uint32_t cap = *pSwapchainImageCount;
    uint32_t n = cap < sc->image_count ? cap : sc->image_count;
    for (uint32_t i = 0; i < n; i++) {
        pSwapchainImages[i] = sc->slots[i].image;
    }
    *pSwapchainImageCount = n;
    *out_res = (n < sc->image_count) ? VK_INCOMPLETE : VK_SUCCESS;
    swapchain_unref(sc);
    return true;
}

static VkResult retired_result_locked(ShengWlSwapchain *sc) {
    if (atomic_load_explicit(&sc->surface_dead, memory_order_acquire) ||
        wl_display_get_error(sc->wl_dpy) != 0) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    return VK_ERROR_OUT_OF_DATE_KHR;
}

bool sheng_wsi_acquire_next_image(const ShengWsiDevFuncs *dev_fn,
                                  VkSwapchainKHR swapchain,
                                  uint64_t timeout,
                                  VkSemaphore semaphore,
                                  VkFence fence,
                                  uint32_t *pImageIndex,
                                  VkResult *out_res) {
    ShengWlSwapchain *sc = find_swapchain_ref(swapchain);
    if (!sc) return false;

    pthread_mutex_lock(&sc->lock);
    if (sc->retired || atomic_load_explicit(&sc->retiring, memory_order_acquire) ||
        !sc->surf_wrap || wl_display_get_error(sc->wl_dpy) != 0) {
        VkResult res = retired_result_locked(sc);
        pthread_mutex_unlock(&sc->lock);
        swapchain_unref(sc);
        *out_res = res;
        return true;
    }

    int chosen = -1;
    struct timespec start_ts;
    clock_gettime(CLOCK_MONOTONIC, &start_ts);
    uint64_t start_ns = (uint64_t)start_ts.tv_sec * 1000000000ULL + (uint64_t)start_ts.tv_nsec;

    for (;;) {
        if (sc->retired || atomic_load_explicit(&sc->retiring, memory_order_acquire) ||
            !sc->surf_wrap || wl_display_get_error(sc->wl_dpy) != 0) {
            VkResult res = retired_result_locked(sc);
            pthread_mutex_unlock(&sc->lock);
            swapchain_unref(sc);
            *out_res = res;
            return true;
        }
        if (wl_display_dispatch_queue_pending(sc->wl_dpy, sc->wl_queue) < 0) {
            pthread_mutex_unlock(&sc->lock);
            swapchain_unref(sc);
            *out_res = VK_ERROR_SURFACE_LOST_KHR;
            return true;
        }
        for (uint32_t step = 1; step <= sc->image_count; step++) {
            uint32_t idx = (sc->last_acquired + step) % sc->image_count;
            if (!sc->slots[idx].busy_by_compositor && !sc->slots[idx].acquired) {
                chosen = (int)idx;
                break;
            }
        }
        if (chosen >= 0) break;

        if (timeout == 0) {
            pthread_mutex_unlock(&sc->lock);
            swapchain_unref(sc);
            *out_res = VK_NOT_READY;
            return true;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        uint64_t now_ns = (uint64_t)now_ts.tv_sec * 1000000000ULL + (uint64_t)now_ts.tv_nsec;
        uint64_t elapsed = now_ns - start_ns;
        int wait_ms = 10;
        if (timeout != UINT64_MAX) {
            if (elapsed >= timeout) {
                pthread_mutex_unlock(&sc->lock);
                swapchain_unref(sc);
                *out_res = VK_TIMEOUT;
                return true;
            }
            uint64_t rem_ms = (timeout - elapsed + 999999ULL) / 1000000ULL;
            if (rem_ms < (uint64_t)wait_ms) wait_ms = (int)rem_ms;
            if (wait_ms < 1) wait_ms = 1;
        }
        if (wl_wait_queue_ms(sc->wl_dpy, sc->wl_queue, wait_ms) < 0) {
            pthread_mutex_unlock(&sc->lock);
            swapchain_unref(sc);
            *out_res = VK_ERROR_SURFACE_LOST_KHR;
            return true;
        }
    }

    SwapSlot *slot = &sc->slots[chosen];
    if (slot->fence_submitted) {
        for (int attempt = 0; attempt < 20; attempt++) {
            if (atomic_load_explicit(&sc->retiring, memory_order_acquire)) {
                VkResult res = retired_result_locked(sc);
                pthread_mutex_unlock(&sc->lock);
                swapchain_unref(sc);
                *out_res = res;
                return true;
            }
            VkResult wr = dev_fn->wait_fences(sc->device, 1, &slot->present_fence, VK_TRUE, 50000000ULL);
            if (wr != VK_TIMEOUT) {
                slot->fence_submitted = false;
                break;
            }
        }
    }

    if (sc->retired || atomic_load_explicit(&sc->retiring, memory_order_acquire) ||
        !sc->surf_wrap || wl_display_get_error(sc->wl_dpy) != 0) {
        VkResult res = retired_result_locked(sc);
        pthread_mutex_unlock(&sc->lock);
        swapchain_unref(sc);
        *out_res = res;
        return true;
    }

    slot->acquired = true;
    sc->last_acquired = (uint32_t)chosen;
    *pImageIndex = (uint32_t)chosen;

    if (semaphore != VK_NULL_HANDLE || fence != VK_NULL_HANDLE) {
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        if (semaphore != VK_NULL_HANDLE) {
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &semaphore;
        }
        dev_fn->queue_submit(sc->gfx_queue, 1, &si, fence);
    }

    pthread_mutex_unlock(&sc->lock);
    swapchain_unref(sc);
    *out_res = VK_SUCCESS;
    return true;
}

static const VkPresentRegionsKHR *find_present_regions(const void *pNext) {
    const VkBaseInStructure *cur = (const VkBaseInStructure *)pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR) {
            return (const VkPresentRegionsKHR *)cur;
        }
        cur = cur->pNext;
    }
    return NULL;
}

static const VkSwapchainPresentFenceInfoEXT *find_present_fence_info(const void *pNext) {
    const VkBaseInStructure *cur = (const VkBaseInStructure *)pNext;
    while (cur) {
        if (cur->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT) {
            return (const VkSwapchainPresentFenceInfoEXT *)cur;
        }
        cur = cur->pNext;
    }
    return NULL;
}

bool sheng_wsi_queue_present(const ShengWsiDevFuncs *dev_fn,
                             VkQueue queue,
                             const VkPresentInfoKHR *pPresentInfo,
                             VkResult *out_res) {
    if (!pPresentInfo || pPresentInfo->swapchainCount == 0) return false;

    /* Check if any swapchain in pPresentInfo belongs to us */
    bool any_ours = false;
    pthread_mutex_lock(&g_wsi_lock);
    for (uint32_t i = 0; i < pPresentInfo->swapchainCount && !any_ours; i++) {
        VkSwapchainKHR h = pPresentInfo->pSwapchains[i];
        for (ShengWlSwapchain *sc = g_swapchains; sc; sc = sc->next) {
            if ((VkSwapchainKHR)(uintptr_t)sc == h) {
                any_ours = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_wsi_lock);
    if (!any_ours) return false;

    const VkPresentRegionsKHR *regions = find_present_regions(pPresentInfo->pNext);
    const VkSwapchainPresentFenceInfoEXT *pfence = find_present_fence_info(pPresentInfo->pNext);
    VkResult overall = VK_SUCCESS;
    bool consumed_wait_sems = false;

    for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
        ShengWlSwapchain *sc = find_swapchain_ref(pPresentInfo->pSwapchains[i]);
        if (!sc) {
            /* Forward any non-Wayland swapchain in a mixed present */
            VkPresentInfoKHR sub = *pPresentInfo;
            sub.pNext = NULL;
            sub.waitSemaphoreCount = consumed_wait_sems ? 0 : pPresentInfo->waitSemaphoreCount;
            sub.pWaitSemaphores = consumed_wait_sems ? NULL : pPresentInfo->pWaitSemaphores;
            sub.swapchainCount = 1;
            sub.pSwapchains = &pPresentInfo->pSwapchains[i];
            sub.pImageIndices = &pPresentInfo->pImageIndices[i];
            VkResult sr = VK_SUCCESS;
            sub.pResults = &sr;
            VkResult r = dev_fn->next_queue_present(queue, &sub);
            consumed_wait_sems = true;
            if (pPresentInfo->pResults) pPresentInfo->pResults[i] = sr;
            if (overall == VK_SUCCESS && r != VK_SUCCESS) overall = r;
            continue;
        }

        uint32_t idx = pPresentInfo->pImageIndices[i];
        pthread_mutex_lock(&sc->lock);
        if (sc->retired || atomic_load_explicit(&sc->retiring, memory_order_acquire) ||
            !sc->surf_wrap || idx >= sc->image_count || wl_display_get_error(sc->wl_dpy) != 0) {
            VkResult res = (idx >= sc->image_count) ? VK_ERROR_OUT_OF_DATE_KHR : retired_result_locked(sc);
            if (pfence && i < pfence->swapchainCount && pfence->pFences && pfence->pFences[i] != VK_NULL_HANDLE) {
                dev_fn->queue_submit(queue, 0, NULL, pfence->pFences[i]);
            }
            pthread_mutex_unlock(&sc->lock);
            swapchain_unref(sc);
            if (pPresentInfo->pResults) pPresentInfo->pResults[i] = res;
            if (overall == VK_SUCCESS) overall = res;
            continue;
        }

        sc->gfx_queue = queue;
        SwapSlot *slot = &sc->slots[idx];

        /*
         * Wait for GPU rendering to complete before committing to KWin so KWin
         * always reads finished pixels (kernel 5.15 lacks DMA_BUF_IOCTL_IMPORT_SYNC_FILE).
         * Also properly consumes pWaitSemaphores per Vulkan spec.
         */
        dev_fn->reset_fences(sc->device, 1, &slot->present_fence);
        VkPipelineStageFlags stage_stack[8];
        VkPipelineStageFlags *stages = stage_stack;
        uint32_t wcnt = consumed_wait_sems ? 0 : pPresentInfo->waitSemaphoreCount;
        if (wcnt > 8) {
            stages = (VkPipelineStageFlags *)malloc(wcnt * sizeof(*stages));
        }
        for (uint32_t s = 0; s < wcnt; s++) {
            stages[s] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        VkSubmitInfo si;
        memset(&si, 0, sizeof(si));
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = wcnt;
        si.pWaitSemaphores = wcnt ? pPresentInfo->pWaitSemaphores : NULL;
        si.pWaitDstStageMask = wcnt ? stages : NULL;
        VkResult sub_res = dev_fn->queue_submit(queue, 1, &si, slot->present_fence);
        consumed_wait_sems = true;
        if (stages != stage_stack) free(stages);

        bool aborted = false;
        VkResult abort_res = VK_ERROR_OUT_OF_DATE_KHR;

        if (sub_res == VK_SUCCESS) {
            slot->fence_submitted = true;
            for (int attempt = 0; attempt < 20; attempt++) {
                if (atomic_load_explicit(&sc->retiring, memory_order_acquire)) {
                    aborted = true;
                    abort_res = retired_result_locked(sc);
                    break;
                }
                VkResult wr = dev_fn->wait_fences(sc->device, 1, &slot->present_fence, VK_TRUE, 50000000ULL);
                if (wr != VK_TIMEOUT) {
                    slot->fence_submitted = false;
                    break;
                }
            }
        }

        /* For FIFO present mode, pace commits against KWin's wl_surface_frame VSync callback */
        if (!aborted &&
            (sc->present_mode == VK_PRESENT_MODE_FIFO_KHR ||
             sc->present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR)) {
            struct timespec t0;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            uint64_t t0_ns = (uint64_t)t0.tv_sec * 1000000000ULL + (uint64_t)t0.tv_nsec;
            while (sc->frame_pending) {
                if (sc->retired || atomic_load_explicit(&sc->retiring, memory_order_acquire) ||
                    !sc->surf_wrap || wl_display_get_error(sc->wl_dpy) != 0) {
                    aborted = true;
                    abort_res = retired_result_locked(sc);
                    break;
                }
                if (wl_display_dispatch_queue_pending(sc->wl_dpy, sc->wl_queue) < 0) {
                    aborted = true;
                    abort_res = VK_ERROR_SURFACE_LOST_KHR;
                    break;
                }
                if (!sc->frame_pending) break;
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                uint64_t el_ms = (((uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec) - t0_ns) / 1000000ULL;
                if (el_ms >= 80) {
                    /* Surface likely occluded/minimized; don't stall app indefinitely */
                    break;
                }
                int slice_ms = (int)(80 - el_ms);
                if (slice_ms > 10) slice_ms = 10;
                if (slice_ms < 1) slice_ms = 1;
                int r = wl_wait_queue_ms(sc->wl_dpy, sc->wl_queue, slice_ms);
                if (r < 0) {
                    aborted = true;
                    abort_res = VK_ERROR_SURFACE_LOST_KHR;
                    break;
                }
            }
        }

        /* Final check right before issuing any wl_surface_* protocol requests */
        if (!aborted &&
            (sc->retired || atomic_load_explicit(&sc->retiring, memory_order_acquire) ||
             !sc->surf_wrap || wl_display_get_error(sc->wl_dpy) != 0)) {
            aborted = true;
            abort_res = retired_result_locked(sc);
        }

        if (aborted) {
            slot->acquired = false;
            if (pfence && i < pfence->swapchainCount && pfence->pFences && pfence->pFences[i] != VK_NULL_HANDLE) {
                dev_fn->queue_submit(queue, 0, NULL, pfence->pFences[i]);
            }
            pthread_mutex_unlock(&sc->lock);
            swapchain_unref(sc);
            if (pPresentInfo->pResults) pPresentInfo->pResults[i] = abort_res;
            if (overall == VK_SUCCESS) overall = abort_res;
            continue;
        }

        if ((sc->present_mode == VK_PRESENT_MODE_FIFO_KHR ||
             sc->present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR) &&
            !sc->frame_pending) {
            sc->frame_cb = wl_surface_frame(sc->surf_wrap);
            if (sc->frame_cb) {
                sc->frame_pending = true;
                wl_callback_add_listener(sc->frame_cb, &kFrameListener, sc);
            }
        }

        wl_surface_attach(sc->surf_wrap, slot->wl_buf, 0, 0);
        bool sent_partial = false;
        if (regions && i < regions->swapchainCount && regions->pRegions &&
            regions->pRegions[i].rectangleCount > 0 && regions->pRegions[i].pRectangles) {
            const VkPresentRegionKHR *pr = &regions->pRegions[i];
            for (uint32_t r = 0; r < pr->rectangleCount; r++) {
                const VkRectLayerKHR *rc = &pr->pRectangles[r];
                wl_surface_damage_buffer(sc->surf_wrap, rc->offset.x, rc->offset.y,
                                         (int32_t)rc->extent.width, (int32_t)rc->extent.height);
            }
            sent_partial = true;
        }
        if (!sent_partial) {
            wl_surface_damage_buffer(sc->surf_wrap, 0, 0, (int32_t)sc->width, (int32_t)sc->height);
        }
        slot->acquired = false;
        slot->busy_by_compositor = true;
        wl_surface_commit(sc->surf_wrap);
        VkResult pres_res = VK_SUCCESS;
        if ((wl_display_flush(sc->wl_dpy) < 0 && errno != EAGAIN) ||
            wl_display_get_error(sc->wl_dpy) != 0) {
            pres_res = VK_ERROR_SURFACE_LOST_KHR;
        }

        if (pfence && i < pfence->swapchainCount && pfence->pFences && pfence->pFences[i] != VK_NULL_HANDLE) {
            dev_fn->queue_submit(queue, 0, NULL, pfence->pFences[i]);
        }

        if (pPresentInfo->pResults) pPresentInfo->pResults[i] = pres_res;
        if (overall == VK_SUCCESS && pres_res != VK_SUCCESS) overall = pres_res;
        pthread_mutex_unlock(&sc->lock);
        swapchain_unref(sc);
    }

    *out_res = overall;
    return true;
}
