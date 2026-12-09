#ifdef SHENG_HAVE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/utils/dict.h>
#endif

#include "sheng_hwc_output.h"

#include "sheng_hwc_backend.h"
#include "sheng_hwc_egl_backend.h"
#include "sheng_hwc_protocol.h"

#include "colors/colordevice.h"
#include "colors/colormanager.h"
#include "core/outputconfiguration.h"
#include "core/renderbackend.h"
#include "core/renderloop.h"
#include "core/renderloop_p.h"
#include "cursor.h"
#include "effect/effecthandler.h"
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
#include <unordered_map>

namespace sheng_hwc {

namespace {

constexpr std::chrono::nanoseconds kVidcProbeLeadNs = std::chrono::milliseconds(1500);
constexpr std::chrono::nanoseconds kVidcProbeIntervalNs = std::chrono::milliseconds(400);
constexpr std::chrono::nanoseconds kMediaHoldNs = std::chrono::milliseconds(1500);
constexpr std::chrono::nanoseconds kIdleMidThresholdNs = std::chrono::milliseconds(2000);
constexpr std::chrono::nanoseconds kIdleDeepThresholdNs = std::chrono::milliseconds(4000);
constexpr int kIdleMidRefreshMhz = 30000;
constexpr int kIdleDeepRefreshMhz = 20000;

std::chrono::nanoseconds steadyNowNs()
{
    return std::chrono::steady_clock::now().time_since_epoch();
}

int watchdogIntervalMs(int refreshMhz)
{
    return std::clamp(2'000'000 / std::max(1, refreshMhz) + 12, 20, 130);
}

bool readVidcIrqTotal(uint64_t &outTotal)
{
    const int fd = ::open("/proc/interrupts", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char buf[4096];
    char line[512];
    size_t lineLen = 0;
    bool found = false;

    auto checkLine = [&](const char *s, size_t len) -> bool {
        if (len < 8 || !std::strstr(s, "msm-vidc")) {
            return false;
        }
        const char *colon = std::strchr(s, ':');
        if (!colon) {
            return false;
        }
        const char *p = colon + 1;
        uint64_t sum = 0;
        bool anyNum = false;
        while (*p) {
            while (*p == ' ' || *p == '\t') {
                ++p;
            }
            if (*p < '0' || *p > '9') {
                break;
            }
            uint64_t val = 0;
            while (*p >= '0' && *p <= '9') {
                val = val * 10u + static_cast<uint64_t>(*p - '0');
                ++p;
            }
            sum += val;
            anyNum = true;
        }
        if (anyNum) {
            outTotal = sum;
            return true;
        }
        return false;
    };

    while (!found) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\n') {
                line[lineLen] = '\0';
                if (checkLine(line, lineLen)) {
                    found = true;
                    break;
                }
                lineLen = 0;
            } else if (lineLen + 1 < sizeof(line)) {
                line[lineLen++] = buf[i];
            }
        }
    }
    if (!found && lineLen > 0) {
        line[lineLen] = '\0';
        found = checkLine(line, lineLen);
    }
    ::close(fd);
    return found;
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

struct ShengHwcOutput::PipeWireAudioMonitor
{
    explicit PipeWireAudioMonitor(ShengHwcOutput *owner)
        : m_owner(owner)
    {
        m_reconnectTimer.setSingleShot(true);
        m_reconnectTimer.setInterval(5000);
        QObject::connect(&m_reconnectTimer, &QTimer::timeout, owner, [this]() {
            connectToPipeWire();
        });
        connectToPipeWire();
    }

    ~PipeWireAudioMonitor()
    {
        m_reconnectTimer.stop();
        disconnectPipeWire();
    }

