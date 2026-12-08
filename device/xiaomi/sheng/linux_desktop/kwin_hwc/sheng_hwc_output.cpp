#include "sheng_hwc_output.h"

#include "sheng_hwc_backend.h"
#include "sheng_hwc_egl_backend.h"
#include "sheng_hwc_protocol.h"

#include "colors/colordevice.h"
#include "colors/colormanager.h"
#include "core/outputconfiguration.h"
#include "core/renderbackend.h"
#include "core/renderloop.h"
#include "cursor.h"
#include "main.h"
#include "utils/softwarevsyncmonitor.h"
#include "workspace.h"

#include <QMetaObject>
#include <QSocketNotifier>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sheng_hwc {

namespace {

std::chrono::nanoseconds steadyNowNs()
{
    return std::chrono::steady_clock::now().time_since_epoch();
}

int watchdogIntervalMs(int refreshMhz)
{
    return std::clamp(2'000'000 / std::max(1, refreshMhz) + 6, 16, 60);
}

bool isBuiltInPanelSize(const QSize &pixelSize)
{
    return (pixelSize.width() == 3048 && pixelSize.height() == 2032)
        || (pixelSize.width() == 2032 && pixelSize.height() == 3048);
}

QSize computePhysicalSizeMm(const QSize &pixelSize, qreal scale)
{
    if (pixelSize.width() == 3048 && pixelSize.height() == 2032) {
        return QSize(258, 172);
    }
    if (pixelSize.width() == 2032 && pixelSize.height() == 3048) {
        return QSize(172, 258);
    }
    const double effScale = std::clamp<double>(scale > 0.0 ? scale : 1.0, 0.5, 4.0);
    const double dpi = 96.0 * effScale;
    const int wMm = std::max(50, static_cast<int>(std::lround(pixelSize.width() * 25.4 / dpi)));
    const int hMm = std::max(50, static_cast<int>(std::lround(pixelSize.height() * 25.4 / dpi)));
    return QSize(wMm, hMm);
}

qreal defaultScaleForSize(const QSize &pixelSize, qreal builtInScale)
{
    if (isBuiltInPanelSize(pixelSize)) {
        return std::clamp<qreal>(builtInScale > 0.0 ? builtInScale : 2.0, 0.5, 4.0);
    }
    const int maxDim = std::max(pixelSize.width(), pixelSize.height());
    if (maxDim <= 1920) {
        return 1.0;
    }
    if (maxDim <= 2880) {
        return 1.25;
    }
    return 1.5;
}

} // namespace

