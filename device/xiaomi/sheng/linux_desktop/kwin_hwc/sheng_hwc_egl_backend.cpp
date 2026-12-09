#include "sheng_hwc_egl_backend.h"

#include "sheng_hwc_backend.h"
#include "sheng_hwc_output.h"

#include "compositor.h"
#include "core/colorpipeline.h"
#include "core/colorspace.h"
#include "core/drmdevice.h"
#include "core/graphicsbuffer.h"
#include "core/output.h"
#include "core/renderbackend.h"
#include "core/renderloop.h"
#include "core/syncobjtimeline.h"
#include "cursor.h"
#include "effect/effecthandler.h"
#include "main.h"
#include "opengl/eglcontext.h"
#include "opengl/egldisplay.h"
#include "opengl/eglnativefence.h"
#include "opengl/glframebuffer.h"
#include "opengl/gltexture.h"
#include "opengl/glutils.h"
#include "platformsupport/scenes/opengl/basiceglsurfacetexture_wayland.h"
#include "scene/decorationitem.h"
#include "scene/shadowitem.h"
#include "scene/surfaceitem_wayland.h"
#include "scene/windowitem.h"
#include "scene/workspacescene.h"
#include "wayland/linuxdmabufv1clientbuffer.h"
#include "wayland/surface.h"
#include "wayland_server.h"
#include "window.h"
#include "workspace.h"

#include <QMetaObject>
#include <QSocketNotifier>

#include <drm_fourcc.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

#ifndef DRM_FORMAT_MOD_QCOM_COMPRESSED
#define DRM_FORMAT_MOD_QCOM_COMPRESSED 0x0500000000000001ULL
#endif

#ifndef DRM_FORMAT_P010
#define DRM_FORMAT_P010 fourcc_code('P', '0', '1', '0')
#endif

#ifndef EGL_PLATFORM_SURFACELESS_MESA
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD
#endif

#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif

#ifndef EGL_SYNC_NATIVE_FENCE_FD_ANDROID
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#endif

