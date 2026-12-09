#pragma once

#include "core/output.h"
#include "core/renderbackend.h"

#include <QTimer>

#include <chrono>
#include <cstdint>
#include <memory>

class QSocketNotifier;

namespace KWin
{

class OutputFrame;
class RenderLoop;
class SoftwareVsyncMonitor;

} // namespace KWin

namespace sheng_hwc
{

class ShengHwcBackend;
struct ShwcVsyncShm;

class ShengHwcOutput : public KWin::Output
{
    Q_OBJECT

public:
    ShengHwcOutput(ShengHwcBackend *backend, const QSize &pixelSize, qreal scale, int refreshMhz);
    ~ShengHwcOutput() override;

    KWin::RenderLoop *renderLoop() const override;
    void applyChanges(const KWin::OutputConfiguration &config) override;
    bool updateCursorLayer(std::optional<std::chrono::nanoseconds> allowedVrrDelay) override;
    bool setChannelFactors(const QVector3D &rgb) override;
    void resendNightLightState();

    void updateEnabled(bool enabled);
    void updateGeometryFromSwapchain(const QSize &pixelSize, int refreshMhz, qreal requestedScale = 0.0);

    bool isApplyingSwapchainConfig() const { return m_applyingSwapchainConfig; }
    bool isScaleGuardedAfterSwapchainResize() const;

    void attachExternalVsync(int shmFd, int eventFd, int refreshMhz);
    void detachExternalVsync();

    void present(const std::shared_ptr<KWin::OutputFrame> &frame, bool frameSubmitted = true, uint64_t slotBusySkips = 0);
    void discardPendingFrame() { m_frame.reset(); }

    void notifyUserActivity();
    void notifyMediaActivity();
    void setPipeWireAudioActive(bool active);

    bool isInhibitedByVisibility() const;
    bool queryDisplayVisible() const;

private:
    enum class IdlePaceTier {
        None,
        Mid30,
        Deep20,
    };
    struct PipeWireAudioMonitor;

    void onSoftwareVblank(std::chrono::nanoseconds timestamp);
    void onExternalVsyncReadable();
    void onWatchdogTimeout();
    void onVisibilityPollTimeout();

    void completePendingFrame(std::chrono::nanoseconds timestamp);
    void setVisibilityInhibited(bool inhibited);
    void syncRenderLoopRefreshFromShm(uint64_t shmPeriodNs);
    void probeVidcVideoDecodeActive(std::chrono::nanoseconds now);
    void applyEffectiveRefreshRate(std::chrono::nanoseconds now, bool wakeRenderLoopTimer, const char *wakeReason);
    QList<std::shared_ptr<KWin::OutputMode>> buildAdaptiveModes(const QSize &pixelSize, int peakRefreshMhz);
    std::chrono::nanoseconds nextMonotonicTimestamp(uint64_t hintNs = 0);

    ShengHwcBackend *const m_backend;
    std::unique_ptr<KWin::RenderLoop> m_renderLoop;
    std::unique_ptr<KWin::SoftwareVsyncMonitor> m_vsyncMonitor;
    std::shared_ptr<KWin::OutputMode> m_peakMode;
    std::shared_ptr<KWin::OutputMode> m_adaptiveLowMode;
    int m_nominalRefreshMhz = 144000;
    int m_baseRefreshMhz = 144000;

    bool m_idlePacingEnabled = true;
    IdlePaceTier m_idlePaceTier = IdlePaceTier::None;
    std::chrono::nanoseconds m_lastInputActivityNs{0};
    std::chrono::nanoseconds m_lastMediaActivityNs{0};
    bool m_pipewireAudioActive = false;
    std::chrono::nanoseconds m_lastVidcProbeNs{0};
    uint64_t m_lastVidcIrqCount = 0;
    bool m_haveVidcIrqBaseline = false;
    std::unique_ptr<PipeWireAudioMonitor> m_pwAudioMonitor;

    std::shared_ptr<KWin::OutputFrame> m_frame;
    std::chrono::nanoseconds m_lastPresentedNs{0};
    std::chrono::nanoseconds m_lastExternalVsyncTimeNs{0};
    uint64_t m_staleShmTimeNs = 0;
    bool m_softwareFallbackActive = false;

    int m_vsyncShmFd = -1;
    int m_vsyncEventFd = -1;
    void *m_shmMap = nullptr;
    size_t m_shmMapSize = 0;
    const ShwcVsyncShm *m_shm = nullptr;
    std::unique_ptr<QSocketNotifier> m_vsyncNotifier;

    bool m_inhibitedByVisibility = false;
    qreal m_builtInScale = 2.0;
    bool m_applyingSwapchainConfig = false;
    std::chrono::nanoseconds m_swapchainScaleGuardUntilNs{0};
    QTimer m_frameWatchdogTimer;
    std::chrono::nanoseconds m_pendingFrameDeadlineNs{0};
    QTimer m_visibilityPollTimer;

    bool m_perfLogEnabled = false;
    std::chrono::nanoseconds m_perfWindowStartNs{0};
    std::chrono::nanoseconds m_perfLastPresentStartNs{0};
    std::chrono::nanoseconds m_perfLastVblankNs{0};
    uint64_t m_perfFrames = 0;
    uint64_t m_perfSlotSkips = 0;
    uint64_t m_perfWatchdogFallbacks = 0;
    uint64_t m_perfPresentToVblankSumUs = 0;
    uint64_t m_perfPresentToVblankMaxUs = 0;
    uint64_t m_perfIntervalSumUs = 0;
    uint64_t m_perfIntervalMaxUs = 0;

    bool m_hwNightLightEnabled = true;
    bool m_nightLightActive = false;
    uint32_t m_nightLightTemp = 6500;
    float m_nightLightR = 1.0f;
    float m_nightLightG = 1.0f;
    float m_nightLightB = 1.0f;
};

} // namespace sheng_hwc