ShengHwcOutput::ShengHwcOutput(ShengHwcBackend *backend, const QSize &pixelSize, qreal scale, int refreshMhz)
    : KWin::Output(backend)
    , m_backend(backend)
    , m_renderLoop(std::make_unique<KWin::RenderLoop>(this))
    , m_vsyncMonitor(KWin::SoftwareVsyncMonitor::create())
{
    connect(m_vsyncMonitor.get(), &KWin::VsyncMonitor::vblankOccurred, this, &ShengHwcOutput::onSoftwareVblank);

    const qreal initialScale = (std::isfinite(scale) && scale >= 0.5 && scale <= 4.0) ? scale : 2.0;
    if (isBuiltInPanelSize(pixelSize)) {
        m_builtInScale = initialScale;
    }

    Information info{};
    info.name = QStringLiteral("SHENG-0");
    info.manufacturer = QStringLiteral("Xiaomi");
    info.model = QStringLiteral("Sheng-Panel");
    info.serialNumber = QStringLiteral("SHENG-HWC-0");
    // Virtual 3:2 physical size (~300 PPI on 3048x2032) so KWin chooseScale() (targetDpi=150) picks exact 2.0.
    info.physicalSize = computePhysicalSizeMm(pixelSize, initialScale);
    info.panelOrientation = KWin::OutputTransform::Kind::Normal;
    info.internal = true;
    setInformation(info);

    const int effectiveRefresh = refreshMhz > 0 ? refreshMhz : 144000;
    const auto modeList = buildAdaptiveModes(pixelSize, effectiveRefresh);

    m_renderLoop->setRefreshRate(effectiveRefresh);
    m_renderLoop->setPresentationSafetyMargin(
        effectiveRefresh <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500));
    m_vsyncMonitor->setRefreshRate(effectiveRefresh);

    State initialState{};
    initialState.position = QPoint(0, 0);
    initialState.scale = initialScale;
    initialState.modes = modeList;
    initialState.currentMode = m_peakMode;
    initialState.brightnessSetting = 1.0;
    initialState.currentBrightness = 1.0;
    initialState.allowSdrSoftwareBrightness = false;
    initialState.dimming = 1.0;
    setState(initialState);

    m_frameWatchdogTimer.setSingleShot(true);
    m_frameWatchdogTimer.setTimerType(Qt::CoarseTimer);
    m_frameWatchdogTimer.setInterval(watchdogIntervalMs(effectiveRefresh));
    connect(&m_frameWatchdogTimer, &QTimer::timeout, this, &ShengHwcOutput::onWatchdogTimeout);

    m_visibilityPollTimer.setSingleShot(false);
    m_visibilityPollTimer.setInterval(500);
    connect(&m_visibilityPollTimer, &QTimer::timeout, this, &ShengHwcOutput::onVisibilityPollTimeout);

    m_perfLogEnabled = qEnvironmentVariableIntValue("SHENG_HWC_PERF_LOG") != 0;
    m_hwNightLightEnabled = qEnvironmentVariableIntValue("SHENG_HW_NIGHTLIGHT") == 1
        && qEnvironmentVariableIntValue("SHENG_SW_NIGHTLIGHT") != 1;
}

ShengHwcOutput::~ShengHwcOutput()
{
    detachExternalVsync();
}

KWin::RenderLoop *ShengHwcOutput::renderLoop() const
{
    return m_renderLoop.get();
}

bool ShengHwcOutput::updateCursorLayer(std::optional<std::chrono::nanoseconds> allowedVrrDelay)
{
    (void)allowedVrrDelay;
    if (!m_backend) {
        return false;
    }
    if (auto *egl = m_backend->eglBackend()) {
        return egl->updateCursorLayer(this);
    }
    return false;
}

bool ShengHwcOutput::setChannelFactors(const QVector3D &rgb)
{
    if (!m_hwNightLightEnabled) {
        return false;
    }

    auto linearToGamma22 = [](float c) -> float {
        const float clamped = std::clamp(c, 0.0f, 1.0f);
        if (clamped <= 0.0f) {
            return 0.0f;
        }
        if (clamped >= 1.0f) {
            return 1.0f;
        }
        return std::pow(clamped, 1.0f / 2.2f);
    };

    float r = linearToGamma22(rgb.x());
    float g = linearToGamma22(rgb.y());
    float b = linearToGamma22(rgb.z());

    uint32_t temp = 6500u;
    if (auto *app = KWin::kwinApp()) {
        if (auto *cm = app->colorManager()) {
            if (auto *dev = cm->findDevice(this)) {
                temp = std::clamp<uint32_t>(dev->temperature(), 1000u, 6500u);
            }
        }
    }

    const bool nonIdentity = (r < 0.9995f || g < 0.9995f || b < 0.9995f);
    bool active = nonIdentity && temp < 6500u;
    if (nonIdentity && temp >= 6500u) {
        // ColorDevice may invoke setChannelFactors before temperature query matches; keep active.
        active = true;
        temp = 3000u;
    }
    if (!active) {
        temp = 6500u;
        r = 1.0f;
        g = 1.0f;
        b = 1.0f;
    }

    const bool changed = (active != m_nightLightActive)
        || (temp != m_nightLightTemp)
        || (std::abs(r - m_nightLightR) > 1e-4f)
        || (std::abs(g - m_nightLightG) > 1e-4f)
        || (std::abs(b - m_nightLightB) > 1e-4f);

    m_nightLightActive = active;
    m_nightLightTemp = temp;
    m_nightLightR = r;
    m_nightLightG = g;
    m_nightLightB = b;

    if (changed && m_backend) {
        m_backend->sendSetNightLight(active, temp, r, g, b);
    }
    return true;
}