    void connectToPipeWire()
    {
#ifdef SHENG_HAVE_PIPEWIRE
        if (m_core) {
            return;
        }
        static bool s_pwInited = false;
        if (!s_pwInited) {
            pw_init(nullptr, nullptr);
            s_pwInited = true;
        }
        m_loop = pw_loop_new(nullptr);
        if (!m_loop) {
            m_reconnectTimer.start();
            return;
        }
        pw_loop_enter(m_loop);
        m_context = pw_context_new(m_loop, nullptr, 0);
        if (!m_context) {
            disconnectPipeWire();
            m_reconnectTimer.start();
            return;
        }
        m_core = pw_context_connect(m_context, nullptr, 0);
        if (!m_core) {
            disconnectPipeWire();
            m_reconnectTimer.start();
            return;
        }

        m_coreEvents = {};
        m_coreEvents.version = PW_VERSION_CORE_EVENTS;
        m_coreEvents.error = &PipeWireAudioMonitor::onCoreError;
        pw_core_add_listener(m_core, &m_coreListener, &m_coreEvents, this);

        m_registry = pw_core_get_registry(m_core, PW_VERSION_REGISTRY, 0);
        if (!m_registry) {
            disconnectPipeWire();
            m_reconnectTimer.start();
            return;
        }
        m_registryEvents = {};
        m_registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
        m_registryEvents.global = &PipeWireAudioMonitor::onRegistryGlobal;
        m_registryEvents.global_remove = &PipeWireAudioMonitor::onRegistryGlobalRemove;
        pw_registry_add_listener(m_registry, &m_registryListener, &m_registryEvents, this);

        pw_loop_iterate(m_loop, 0);

        const int pwFd = pw_loop_get_fd(m_loop);
        if (pwFd >= 0) {
            m_notifier = std::make_unique<QSocketNotifier>(pwFd, QSocketNotifier::Read, m_owner);
            QObject::connect(m_notifier.get(), &QSocketNotifier::activated, m_owner, [this]() {
                if (m_loop && !m_disconnectQueued) {
                    pw_loop_iterate(m_loop, 0);
                }
            });
        }
#endif
    }

    void disconnectPipeWire()
    {
#ifdef SHENG_HAVE_PIPEWIRE
        m_disconnectQueued = false;
        if (m_notifier) {
            m_notifier->setEnabled(false);
            m_notifier.reset();
        }
        for (auto &[id, watched] : m_watchedSinks) {
            if (watched) {
                spa_hook_remove(&watched->listener);
                if (watched->node) {
                    pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(watched->node));
                    watched->node = nullptr;
                }
            }
        }
        m_watchedSinks.clear();
        if (m_registry) {
            spa_hook_remove(&m_registryListener);
            pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(m_registry));
            m_registry = nullptr;
        }
        if (m_core) {
            spa_hook_remove(&m_coreListener);
            pw_core_disconnect(m_core);
            m_core = nullptr;
        }
        if (m_context) {
            pw_context_destroy(m_context);
            m_context = nullptr;
        }
        if (m_loop) {
            pw_loop_leave(m_loop);
            pw_loop_destroy(m_loop);
            m_loop = nullptr;
        }
        if (m_anyRunning) {
            m_anyRunning = false;
            m_owner->setPipeWireAudioActive(false);
        }
#endif
    }