namespace sheng_hwc {

namespace {

constexpr size_t kMaxDirectScanoutCache = 30;
constexpr std::chrono::milliseconds kMaxDirectBufHoldDuration{75};
constexpr int kDirectHoldSafetyTimerMs = 80;
constexpr uint32_t kMaxDirectBufInFlightPerEntry = 4;

std::chrono::nanoseconds steadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
}

bool isVideoDrmFormat(uint32_t format)
{
    switch (format) {
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_NV21:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_YUV420:
    case DRM_FORMAT_YVU420:
    case DRM_FORMAT_YUYV:
    case DRM_FORMAT_UYVY:
        return true;
    default:
        return false;
    }
}

bool isStaticShellWindow(const KWin::Window *window)
{
    return window && (window->isDock() || window->isDesktop());
}

bool isDirectScanoutFormatAllowed(uint32_t format, uint64_t modifier)
{
    if (modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED) {
        return format == DRM_FORMAT_XBGR8888 || format == DRM_FORMAT_ABGR8888;
    }
    if (modifier == DRM_FORMAT_MOD_LINEAR) {
        return format == DRM_FORMAT_XBGR8888 || format == DRM_FORMAT_ABGR8888
            || format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888;
    }
    return false;
}

bool regionActuallyContains(const QRegion &region, const QRect &rect)
{
    return !rect.isEmpty() && (region & rect) == rect;
}

// Intercept epoxy_eglDupNativeFenceFDANDROID between doBeginFrame() and doEndFrame() so we
// reuse the exact sync_file FD already flushed by KWin::ItemRendererOpenGL::endFrame() instead
// of issuing a redundant second eglCreateSyncKHR + glFlush + vkQueueSubmit + kgsl_ioctl per frame.
using DupNativeFenceFn = EGLint (EPOXY_CALLSPEC *)(EGLDisplay, EGLSyncKHR);
DupNativeFenceFn g_realDupNativeFenceFd = nullptr;
bool g_captureNextNativeFence = false;
EGLDisplay g_captureDisplay = EGL_NO_DISPLAY;
int g_capturedFenceFd = -1;

EGLint EPOXY_CALLSPEC hookedDupNativeFenceFd(EGLDisplay dpy, EGLSyncKHR sync)
{
    const EGLint fd = g_realDupNativeFenceFd ? g_realDupNativeFenceFd(dpy, sync) : -1;
    if (g_captureNextNativeFence && fd >= 0
        && (g_captureDisplay == EGL_NO_DISPLAY || dpy == g_captureDisplay)) {
        const int dupFd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (dupFd >= 0) {
            if (g_capturedFenceFd >= 0) {
                ::close(g_capturedFenceFd);
            }
            g_capturedFenceFd = dupFd;
        }
    }
    return fd;
}

void installNativeFenceHook()
{
    if (!g_realDupNativeFenceFd) {
        auto resolved = reinterpret_cast<DupNativeFenceFn>(
            eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        if (!resolved || resolved == &hookedDupNativeFenceFd) {
            return;
        }
        g_realDupNativeFenceFd = resolved;
    }
    if (epoxy_eglDupNativeFenceFDANDROID != &hookedDupNativeFenceFd) {
        epoxy_eglDupNativeFenceFDANDROID = &hookedDupNativeFenceFd;
    }
}

void beginNativeFenceCapture(EGLDisplay dpy)
{
    installNativeFenceHook();
    if (g_capturedFenceFd >= 0) {
        ::close(g_capturedFenceFd);
        g_capturedFenceFd = -1;
    }
    g_captureDisplay = dpy;
    g_captureNextNativeFence = true;
}

KWin::FileDescriptor takeCapturedNativeFence()
{
    g_captureNextNativeFence = false;
    g_captureDisplay = EGL_NO_DISPLAY;
    return KWin::FileDescriptor(std::exchange(g_capturedFenceFd, -1));
}

struct MultiPlaneCandidate {
    KWin::SurfaceItem *surfaceItem = nullptr;
    KWin::GraphicsBuffer *buffer = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    uint32_t pitch = 0;
    uint32_t offset = 0;
    uint64_t modifier = 0;
    int dmabufFd = -1;
    QRectF srcBox;
    QRect srcRect;
    QRect dstRect;
    bool opaque = false;
    float alpha = 1.0f;
};

bool surfaceSubtreeHasVideoSignal(KWin::SurfaceItem *item)
{
    if (!item || !item->isVisible()) {
        return false;
    }
    if (item->contentType() == KWin::ContentType::Video) {
        return true;
    }
    if (auto *waylandSi = qobject_cast<KWin::SurfaceItemWayland *>(item); waylandSi && waylandSi->surface()) {
        if (KWin::GraphicsBuffer *buf = waylandSi->surface()->buffer()) {
            if (const KWin::DmaBufAttributes *attrs = buf->dmabufAttributes(); attrs && isVideoDrmFormat(attrs->format)) {
                return true;
            }
        }
    }
    const QList<KWin::Item *> children = item->childItems();
    for (KWin::Item *child : children) {
        if (auto *childSurf = qobject_cast<KWin::SurfaceItem *>(child)) {
            if (surfaceSubtreeHasVideoSignal(childSurf)) {
                return true;
            }
        }
    }
    return false;
}

bool collectSubtreeCandidates(KWin::SurfaceItem *item,
                              KWin::Window *window,
                              KWin::Output *output,
                              const QRect &fullPhysRect,
                              bool allowStaticShellEffects,
                              std::vector<MultiPlaneCandidate> &topToBottom,
                              QRegion &occludedLogical,
                              QRegion &occludedPhys,
                              uint32_t &rejectMask,
                              bool &sawVideoSurface)
{
    if (!item || !item->isVisible()) {
        return true;
    }
    if (item->contentType() == KWin::ContentType::Video) {
        sawVideoSurface = true;
    }
    const QList<KWin::Item *> children = item->sortedChildItems();
    auto it = children.rbegin();
    for (; it != children.rend(); ++it) {
        KWin::Item *child = *it;
        if (child->z() < 0) {
            break;
        }
        if (child->isVisible()) {
            const QRect childRect = child->mapToScene(child->boundingRect()).toAlignedRect();
            if (!regionActuallyContains(occludedLogical, childRect)) {
                auto *childSurf = qobject_cast<KWin::SurfaceItem *>(child);
                if (!childSurf || !collectSubtreeCandidates(childSurf, window, output, fullPhysRect, allowStaticShellEffects, topToBottom, occludedLogical, occludedPhys, rejectMask, sawVideoSurface)) {
                    return false;
                }
            }
        }
    }

    const QRectF sceneRectF = item->mapToScene(QRectF(QPointF(0, 0), item->size()));
    const QRect sceneRect = sceneRectF.toAlignedRect();
    const QRect visibleSceneRect = sceneRect.intersected(output->geometry());
    if (!sceneRect.isEmpty() && (visibleSceneRect.isEmpty() || !regionActuallyContains(occludedLogical, visibleSceneRect))) {
        const bool surfHasBlockingEffects = item->hasEffects() && !allowStaticShellEffects;
        if (topToBottom.size() >= kMaxDirectPlanes || surfHasBlockingEffects) {
            if ((rejectMask & (1u << 10)) == 0) {
                rejectMask |= (1u << 10);
                qInfo("ShengHwcEglLayer: multi-plane skip (planes=%zu/max=%u or surfHasEffects=%d win=%s)",
                      topToBottom.size(), kMaxDirectPlanes, item->hasEffects() ? 1 : 0,
                      qPrintable(window->resourceClass()));
            }
            return false;
        }
        auto *waylandSi = qobject_cast<KWin::SurfaceItemWayland *>(item);
        if (!waylandSi || !waylandSi->surface()) {
            if ((rejectMask & (1u << 11)) == 0) {
                rejectMask |= (1u << 11);
                qInfo("ShengHwcEglLayer: multi-plane skip (non-wayland surface win=%s)", qPrintable(window->resourceClass()));
            }
            return false;
        }
        KWin::GraphicsBuffer *buf = waylandSi->surface()->buffer();
        if (!buf) {
            return false;
        }
        const KWin::DmaBufAttributes *attrs = buf->dmabufAttributes();
        if (attrs && isVideoDrmFormat(attrs->format)) {
            sawVideoSurface = true;
        }
        if (!attrs || attrs->planeCount != 1 || attrs->offset[0] != 0 || !attrs->fd[0].isValid()
            || attrs->width <= 0 || attrs->height <= 0) {
            if ((rejectMask & (1u << 12)) == 0) {
                rejectMask |= (1u << 12);
                qInfo("ShengHwcEglLayer: multi-plane skip (non-dmabuf or invalid attrs=%p planes=%d win=%s size=%dx%d)",
                      static_cast<const void *>(attrs), attrs ? attrs->planeCount : -1,
                      qPrintable(window->resourceClass()),
                      attrs ? attrs->width : -1, attrs ? attrs->height : -1);
            }
            return false;
        }
        if (!isDirectScanoutFormatAllowed(attrs->format, attrs->modifier)) {
            if ((rejectMask & (1u << 13)) == 0) {
                rejectMask |= (1u << 13);
                qInfo("ShengHwcEglLayer: multi-plane skip (fmt=0x%x mod=0x%llx %dx%d stride=%u win=%s)",
                      attrs->format, static_cast<unsigned long long>(attrs->modifier),
                      attrs->width, attrs->height, attrs->pitch[0], qPrintable(window->resourceClass()));
            }
            return false;
        }
        if (item->bufferTransform() != KWin::OutputTransform::Kind::Normal) {
            return false;
        }
        const KWin::ColorPipeline colorPipeline =
            KWin::ColorPipeline::create(item->colorDescription(), output->colorDescription(), item->renderingIntent());
        if (!colorPipeline.isIdentity()) {
            if ((rejectMask & (1u << 14)) == 0) {
                rejectMask |= (1u << 14);
                qInfo("ShengHwcEglLayer: multi-plane skip (non-identity colorPipeline win=%s)",
                      qPrintable(window->resourceClass()));
            }
            return false;
        }

        const qreal scale = output->scale();
        const QRectF localRect = sceneRectF.translated(-output->geometryF().topLeft());
        const int dstL = static_cast<int>(std::lround(localRect.left() * scale));
        const int dstT = static_cast<int>(std::lround(localRect.top() * scale));
        const int dstR = static_cast<int>(std::lround(localRect.right() * scale));
        const int dstB = static_cast<int>(std::lround(localRect.bottom() * scale));
        const QRect dstRect(dstL, dstT, dstR - dstL, dstB - dstT);
        const QRect clippedDst = dstRect.intersected(fullPhysRect);
        if (dstRect.width() <= 0 || dstRect.height() <= 0 || clippedDst.isEmpty()) {
            if ((rejectMask & (1u << 15)) == 0) {
                rejectMask |= (1u << 15);
                qInfo("ShengHwcEglLayer: multi-plane skip (dstRect=%d,%d %dx%d offscreen vs %dx%d win=%s)",
                      dstRect.x(), dstRect.y(), dstRect.width(), dstRect.height(),
                      fullPhysRect.width(), fullPhysRect.height(), qPrintable(window->resourceClass()));
            }
            return false;
        }

        const QRectF srcBox = item->bufferSourceBox();
        const QRect rawSrcRect(
            static_cast<int>(std::lround(srcBox.x())),
            static_cast<int>(std::lround(srcBox.y())),
            static_cast<int>(std::lround(srcBox.width())),
            static_cast<int>(std::lround(srcBox.height())));
        const QRect bufBounds(0, 0, attrs->width, attrs->height);
        if (srcBox.width() <= 0.0 || srcBox.height() <= 0.0
            || rawSrcRect.width() <= 0 || rawSrcRect.height() <= 0
            || !bufBounds.contains(rawSrcRect)) {
            if ((rejectMask & (1u << 16)) == 0) {
                rejectMask |= (1u << 16);
                qInfo("ShengHwcEglLayer: multi-plane skip (srcRect=%d,%d %dx%d buf=%dx%d win=%s)",
                      rawSrcRect.x(), rawSrcRect.y(), rawSrcRect.width(), rawSrcRect.height(),
                      attrs->width, attrs->height, qPrintable(window->resourceClass()));
            }
            return false;
        }

        QRect srcRect = rawSrcRect;
        if (clippedDst != dstRect) {
            const double scaleX = srcBox.width() / static_cast<double>(dstRect.width());
            const double scaleY = srcBox.height() / static_cast<double>(dstRect.height());
            const double cl = srcBox.x() + static_cast<double>(clippedDst.x() - dstRect.x()) * scaleX;
            const double ct = srcBox.y() + static_cast<double>(clippedDst.y() - dstRect.y()) * scaleY;
            const double cr = srcBox.x() + static_cast<double>(clippedDst.x() + clippedDst.width() - dstRect.x()) * scaleX;
            const double cb = srcBox.y() + static_cast<double>(clippedDst.y() + clippedDst.height() - dstRect.y()) * scaleY;
            const int rx = std::clamp(static_cast<int>(std::lround(cl)), 0, attrs->width - 1);
            const int ry = std::clamp(static_cast<int>(std::lround(ct)), 0, attrs->height - 1);
            const int rr = std::clamp(static_cast<int>(std::lround(cr)), rx + 1, attrs->width);
            const int rb = std::clamp(static_cast<int>(std::lround(cb)), ry + 1, attrs->height);
            srcRect = QRect(rx, ry, rr - rx, rb - ry);
            if (srcRect.width() <= 0 || srcRect.height() <= 0 || !bufBounds.contains(srcRect)) {
                return false;
            }
        }

        const float alpha = static_cast<float>(std::clamp(window->opacity() * item->opacity(), 0.0, 1.0));
        if (alpha <= 0.001f) {
            // Effectively invisible surface.
        } else {
            const bool formatNoAlpha = (attrs->format == DRM_FORMAT_XBGR8888 || attrs->format == DRM_FORMAT_XRGB8888);
            const QRegion surfOpaque = item->opaque();
            const QRect surfLocalFloor(0, 0,
                                       std::max(1, static_cast<int>(std::floor(item->size().width()))),
                                       std::max(1, static_cast<int>(std::floor(item->size().height()))));
            const bool fullyOpaque = (alpha >= 0.999f)
                && (formatNoAlpha || regionActuallyContains(surfOpaque, surfLocalFloor));

            // Crop bottom planes tightly to their physically uncovered bounding rect (e.g. desktop
            // wallpaper behind maximized Chrome) so SDM MultiRect can pack vertically disjoint
            // planes onto the same SSPP hardware pipes and avoid scanning occluded pixels.
            QRect effSrcRect = srcRect;
            QRect effDstRect = clippedDst;
            if (!occludedPhys.isEmpty()) {
                const QRegion uncoveredPhys = QRegion(clippedDst) - occludedPhys;
                if (uncoveredPhys.isEmpty()) {
                    goto traverse_below_children;
                }
                const QRect cropDst = uncoveredPhys.boundingRect().intersected(clippedDst);
                if (!cropDst.isEmpty() && cropDst != clippedDst) {
                    const double scaleX = static_cast<double>(srcRect.width()) / static_cast<double>(clippedDst.width());
                    const double scaleY = static_cast<double>(srcRect.height()) / static_cast<double>(clippedDst.height());
                    const int cx = std::clamp(srcRect.x() + static_cast<int>(std::lround(static_cast<double>(cropDst.x() - clippedDst.x()) * scaleX)),
                                              srcRect.x(), srcRect.x() + srcRect.width() - 1);
                    const int cy = std::clamp(srcRect.y() + static_cast<int>(std::lround(static_cast<double>(cropDst.y() - clippedDst.y()) * scaleY)),
                                              srcRect.y(), srcRect.y() + srcRect.height() - 1);
                    const int cr = std::clamp(srcRect.x() + static_cast<int>(std::lround(static_cast<double>(cropDst.x() + cropDst.width() - clippedDst.x()) * scaleX)),
                                              cx + 1, srcRect.x() + srcRect.width());
                    const int cb = std::clamp(srcRect.y() + static_cast<int>(std::lround(static_cast<double>(cropDst.y() + cropDst.height() - clippedDst.y()) * scaleY)),
                                              cy + 1, srcRect.y() + srcRect.height());
                    if (cr > cx && cb > cy) {
                        effSrcRect = QRect(cx, cy, cr - cx, cb - cy);
                        effDstRect = cropDst;
                    }
                }
            }

            if (fullyOpaque) {
                occludedLogical += visibleSceneRect;
                occludedPhys += clippedDst;
            } else if (alpha >= 0.999f && !surfOpaque.isEmpty()) {
                occludedLogical += (item->mapToScene(surfOpaque) & output->geometry());
            }

            MultiPlaneCandidate cand{};
            cand.surfaceItem = item;
            cand.buffer = buf;
            cand.width = static_cast<uint32_t>(attrs->width);
            cand.height = static_cast<uint32_t>(attrs->height);
            cand.format = attrs->format;
            cand.pitch = attrs->pitch[0];
            cand.offset = attrs->offset[0];
            cand.modifier = attrs->modifier;
            cand.dmabufFd = attrs->fd[0].get();
            cand.srcBox = srcBox;
            cand.srcRect = effSrcRect;
            cand.dstRect = effDstRect;
            cand.opaque = fullyOpaque;
            cand.alpha = alpha;
            topToBottom.push_back(cand);
        }
    }

traverse_below_children:
    for (; it != children.rend(); ++it) {
        KWin::Item *child = *it;
        if (child->isVisible()) {
            const QRect childRect = child->mapToScene(child->boundingRect()).toAlignedRect();
            if (!regionActuallyContains(occludedLogical, childRect)) {
                auto *childSurf = qobject_cast<KWin::SurfaceItem *>(child);
                if (!childSurf || !collectSubtreeCandidates(childSurf, window, output, fullPhysRect, allowStaticShellEffects, topToBottom, occludedLogical, occludedPhys, rejectMask, sawVideoSurface)) {
                    return false;
                }
            }
        }
    }
    return true;
}

} // namespace

ShengHwcEglLayer::ShengHwcEglLayer(KWin::Output *output, ShengHwcEglBackend *backend)
    : KWin::OutputLayer(output)
    , m_backend(backend)
{
    bool valid = false;
    const int envVal = qEnvironmentVariableIntValue("SHENG_HWC_DIRECT_SCANOUT", &valid);
    m_directScanoutEnabled = !(valid && envVal == 0);

    bool mpValid = false;
    const int mpEnv = qEnvironmentVariableIntValue("SHENG_HWC_MULTI_PLANE", &mpValid);
    m_multiPlaneEnabled = !(mpValid && mpEnv == 0);

    m_directHoldFallbackTimer.setSingleShot(true);
    m_directHoldFallbackTimer.setInterval(kDirectHoldSafetyTimerMs);
    connect(&m_directHoldFallbackTimer, &QTimer::timeout, this, &ShengHwcEglLayer::onDirectHoldFallbackTimeout);
}

ShengHwcEglLayer::~ShengHwcEglLayer()
{
    if (m_backend && m_backend->openglContext()) {
        m_backend->makeCurrent();
    }
    resetSwapchain();
    releaseDummyTarget();
}

std::shared_ptr<KWin::GLTexture> ShengHwcEglLayer::texture() const
{
    return m_currentTexture ? m_currentTexture : m_dummyTexture;
}

KWin::DrmDevice *ShengHwcEglLayer::scanoutDevice() const
{
    return m_backend->drmDevice();
}

QHash<uint32_t, QList<uint64_t>> ShengHwcEglLayer::supportedDrmFormats() const
{
    // Advertise the exact QTI SDM HWC3 direct-scanout compatible formats directly (do not
    // filter by Mesa Zink's EGL sampling modifiers since direct scanout bypasses KWin GL
    // completely and goes straight to QTI Gralloc4 -> SurfaceFlinger -> SDM).
    return {
        {DRM_FORMAT_XBGR8888, {DRM_FORMAT_MOD_QCOM_COMPRESSED, DRM_FORMAT_MOD_LINEAR}},
        {DRM_FORMAT_ABGR8888, {DRM_FORMAT_MOD_QCOM_COMPRESSED, DRM_FORMAT_MOD_LINEAR}},
        {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
        {DRM_FORMAT_ARGB8888, {DRM_FORMAT_MOD_LINEAR}},
    };
}

bool ShengHwcEglLayer::ensureDummyTarget(const QSize &nativeSize)
{
    if (m_dummyFramebuffer && m_dummyTexture && m_dummyTexture->size() == nativeSize && m_dummyFramebuffer->valid()) {
        return true;
    }

    releaseDummyTarget();

    std::shared_ptr<KWin::GLTexture> tex = KWin::GLTexture::allocate(GL_RGBA8, nativeSize);
    if (!tex) {
        qWarning("ShengHwcEglLayer: failed to allocate dummy texture %dx%d", nativeSize.width(), nativeSize.height());
        return false;
    }

    auto fbo = std::make_unique<KWin::GLFramebuffer>(tex.get());
    if (!fbo->valid()) {
        qWarning("ShengHwcEglLayer: failed to create dummy GLFramebuffer %dx%d", nativeSize.width(), nativeSize.height());
        return false;
    }

    m_dummyTexture = std::move(tex);
    m_dummyFramebuffer = std::move(fbo);
    m_dummyNeedsFullRepaint = true;
    return true;
}

void ShengHwcEglLayer::releaseDummyTarget()
{
    m_dummyFramebuffer.reset();
    m_dummyTexture.reset();
    m_dummyNeedsFullRepaint = true;
}

void ShengHwcEglLayer::clearDirectCache(bool notifyAndroid)
{
    m_directHoldFallbackTimer.stop();
    m_directBufHoldStartNs = std::chrono::nanoseconds::zero();
    m_directBufHoldTimedOut = false;
    m_pendingDirectBufId = 0;
    m_hasPendingMultiPlane = false;
    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
    std::vector<std::pair<KWin::GraphicsBuffer *, uint32_t>> refsToRelease;
    refsToRelease.reserve(m_directById.size());
    std::vector<uint32_t> idsToUnregister;
    if (notifyAndroid) {
        idsToUnregister.reserve(m_directById.size());
    }

    for (auto &[id, entry] : m_directById) {
        if (!entry) {
            continue;
        }
        QObject::disconnect(entry->destroyedConn);
        if (entry->releaseFenceNotifier) {
            entry->releaseFenceNotifier->setEnabled(false);
            entry->releaseFenceNotifier.reset();
        }
        if (entry->releaseFenceFd >= 0) {
            ::close(entry->releaseFenceFd);
            entry->releaseFenceFd = -1;
        }
        entry->inFlightReleasePoint.reset();
        const uint32_t count = std::exchange(entry->inFlightCount, 0u);
        KWin::GraphicsBuffer *ref = std::exchange(entry->inFlightRef, nullptr);
        if (ref && count > 0) {
            refsToRelease.emplace_back(ref, count);
        }
        if (notifyAndroid) {
            idsToUnregister.push_back(id);
        }
    }
    m_directById.clear();
    m_directIdByBuffer.clear();
    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
    m_hasPendingMultiPlane = false;
    m_waitingForDirectBufRelease = false;
    m_loggedDirectScanoutActive = false;
    m_loggedMultiPlaneCount = 0;
    m_loggedDirectRejectMask = 0;
    m_loggedMultiPlaneRejectMask = 0;

    if (notifyAndroid && m_backend && m_backend->backend()) {
        for (uint32_t id : idsToUnregister) {
            m_backend->backend()->sendUnregisterDirectBuf(id);
        }
    }
    for (const auto &[buf, count] : refsToRelease) {
        for (uint32_t i = 0; i < count; ++i) {
            buf->unref();
        }
    }
}

bool ShengHwcEglLayer::isLatchedOnAnyPlane(uint32_t bufId) const
{
    if (bufId == 0) {
        return false;
    }
    const uint32_t count = std::min(m_latchedPlaneCount, kMaxDirectPlanes);
    for (uint32_t p = 0; p < count; ++p) {
        if (m_latchedPlaneBufIds[p] == bufId) {
            return true;
        }
    }
    return false;
}

bool ShengHwcEglLayer::evictOneDirectBuf(const uint32_t *protectedIds, size_t protectedCount)
{
    uint32_t victimId = 0;
    uint64_t oldestSeq = UINT64_MAX;
    for (const auto &[id, entry] : m_directById) {
        if (!entry || entry->inFlightCount > 0 || entry->inFlightRef || entry->releaseFenceNotifier) {
            continue;
        }
        bool isProtected = false;
        for (size_t i = 0; i < protectedCount; ++i) {
            if (protectedIds[i] == id) {
                isProtected = true;
                break;
            }
        }
        if (isProtected) {
            continue;
        }
        if (entry->lastUsedSeq < oldestSeq) {
            oldestSeq = entry->lastUsedSeq;
            victimId = id;
        }
    }
    if (victimId == 0) {
        return false;
    }
    auto it = m_directById.find(victimId);
    if (it == m_directById.end()) {
        return false;
    }
    auto entry = std::move(it->second);
    m_directById.erase(it);
    if (entry) {
        QObject::disconnect(entry->destroyedConn);
        if (entry->buffer) {
            m_directIdByBuffer.erase(entry->buffer);
        }
        if (m_backend && m_backend->backend()) {
            m_backend->backend()->sendUnregisterDirectBuf(victimId);
        }
    }
    return true;
}

bool ShengHwcEglLayer::registerDirectBuf(KWin::GraphicsBuffer *buffer, uint32_t width, uint32_t height,
                                         uint32_t format, uint32_t strideBytes, uint32_t offsetBytes,
                                         uint64_t modifier, int dmabufFd,
                                         const uint32_t *protectedIds, size_t protectedCount)
{
    if (m_directById.size() >= kMaxDirectScanoutCache && !evictOneDirectBuf(protectedIds, protectedCount)) {
        return false;
    }
    const uint32_t bufId = ++m_nextDirectBufId;
    if (bufId == 0) {
        return false;
    }
    if (!m_backend->backend()->sendRegisterDirectBuf(bufId, width, height, format,
                                                     strideBytes, offsetBytes, modifier, dmabufFd)) {
        return false;
    }
    auto entry = std::make_unique<DirectBufEntry>();
    entry->bufId = bufId;
    entry->buffer = buffer;
    entry->state = DirectBufEntry::State::Registering;
    entry->lastUsedSeq = ++m_directUseSeq;
    entry->destroyedConn = connect(buffer, &QObject::destroyed, this, [this, bufId]() {
        onDirectBufDestroyed(bufId);
    });
    m_directById.emplace(bufId, std::move(entry));
    m_directIdByBuffer.emplace(buffer, bufId);
    return true;
}

void ShengHwcEglLayer::finishDirectBufRelease(uint32_t bufId)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end() || !it->second) {
        return;
    }
    DirectBufEntry &entry = *it->second;
    if (entry.releaseFenceNotifier) {
        entry.releaseFenceNotifier->setEnabled(false);
        entry.releaseFenceNotifier.reset();
    }
    if (entry.releaseFenceFd >= 0) {
        ::close(entry.releaseFenceFd);
        entry.releaseFenceFd = -1;
    }
    const uint32_t remaining = std::exchange(entry.inFlightCount, 0u);
    for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
        if (m_latchedPlaneBufIds[p] == bufId) {
            m_latchedPlaneBufIds[p] = 0;
        }
    }
    entry.inFlightReleasePoint.reset();
    KWin::GraphicsBuffer *ref = std::exchange(entry.inFlightRef, nullptr);
    if (ref) {
        const uint32_t unrefs = remaining > 0 ? remaining : 1u;
        for (uint32_t i = 0; i < unrefs; ++i) {
            ref->unref();
        }
    }
    if (m_waitingForDirectBufRelease) {
        m_waitingForDirectBufRelease = false;
        m_directHoldFallbackTimer.stop();
        addRepaint(QRect(0, 0, 1, 1));
        if (m_output && m_output->renderLoop()) {
            m_output->renderLoop()->scheduleRepaint();
        }
    }
}