void ShengHwcOutput::resendNightLightState()
{
    if (!m_hwNightLightEnabled || !m_backend) {
        return;
    }
    m_backend->sendSetNightLight(m_nightLightActive, m_nightLightTemp,
                                 m_nightLightR, m_nightLightG, m_nightLightB);
}

void ShengHwcOutput::updateEnabled(bool enabled)
{
    State next = m_state;
    next.enabled = enabled;
    setState(next);
}

bool ShengHwcOutput::isScaleGuardedAfterSwapchainResize() const
{
    return !m_applyingSwapchainConfig && steadyNowNs() < m_swapchainScaleGuardUntilNs;
}

QList<std::shared_ptr<KWin::OutputMode>> ShengHwcOutput::buildAdaptiveModes(const QSize &pixelSize, int peakRefreshMhz)
{
    m_nominalRefreshMhz = peakRefreshMhz > 0 ? peakRefreshMhz : 144000;
    m_peakMode = std::make_shared<KWin::OutputMode>(pixelSize, m_nominalRefreshMhz, KWin::OutputMode::Flag::Preferred);
    QList<std::shared_ptr<KWin::OutputMode>> modes{m_peakMode};
    if (m_nominalRefreshMhz > 65000) {
        m_adaptiveLowMode = std::make_shared<KWin::OutputMode>(pixelSize, 60000);
        modes.append(m_adaptiveLowMode);
    } else {
        m_adaptiveLowMode.reset();
    }
    return modes;
}

void ShengHwcOutput::updateGeometryFromSwapchain(const QSize &pixelSize, int refreshMhz, qreal requestedScale)
{
    const int effectiveRefresh = refreshMhz > 0 ? refreshMhz : m_nominalRefreshMhz;
    const qreal effectiveScale = (std::isfinite(requestedScale) && requestedScale >= 0.5 && requestedScale <= 4.0)
        ? std::clamp<qreal>(requestedScale, 0.5, 4.0)
        : defaultScaleForSize(pixelSize, m_builtInScale);

    const QSize targetPhysMm = computePhysicalSizeMm(pixelSize, effectiveScale);
    if (m_information.physicalSize != targetPhysMm) {
        Information info = m_information;
        info.physicalSize = targetPhysMm;
        setInformation(info);
    }

    m_frameWatchdogTimer.setInterval(watchdogIntervalMs(effectiveRefresh));

    const bool sizeChanged = (pixelSize != modeSize());
    const bool refreshChanged = (effectiveRefresh != m_nominalRefreshMhz);
    const bool scaleChanged = (std::abs(effectiveScale - scale()) >= 1e-4);
    if (!sizeChanged && !refreshChanged && !scaleChanged) {
        return;
    }

    const auto modeList = buildAdaptiveModes(pixelSize, effectiveRefresh);

    if (auto *ws = KWin::workspace()) {
        KWin::OutputConfiguration cfg;
        auto props = cfg.changeSet(this);
        props->enabled = true;
        props->pos = QPoint(0, 0);
        props->mode = m_peakMode;
        props->desiredModeSize = pixelSize;
        props->desiredModeRefreshRate = effectiveRefresh;
        props->scale = effectiveScale;
        props->transform = KWin::OutputTransform::Kind::Normal;
        props->manualTransform = KWin::OutputTransform::Kind::Normal;

        m_applyingSwapchainConfig = true;
        const bool ok = ws->applyOutputConfiguration(cfg);
        m_applyingSwapchainConfig = false;
        if (ok) {
            if (sizeChanged || scaleChanged) {
                m_swapchainScaleGuardUntilNs = steadyNowNs() + std::chrono::milliseconds(1500);
            }
            qInfo("ShengHwcOutput: applied swapchain geometry %dx%d@%dmHz scale=%.3f (logical %.0fx%.0f)",
                  modeSize().width(), modeSize().height(), refreshRate(), scale(),
                  geometryF().width(), geometryF().height());
            return;
        }
        qWarning("ShengHwcOutput: workspace()->applyOutputConfiguration failed; falling back to direct setState");
    }

    State next = m_state;
    next.modes = modeList;
    next.currentMode = m_peakMode;
    next.scale = effectiveScale;

    m_renderLoop->setRefreshRate(effectiveRefresh);
    m_renderLoop->setPresentationSafetyMargin(
        effectiveRefresh <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500));
    m_vsyncMonitor->setRefreshRate(effectiveRefresh);
    m_frameWatchdogTimer.setInterval(watchdogIntervalMs(effectiveRefresh));
    setState(next);
    Q_EMIT changed();
    qInfo("ShengHwcOutput: updated swapchain geometry (direct) %dx%d@%dmHz scale=%.3f",
          modeSize().width(), modeSize().height(), refreshRate(), scale());
}

