#pragma once

#include "sheng_hwc_protocol.h"

#include "core/outputlayer.h"
#include "platformsupport/scenes/opengl/abstract_egl_backend.h"
#include "utils/filedescriptor.h"

#include <QMetaObject>
#include <QRegion>
#include <QTimer>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>

class QSocketNotifier;

namespace KWin
{

class ColorDescription;
class DrmDevice;
class GLFramebuffer;
class GLTexture;
class GraphicsBuffer;
class Output;
class OutputFrame;
class SurfaceItem;
class SyncReleasePoint;
enum class RenderingIntent;

} // namespace KWin

namespace sheng_hwc
{

class ShengHwcBackend;
class ShengHwcEglBackend;

struct SwapchainSlot {
    uint32_t strideBytes = 0;
    uint32_t offsetBytes = 0;
    uint64_t drmModifier = 0;
    std::shared_ptr<KWin::GLTexture> texture;
    std::unique_ptr<KWin::GLFramebuffer> framebuffer;
    KWin::FileDescriptor releaseFenceFd;
    QRegion pendingDamage;
    bool valid = false;
    bool inFlightToAndroid = false;
};

class ShengHwcEglLayer : public KWin::OutputLayer
{
public:
    ShengHwcEglLayer(KWin::Output *output, ShengHwcEglBackend *backend);
    ~ShengHwcEglLayer() override;

    std::optional<KWin::OutputLayerBeginFrameInfo> doBeginFrame() override;
    bool doEndFrame(const QRegion &renderedRegion, const QRegion &damagedRegion, KWin::OutputFrame *frame) override;
    bool doImportScanoutBuffer(KWin::GraphicsBuffer *buffer, const KWin::ColorDescription &color,
                               KWin::RenderingIntent intent, const std::shared_ptr<KWin::OutputFrame> &frame) override;

    KWin::DrmDevice *scanoutDevice() const override;
    QHash<uint32_t, QList<uint64_t>> supportedDrmFormats() const override;

    std::shared_ptr<KWin::GLTexture> texture() const;

    bool importSwapchain(const ShwcSwapchainInit &init, const int slotFds[kMaxSwapchainSlots]);
    void resetSwapchain();
    void releaseSlot(uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd);
    void onDirectBufAck(uint32_t bufId, bool accepted);
    void releaseDirectBuf(uint32_t bufId, KWin::FileDescriptor &&releaseFenceFd);
    void scheduleFullRepaint();

    bool consumePendingPresent(uint32_t &slotIndexOut, QRect &damageOut, KWin::FileDescriptor &renderFenceOut);
    bool consumePendingDirectPresent(uint32_t &bufIdOut, QRect &damageOut);
    bool consumePendingMultiPlanePresent(ShwcPresentLayers &layersOut);
    void rollbackPendingMultiPlane(const ShwcPresentLayers &layers);
    uint64_t takeSlotBusySkipCount();

private:
    struct DirectBufEntry {
        enum class State {
            Registering,
            Ready,
            Rejected,
        };
        uint32_t bufId = 0;
        KWin::GraphicsBuffer *buffer = nullptr;
        QMetaObject::Connection destroyedConn;
        State state = State::Registering;
        uint32_t inFlightCount = 0;
        KWin::GraphicsBuffer *inFlightRef = nullptr;
        std::shared_ptr<KWin::SyncReleasePoint> inFlightReleasePoint;
        int releaseFenceFd = -1;
        std::unique_ptr<QSocketNotifier> releaseFenceNotifier;
        uint64_t lastUsedSeq = 0;
    };

    enum class MultiPlaneResult {
        Ready,
        HoldTransient,
        FallbackToGL,
    };

    bool ensureDummyTarget(const QSize &nativeSize);
    void releaseDummyTarget();
    int pickFreeSlotIndex() const;
    void gpuWaitFenceFd(KWin::FileDescriptor &&fenceFd);
    void clearDirectCache(bool notifyAndroid);
    bool evictOneDirectBuf(const uint32_t *protectedIds = nullptr, size_t protectedCount = 0);
    bool isLatchedOnAnyPlane(uint32_t bufId) const;
    void finishDirectBufRelease(uint32_t bufId);
    void onDirectBufDestroyed(uint32_t bufId);
    void onDirectHoldFallbackTimeout();
    void markSwapchainSlotsFullDirty();
    void probeVisibleVideoSurfaces() const;
    MultiPlaneResult tryPrepareMultiPlaneScanout();
    bool registerDirectBuf(KWin::GraphicsBuffer *buffer, uint32_t width, uint32_t height,
                           uint32_t format, uint32_t strideBytes, uint32_t offsetBytes,
                           uint64_t modifier, int dmabufFd,
                           const uint32_t *protectedIds = nullptr, size_t protectedCount = 0);

    ShengHwcEglBackend *const m_backend;

    std::shared_ptr<KWin::GLTexture> m_dummyTexture;
    std::unique_ptr<KWin::GLFramebuffer> m_dummyFramebuffer;
    bool m_dummyNeedsFullRepaint = true;

    std::array<SwapchainSlot, kMaxSwapchainSlots> m_slots;
    uint32_t m_slotCount = 0;
    QSize m_swapchainSize;
    bool m_swapchainActive = false;

    int m_currentSlotIndex = -1;
    int m_lastPresentedSlot = -1;
    bool m_waitingForSlotRelease = false;
    bool m_skippedFrameDueToSlotBusy = false;
    uint64_t m_slotBusySkipCount = 0;