void ShengHwcEglLayer::onDirectHoldFallbackTimeout()
{
    if (!m_waitingForDirectBufRelease) {
        return;
    }
    m_waitingForDirectBufRelease = false;
    m_directBufHoldTimedOut = true;
    addRepaint(QRect(0, 0, 1, 1));
    if (m_output && m_output->renderLoop()) {
        m_output->renderLoop()->scheduleRepaint();
    }
}

void ShengHwcEglLayer::onDirectBufDestroyed(uint32_t bufId)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end()) {
        return;
    }
    auto entry = std::move(it->second);
    m_directById.erase(it);
    for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
        if (m_latchedPlaneBufIds[p] == bufId) {
            m_latchedPlaneBufIds[p] = 0;
        }
    }
    if (entry) {
        QObject::disconnect(entry->destroyedConn);
        if (entry->buffer) {
            m_directIdByBuffer.erase(entry->buffer);
        }
        if (entry->releaseFenceNotifier) {
            entry->releaseFenceNotifier->setEnabled(false);
            entry->releaseFenceNotifier.reset();
        }
        if (entry->releaseFenceFd >= 0) {
            ::close(entry->releaseFenceFd);
            entry->releaseFenceFd = -1;
        }
        entry->inFlightReleasePoint.reset();
        if (m_backend && m_backend->backend()) {
            m_backend->backend()->sendUnregisterDirectBuf(bufId);
        }
    }
}

void ShengHwcEglLayer::markSwapchainSlotsFullDirty()
{
    for (uint32_t i = 0; i < m_slotCount; ++i) {
        if (m_slots[i].valid) {
            m_slots[i].pendingDamage = KWin::infiniteRegion();
        }
    }
}

void ShengHwcEglLayer::onDirectBufAck(uint32_t bufId, bool accepted)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end() || !it->second) {
        return;
    }
    it->second->state = accepted ? DirectBufEntry::State::Ready : DirectBufEntry::State::Rejected;
    if (m_waitingForDirectBufRelease) {
        m_waitingForDirectBufRelease = false;
        m_directHoldFallbackTimer.stop();
        addRepaint(QRect(0, 0, 1, 1));
        if (m_output && m_output->renderLoop()) {
            m_output->renderLoop()->scheduleRepaint();
        }
    }
}

void ShengHwcEglLayer::releaseDirectBuf(uint32_t bufId, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_directById.find(bufId);
    if (it == m_directById.end() || !it->second) {
        return;
    }
    DirectBufEntry &entry = *it->second;
    if (entry.inFlightCount > 1) {
        // Released from an older plane index after an atomic plane-index shift; the newer plane
        // still owns and scans out the exact same read-only buffer, so keep it latched and only
        // drop the extra reference count.
        entry.inFlightCount--;
        if (entry.inFlightRef) {
            entry.inFlightRef->unref();
        }
        if (m_waitingForDirectBufRelease) {
            m_waitingForDirectBufRelease = false;
            m_directHoldFallbackTimer.stop();
            addRepaint(QRect(0, 0, 1, 1));
            if (m_output && m_output->renderLoop()) {
                m_output->renderLoop()->scheduleRepaint();
            }
        }
        return;
    }
    if (entry.inFlightReleasePoint && releaseFenceFd.isValid()) {
        entry.inFlightReleasePoint->addReleaseFence(releaseFenceFd);
    }
    if (releaseFenceFd.isValid()) {
        struct pollfd pfd{};
        pfd.fd = releaseFenceFd.get();
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 0) == 1 && (pfd.revents & (POLLIN | POLLERR | POLLHUP))) {
            releaseFenceFd.reset();
        }
    }
    if (!releaseFenceFd.isValid()) {
        finishDirectBufRelease(bufId);
        return;
    }
    // Wait asynchronously on SF's release sync_file before releasing wl_buffer back to the client
    // so the client never overwrites a dmabuf still being scanned out by SDM.
    if (entry.releaseFenceNotifier) {
        entry.releaseFenceNotifier->setEnabled(false);
        entry.releaseFenceNotifier.reset();
    }
    if (entry.releaseFenceFd >= 0) {
        ::close(entry.releaseFenceFd);
    }
    entry.releaseFenceFd = releaseFenceFd.take();
    entry.releaseFenceNotifier = std::make_unique<QSocketNotifier>(entry.releaseFenceFd, QSocketNotifier::Read, this);
    connect(entry.releaseFenceNotifier.get(), &QSocketNotifier::activated, this, [this, bufId]() {
        finishDirectBufRelease(bufId);
    });
}