void ShengHwcOutput::applyChanges(const KWin::OutputConfiguration &config)
{
    auto props = config.constChangeSet(this);
    if (!props) {
        return;
    }

    Q_EMIT aboutToChange(props.get());

    const qreal oldScale = m_state.scale;
    const KWin::OutputTransform oldTransform = m_state.transform;
    const std::shared_ptr<KWin::OutputMode> oldMode = m_state.currentMode;

    State next = m_state;
    next.enabled = props->enabled.value_or(m_state.enabled);
    next.transform = props->transform.value_or(m_state.transform);
    next.manualTransform = props->manualTransform.value_or(m_state.manualTransform);
    next.position = props->pos.value_or(m_state.position);
    if (props->scale.has_value() && std::isfinite(*props->scale)) {
        next.scale = std::clamp<qreal>(*props->scale, 0.5, 4.0);
    }
    next.desiredModeSize = props->desiredModeSize.value_or(m_state.desiredModeSize);
    next.desiredModeRefreshRate = props->desiredModeRefreshRate.value_or(m_state.desiredModeRefreshRate);
    next.currentMode = props->mode.value_or(m_state.currentMode).lock();
    if (m_applyingSwapchainConfig && m_peakMode) {
        next.modes = m_adaptiveLowMode
            ? QList<std::shared_ptr<KWin::OutputMode>>{m_peakMode, m_adaptiveLowMode}
            : QList<std::shared_ptr<KWin::OutputMode>>{m_peakMode};
        next.currentMode = m_peakMode;
    } else if (!m_applyingSwapchainConfig && m_peakMode) {
        next.currentMode = m_peakMode;
    } else if (!next.currentMode && !next.modes.isEmpty()) {
        next.currentMode = next.modes.front();
    } else if (!m_applyingSwapchainConfig && next.currentMode && !next.modes.isEmpty()
               && !next.modes.contains(next.currentMode)) {
        next.currentMode = next.modes.front();
    }
    next.brightnessSetting = 1.0;
    next.currentBrightness = 1.0;
    next.allowSdrSoftwareBrightness = false;
    next.dimming = 1.0;

    if (!m_applyingSwapchainConfig && next.currentMode && isBuiltInPanelSize(next.currentMode->size())) {
        m_builtInScale = next.scale;
    }

    const bool needsFullRepaint = (next.scale != oldScale)
        || (next.transform != oldTransform)
        || (next.currentMode != oldMode);

    setState(next);
    if (next.currentMode) {
        m_renderLoop->setRefreshRate(next.currentMode->refreshRate());
        m_vsyncMonitor->setRefreshRate(next.currentMode->refreshRate());
        m_frameWatchdogTimer.setInterval(watchdogIntervalMs(next.currentMode->refreshRate()));
    }

    Q_EMIT changed();

    if (needsFullRepaint) {
        if (m_backend) {
            if (auto *egl = m_backend->eglBackend()) {
                egl->scheduleFullRepaint(this);
            }
        }
        m_renderLoop->scheduleRepaint();
    }
}