private:
#ifdef SHENG_HAVE_PIPEWIRE
    struct WatchedSink {
        PipeWireAudioMonitor *monitor = nullptr;
        uint32_t id = 0;
        struct pw_node *node = nullptr;
        struct spa_hook listener{};
        bool running = false;
    };

    void updateAudioRunningState()
    {
        bool any = false;
        for (const auto &[id, watched] : m_watchedSinks) {
            if (watched && watched->running) {
                any = true;
                break;
            }
        }
        if (any != m_anyRunning) {
            m_anyRunning = any;
            m_owner->setPipeWireAudioActive(any);
        }
    }

    static void onCoreError(void *data, uint32_t id, int seq, int res, const char *message)
    {
        (void)seq;
        (void)res;
        (void)message;
        auto *self = static_cast<PipeWireAudioMonitor *>(data);
        if (!self || id != PW_ID_CORE || self->m_disconnectQueued) {
            return;
        }
        self->m_disconnectQueued = true;
        QMetaObject::invokeMethod(self->m_owner, [self]() {
            self->disconnectPipeWire();
            self->m_reconnectTimer.start();
        }, Qt::QueuedConnection);
    }

    static void onNodeInfo(void *data, const struct pw_node_info *info)
    {
        auto *watched = static_cast<WatchedSink *>(data);
        if (!watched || !watched->monitor || !info) {
            return;
        }
        const bool isRunning = (info->state == PW_NODE_STATE_RUNNING);
        if (watched->running != isRunning) {
            watched->running = isRunning;
            watched->monitor->updateAudioRunningState();
        }
    }

    static void onRegistryGlobal(void *data, uint32_t id, uint32_t permissions,
                                 const char *type, uint32_t version, const struct spa_dict *props)
    {
        (void)permissions;
        (void)version;
        auto *self = static_cast<PipeWireAudioMonitor *>(data);
        if (!self || !self->m_registry || !type || !props) {
            return;
        }
        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) {
            return;
        }
        const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mediaClass || std::strcmp(mediaClass, "Audio/Sink") != 0) {
            return;
        }
        if (self->m_watchedSinks.find(id) != self->m_watchedSinks.end()) {
            return;
        }
        auto *node = static_cast<struct pw_node *>(
            pw_registry_bind(self->m_registry, id, type, PW_VERSION_NODE, 0));
        if (!node) {
            return;
        }
        auto watched = std::make_unique<WatchedSink>();
        watched->monitor = self;
        watched->id = id;
        watched->node = node;
        self->m_nodeEvents = {};
        self->m_nodeEvents.version = PW_VERSION_NODE_EVENTS;
        self->m_nodeEvents.info = &PipeWireAudioMonitor::onNodeInfo;
        pw_node_add_listener(node, &watched->listener, &self->m_nodeEvents, watched.get());
        self->m_watchedSinks.emplace(id, std::move(watched));
    }

    static void onRegistryGlobalRemove(void *data, uint32_t id)
    {
        auto *self = static_cast<PipeWireAudioMonitor *>(data);
        if (!self) {
            return;
        }
        auto it = self->m_watchedSinks.find(id);
        if (it == self->m_watchedSinks.end()) {
            return;
        }
        if (it->second) {
            spa_hook_remove(&it->second->listener);
            if (it->second->node) {
                pw_proxy_destroy(reinterpret_cast<struct pw_proxy *>(it->second->node));
                it->second->node = nullptr;
            }
        }
        self->m_watchedSinks.erase(it);
        self->updateAudioRunningState();
    }

    struct pw_loop *m_loop = nullptr;
    struct pw_context *m_context = nullptr;
    struct pw_core *m_core = nullptr;
    struct spa_hook m_coreListener{};
    struct pw_core_events m_coreEvents{};
    struct pw_registry *m_registry = nullptr;
    struct spa_hook m_registryListener{};
    struct pw_registry_events m_registryEvents{};
    struct pw_node_events m_nodeEvents{};
    std::unordered_map<uint32_t, std::unique_ptr<WatchedSink>> m_watchedSinks;
    std::unique_ptr<QSocketNotifier> m_notifier;
    bool m_anyRunning = false;
    bool m_disconnectQueued = false;
#endif
    ShengHwcOutput *const m_owner;
    QTimer m_reconnectTimer;
};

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
    m_baseRefreshMhz = effectiveRefresh;
    m_lastInputActivityNs = steadyNowNs();

    bool paceValid = false;
    const int paceEnv = qEnvironmentVariableIntValue("SHENG_HWC_IDLE_PACE", &paceValid);
    m_idlePacingEnabled = !(paceValid && paceEnv == 0);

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

    if (m_idlePacingEnabled) {
        m_pwAudioMonitor = std::make_unique<PipeWireAudioMonitor>(this);
    }
}