bool ShengHwcEglLayer::doImportScanoutBuffer(KWin::GraphicsBuffer *buffer, const KWin::ColorDescription &color,
                                             KWin::RenderingIntent intent, const std::shared_ptr<KWin::OutputFrame> &frame)
{
    (void)frame;

    // When multi-plane direct scanout is enabled, handle 1-plane fullscreen and 2..4-plane
    // desktop uniformly via tryPrepareMultiPlaneScanout() (SHWC_TYPE_PRESENT_LAYERS) so
    // transitions between 1 and N planes never bounce between ShengLinuxMain and ShengLinuxPlane*
    // and always preserve explicit sync (bufferReleasePoint) and kPlaneFlagReuseBuf.
    if (m_multiPlaneEnabled) {
        return false;
    }

    if (!m_directScanoutEnabled || !m_swapchainActive || !buffer || !m_output || !m_backend || !m_backend->backend()) {
        return false;
    }
    auto *shengOutput = static_cast<ShengHwcOutput *>(m_output);
    const bool visible = !shengOutput->isInhibitedByVisibility() && shengOutput->queryDisplayVisible();
    if (!visible || m_swapchainSize != m_output->modeSize()) {
        return false;
    }
    if (offloadTransform() != KWin::OutputTransform::Kind::Normal) {
        if ((m_loggedDirectRejectMask & 1u) == 0) {
            m_loggedDirectRejectMask |= 1u;
            qInfo("ShengHwcEglLayer: direct scanout skip (transform)");
        }
        return false;
    }
    const KWin::ColorPipeline colorPipeline =
        KWin::ColorPipeline::create(color, m_output->colorDescription(), intent);
    if (!colorPipeline.isIdentity()) {
        if ((m_loggedDirectRejectMask & 2u) == 0) {
            m_loggedDirectRejectMask |= 2u;
            qInfo("ShengHwcEglLayer: direct scanout skip (non-identity color pipeline tf=%d)",
                  static_cast<int>(color.transferFunction().type));
        }
        return false;
    }
    const QRect fullRect(QPoint(0, 0), m_swapchainSize);
    if (targetRect() != fullRect || sourceRect() != QRectF(fullRect)) {
        if ((m_loggedDirectRejectMask & 4u) == 0) {
            m_loggedDirectRejectMask |= 4u;
            qInfo("ShengHwcEglLayer: direct scanout skip (rect target=%d,%d %dx%d src=%.1f,%.1f %.1fx%.1f swap=%dx%d)",
                  targetRect().x(), targetRect().y(), targetRect().width(), targetRect().height(),
                  sourceRect().x(), sourceRect().y(), sourceRect().width(), sourceRect().height(),
                  fullRect.width(), fullRect.height());
        }
        return false;
    }
    const KWin::DmaBufAttributes *attrs = buffer->dmabufAttributes();
    if (!attrs || attrs->planeCount != 1 || attrs->offset[0] != 0 || !attrs->fd[0].isValid()
        || attrs->width != m_swapchainSize.width() || attrs->height != m_swapchainSize.height()) {
        if ((m_loggedDirectRejectMask & 8u) == 0) {
            m_loggedDirectRejectMask |= 8u;
            qInfo("ShengHwcEglLayer: direct scanout skip (dmabuf attrs planes=%d size=%dx%d off=%u)",
                  attrs ? attrs->planeCount : -1,
                  attrs ? attrs->width : -1,
                  attrs ? attrs->height : -1,
                  attrs ? attrs->offset[0] : 0u);
        }
        return false;
    }
    if (!isDirectScanoutFormatAllowed(attrs->format, attrs->modifier)) {
        if ((m_loggedDirectRejectMask & 16u) == 0) {
            m_loggedDirectRejectMask |= 16u;
            qInfo("ShengHwcEglLayer: direct scanout skip (fmt=0x%x mod=0x%llx)",
                  attrs->format, static_cast<unsigned long long>(attrs->modifier));
        }
        return false;
    }

    auto idIt = m_directIdByBuffer.find(buffer);
    if (idIt == m_directIdByBuffer.end()) {
        registerDirectBuf(buffer,
                          static_cast<uint32_t>(attrs->width),
                          static_cast<uint32_t>(attrs->height),
                          attrs->format,
                          attrs->pitch[0],
                          attrs->offset[0],
                          attrs->modifier,
                          attrs->fd[0].get());
        // Composite this initial registration frame via normal GL; subsequent frames scan out directly
        // as soon as Android ACKs the imported QTI AHardwareBuffer.
        return false;
    }

    auto entryIt = m_directById.find(idIt->second);
    if (entryIt == m_directById.end() || !entryIt->second) {
        m_directIdByBuffer.erase(idIt);
        return false;
    }
    DirectBufEntry &entry = *entryIt->second;
    entry.lastUsedSeq = ++m_directUseSeq;
    if (entry.state != DirectBufEntry::State::Ready || entry.inFlightCount > 0 || entry.inFlightRef || entry.releaseFenceNotifier) {
        return false;
    }

    buffer->ref();
    entry.inFlightRef = buffer;
    entry.inFlightCount = 1;
    markSwapchainSlotsFullDirty();

    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
    m_hasPendingMultiPlane = false;
    m_pendingPresentSlot = -1;
    m_pendingRenderFence.reset();
    m_pendingDirectBufId = entry.bufId;
    m_pendingDamageRect = fullRect;

    if (!m_loggedDirectScanoutActive) {
        m_loggedDirectScanoutActive = true;
        qInfo("ShengHwcEglLayer: direct scanout active (buf_id=%u %dx%d fmt=0x%x mod=0x%llx)",
              entry.bufId, attrs->width, attrs->height, attrs->format,
              static_cast<unsigned long long>(attrs->modifier));
    }
    return true;
}

void ShengHwcEglLayer::probeVisibleVideoSurfaces() const
{
    if (!m_output) {
        return;
    }
    KWin::Workspace *ws = KWin::workspace();
    if (!ws) {
        return;
    }
    const QList<KWin::Window *> &stack = ws->stackingOrder();
    for (int i = stack.count() - 1; i >= 0; --i) {
        KWin::Window *window = stack[i];
        if (!window || window->isDeleted() || !window->isOnOutput(m_output)) {
            continue;
        }
        KWin::WindowItem *wi = window->windowItem();
        if (!wi || !wi->isVisible() || window->opacity() <= 0.0) {
            continue;
        }
        if (surfaceSubtreeHasVideoSignal(wi->surfaceItem())) {
            static_cast<ShengHwcOutput *>(m_output)->notifyMediaActivity();
            return;
        }
    }
}