void ShengHwcOutput::attachExternalVsync(int shmFd, int eventFd, int refreshMhz)
{
    detachExternalVsync();

    if (shmFd < 0 || eventFd < 0) {
        if (shmFd >= 0) {
            ::close(shmFd);
        }
        if (eventFd >= 0) {
            ::close(eventFd);
        }
        return;
    }

    struct stat st{};
    size_t shmSize = 0;
    if (::fstat(shmFd, &st) == 0) {
        if (st.st_size > 0) {
            shmSize = static_cast<size_t>(st.st_size);
        } else if (S_ISCHR(st.st_mode)) {
            constexpr unsigned long kAshmemGetSize = _IO(0x77, 4);
            const int ashmemSize = ::ioctl(shmFd, kAshmemGetSize, 0);
            if (ashmemSize > 0) {
                shmSize = static_cast<size_t>(ashmemSize);
            }
        }
    }
    if (shmSize < sizeof(ShwcVsyncShm)) {
        qWarning("ShengHwcOutput: invalid vsync_shm_fd size (%zu, st_size=%ld)",
                 shmSize, static_cast<long>(st.st_size));
        ::close(shmFd);
        ::close(eventFd);
        return;
    }

    void *mapped = ::mmap(nullptr, shmSize, PROT_READ, MAP_SHARED, shmFd, 0);
    if (mapped == MAP_FAILED) {
        qWarning("ShengHwcOutput: mmap vsync_shm_fd failed: %s", std::strerror(errno));
        ::close(shmFd);
        ::close(eventFd);
        return;
    }

    const int flags = ::fcntl(eventFd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(eventFd, F_SETFL, flags | O_NONBLOCK);
    }

    m_vsyncShmFd = shmFd;
    m_vsyncEventFd = eventFd;
    m_shmMap = mapped;
    m_shmMapSize = shmSize;
    m_shm = static_cast<const ShwcVsyncShm *>(mapped);

    m_lastExternalVsyncTimeNs = std::chrono::nanoseconds::zero();
    m_staleShmTimeNs = 0;
    m_softwareFallbackActive = false;

    m_vsyncNotifier = std::make_unique<QSocketNotifier>(m_vsyncEventFd, QSocketNotifier::Read, this);
    connect(m_vsyncNotifier.get(), &QSocketNotifier::activated, this, &ShengHwcOutput::onExternalVsyncReadable);

    if (refreshMhz > 0) {
        m_renderLoop->setRefreshRate(refreshMhz);
        m_vsyncMonitor->setRefreshRate(refreshMhz);
        m_frameWatchdogTimer.setInterval(watchdogIntervalMs(refreshMhz));
    }

    const bool visible = queryDisplayVisible();
    setVisibilityInhibited(!visible);
    if (visible) {
        if (auto *egl = m_backend->eglBackend()) {
            egl->scheduleFullRepaint(this);
        }
        m_renderLoop->scheduleRepaint();
    }
}

void ShengHwcOutput::detachExternalVsync()
{
    m_frameWatchdogTimer.stop();
    m_visibilityPollTimer.stop();
    m_lastExternalVsyncTimeNs = std::chrono::nanoseconds::zero();
    m_staleShmTimeNs = 0;
    m_softwareFallbackActive = false;

    if (m_vsyncNotifier) {
        m_vsyncNotifier->setEnabled(false);
        m_vsyncNotifier.reset();
    }
    if (m_shmMap) {
        ::munmap(m_shmMap, m_shmMapSize);
        m_shmMap = nullptr;
        m_shmMapSize = 0;
        m_shm = nullptr;
    }
    if (m_vsyncShmFd >= 0) {
        ::close(m_vsyncShmFd);
        m_vsyncShmFd = -1;
    }
    if (m_vsyncEventFd >= 0) {
        ::close(m_vsyncEventFd);
        m_vsyncEventFd = -1;
    }

    setVisibilityInhibited(true);
    completePendingFrame(nextMonotonicTimestamp());
}

bool ShengHwcOutput::isInhibitedByVisibility() const
{
    return m_inhibitedByVisibility;
}

bool ShengHwcOutput::queryDisplayVisible() const
{
    if (!m_shm) {
        return false;
    }
    return m_shm->display_visible.load(std::memory_order_acquire) != 0;
}