    int m_pendingPresentSlot = -1;
    uint32_t m_pendingDirectBufId = 0;
    bool m_hasPendingMultiPlane = false;
    ShwcPresentLayers m_pendingMultiPlane{};
    QRect m_pendingDamageRect;
    KWin::FileDescriptor m_pendingRenderFence;

    bool m_directScanoutEnabled = true;
    bool m_multiPlaneEnabled = true;
    bool m_waitingForDirectBufRelease = false;
    std::chrono::nanoseconds m_directBufHoldStartNs{0};
    bool m_directBufHoldTimedOut = false;
    const char *m_lastMultiPlaneFallbackReason = "unknown";
    QTimer m_directHoldFallbackTimer;
    bool m_loggedDirectScanoutActive = false;
    uint32_t m_loggedMultiPlaneCount = 0;
    uint32_t m_loggedDirectRejectMask = 0;
    uint32_t m_loggedMultiPlaneRejectMask = 0;
    uint32_t m_nextDirectBufId = 0;
    uint64_t m_directUseSeq = 0;
    std::array<uint32_t, kMaxDirectPlanes> m_latchedPlaneBufIds{};
    uint32_t m_latchedPlaneCount = 0;
    std::unordered_map<uint32_t, std::unique_ptr<DirectBufEntry>> m_directById;
    std::unordered_map<KWin::GraphicsBuffer *, uint32_t> m_directIdByBuffer;

    std::shared_ptr<KWin::GLTexture> m_currentTexture;
};

class ShengHwcCursorLayer : public KWin::OutputLayer
{
public:
    ShengHwcCursorLayer(KWin::Output *output, ShengHwcEglBackend *backend);
    ~ShengHwcCursorLayer() override;

    QList<QSize> recommendedSizes() const override;
    std::optional<KWin::OutputLayerBeginFrameInfo> doBeginFrame() override;
    bool doEndFrame(const QRegion &renderedRegion, const QRegion &damagedRegion, KWin::OutputFrame *frame) override;
    KWin::DrmDevice *scanoutDevice() const override;
    QHash<uint32_t, QList<uint64_t>> supportedDrmFormats() const override;

    bool importCursorSwapchain(const ShwcCursorInit &init, const int slotFds[kMaxCursorSlots]);
    void resetCursorSwapchain();
    void releaseCursorSlot(uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd);
    bool updateCursor();

private:
    int pickFreeSlotIndex() const;
    void gpuWaitFenceFd(KWin::FileDescriptor &&fenceFd);

    ShengHwcEglBackend *const m_backend;
    bool m_hwCursorEnabled = true;
    bool m_active = false;
    QSize m_cursorSize{static_cast<int>(kCursorBufferSize), static_cast<int>(kCursorBufferSize)};
    uint32_t m_slotCount = 0;
    std::array<SwapchainSlot, kMaxCursorSlots> m_slots;
    int m_currentSlotIndex = -1;
    int m_lastPresentedSlot = -1;
    int m_pendingSlot = -1;
    bool m_hasPendingBuffer = false;
    KWin::FileDescriptor m_pendingRenderFence;
    bool m_lastSentVisible = false;
    QPoint m_lastSentPos;
};

class ShengHwcEglBackend : public KWin::AbstractEglBackend
{
    Q_OBJECT

public:
    explicit ShengHwcEglBackend(ShengHwcBackend *backend);
    ~ShengHwcEglBackend() override;

    void init() override;
    std::unique_ptr<KWin::SurfaceTexture> createSurfaceTextureWayland(KWin::SurfacePixmap *pixmap) override;
    std::pair<std::shared_ptr<KWin::GLTexture>, KWin::ColorDescription> textureForOutput(KWin::Output *output) const override;
    KWin::OutputLayer *primaryLayer(KWin::Output *output) override;
    KWin::OutputLayer *cursorLayer(KWin::Output *output) override;
    bool present(KWin::Output *output, const std::shared_ptr<KWin::OutputFrame> &frame) override;

    KWin::DrmDevice *drmDevice() const override;
    ShengHwcBackend *backend() const;

    bool importSwapchain(KWin::Output *output, const ShwcSwapchainInit &init, const int slotFds[kMaxSwapchainSlots]);
    void resetSwapchain(KWin::Output *output);
    void releaseSlot(KWin::Output *output, uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd);
    void onDirectBufAck(KWin::Output *output, uint32_t bufId, bool accepted);
    void releaseDirectBuf(KWin::Output *output, uint32_t bufId, KWin::FileDescriptor &&releaseFenceFd);
    void scheduleFullRepaint(KWin::Output *output);

    bool importCursorSwapchain(KWin::Output *output, const ShwcCursorInit &init, const int slotFds[kMaxCursorSlots]);
    void releaseCursorSlot(KWin::Output *output, uint32_t slotIndex, KWin::FileDescriptor &&releaseFenceFd);
    bool updateCursorLayer(KWin::Output *output);

private:
    struct OutputLayers {
        std::unique_ptr<ShengHwcEglLayer> primary;
        std::unique_ptr<ShengHwcCursorLayer> cursor;
    };

    bool initializeEgl();
    bool initRenderingContext();
    void addOutput(KWin::Output *output);
    void removeOutput(KWin::Output *output);

    ShengHwcBackend *const m_backend;
    std::map<KWin::Output *, OutputLayers> m_outputs;
};

} // namespace sheng_hwc