ShengHwcEglLayer::MultiPlaneResult ShengHwcEglLayer::tryPrepareMultiPlaneScanout()
{
    auto fallbackGl = [this](const char *reason) -> MultiPlaneResult {
        m_directBufHoldStartNs = std::chrono::nanoseconds::zero();
        m_directBufHoldTimedOut = false;
        m_directHoldFallbackTimer.stop();
        m_lastMultiPlaneFallbackReason = reason;
        return MultiPlaneResult::FallbackToGL;
    };

    if (!m_directScanoutEnabled || !m_multiPlaneEnabled || !m_swapchainActive
        || !m_output || !m_backend || !m_backend->backend()) {
        return fallbackGl("disabled-or-no-swapchain");
    }
    auto *shengOutput = static_cast<ShengHwcOutput *>(m_output);
    const bool visible = !shengOutput->isInhibitedByVisibility() && shengOutput->queryDisplayVisible();
    if (!visible || m_swapchainSize != m_output->modeSize()) {
        return fallbackGl("invisible-or-size-mismatch");
    }
    if (m_output->transform() != KWin::OutputTransform::Kind::Normal) {
        return fallbackGl("transform");
    }
    if (KWin::effects && (KWin::effects->blocksDirectScanout() || KWin::effects->hasActiveFullScreenEffect())) {
        if ((m_loggedMultiPlaneRejectMask & 1u) == 0) {
            m_loggedMultiPlaneRejectMask |= 1u;
            qInfo("ShengHwcEglLayer: multi-plane skip (effect blocks direct scanout)");
        }
        return fallbackGl("effect-blocks");
    }

    // Require hardware cursor whenever a pointer cursor is visible on this output so the
    // software cursor sublayer is never hidden behind multi-plane direct scanout.
    if (auto *cursors = KWin::Cursors::self(); cursors && !cursors->isCursorHidden()) {
        if (const KWin::Cursor *cursor = cursors->currentCursor(); cursor && cursor->isOnOutput(m_output)) {
            KWin::OutputLayer *cursorLyr = m_backend->cursorLayer(m_output);
            if (!cursorLyr || !cursorLyr->isEnabled()) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 6)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 6);
                    qInfo("ShengHwcEglLayer: multi-plane skip (hw cursor layer not enabled)");
                }
                return fallbackGl("hw-cursor-disabled");
            }
        }
    }

    KWin::Workspace *ws = KWin::workspace();
    KWin::WorkspaceScene *scene = KWin::Compositor::self() ? KWin::Compositor::self()->scene() : nullptr;
    if (!ws || !scene) {
        return fallbackGl("no-scene");
    }

    if (KWin::Item *overlay = scene->overlayItem()) {
        const auto overlayChildren = overlay->childItems();
        for (KWin::Item *c : overlayChildren) {
            if (c && c->isVisible()) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 7)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 7);
                    qInfo("ShengHwcEglLayer: multi-plane skip (scene overlayItem visible)");
                }
                return fallbackGl("overlay-visible");
            }
        }
    }

    const QRect outputLogicalRect = m_output->geometry();
    const QRect fullPhysRect(QPoint(0, 0), m_swapchainSize);
    QRegion occludedLogical;
    QRegion occludedPhys;
    std::vector<MultiPlaneCandidate> topToBottom;
    topToBottom.reserve(kMaxDirectPlanes);
    bool sawVideoSurface = false;

    const QList<KWin::Window *> &stack = ws->stackingOrder();
    for (int i = stack.count() - 1; i >= 0; --i) {
        KWin::Window *window = stack[i];
        if (!window || window->isDeleted() || !window->isOnOutput(m_output)) {
            continue;
        }
        KWin::WindowItem *wi = window->windowItem();
        if (!wi || !wi->isVisible() || window->opacity() <= 0.0) {
            continue;
        }
        const QRect winSceneRect = wi->mapToScene(wi->boundingRect()).toAlignedRect().intersected(outputLogicalRect);
        if (winSceneRect.isEmpty() || regionActuallyContains(occludedLogical, winSceneRect)) {
            continue;
        }

        const bool isStaticShell = isStaticShellWindow(window);
        // Static Plasma shell docks/desktops can retain non-blocking ItemEffects (e.g. background
        // contrast/blur hints) even when completely idle while blocksDirectScanout() and
        // hasActiveFullScreenEffect() are false; allow them to participate as direct planes.
        const bool allowStaticShellEffects = isStaticShell && window->opacity() >= 0.999
            && !window->isInteractiveMove() && !window->isInteractiveResize();
        const bool hasBlockingWindowEffect = wi->hasEffects() && !allowStaticShellEffects;

        if (!window->isClient() || hasBlockingWindowEffect || window->isInteractiveMove() || window->isInteractiveResize()) {
            if ((m_loggedMultiPlaneRejectMask & (1u << 2)) == 0) {
                m_loggedMultiPlaneRejectMask |= (1u << 2);
                qInfo("ShengHwcEglLayer: multi-plane skip (win=%s type=%d isClient=%d hasEffects=%d move=%d resize=%d)",
                      qPrintable(window->resourceClass()), static_cast<int>(window->windowType()),
                      window->isClient() ? 1 : 0, wi->hasEffects() ? 1 : 0,
                      window->isInteractiveMove() ? 1 : 0, window->isInteractiveResize() ? 1 : 0);
            }
            return fallbackGl("window-effect-or-move-resize");
        }

        KWin::SurfaceItem *rootSurface = wi->surfaceItem();
        const QRect rootSurfSceneRect = rootSurface
            ? rootSurface->mapToScene(QRectF(QPointF(0, 0), rootSurface->size())).toAlignedRect().intersected(outputLogicalRect)
            : QRect();

        if (KWin::DecorationItem *deco = wi->decorationItem(); deco && deco->isVisible()) {
            const QRect decoRect = deco->mapToScene(deco->boundingRect()).toAlignedRect().intersected(outputLogicalRect);
            const QRegion decoExposed = QRegion(decoRect) - occludedLogical - QRegion(rootSurfSceneRect);
            if (!decoExposed.isEmpty()) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 3)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 3);
                    qInfo("ShengHwcEglLayer: multi-plane skip (decorationItem visible win=%s type=%d)",
                          qPrintable(window->resourceClass()), static_cast<int>(window->windowType()));
                }
                return fallbackGl("decoration-visible");
            }
        }
        // Floating windows with exposed drop shadows fall back to GL so shadows stay intact;
        // allow static Plasma dock/desktop surfaces and windows whose shadow margins are completely
        // off-screen or occluded to stay on direct HWC planes.
        if (!isStaticShell) {
            if (KWin::ShadowItem *shadow = wi->shadowItem(); shadow && shadow->isVisible()) {
                const QRect shadowRect = shadow->mapToScene(shadow->boundingRect()).toAlignedRect().intersected(outputLogicalRect);
                const QRegion shadowExposed = QRegion(shadowRect) - occludedLogical - QRegion(rootSurfSceneRect);
                if (!shadowExposed.isEmpty()) {
                    if ((m_loggedMultiPlaneRejectMask & (1u << 4)) == 0) {
                        m_loggedMultiPlaneRejectMask |= (1u << 4);
                        qInfo("ShengHwcEglLayer: multi-plane skip (shadowItem visible win=%s type=%d)",
                              qPrintable(window->resourceClass()), static_cast<int>(window->windowType()));
                    }
                    return fallbackGl("shadow-visible");
                }
            }
        }

        if (!rootSurface || !rootSurface->isVisible()) {
            return fallbackGl("no-root-surface");
        }
        if (!collectSubtreeCandidates(rootSurface, window, m_output, fullPhysRect, allowStaticShellEffects, topToBottom, occludedLogical, occludedPhys, m_loggedMultiPlaneRejectMask, sawVideoSurface)) {
            if (sawVideoSurface) {
                shengOutput->notifyMediaActivity();
            }
            return fallbackGl("subtree-rejected");
        }
        if (regionActuallyContains(occludedLogical, outputLogicalRect)) {
            break;
        }
    }

    if (sawVideoSurface) {
        shengOutput->notifyMediaActivity();
    }

    if (topToBottom.empty() || !regionActuallyContains(occludedLogical, outputLogicalRect)) {
        if ((m_loggedMultiPlaneRejectMask & (1u << 5)) == 0 && !topToBottom.empty()) {
            m_loggedMultiPlaneRejectMask |= (1u << 5);
            const QRect occB = occludedLogical.boundingRect();
            qInfo("ShengHwcEglLayer: multi-plane skip (uncovered: planes=%zu occ=%d,%d %dx%d out=%dx%d)",
                  topToBottom.size(), occB.x(), occB.y(), occB.width(), occB.height(),
                  outputLogicalRect.width(), outputLogicalRect.height());
        }
        return fallbackGl("uncovered");
    }

    std::reverse(topToBottom.begin(), topToBottom.end());
    const uint32_t planeCount = static_cast<uint32_t>(topToBottom.size());

    // Reject duplicate GraphicsBuffer* across two distinct planes in the same frame.
    for (uint32_t i = 0; i < planeCount; ++i) {
        for (uint32_t j = i + 1; j < planeCount; ++j) {
            if (topToBottom[i].buffer == topToBottom[j].buffer) {
                if ((m_loggedMultiPlaneRejectMask & (1u << 8)) == 0) {
                    m_loggedMultiPlaneRejectMask |= (1u << 8);
                    qInfo("ShengHwcEglLayer: multi-plane skip (duplicate buffer across planes %u and %u)", i, j);
                }
                return fallbackGl("duplicate-buffer");
            }
        }
    }

    // Collect already-known IDs in this frame so LRU eviction never evicts a sibling plane.
    uint32_t protectedIds[kMaxDirectPlanes] = {};
    size_t protectedCount = 0;
    for (uint32_t p = 0; p < planeCount; ++p) {
        auto idIt = m_directIdByBuffer.find(topToBottom[p].buffer);
        if (idIt != m_directIdByBuffer.end()) {
            protectedIds[protectedCount++] = idIt->second;
        }
    }

    bool allReady = true;
    const char *notReadyReason = "direct-buf-not-ready";
    std::array<DirectBufEntry *, kMaxDirectPlanes> entries{};
    std::array<bool, kMaxDirectPlanes> reuseBuf{};

    for (uint32_t p = 0; p < planeCount; ++p) {
        const MultiPlaneCandidate &cand = topToBottom[p];
        auto idIt = m_directIdByBuffer.find(cand.buffer);
        if (idIt == m_directIdByBuffer.end()) {
            registerDirectBuf(cand.buffer, cand.width, cand.height, cand.format,
                              cand.pitch, cand.offset, cand.modifier, cand.dmabufFd,
                              protectedIds, protectedCount);
            if (auto newIt = m_directIdByBuffer.find(cand.buffer); newIt != m_directIdByBuffer.end()
                && protectedCount < kMaxDirectPlanes) {
                protectedIds[protectedCount++] = newIt->second;
            }
            allReady = false;
            notReadyReason = "direct-buf-registering";
            continue;
        }
        auto entryIt = m_directById.find(idIt->second);
        if (entryIt == m_directById.end() || !entryIt->second) {
            m_directIdByBuffer.erase(idIt);
            allReady = false;
            notReadyReason = "direct-buf-missing";
            continue;
        }
        DirectBufEntry &entry = *entryIt->second;
        entry.lastUsedSeq = ++m_directUseSeq;
        if (entry.state == DirectBufEntry::State::Rejected) {
            return fallbackGl("direct-buf-rejected");
        }
        if (entry.state != DirectBufEntry::State::Ready) {
            allReady = false;
            notReadyReason = "direct-buf-registering";
            continue;
        }
        const bool samePlaneReuse = (p < m_latchedPlaneCount && m_latchedPlaneBufIds[p] == entry.bufId
                                     && entry.inFlightCount > 0 && !entry.releaseFenceNotifier);
        const bool planeIndexShift = !samePlaneReuse && entry.inFlightCount > 0
            && entry.inFlightCount < kMaxDirectBufInFlightPerEntry
            && isLatchedOnAnyPlane(entry.bufId) && !entry.releaseFenceNotifier;
        const bool freshFree = (entry.inFlightCount == 0 && !entry.inFlightRef && !entry.releaseFenceNotifier);
        if (!samePlaneReuse && !planeIndexShift && !freshFree) {
            allReady = false;
            notReadyReason = entry.releaseFenceNotifier ? "direct-buf-release-fence" : "direct-buf-in-flight";
            continue;
        }
        entries[p] = &entry;
        reuseBuf[p] = samePlaneReuse;
    }

    if (!allReady) {
        // Trigger a follow-up composite once the pending direct-buf ACK or release arrives.
        // When multi-plane scanout is ALREADY active on screen, hold the latched hardware planes
        // cleanly for up to kMaxDirectBufHoldDuration (75ms, covering a full 30Hz SF scanout during
        // 30Hz -> 60/144Hz transitions) instead of tearing down ShengLinuxPlane* for a 1-frame GL bounce.
        const auto now = steadyNowNs();
        if (m_latchedPlaneCount > 0 && !m_directBufHoldTimedOut) {
            if (m_directBufHoldStartNs.count() == 0) {
                m_directBufHoldStartNs = now;
            }
            if ((now - m_directBufHoldStartNs) < kMaxDirectBufHoldDuration) {
                m_waitingForDirectBufRelease = true;
                if (!m_directHoldFallbackTimer.isActive()) {
                    m_directHoldFallbackTimer.start();
                }
                return MultiPlaneResult::HoldTransient;
            }
        }
        m_waitingForDirectBufRelease = true;
        return fallbackGl(notReadyReason);
    }
    m_waitingForDirectBufRelease = false;
    m_directBufHoldStartNs = std::chrono::nanoseconds::zero();
    m_directBufHoldTimedOut = false;
    m_directHoldFallbackTimer.stop();

    ShwcPresentLayers batch{};
    batch.layer_count = planeCount;
    batch.flags = 0;

    for (uint32_t p = 0; p < planeCount; ++p) {
        const MultiPlaneCandidate &cand = topToBottom[p];
        DirectBufEntry &entry = *entries[p];
        ShwcLayerDesc &desc = batch.layers[p];
        desc.buf_id = entry.bufId;
        desc.flags = (cand.opaque ? kPlaneFlagOpaque : 0u) | (reuseBuf[p] ? kPlaneFlagReuseBuf : 0u);
        desc.src_x = cand.srcRect.x();
        desc.src_y = cand.srcRect.y();
        desc.src_w = cand.srcRect.width();
        desc.src_h = cand.srcRect.height();
        desc.dst_x = cand.dstRect.x();
        desc.dst_y = cand.dstRect.y();
        desc.dst_w = cand.dstRect.width();
        desc.dst_h = cand.dstRect.height();
        desc.alpha = cand.alpha;
        desc.reserved = 0;

        if (!reuseBuf[p]) {
            const QRegion surfDmg = cand.surfaceItem->damage();
            if (!surfDmg.isEmpty() && surfDmg != KWin::infiniteRegion()) {
                const QSizeF surfSize = cand.surfaceItem->size();
                if (surfSize.width() > 0.0 && surfSize.height() > 0.0) {
                    const QRect lb = surfDmg.boundingRect();
                    const double sx = cand.srcBox.width() / surfSize.width();
                    const double sy = cand.srcBox.height() / surfSize.height();
                    const QRect bufDmg = QRectF(cand.srcBox.x() + lb.x() * sx,
                                                cand.srcBox.y() + lb.y() * sy,
                                                lb.width() * sx,
                                                lb.height() * sy)
                                             .toAlignedRect()
                                             .intersected(cand.srcRect);
                    if (!bufDmg.isEmpty()) {
                        desc.dmg_x = bufDmg.x();
                        desc.dmg_y = bufDmg.y();
                        desc.dmg_w = bufDmg.width();
                        desc.dmg_h = bufDmg.height();
                    }
                }
            }
            cand.buffer->ref();
            entry.inFlightRef = cand.buffer;
            entry.inFlightCount++;
            if (!entry.inFlightReleasePoint) {
                entry.inFlightReleasePoint = cand.surfaceItem->bufferReleasePoint();
            }
            cand.surfaceItem->destroyPixmap();
        }
        cand.surfaceItem->resetDamage();
        m_latchedPlaneBufIds[p] = entry.bufId;
    }
    for (uint32_t p = planeCount; p < kMaxDirectPlanes; ++p) {
        m_latchedPlaneBufIds[p] = 0;
    }
    m_latchedPlaneCount = planeCount;

    markSwapchainSlotsFullDirty();
    m_pendingPresentSlot = -1;
    m_pendingDirectBufId = 0;
    m_pendingRenderFence.reset();
    m_currentSlotIndex = -1;
    m_pendingMultiPlane = batch;
    m_hasPendingMultiPlane = true;

    if (m_loggedMultiPlaneCount != planeCount) {
        m_loggedMultiPlaneCount = planeCount;
        qInfo("ShengHwcEglLayer: multi-plane direct scanout active (%u planes: p0=%dx%d@%d,%d%s)",
              planeCount,
              batch.layers[0].dst_w, batch.layers[0].dst_h,
              batch.layers[0].dst_x, batch.layers[0].dst_y,
              (batch.layers[0].flags & kPlaneFlagOpaque) ? " opaque" : " alpha");
    }
    return MultiPlaneResult::Ready;
}

void ShengHwcEglLayer::resetSwapchain()
{
    clearDirectCache(false);
    if (m_backend->openglContext()) {
        m_backend->makeCurrent();
    }
    m_currentTexture.reset();
    m_pendingRenderFence.reset();
    m_pendingPresentSlot = -1;
    m_pendingDirectBufId = 0;
    m_pendingDamageRect = QRect();
    m_currentSlotIndex = -1;
    m_lastPresentedSlot = -1;
    m_waitingForSlotRelease = false;
    m_skippedFrameDueToSlotBusy = false;
    m_swapchainActive = false;
    m_slotCount = 0;
    m_swapchainSize = QSize();

    for (auto &slot : m_slots) {
        slot.framebuffer.reset();
        slot.texture.reset();
        slot.releaseFenceFd.reset();
        slot.pendingDamage = QRegion();
        slot.strideBytes = 0;
        slot.offsetBytes = 0;
        slot.drmModifier = 0;
        slot.valid = false;
        slot.inFlightToAndroid = false;
    }
    releaseDummyTarget();
}