void ShengHwcOutput::setVisibilityInhibited(bool inhibited)
{
    if (inhibited == m_inhibitedByVisibility) {
        return;
    }
    m_inhibitedByVisibility = inhibited;
    if (inhibited) {
        m_renderLoop->inhibit();
        completePendingFrame(nextMonotonicTimestamp());
        if (m_shm) {
            m_visibilityPollTimer.start();
        }
    } else {
        m_visibilityPollTimer.stop();
        m_renderLoop->uninhibit();
        if (auto *egl = m_backend->eglBackend()) {
            egl->scheduleFullRepaint(this);
        }
        m_renderLoop->scheduleRepaint();
        // Promote hardware cursor now that SurfaceFlinger has an active visible surface.
        QMetaObject::invokeMethod(this, []() {
            if (auto *cursors = KWin::Cursors::self()) {
                Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
            }
        }, Qt::QueuedConnection);
    }
}

std::chrono::nanoseconds ShengHwcOutput::nextMonotonicTimestamp(uint64_t hintNs)
{
    const auto now = steadyNowNs();
    std::chrono::nanoseconds ts = now;
    if (hintNs > 0) {
        const auto hint = std::chrono::nanoseconds(static_cast<int64_t>(hintNs));
        const auto diff = hint > now ? (hint - now) : (now - hint);
        if (diff < std::chrono::seconds(1)) {
            ts = hint;
        }
    }
    if (ts <= m_lastPresentedNs) {
        ts = m_lastPresentedNs + std::chrono::nanoseconds(1);
    }
    return ts;
}

void ShengHwcOutput::completePendingFrame(std::chrono::nanoseconds timestamp)
{
    // Clear deadline instead of calling m_frameWatchdogTimer.stop() on every frame
    // (eliminates 288 timerfd_settime/s syscalls at 144Hz; timer naturally idles out).
    m_pendingFrameDeadlineNs = std::chrono::nanoseconds::zero();
    if (m_frame) {
        if (m_perfLogEnabled) {
            const auto now = steadyNowNs();
            if (m_perfWindowStartNs.count() == 0) {
                m_perfWindowStartNs = now;
            }
            if (m_perfLastPresentStartNs.count() > 0 && now >= m_perfLastPresentStartNs) {
                const uint64_t waitUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(now - m_perfLastPresentStartNs).count());
                m_perfPresentToVblankSumUs += waitUs;
                m_perfPresentToVblankMaxUs = std::max(m_perfPresentToVblankMaxUs, waitUs);
            }
            if (m_perfLastVblankNs.count() > 0 && timestamp > m_perfLastVblankNs) {
                const uint64_t dtUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(timestamp - m_perfLastVblankNs).count());
                if (dtUs < 500'000ULL) {
                    m_perfIntervalSumUs += dtUs;
                    m_perfIntervalMaxUs = std::max(m_perfIntervalMaxUs, dtUs);
                }
            }
            m_perfLastVblankNs = timestamp;
            m_perfFrames++;

            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_perfWindowStartNs).count();
            if (elapsedMs >= 3000 && m_perfFrames > 0) {
                const double fps = (static_cast<double>(m_perfFrames) * 1000.0) / static_cast<double>(elapsedMs);
                const double avgWaitMs = (static_cast<double>(m_perfPresentToVblankSumUs) / static_cast<double>(m_perfFrames)) / 1000.0;
                const double maxWaitMs = static_cast<double>(m_perfPresentToVblankMaxUs) / 1000.0;
                const double avgDtMs = (static_cast<double>(m_perfIntervalSumUs) / static_cast<double>(m_perfFrames)) / 1000.0;
                const double maxDtMs = static_cast<double>(m_perfIntervalMaxUs) / 1000.0;
                qInfo("ShengHwcPerf: frames=%llu fps=%.1f dt_avg=%.2fms dt_max=%.2fms wait_avg=%.2fms wait_max=%.2fms slot_skips=%llu watchdogs=%llu",
                      static_cast<unsigned long long>(m_perfFrames), fps, avgDtMs, maxDtMs,
                      avgWaitMs, maxWaitMs,
                      static_cast<unsigned long long>(m_perfSlotSkips),
                      static_cast<unsigned long long>(m_perfWatchdogFallbacks));
                m_perfWindowStartNs = now;
                m_perfFrames = 0;
                m_perfSlotSkips = 0;
                m_perfWatchdogFallbacks = 0;
                m_perfPresentToVblankSumUs = 0;
                m_perfPresentToVblankMaxUs = 0;
                m_perfIntervalSumUs = 0;
                m_perfIntervalMaxUs = 0;
            }
        }
        m_lastPresentedNs = timestamp;
        auto frame = std::move(m_frame);
        frame->presented(timestamp, KWin::PresentationMode::VSync);
    }
}