ShengHwcOutput::~ShengHwcOutput()
{
    m_pwAudioMonitor.reset();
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

    m_baseRefreshMhz = effectiveRefresh;
    m_lastInputActivityNs = steadyNowNs();
    m_haveVidcIrqBaseline = false;
    m_idlePaceTier = IdlePaceTier::None;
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
        m_baseRefreshMhz = next.currentMode->refreshRate();
        m_lastInputActivityNs = steadyNowNs();
        m_haveVidcIrqBaseline = false;
        m_idlePaceTier = IdlePaceTier::None;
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
        m_baseRefreshMhz = refreshMhz;
        m_lastInputActivityNs = steadyNowNs();
        m_haveVidcIrqBaseline = false;
        m_idlePaceTier = IdlePaceTier::None;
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
        m_lastInputActivityNs = steadyNowNs();
        m_haveVidcIrqBaseline = false;
        m_idlePaceTier = IdlePaceTier::None;
        m_baseRefreshMhz = m_nominalRefreshMhz;
        m_renderLoop->setRefreshRate(m_nominalRefreshMhz);
        m_renderLoop->setPresentationSafetyMargin(
            m_nominalRefreshMhz <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500));
        m_renderLoop->uninhibit();
        if (auto *egl = m_backend->eglBackend()) {
            egl->scheduleFullRepaint(this);
        }
        m_renderLoop->scheduleRepaint();
        // Promote hardware cursor now that SurfaceFlinger has an active visible surface,
        // then trigger a lightweight primary repaint so static desktops promote straight to
        // multi-plane direct scanout once the hardware cursor layer is enabled.
        QMetaObject::invokeMethod(this, [this]() {
            if (auto *cursors = KWin::Cursors::self()) {
                Q_EMIT cursors->currentCursorChanged(cursors->currentCursor());
            }
            if (m_backend && m_backend->eglBackend()) {
                if (KWin::OutputLayer *primary = m_backend->eglBackend()->primaryLayer(this)) {
                    primary->addRepaint(QRect(0, 0, 1, 1));
                    m_renderLoop->scheduleRepaint();
                }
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

void ShengHwcOutput::notifyUserActivity()
{
    const auto now = steadyNowNs();
    m_lastInputActivityNs = now;
    m_haveVidcIrqBaseline = false;
    const bool wasIdle = (m_idlePaceTier != IdlePaceTier::None);
    if (m_baseRefreshMhz < m_nominalRefreshMhz) {
        m_baseRefreshMhz = m_nominalRefreshMhz;
    }
    if (!wasIdle && std::abs(m_renderLoop->refreshRate() - m_baseRefreshMhz) < 1000) {
        return;
    }
    applyEffectiveRefreshRate(now, /*wakeRenderLoopTimer=*/true, "input");
}

void ShengHwcOutput::notifyMediaActivity()
{
    const auto now = steadyNowNs();
    m_lastMediaActivityNs = now;
    const int minMediaMhz = std::min(m_nominalRefreshMhz, 60000);
    if (m_idlePaceTier == IdlePaceTier::None && m_renderLoop->refreshRate() >= minMediaMhz - 1000) {
        return;
    }
    applyEffectiveRefreshRate(now, /*wakeRenderLoopTimer=*/true, "media");
}

void ShengHwcOutput::setPipeWireAudioActive(bool active)
{
    const auto now = steadyNowNs();
    const bool changed = (m_pipewireAudioActive != active);
    m_pipewireAudioActive = active;
    if (active) {
        m_lastMediaActivityNs = now;
        applyEffectiveRefreshRate(now, /*wakeRenderLoopTimer=*/true, "audio");
    } else if (changed) {
        m_lastMediaActivityNs = now;
    }
}

void ShengHwcOutput::probeVidcVideoDecodeActive(std::chrono::nanoseconds now)
{
    if (m_lastVidcProbeNs.count() > 0 && now >= m_lastVidcProbeNs
        && (now - m_lastVidcProbeNs) < kVidcProbeIntervalNs) {
        return;
    }
    m_lastVidcProbeNs = now;

    uint64_t total = 0;
    if (!readVidcIrqTotal(total)) {
        return;
    }
    if (m_haveVidcIrqBaseline && total > m_lastVidcIrqCount) {
        m_lastMediaActivityNs = now;
    }
    m_lastVidcIrqCount = total;
    m_haveVidcIrqBaseline = true;
}

void ShengHwcOutput::applyEffectiveRefreshRate(std::chrono::nanoseconds now, bool wakeRenderLoopTimer, const char *wakeReason)
{
    const int baseMhz = std::clamp(m_baseRefreshMhz > 0 ? m_baseRefreshMhz : m_nominalRefreshMhz, 10000, 240000);
    IdlePaceTier desiredTier = IdlePaceTier::None;
    int desiredMhz = baseMhz;

    const bool interactiveEffect = (KWin::workspace() && KWin::workspace()->moveResizeWindow() != nullptr)
        || (KWin::effects && (KWin::effects->blocksDirectScanout() || KWin::effects->hasActiveFullScreenEffect()));

    if (m_idlePacingEnabled && !interactiveEffect && !m_inhibitedByVisibility) {
        const auto inputIdleNs = (m_lastInputActivityNs.count() > 0 && now >= m_lastInputActivityNs)
            ? (now - m_lastInputActivityNs)
            : std::chrono::nanoseconds::zero();

        if (inputIdleNs >= kVidcProbeLeadNs && !m_pipewireAudioActive) {
            probeVidcVideoDecodeActive(now);
        }

        const bool interactiveActive = (inputIdleNs < kIdleMidThresholdNs);
        const bool mediaActive = m_pipewireAudioActive
            || (m_lastMediaActivityNs.count() > 0 && now >= m_lastMediaActivityNs
                && (now - m_lastMediaActivityNs) < kMediaHoldNs);

        if (interactiveActive) {
            // Keep interactive input responsive even if SF is still transitioning out of 30Hz Low30.
            if (desiredMhz < 55000 && m_nominalRefreshMhz >= 55000) {
                desiredMhz = m_nominalRefreshMhz;
            }
        } else if (mediaActive) {
            // Ensure active video/audio playback exits Android's Low30 (30Hz) tier cleanly.
            if (desiredMhz < 55000 && m_nominalRefreshMhz >= 55000) {
                desiredMhz = std::min(m_nominalRefreshMhz, 60000);
            }
        } else if (inputIdleNs >= kIdleDeepThresholdNs) {
            desiredTier = IdlePaceTier::Deep20;
            desiredMhz = std::min(baseMhz, kIdleDeepRefreshMhz);
        } else if (inputIdleNs >= kIdleMidThresholdNs) {
            desiredTier = IdlePaceTier::Mid30;
            desiredMhz = std::min(baseMhz, kIdleMidRefreshMhz);
        }
    }

    const IdlePaceTier prevTier = m_idlePaceTier;
    m_idlePaceTier = desiredTier;

    if (prevTier != desiredTier) {
        if (desiredTier == IdlePaceTier::None) {
            qInfo("ShengHwcOutput: idle pacing -> active (%dmHz, reason=%s)",
                  desiredMhz, wakeReason ? wakeReason : (interactiveEffect ? "effect" : "media"));
        } else {
            qInfo("ShengHwcOutput: idle pacing -> %s (%dmHz)",
                  desiredTier == IdlePaceTier::Deep20 ? "20Hz" : "30Hz", desiredMhz);
        }
    }

    if (std::abs(desiredMhz - m_renderLoop->refreshRate()) >= 1000) {
        m_renderLoop->setRefreshRate(desiredMhz);
        m_renderLoop->setPresentationSafetyMargin(
            desiredMhz <= 65000 ? std::chrono::milliseconds(3) : std::chrono::microseconds(1500));
        m_vsyncMonitor->setRefreshRate(desiredMhz);
        m_frameWatchdogTimer.setInterval(watchdogIntervalMs(std::max(desiredMhz, 20000)));
    }

    // When waking from idle pacing back to active (first mouse/key/touch or media start),
    // immediately cancel any long idle compositeTimer (e.g. 50ms) and reschedule at the new
    // native refresh interval so the next frame dispatches within <1ms.
    if (wakeRenderLoopTimer && prevTier != IdlePaceTier::None && desiredTier == IdlePaceTier::None
        && !m_inhibitedByVisibility) {
        if (auto *rlp = KWin::RenderLoopPrivate::get(m_renderLoop.get())) {
            if (rlp->compositeTimer.isActive()) {
                rlp->compositeTimer.stop();
                rlp->nextPresentationTimestamp = rlp->lastPresentationTimestamp;
                rlp->scheduleRepaint(rlp->lastPresentationTimestamp);
            }
        }
    }
}

void ShengHwcOutput::syncRenderLoopRefreshFromShm(uint64_t shmPeriodNs)
{
    if (shmPeriodNs >= 4'000'000ULL && shmPeriodNs <= 100'000'000ULL) {
        const int liveMhz = std::clamp<int>(
            static_cast<int>(std::llround(1'000'000'000'000.0 / static_cast<double>(shmPeriodNs))),
            10000,
            240000);
        m_baseRefreshMhz = liveMhz;
        // Keep Output::refreshRate() (and therefore wp_presentation_feedback's refresh duration)
        // synchronized with live adaptive pacing WITHOUT emitting currentModeChanged/KScreen churn
        // so Chrome's Viz BeginFrameSource and VideoRendererAlgorithm see the exact 16.67ms
        // window at 60Hz instead of dropping 60fps video frames against a stale 6.94ms interval.
        const auto targetMode = (liveMhz <= 65000 && m_adaptiveLowMode) ? m_adaptiveLowMode : m_peakMode;
        if (targetMode && m_state.currentMode != targetMode) {
            m_state.currentMode = targetMode;
        }
    }
    applyEffectiveRefreshRate(steadyNowNs(), /*wakeRenderLoopTimer=*/false, nullptr);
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
        const int64_t fallbackPeriodNs = 1'000'000'000'000LL / std::max<int64_t>(1, m_baseRefreshMhz);
        const auto framePeriodNs = std::chrono::nanoseconds(
            (shmPeriodNs >= 4'000'000ULL && shmPeriodNs <= 100'000'000ULL)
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
                static_cast<int>((framePeriodNs.count() * 3) / 1'000'000LL) + 12,
                24,
                130);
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

    applyEffectiveRefreshRate(steadyNowNs(), /*wakeRenderLoopTimer=*/false, nullptr);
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