bool ShengHwcEglLayer::importSwapchain(const ShwcSwapchainInit &init, const int slotFds[kMaxSwapchainSlots])
{
    m_backend->makeCurrent();
    resetSwapchain();

    if (init.width == 0 || init.height == 0 || init.slot_count == 0 || init.slot_count > kMaxSwapchainSlots) {
        qWarning("ShengHwcEglLayer: invalid swapchain params %ux%u slots=%u",
                 init.width, init.height, init.slot_count);
        return false;
    }

    const uint32_t drmFormat = init.drm_format != 0 ? init.drm_format : DRM_FORMAT_XBGR8888;
    const QSize size(static_cast<int>(init.width), static_cast<int>(init.height));

    for (uint32_t i = 0; i < init.slot_count; ++i) {
        if (slotFds[i] < 0) {
            qWarning("ShengHwcEglLayer: slot %u has invalid fd", i);
            resetSwapchain();
            return false;
        }

        const int dupFd = ::fcntl(slotFds[i], F_DUPFD_CLOEXEC, 0);
        if (dupFd < 0) {
            qWarning("ShengHwcEglLayer: fcntl(F_DUPFD_CLOEXEC) failed for slot %u: %s", i, std::strerror(errno));
            resetSwapchain();
            return false;
        }

        KWin::DmaBufAttributes attrs;
        attrs.planeCount = 1;
        attrs.width = size.width();
        attrs.height = size.height();
        attrs.format = drmFormat;
        attrs.modifier = init.slot_descs[i].drm_modifier;
        attrs.offset[0] = init.slot_descs[i].offset_bytes;
        attrs.pitch[0] = init.slot_descs[i].stride_bytes;
        attrs.fd[0] = KWin::FileDescriptor(dupFd);

        std::shared_ptr<KWin::GLTexture> tex = m_backend->importDmaBufAsTexture(attrs);
        if (!tex) {
            qWarning("ShengHwcEglLayer: importDmaBufAsTexture failed for slot %u (fmt=0x%x mod=0x%llx)",
                     i, drmFormat, static_cast<unsigned long long>(init.slot_descs[i].drm_modifier));
            resetSwapchain();
            return false;
        }

        auto fbo = std::make_unique<KWin::GLFramebuffer>(tex.get());
        if (!fbo->valid()) {
            qWarning("ShengHwcEglLayer: GLFramebuffer invalid for slot %u (fmt=0x%x mod=0x%llx)",
                     i, drmFormat, static_cast<unsigned long long>(init.slot_descs[i].drm_modifier));
            fbo.reset();
            resetSwapchain();
            return false;
        }

        SwapchainSlot &slot = m_slots[i];
        slot.strideBytes = init.slot_descs[i].stride_bytes;
        slot.offsetBytes = init.slot_descs[i].offset_bytes;
        slot.drmModifier = init.slot_descs[i].drm_modifier;
        slot.texture = std::move(tex);
        slot.framebuffer = std::move(fbo);
        slot.pendingDamage = KWin::infiniteRegion();
        slot.valid = true;
        slot.inFlightToAndroid = false;
    }

    m_slotCount = init.slot_count;
    m_swapchainSize = size;
    m_swapchainActive = true;
    m_lastPresentedSlot = -1;
    scheduleFullRepaint();
    qInfo("ShengHwcEglLayer: imported %u swapchain slots (%dx%d fmt=0x%x mod=0x%llx stride=%u)",
          m_slotCount, size.width(), size.height(), drmFormat,
          static_cast<unsigned long long>(init.slot_descs[0].drm_modifier), init.slot_descs[0].stride_bytes);
    return true;
}

void ShengHwcEglLayer::releaseSlot(uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    if (slotIndex >= m_slotCount || !m_slots[slotIndex].valid) {
        return;
    }

    m_slots[slotIndex].releaseFenceFd = std::move(releaseFenceFd);
    m_slots[slotIndex].inFlightToAndroid = false;

    if (m_waitingForSlotRelease) {
        m_waitingForSlotRelease = false;
        if (m_skippedFrameDueToSlotBusy) {
            m_skippedFrameDueToSlotBusy = false;
            addRepaint(KWin::infiniteRegion());
        } else if (m_output && m_output->renderLoop()) {
            m_output->renderLoop()->scheduleRepaint();
        }
    }
}

void ShengHwcEglLayer::scheduleFullRepaint()
{
    for (uint32_t i = 0; i < m_slotCount; ++i) {
        if (m_slots[i].valid) {
            m_slots[i].pendingDamage = KWin::infiniteRegion();
        }
    }
    m_dummyNeedsFullRepaint = true;
    addRepaint(KWin::infiniteRegion());
}

int ShengHwcEglLayer::pickFreeSlotIndex() const
{
    if (!m_swapchainActive || m_slotCount == 0) {
        return -1;
    }
    for (uint32_t step = 1; step <= m_slotCount; ++step) {
        const uint32_t idx = (static_cast<uint32_t>(m_lastPresentedSlot + 1) + step - 1) % m_slotCount;
        if (m_slots[idx].valid && !m_slots[idx].inFlightToAndroid) {
            return static_cast<int>(idx);
        }
    }
    return -1;
}