void ShengHwcOutput::syncRenderLoopRefreshFromShm(uint64_t shmPeriodNs)
{
    if (shmPeriodNs < 4'000'000ULL || shmPeriodNs > 50'000'000ULL) {
        return;
    }
    const int liveMhz = std::clamp<int>(
        static_cast<int>(std::llround(1'000'000'000'000.0 / static_cast<double>(shmPeriodNs))),
        24000,
        240000);
    if (std::abs(liveMhz - m_renderLoop->refreshRate()) >= 2000) {
        m_renderLoop->setRefreshRate(liveMhz);
        m_renderLoop->setPresentationSafetyMargin(
            liveMhz <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500));
        m_vsyncMonitor->setRefreshRate(liveMhz);
        m_frameWatchdogTimer.setInterval(watchdogIntervalMs(liveMhz));
    }
    // Keep Output::refreshRate() (and therefore wp_presentation_feedback's refresh duration)
    // synchronized with live adaptive pacing WITHOUT emitting currentModeChanged/KScreen churn
    // so Chrome's Viz BeginFrameSource and VideoRendererAlgorithm see the exact 16.67ms
    // window at 60Hz instead of dropping 60fps video frames against a stale 6.94ms interval.
    const auto targetMode = (liveMhz <= 65000 && m_adaptiveLowMode) ? m_adaptiveLowMode : m_peakMode;
    if (targetMode && m_state.currentMode != targetMode) {
        m_state.currentMode = targetMode;
    }
}

void ShengHwcOutput::present(const std::shared_ptr<KWin::OutputFrame> &frame, bool frameSubmitted, uint64_t slotBusySkips)
{
    if (m_frame) {
        completePendingFrame(nextMonotonicTimestamp());
    }

    if (m_perfLogEnabled) {
        m_perfLastPresentStartNs = steadyNowNs();
        m_perfSlotSkips += slotBusySkips;
    }

    m_frame = frame;
    Q_EMIT outputChange(frame->damage());

    if (!queryDisplayVisible()) {
        setVisibilityInhibited(true);
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }

    if (m_vsyncNotifier) {
        const auto now = steadyNowNs();
        const uint64_t shmTimeNs = m_shm ? m_shm->frame_time_ns.load(std::memory_order_acquire) : 0;
        const uint64_t shmPeriodNs = m_shm ? m_shm->period_ns.load(std::memory_order_acquire) : 0;
        syncRenderLoopRefreshFromShm(shmPeriodNs);
        // Use live Choreographer / external software-paced VSync period when valid (handles
        // 144Hz <-> 60Hz and external 120Hz <-> 60Hz adaptive switching cleanly).
        const int64_t fallbackPeriodNs = 1'000'000'000'000LL / std::max<int64_t>(1, m_renderLoop->refreshRate());
        const auto framePeriodNs = std::chrono::nanoseconds(
            (shmPeriodNs >= 4'000'000ULL && shmPeriodNs <= 50'000'000ULL)
                ? static_cast<int64_t>(shmPeriodNs)
                : fallbackPeriodNs);
        const auto maxStale = framePeriodNs * 3;
        const bool haveRecentExternal =
            m_lastExternalVsyncTimeNs.count() > 0 && (now - m_lastExternalVsyncTimeNs) <= maxStale;
        const bool haveRecentShm =
            shmTimeNs > 0
            && shmTimeNs != m_staleShmTimeNs
            && now >= std::chrono::nanoseconds(static_cast<int64_t>(shmTimeNs))
            && (now - std::chrono::nanoseconds(static_cast<int64_t>(shmTimeNs))) <= maxStale;

        if (haveRecentExternal || haveRecentShm) {
            m_softwareFallbackActive = false;
            const int liveWatchdogMs = std::clamp<int>(
                static_cast<int>((framePeriodNs.count() * 3) / 1'000'000LL) + 8,
                24,
                75);
            m_pendingFrameDeadlineNs = now + std::chrono::milliseconds(liveWatchdogMs);
            if (!m_frameWatchdogTimer.isActive()) {
                m_frameWatchdogTimer.start(liveWatchdogMs);
            }
            return;
        }

        // Only ping wake.sock when waking from idle (>3 VSyncs since last external VSync)
        // so steady-state frames lock strictly to Android Choreographer / external timerfd VSync.
        if (frameSubmitted) {
            m_backend->pingWakeSocket('W');
        }
        m_softwareFallbackActive = true;
        m_vsyncMonitor->arm();
        return;
    }

    m_softwareFallbackActive = false;
    m_vsyncMonitor->arm();
}

void ShengHwcOutput::onSoftwareVblank(std::chrono::nanoseconds timestamp)
{
    if (m_vsyncNotifier && !m_softwareFallbackActive) {
        return;
    }
    m_softwareFallbackActive = false;
    completePendingFrame(nextMonotonicTimestamp(static_cast<uint64_t>(std::max<int64_t>(0, timestamp.count()))));
}

void ShengHwcOutput::onExternalVsyncReadable()
{
    uint64_t counter = 0;
    while (true) {
        const ssize_t n = ::read(m_vsyncEventFd, &counter, sizeof(counter));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
    }

    if (!m_shm) {
        return;
    }

    const bool visible = queryDisplayVisible();
    if (!visible) {
        setVisibilityInhibited(true);
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }

    m_lastExternalVsyncTimeNs = steadyNowNs();
    m_softwareFallbackActive = false;
    m_staleShmTimeNs = 0;

    if (m_inhibitedByVisibility) {
        setVisibilityInhibited(false);
    }

    const uint64_t shmPeriodNs = m_shm->period_ns.load(std::memory_order_acquire);
    syncRenderLoopRefreshFromShm(shmPeriodNs);

    const uint64_t shmTimeNs = m_shm->frame_time_ns.load(std::memory_order_acquire);
    completePendingFrame(nextMonotonicTimestamp(shmTimeNs));
}

void ShengHwcOutput::onWatchdogTimeout()
{
    if (!m_frame || m_pendingFrameDeadlineNs.count() == 0) {
        // Coalesced watchdog expired after frame already presented; stay disarmed at idle.
        return;
    }
    const auto now = steadyNowNs();
    if (now < m_pendingFrameDeadlineNs) {
        const int remMs = std::max<int>(
            8,
            static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(m_pendingFrameDeadlineNs - now).count()) + 1);
        m_frameWatchdogTimer.start(remMs);
        return;
    }
    if (m_perfLogEnabled) {
        m_perfWatchdogFallbacks++;
    }
    m_lastExternalVsyncTimeNs = std::chrono::nanoseconds::zero();
    m_softwareFallbackActive = false;
    m_staleShmTimeNs = m_shm ? m_shm->frame_time_ns.load(std::memory_order_acquire) : 0;

    if (!m_shm) {
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }
    if (!queryDisplayVisible()) {
        setVisibilityInhibited(true);
        completePendingFrame(nextMonotonicTimestamp());
        return;
    }
    completePendingFrame(nextMonotonicTimestamp());
}

void ShengHwcOutput::onVisibilityPollTimeout()
{
    if (!m_shm) {
        m_visibilityPollTimer.stop();
        return;
    }
    if (queryDisplayVisible()) {
        setVisibilityInhibited(false);
    }
}

} // namespace sheng_hwc