void ShengHwcEglLayer::gpuWaitFenceFd(KWin::FileDescriptor &&fenceFd)
{
    if (!fenceFd.isValid()) {
        return;
    }

    KWin::EglDisplay *display = m_backend->eglDisplayObject();
    if (!display) {
        fenceFd.reset();
        return;
    }

    const EGLint attribs[] = {
        EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fenceFd.get(),
        EGL_NONE,
    };
    EGLSyncKHR sync = eglCreateSyncKHR(display->handle(), EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
    if (sync != EGL_NO_SYNC_KHR) {
        // eglCreateSyncKHR takes ownership of the sync fd on success.
        fenceFd.take();
        if (eglWaitSync(display->handle(), sync, 0) != EGL_TRUE) {
            if (eglClientWaitSyncKHR(display->handle(), sync, 0, 16'000'000ULL) == EGL_FALSE) {
                qWarning("ShengHwcEglLayer: release fence wait fallback failed (eglError=0x%x)",
                         static_cast<unsigned int>(eglGetError()));
            }
        }
        eglDestroySyncKHR(display->handle(), sync);
    } else {
        qWarning("ShengHwcEglLayer: failed to import release fence fd (%d), eglError=0x%x",
                 fenceFd.get(), static_cast<unsigned int>(eglGetError()));
        fenceFd.reset();
    }
}

std::optional<KWin::OutputLayerBeginFrameInfo> ShengHwcEglLayer::doBeginFrame()
{
    m_pendingDirectBufId = 0;
    m_hasPendingMultiPlane = false;

    // Fast path (P1): try multi-plane zero-copy direct scanout BEFORE touching EGL/Zink at all.
    // Returning std::nullopt skips paintPass()/endFrame() while WaylandCompositor still invokes
    // present() (which sends atomic SHWC_TYPE_PRESENT_LAYERS) and framePass().
    const MultiPlaneResult mpRes = tryPrepareMultiPlaneScanout();
    if (mpRes == MultiPlaneResult::Ready || mpRes == MultiPlaneResult::HoldTransient) {
        return std::nullopt;
    }
    probeVisibleVideoSurfaces();

    m_backend->makeCurrent();

    const QSize nativeSize = m_output->modeSize();
    auto *shengOutput = static_cast<ShengHwcOutput *>(m_output);
    const bool visible = !shengOutput->isInhibitedByVisibility() && shengOutput->queryDisplayVisible();

    if (m_swapchainActive && visible && m_swapchainSize == nativeSize) {
        const int idx = pickFreeSlotIndex();
        if (idx >= 0) {
            SwapchainSlot &slot = m_slots[idx];
            gpuWaitFenceFd(std::move(slot.releaseFenceFd));

            m_currentSlotIndex = idx;
            m_currentTexture = slot.texture;
            m_skippedFrameDueToSlotBusy = false;

            KWin::EglDisplay *dpy = m_backend->eglDisplayObject();
            beginNativeFenceCapture(dpy ? dpy->handle() : EGL_NO_DISPLAY);

            return KWin::OutputLayerBeginFrameInfo{
                .renderTarget = KWin::RenderTarget(slot.framebuffer.get()),
                .repaint = slot.pendingDamage,
            };
        }
        // All swapchain slots are transiently in flight to SurfaceFlinger.
        // Skip GPU rendering completely instead of wasting a full-screen dummy FBO pass;
        // mark slots dirty because postPaintPass() resets layer repaints for skipped frames.
        m_waitingForSlotRelease = true;
        m_skippedFrameDueToSlotBusy = true;
        m_slotBusySkipCount++;
        m_currentSlotIndex = -1;
        m_pendingPresentSlot = -1;
        m_pendingRenderFence.reset();
        for (uint32_t i = 0; i < m_slotCount; ++i) {
            if (m_slots[i].valid) {
                m_slots[i].pendingDamage = KWin::infiniteRegion();
            }
        }
        return std::nullopt;
    }

    m_currentSlotIndex = -1;
    if (!ensureDummyTarget(nativeSize)) {
        return std::nullopt;
    }

    m_currentTexture = m_dummyTexture;

    const QRegion repaint = m_dummyNeedsFullRepaint ? KWin::infiniteRegion() : QRegion();
    m_dummyNeedsFullRepaint = false;

    return KWin::OutputLayerBeginFrameInfo{
        .renderTarget = KWin::RenderTarget(m_dummyFramebuffer.get()),
        .repaint = repaint,
    };
}

bool ShengHwcEglLayer::doEndFrame(const QRegion &renderedRegion, const QRegion &damagedRegion, KWin::OutputFrame *frame)
{
    (void)frame;

    if (m_currentSlotIndex >= 0 && m_currentSlotIndex < static_cast<int>(m_slotCount)) {
        SwapchainSlot &slot = m_slots[m_currentSlotIndex];
        const QRegion infinite(KWin::infiniteRegion());
        const QRegion priorPending = slot.pendingDamage;
        const QRegion totalDirty = (renderedRegion == infinite || damagedRegion == infinite)
            ? infinite
            : (renderedRegion | damagedRegion);
        const QRegion otherDirty = (priorPending == infinite)
            ? damagedRegion
            : ((totalDirty == infinite) ? infinite : (damagedRegion | (renderedRegion - priorPending)));

        slot.pendingDamage = QRegion();
        for (uint32_t i = 0; i < m_slotCount; ++i) {
            if (static_cast<int>(i) != m_currentSlotIndex && m_slots[i].valid) {
                if (otherDirty == infinite) {
                    m_slots[i].pendingDamage = infinite;
                } else if (m_slots[i].pendingDamage != infinite) {
                    m_slots[i].pendingDamage += otherDirty;
                }
            }
        }

        KWin::FileDescriptor capturedFence = takeCapturedNativeFence();
        if (capturedFence.isValid()) {
            m_pendingRenderFence = std::move(capturedFence);
        } else {
            KWin::EGLNativeFence renderFence(m_backend->eglDisplayObject());
            if (renderFence.isValid()) {
                m_pendingRenderFence = renderFence.takeFileDescriptor();
            } else {
                m_pendingRenderFence.reset();
                glFlush();
            }
        }

        m_pendingPresentSlot = m_currentSlotIndex;
        const QRect fullRect(QPoint(0, 0), slot.framebuffer->size());
        if (totalDirty == infinite || totalDirty.isEmpty()
            || (m_output && m_output->transform() != KWin::OutputTransform::Kind::Normal)) {
            m_pendingDamageRect = fullRect;
        } else {
            const qreal scale = (m_output && m_output->scale() > 0.0) ? m_output->scale() : 1.0;
            const QRect logicalBounds = totalDirty.boundingRect();
            const QRectF scaledBounds(logicalBounds.x() * scale,
                                      logicalBounds.y() * scale,
                                      logicalBounds.width() * scale,
                                      logicalBounds.height() * scale);
            m_pendingDamageRect = scaledBounds.toAlignedRect().intersected(fullRect);
            if (m_pendingDamageRect.isEmpty()) {
                m_pendingDamageRect = fullRect;
            }
        }
        m_currentSlotIndex = -1;
    } else {
        if (m_swapchainActive) {
            const QRegion infinite(KWin::infiniteRegion());
            const QRegion totalDirty = (renderedRegion == infinite || damagedRegion == infinite)
                ? infinite
                : (renderedRegion | damagedRegion);
            for (uint32_t i = 0; i < m_slotCount; ++i) {
                if (m_slots[i].valid) {
                    if (totalDirty == infinite) {
                        m_slots[i].pendingDamage = infinite;
                    } else if (m_slots[i].pendingDamage != infinite) {
                        m_slots[i].pendingDamage += totalDirty;
                    }
                }
            }
        }
        m_pendingPresentSlot = -1;
        m_pendingRenderFence.reset();
        takeCapturedNativeFence();
    }

    return true;
}

bool ShengHwcEglLayer::consumePendingPresent(uint32_t &slotIndexOut, QRect &damageOut, KWin::FileDescriptor &renderFenceOut)
{
    if (m_pendingPresentSlot < 0 || m_pendingPresentSlot >= static_cast<int>(m_slotCount)) {
        return false;
    }

    const uint32_t idx = static_cast<uint32_t>(m_pendingPresentSlot);
    m_pendingPresentSlot = -1;

    m_slots[idx].inFlightToAndroid = true;
    m_lastPresentedSlot = static_cast<int>(idx);
    if (m_latchedPlaneCount != 0 || m_loggedMultiPlaneCount != 0) {
        m_latchedPlaneCount = 0;
        m_latchedPlaneBufIds.fill(0);
        if (m_loggedMultiPlaneCount != 0) {
            m_loggedMultiPlaneCount = 0;
            qInfo("ShengHwcEglLayer: multi-plane direct scanout -> GL fallback (reason=%s)",
                  m_lastMultiPlaneFallbackReason ? m_lastMultiPlaneFallbackReason : "unknown");
        }
    }

    slotIndexOut = idx;
    damageOut = m_pendingDamageRect;
    renderFenceOut = std::move(m_pendingRenderFence);
    return true;
}

bool ShengHwcEglLayer::consumePendingDirectPresent(uint32_t &bufIdOut, QRect &damageOut)
{
    if (m_pendingDirectBufId == 0) {
        return false;
    }
    bufIdOut = std::exchange(m_pendingDirectBufId, 0u);
    damageOut = m_pendingDamageRect;
    return true;
}

bool ShengHwcEglLayer::consumePendingMultiPlanePresent(ShwcPresentLayers &layersOut)
{
    if (!m_hasPendingMultiPlane) {
        return false;
    }
    m_hasPendingMultiPlane = false;
    layersOut = m_pendingMultiPlane;
    return true;
}

void ShengHwcEglLayer::rollbackPendingMultiPlane(const ShwcPresentLayers &layers)
{
    const uint32_t count = std::min(layers.layer_count, kMaxDirectPlanes);
    for (uint32_t p = 0; p < count; ++p) {
        if ((layers.layers[p].flags & kPlaneFlagReuseBuf) == 0u && layers.layers[p].buf_id != 0) {
            releaseDirectBuf(layers.layers[p].buf_id, KWin::FileDescriptor{});
        }
    }
    m_latchedPlaneCount = 0;
    m_latchedPlaneBufIds.fill(0);
}

uint64_t ShengHwcEglLayer::takeSlotBusySkipCount()
{
    const uint64_t skips = m_slotBusySkipCount;
    m_slotBusySkipCount = 0;
    return skips;
}

// -----------------------------------------------------------------------------
// ShengHwcCursorLayer (P2 Hardware Cursor Plane)
// -----------------------------------------------------------------------------

ShengHwcCursorLayer::ShengHwcCursorLayer(KWin::Output *output, ShengHwcEglBackend *backend)
    : KWin::OutputLayer(output)
    , m_backend(backend)
{
    bool valid = false;
    const int envVal = qEnvironmentVariableIntValue("SHENG_HWC_HW_CURSOR", &valid);
    m_hwCursorEnabled = !(valid && envVal == 0);
}

ShengHwcCursorLayer::~ShengHwcCursorLayer()
{
    if (m_backend && m_backend->openglContext()) {
        m_backend->makeCurrent();
    }
    resetCursorSwapchain();
}

QList<QSize> ShengHwcCursorLayer::recommendedSizes() const
{
    return {m_cursorSize};
}

KWin::DrmDevice *ShengHwcCursorLayer::scanoutDevice() const
{
    return m_backend ? m_backend->drmDevice() : nullptr;
}

QHash<uint32_t, QList<uint64_t>> ShengHwcCursorLayer::supportedDrmFormats() const
{
    return {
        {DRM_FORMAT_ABGR8888, {DRM_FORMAT_MOD_LINEAR}},
    };
}

void ShengHwcCursorLayer::resetCursorSwapchain()
{
    const bool wasActive = m_active;
    if (m_backend && m_backend->openglContext()) {
        m_backend->makeCurrent();
    }
    m_active = false;
    m_slotCount = 0;
    m_currentSlotIndex = -1;
    m_lastPresentedSlot = -1;
    m_pendingSlot = -1;
    m_hasPendingBuffer = false;
    m_pendingRenderFence.reset();
    m_lastSentVisible = false;
    setEnabled(false);

    for (auto &slot : m_slots) {
        slot.framebuffer.reset();
        slot.texture.reset();
        slot.releaseFenceFd.reset();
        slot.pendingDamage = QRegion();
        slot.strideBytes = 0;
        slot.offsetBytes = 0;
        slot.drmModifier = 0;
        slot.valid = false;
        slot.inFlightToAndroid = false;
    }

    if (wasActive && KWin::kwinApp() && !KWin::kwinApp()->isTerminating()) {
        QMetaObject::invokeMethod(this, []() {
            if (auto *cursors = KWin::Cursors::self()) {
                Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
            }
        }, Qt::QueuedConnection);
    }
}

bool ShengHwcCursorLayer::importCursorSwapchain(const ShwcCursorInit &init, const int slotFds[kMaxCursorSlots])
{
    if (!m_hwCursorEnabled || !m_backend) {
        return false;
    }
    m_backend->makeCurrent();
    resetCursorSwapchain();

    if (init.width == 0 || init.height == 0 || init.slot_count < 2 || init.slot_count > kMaxCursorSlots) {
        qWarning("ShengHwcCursorLayer: invalid cursor swapchain %ux%u slots=%u",
                 init.width, init.height, init.slot_count);
        return false;
    }

    const uint32_t drmFormat = init.drm_format != 0 ? init.drm_format : DRM_FORMAT_ABGR8888;
    const QSize size(static_cast<int>(init.width), static_cast<int>(init.height));

    for (uint32_t i = 0; i < init.slot_count; ++i) {
        if (slotFds[i] < 0) {
            resetCursorSwapchain();
            return false;
        }
        const int dupFd = ::fcntl(slotFds[i], F_DUPFD_CLOEXEC, 0);
        if (dupFd < 0) {
            resetCursorSwapchain();
            return false;
        }
        KWin::DmaBufAttributes attrs;
        attrs.planeCount = 1;
        attrs.width = size.width();
        attrs.height = size.height();
        attrs.format = drmFormat;
        attrs.modifier = init.slot_descs[i].drm_modifier;
        attrs.offset[0] = init.slot_descs[i].offset_bytes;
        attrs.pitch[0] = init.slot_descs[i].stride_bytes;
        attrs.fd[0] = KWin::FileDescriptor(dupFd);

        std::shared_ptr<KWin::GLTexture> tex = m_backend->importDmaBufAsTexture(attrs);
        if (!tex) {
            qWarning("ShengHwcCursorLayer: importDmaBufAsTexture failed for cursor slot %u", i);
            resetCursorSwapchain();
            return false;
        }
        auto fbo = std::make_unique<KWin::GLFramebuffer>(tex.get());
        if (!fbo->valid()) {
            qWarning("ShengHwcCursorLayer: invalid GLFramebuffer for cursor slot %u", i);
            fbo.reset();
            resetCursorSwapchain();
            return false;
        }

        SwapchainSlot &slot = m_slots[i];
        slot.strideBytes = init.slot_descs[i].stride_bytes;
        slot.offsetBytes = init.slot_descs[i].offset_bytes;
        slot.drmModifier = init.slot_descs[i].drm_modifier;
        slot.texture = std::move(tex);
        slot.framebuffer = std::move(fbo);
        slot.valid = true;
        slot.inFlightToAndroid = false;
    }

    m_cursorSize = size;
    m_slotCount = init.slot_count;
    m_active = true;
    m_lastPresentedSlot = -1;
    m_lastSentVisible = false;

    qInfo("ShengHwcCursorLayer: imported %u hardware cursor slots (%dx%d fmt=0x%x stride=%u)",
          m_slotCount, size.width(), size.height(), drmFormat, init.slot_descs[0].stride_bytes);

    // Promote any currently visible stationary cursor to the hardware plane immediately,
    // then schedule a lightweight primary repaint so even a static desktop promotes straight
    // to multi-plane direct scanout once cursorLayer->isEnabled() becomes true.
    QMetaObject::invokeMethod(this, [this]() {
        if (auto *cursors = KWin::Cursors::self()) {
            Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
        }
        if (m_output && m_output->renderLoop() && m_backend) {
            if (KWin::OutputLayer *primary = m_backend->primaryLayer(m_output)) {
                primary->addRepaint(QRect(0, 0, 1, 1));
                m_output->renderLoop()->scheduleRepaint();
            }
        }
    }, Qt::QueuedConnection);
    return true;
}

void ShengHwcCursorLayer::releaseCursorSlot(uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    if (slotIndex >= m_slotCount || !m_slots[slotIndex].valid) {
        return;
    }
    m_slots[slotIndex].releaseFenceFd = std::move(releaseFenceFd);
    m_slots[slotIndex].inFlightToAndroid = false;
}

int ShengHwcCursorLayer::pickFreeSlotIndex() const
{
    if (!m_active || m_slotCount == 0) {
        return -1;
    }
    for (uint32_t step = 1; step <= m_slotCount; ++step) {
        const uint32_t idx = (static_cast<uint32_t>(m_lastPresentedSlot + 1) + step - 1) % m_slotCount;
        if (m_slots[idx].valid && !m_slots[idx].inFlightToAndroid) {
            return static_cast<int>(idx);
        }
    }
    return -1;
}

void ShengHwcCursorLayer::gpuWaitFenceFd(KWin::FileDescriptor &&fenceFd)
{
    if (!fenceFd.isValid()) {
        return;
    }
    KWin::EglDisplay *display = m_backend->eglDisplayObject();
    if (!display) {
        fenceFd.reset();
        return;
    }
    const EGLint attribs[] = {
        EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fenceFd.get(),
        EGL_NONE,
    };
    EGLSyncKHR sync = eglCreateSyncKHR(display->handle(), EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
    if (sync != EGL_NO_SYNC_KHR) {
        fenceFd.take();
        if (eglWaitSync(display->handle(), sync, 0) != EGL_TRUE) {
            eglClientWaitSyncKHR(display->handle(), sync, 0, 16'000'000ULL);
        }
        eglDestroySyncKHR(display->handle(), sync);
    } else {
        fenceFd.reset();
    }
}

std::optional<KWin::OutputLayerBeginFrameInfo> ShengHwcCursorLayer::doBeginFrame()
{
    if (!m_hwCursorEnabled || !m_active || !m_output || !m_backend) {
        return std::nullopt;
    }
    auto *shengOutput = static_cast<ShengHwcOutput *>(m_output);
    if (shengOutput->isInhibitedByVisibility() || !shengOutput->queryDisplayVisible()) {
        return std::nullopt;
    }
    const int idx = pickFreeSlotIndex();
    if (idx < 0) {
        return std::nullopt;
    }

    m_backend->makeCurrent();
    SwapchainSlot &slot = m_slots[idx];
    gpuWaitFenceFd(std::move(slot.releaseFenceFd));

    m_currentSlotIndex = idx;
    KWin::EglDisplay *dpy = m_backend->eglDisplayObject();
    beginNativeFenceCapture(dpy ? dpy->handle() : EGL_NO_DISPLAY);

    return KWin::OutputLayerBeginFrameInfo{
        .renderTarget = KWin::RenderTarget(slot.framebuffer.get()),
        .repaint = KWin::infiniteRegion(),
    };
}

bool ShengHwcCursorLayer::doEndFrame(const QRegion &renderedRegion, const QRegion &damagedRegion, KWin::OutputFrame *frame)
{
    (void)renderedRegion;
    (void)damagedRegion;
    (void)frame;

    KWin::FileDescriptor fence = takeCapturedNativeFence();
    if (m_currentSlotIndex < 0 || m_currentSlotIndex >= static_cast<int>(m_slotCount)) {
        return false;
    }
    if (!fence.isValid()) {
        KWin::EGLNativeFence fallback(m_backend->eglDisplayObject());
        if (fallback.isValid()) {
            fence = fallback.takeFileDescriptor();
        } else {
            glFlush();
        }
    }
    m_pendingSlot = m_currentSlotIndex;
    m_pendingRenderFence = std::move(fence);
    m_hasPendingBuffer = true;
    m_currentSlotIndex = -1;
    return true;
}

bool ShengHwcCursorLayer::updateCursor()
{
    if (!m_hwCursorEnabled || !m_active || !m_backend || !m_backend->backend()) {
        return false;
    }
    if (!isEnabled()) {
        if (m_lastSentVisible) {
            m_backend->backend()->sendCursorUpdate(false, 0, 0, 0, false, KWin::FileDescriptor{});
            m_lastSentVisible = false;
        }
        m_hasPendingBuffer = false;
        m_pendingSlot = -1;
        m_pendingRenderFence.reset();
        return true;
    }

    const QPoint pos = targetRect().topLeft();
    if (m_hasPendingBuffer && m_pendingSlot >= 0 && m_pendingSlot < static_cast<int>(m_slotCount)) {
        const uint32_t slotIdx = static_cast<uint32_t>(m_pendingSlot);
        m_pendingSlot = -1;
        m_hasPendingBuffer = false;
        KWin::FileDescriptor fence = std::move(m_pendingRenderFence);
        if (!m_backend->backend()->sendCursorUpdate(true, pos.x(), pos.y(), slotIdx, true, std::move(fence))) {
            return false;
        }
        m_slots[slotIdx].inFlightToAndroid = true;
        m_lastPresentedSlot = static_cast<int>(slotIdx);
        m_lastSentVisible = true;
        m_lastSentPos = pos;
        return true;
    }

    if (!m_lastSentVisible || m_lastSentPos != pos) {
        if (!m_backend->backend()->sendCursorUpdate(true, pos.x(), pos.y(), 0, false, KWin::FileDescriptor{})) {
            return false;
        }
        m_lastSentVisible = true;
        m_lastSentPos = pos;
    }
    return true;
}

ShengHwcEglBackend::ShengHwcEglBackend(ShengHwcBackend *backend)
    : KWin::AbstractEglBackend()
    , m_backend(backend)
{
}

ShengHwcEglBackend::~ShengHwcEglBackend()
{
    m_backend->clearEglBackend(this);
    if (openglContext()) {
        makeCurrent();
    }
    m_outputs.clear();
    m_backend->discardPendingOutputFrame();
    cleanup();
}

KWin::DrmDevice *ShengHwcEglBackend::drmDevice() const
{
    return m_backend->drmDevice();
}

ShengHwcBackend *ShengHwcEglBackend::backend() const
{
    return m_backend;
}

bool ShengHwcEglBackend::initializeEgl()
{
    initClientExtensions();

    if (!m_backend->sceneEglDisplayObject()) {
        EGLDisplay rawDisplay = EGL_NO_DISPLAY;

        if (m_backend->drmDevice() && hasClientExtension(QByteArrayLiteral("EGL_EXT_platform_base")) && hasClientExtension(QByteArrayLiteral("EGL_KHR_platform_gbm"))) {
            rawDisplay = eglGetPlatformDisplayEXT(EGL_PLATFORM_GBM_KHR, m_backend->drmDevice()->gbmDevice(), nullptr);
        }

        if (rawDisplay == EGL_NO_DISPLAY && hasClientExtension(QByteArrayLiteral("EGL_EXT_platform_base")) && hasClientExtension(QByteArrayLiteral("EGL_MESA_platform_surfaceless"))) {
            qWarning("ShengHwcEglBackend: falling back to EGL_PLATFORM_SURFACELESS_MESA");
            rawDisplay = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        }

        if (rawDisplay == EGL_NO_DISPLAY) {
            qWarning("ShengHwcEglBackend: failed to obtain EGLDisplay");
            return false;
        }

        auto eglDisplay = KWin::EglDisplay::create(rawDisplay);
        if (!eglDisplay) {
            qWarning("ShengHwcEglBackend: EglDisplay::create() failed");
            return false;
        }
        m_backend->setEglDisplay(std::move(eglDisplay));
    }

    auto *display = m_backend->sceneEglDisplayObject();
    if (!display) {
        return false;
    }
    setEglDisplay(display);
    return true;
}

bool ShengHwcEglBackend::initRenderingContext()
{
    return createContext(EGL_NO_CONFIG_KHR) && makeCurrent();
}

void ShengHwcEglBackend::init()
{
    if (!initializeEgl()) {
        setFailed("Could not initialize EGL");
        return;
    }
    if (!initRenderingContext()) {
        setFailed("Could not initialize rendering context");
        return;
    }

    if (KWin::checkGLError("ShengHwcEglBackend::init")) {
        setFailed("GL error during ShengHwcEglBackend init");
        return;
    }

    setSupportsBufferAge(false);
    installNativeFenceHook();
    initWayland();

    // QTI SM8550 Gralloc4/SDM supports UBWC + GPU_SAMPLED_IMAGE natively for RGBA/RGBX
    // (ABGR8888/XBGR8888), NOT BGRA/BGRX (ARGB8888/XRGB8888, whose linear 256B layout lacks
    // USAGE_HW_TEXTURE in QTI Gralloc4 and gets blacked out by RenderEngine/screencap).
    // Removing ARGB8888/XRGB8888 from linux-dmabuf tranches directs Qt/Plasma and all EGL/Vulkan
    // clients onto native ABGR8888/XBGR8888 QCOM_COMPRESSED UBWC — matching Android SurfaceFlinger
    // and enabling SDM hardware MultiRect + full RenderEngine/screencap readability.
    // QTI SM8550 Gralloc4/SDM supports UBWC for RGBA/RGBX (ABGR8888/XBGR8888), NOT BGRA/BGRX
    // (ARGB8888/XRGB8888). Stripping QCOM_COMPRESSED from ARGB8888/XRGB8888 keeps Chrome on
    // full ABGR8888/XBGR8888 UBWC while letting Qt/Plasma (Vulkan WSI ARGB8888/XRGB8888) allocate
    // linear dmabufs that linux_hwc_jni imports cleanly for multi-plane scanout from frame 1.
    if (KWin::waylandServer() && KWin::waylandServer()->linuxDmabuf() && !m_tranches.isEmpty()) {
        for (auto &tranche : m_tranches) {
            for (const uint32_t bgraFmt : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888}) {
                if (auto it = tranche.formatTable.find(bgraFmt); it != tranche.formatTable.end()) {
                    it->removeAll(DRM_FORMAT_MOD_QCOM_COMPRESSED);
                    if (!it->contains(DRM_FORMAT_MOD_LINEAR)) {
                        it->append(DRM_FORMAT_MOD_LINEAR);
                    }
                }
            }
        }
        KWin::waylandServer()->linuxDmabuf()->setSupportedFormatsWithModifiers(m_tranches);
    }

    const auto existingOutputs = m_backend->outputs();
    for (KWin::Output *output : existingOutputs) {
        addOutput(output);
    }

    connect(m_backend, &ShengHwcBackend::outputAdded, this, &ShengHwcEglBackend::addOutput);
    connect(m_backend, &ShengHwcBackend::outputRemoved, this, &ShengHwcEglBackend::removeOutput);
}

void ShengHwcEglBackend::addOutput(KWin::Output *output)
{
    makeCurrent();
    OutputLayers layers;
    layers.primary = std::make_unique<ShengHwcEglLayer>(output, this);
    layers.cursor = std::make_unique<ShengHwcCursorLayer>(output, this);
    m_outputs[output] = std::move(layers);
}

void ShengHwcEglBackend::removeOutput(KWin::Output *output)
{
    makeCurrent();
    m_outputs.erase(output);
}

std::unique_ptr<KWin::SurfaceTexture> ShengHwcEglBackend::createSurfaceTextureWayland(KWin::SurfacePixmap *pixmap)
{
    return std::make_unique<KWin::BasicEGLSurfaceTextureWayland>(this, pixmap);
}

KWin::OutputLayer *ShengHwcEglBackend::primaryLayer(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    return it != m_outputs.end() ? it->second.primary.get() : nullptr;
}

KWin::OutputLayer *ShengHwcEglBackend::cursorLayer(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    return it != m_outputs.end() ? it->second.cursor.get() : nullptr;
}

std::pair<std::shared_ptr<KWin::GLTexture>, KWin::ColorDescription> ShengHwcEglBackend::textureForOutput(KWin::Output *output) const
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.primary) {
        return {nullptr, KWin::ColorDescription::sRGB};
    }
    return {it->second.primary->texture(), KWin::ColorDescription::sRGB};
}

bool ShengHwcEglBackend::present(KWin::Output *output, const std::shared_ptr<KWin::OutputFrame> &frame)
{
    bool submitted = false;
    uint64_t slotSkips = 0;
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        ShengHwcEglLayer *layer = it->second.primary.get();
        ShwcPresentLayers multiPlane{};
        uint32_t directBufId = 0;
        QRect damageRect;
        if (layer->consumePendingMultiPlanePresent(multiPlane)) {
            submitted = m_backend->sendPresentLayers(multiPlane);
            if (!submitted) {
                layer->rollbackPendingMultiPlane(multiPlane);
            }
        } else if (layer->consumePendingDirectPresent(directBufId, damageRect)) {
            submitted = m_backend->sendPresentDirectBuf(directBufId, damageRect);
            if (!submitted) {
                layer->releaseDirectBuf(directBufId, KWin::FileDescriptor{});
                return false;
            }
        } else {
            uint32_t slotIndex = 0;
            KWin::FileDescriptor renderFence;
            if (layer->consumePendingPresent(slotIndex, damageRect, renderFence)) {
                submitted = m_backend->sendPresentFrame(slotIndex, damageRect, std::move(renderFence));
            }
        }
        slotSkips = layer->takeSlotBusySkipCount();
    }

    static_cast<ShengHwcOutput *>(output)->present(frame, submitted, slotSkips);
    return true;
}

bool ShengHwcEglBackend::importSwapchain(KWin::Output *output, const ShwcSwapchainInit &init, const int slotFds[kMaxSwapchainSlots])
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.primary) {
        return false;
    }
    return it->second.primary->importSwapchain(init, slotFds);
}

void ShengHwcEglBackend::resetSwapchain(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end()) {
        if (it->second.primary) {
            it->second.primary->resetSwapchain();
        }
        if (it->second.cursor) {
            it->second.cursor->resetCursorSwapchain();
        }
    }
}

void ShengHwcEglBackend::releaseSlot(KWin::Output *output, uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->releaseSlot(slotIndex, std::move(releaseFenceFd));
    }
}

void ShengHwcEglBackend::onDirectBufAck(KWin::Output *output, uint32_t bufId, bool accepted)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->onDirectBufAck(bufId, accepted);
    }
}

void ShengHwcEglBackend::releaseDirectBuf(KWin::Output *output, uint32_t bufId, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->releaseDirectBuf(bufId, std::move(releaseFenceFd));
    }
}

void ShengHwcEglBackend::scheduleFullRepaint(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.primary) {
        it->second.primary->scheduleFullRepaint();
    }
}

bool ShengHwcEglBackend::importCursorSwapchain(KWin::Output *output, const ShwcCursorInit &init, const int slotFds[kMaxCursorSlots])
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.cursor) {
        return false;
    }
    return it->second.cursor->importCursorSwapchain(init, slotFds);
}

void ShengHwcEglBackend::releaseCursorSlot(KWin::Output *output, uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd)
{
    auto it = m_outputs.find(output);
    if (it != m_outputs.end() && it->second.cursor) {
        it->second.cursor->releaseCursorSlot(slotIndex, std::move(releaseFenceFd));
    }
}

bool ShengHwcEglBackend::updateCursorLayer(KWin::Output *output)
{
    auto it = m_outputs.find(output);
    if (it == m_outputs.end() || !it->second.cursor) {
        return false;
    }
    return it->second.cursor->updateCursor();
}

} // namespace sheng_hwc
