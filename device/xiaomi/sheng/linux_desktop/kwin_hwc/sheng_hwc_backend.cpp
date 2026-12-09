#include "sheng_hwc_backend.h"

#include "sheng_hwc_egl_backend.h"
#include "sheng_hwc_input.h"
#include "sheng_hwc_output.h"
#include "sheng_hwc_protocol.h"

#include "core/drmdevice.h"
#include "core/outputconfiguration.h"
#include "core/renderloop.h"
#include "utils/filedescriptor.h"

#include <QSocketNotifier>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <xf86drm.h>

namespace sheng_hwc {

namespace {

constexpr uint32_t kMaxRxPayloadBytes = 4u * 1024u * 1024u;
constexpr uint16_t kMaxRxFdsPerMsg = 16u;
constexpr size_t kMaxCmsgFds = 16;
constexpr char kWakeSocketPath[] = "/run/sheng-hwc/wake.sock";

std::unique_ptr<KWin::DrmDevice> openPreferredDrmDevice()
{
    if (auto dev = KWin::DrmDevice::open(QStringLiteral("/dev/dri/renderD128"))) {
        return dev;
    }

    const int count = drmGetDevices2(0, nullptr, 0);
    if (count <= 0) {
        return nullptr;
    }

    QList<drmDevice *> devices(count);
    if (drmGetDevices2(0, devices.data(), devices.size()) < 0) {
        return nullptr;
    }
    auto cleanup = qScopeGuard([&devices]() {
        drmFreeDevices(devices.data(), devices.size());
    });

    for (drmDevice *dev : std::as_const(devices)) {
        if (dev->available_nodes & (1 << DRM_NODE_RENDER)) {
            if (auto opened = KWin::DrmDevice::open(QString::fromLocal8Bit(dev->nodes[DRM_NODE_RENDER]))) {
                return opened;
            }
        }
    }
    return nullptr;
}

void closeFdList(const int *fds, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (fds[i] >= 0) {
            ::close(fds[i]);
        }
    }
}

} // namespace

ShengHwcBackend::ShengHwcBackend(const QSize &initialSize, qreal initialScale, int initialRefreshMhz, QObject *parent)
    : KWin::OutputBackend(parent)
    , m_initialSize(initialSize)
    , m_initialScale(initialScale)
    , m_initialRefreshMhz(initialRefreshMhz)
    , m_drmDevice(openPreferredDrmDevice())
{
    if (!m_drmDevice) {
        qWarning("ShengHwcBackend: failed to open /dev/dri/renderD128; EGL backend will try surfaceless fallback");
    }
}

ShengHwcBackend::~ShengHwcBackend()
{
    closeClient();
    stopDisplaySocket();
    if (m_wakeSockFd >= 0) {
        ::close(m_wakeSockFd);
        m_wakeSockFd = -1;
    }

    if (m_output) {
        m_output->updateEnabled(false);
        m_outputs.removeOne(m_output);
        Q_EMIT outputRemoved(m_output);
        m_output->unref();
        m_output = nullptr;
    }
}

bool ShengHwcBackend::initialize()
{
    m_output = new ShengHwcOutput(this, m_initialSize, m_initialScale, m_initialRefreshMhz);
    m_outputs.append(m_output);
    Q_EMIT outputAdded(m_output);
    m_output->updateEnabled(true);
    Q_EMIT outputsQueried();

    if (!startDisplaySocket()) {
        return false;
    }
    return true;
}

bool ShengHwcBackend::applyOutputChanges(const KWin::OutputConfiguration &config)
{
    KWin::OutputConfiguration filtered;
    for (KWin::Output *output : std::as_const(m_outputs)) {
        if (const auto src = config.constChangeSet(output)) {
            auto dst = filtered.changeSet(output);
            *dst = *src;
            if (dst->scale.has_value()) {
                const double s = *dst->scale;
                if (!std::isfinite(s) || s < 0.5 || s > 4.0) {
                    qWarning("ShengHwcBackend: ignoring invalid scale %f for %s",
                             s, qPrintable(output->name()));
                    dst->scale.reset();
                } else if (output == m_output && m_output->isScaleGuardedAfterSwapchainResize()
                           && std::abs(s - m_output->scale()) >= 1e-4) {
                    qInfo("ShengHwcBackend: ignoring post-resize stale scale %f (keeping %f) for %s",
                          s, m_output->scale(), qPrintable(output->name()));
                    dst->scale.reset();
                }
            }
            dst->brightness = 1.0;
            dst->allowSdrSoftwareBrightness = false;
            dst->dimming = 1.0;
        }
    }
    return KWin::OutputBackend::applyOutputChanges(filtered);
}

std::unique_ptr<KWin::InputBackend> ShengHwcBackend::createInputBackend()
{
    auto backend = std::make_unique<ShengHwcInputBackend>(this);
    m_inputBackend = backend.get();
    return backend;
}

std::unique_ptr<KWin::OpenGLBackend> ShengHwcBackend::createOpenGLBackend()
{
    auto backend = std::make_unique<ShengHwcEglBackend>(this);
    m_eglBackend = backend.get();
    return backend;
}

KWin::EglDisplay *ShengHwcBackend::sceneEglDisplayObject() const
{
    return m_eglDisplay.get();
}

QList<KWin::CompositingType> ShengHwcBackend::supportedCompositors() const
{
    return {KWin::OpenGLCompositing};
}

KWin::Outputs ShengHwcBackend::outputs() const
{
    return m_outputs;
}

KWin::DrmDevice *ShengHwcBackend::drmDevice() const
{
    return m_drmDevice.get();
}

void ShengHwcBackend::setEglDisplay(std::unique_ptr<KWin::EglDisplay> &&display)
{
    m_eglDisplay = std::move(display);
}

ShengHwcOutput *ShengHwcBackend::primaryOutput() const
{
    return m_output;
}

void ShengHwcBackend::discardPendingOutputFrame()
{
    if (m_output) {
        m_output->discardPendingFrame();
    }
}

void ShengHwcBackend::notifyUserActivity()
{
    if (m_output) {
        m_output->notifyUserActivity();
    }
}

ShengHwcEglBackend *ShengHwcBackend::eglBackend() const
{
    return m_eglBackend;
}

void ShengHwcBackend::clearEglBackend(ShengHwcEglBackend *backend)
{
    if (m_eglBackend == backend) {
        m_eglBackend = nullptr;
    }
}

ShengHwcInputBackend *ShengHwcBackend::inputBackend() const
{
    return m_inputBackend;
}

void ShengHwcBackend::clearInputBackend(ShengHwcInputBackend *backend)
{
    if (m_inputBackend == backend) {
        m_inputBackend = nullptr;
    }
}

bool ShengHwcBackend::startDisplaySocket()
{
    stopDisplaySocket();

    if (::mkdir(kDisplaySocketDir, 0777) != 0 && errno != EEXIST) {
        qWarning("ShengHwcBackend: mkdir(%s) failed: %s", kDisplaySocketDir, std::strerror(errno));
        return false;
    }
    ::chmod(kDisplaySocketDir, 0777);
    ::unlink(kDisplaySocketPath);

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        qWarning("ShengHwcBackend: socket() failed: %s", std::strerror(errno));
        return false;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (std::strlen(kDisplaySocketPath) >= sizeof(addr.sun_path)) {
        ::close(fd);
        return false;
    }
    std::strcpy(addr.sun_path, kDisplaySocketPath);

    if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        qWarning("ShengHwcBackend: bind(%s) failed: %s", kDisplaySocketPath, std::strerror(errno));
        ::close(fd);
        return false;
    }
    ::chmod(kDisplaySocketPath, 0666);

    if (::listen(fd, 4) != 0) {
        qWarning("ShengHwcBackend: listen(%s) failed: %s", kDisplaySocketPath, std::strerror(errno));
        ::close(fd);
        ::unlink(kDisplaySocketPath);
        return false;
    }

    m_listenFd = fd;
    m_listenNotifier = std::make_unique<QSocketNotifier>(m_listenFd, QSocketNotifier::Read, this);
    connect(m_listenNotifier.get(), &QSocketNotifier::activated, this, &ShengHwcBackend::acceptClient);
    return true;
}

void ShengHwcBackend::stopDisplaySocket()
{
    if (m_listenNotifier) {
        m_listenNotifier->setEnabled(false);
        m_listenNotifier.reset();
    }
    if (m_listenFd >= 0) {
        ::close(m_listenFd);
        m_listenFd = -1;
        ::unlink(kDisplaySocketPath);
    }
}

void ShengHwcBackend::acceptClient()
{
    while (true) {
        const int clientFd = ::accept4(m_listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (clientFd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            qWarning("ShengHwcBackend: accept4() failed: %s", std::strerror(errno));
            break;
        }

        if (m_clientFd >= 0) {
            qInfo("ShengHwcBackend: replacing existing display client connection");
            closeClient();
        }

        m_clientFd = clientFd;
        constexpr int kSockBufBytes = 262144;
        ::setsockopt(m_clientFd, SOL_SOCKET, SO_SNDBUF, &kSockBufBytes, sizeof(kSockBufBytes));
        ::setsockopt(m_clientFd, SOL_SOCKET, SO_RCVBUF, &kSockBufBytes, sizeof(kSockBufBytes));
        m_clientReadNotifier = std::make_unique<QSocketNotifier>(m_clientFd, QSocketNotifier::Read, this);
        connect(m_clientReadNotifier.get(), &QSocketNotifier::activated, this, &ShengHwcBackend::onClientReadable);

        m_clientWriteNotifier = std::make_unique<QSocketNotifier>(m_clientFd, QSocketNotifier::Write, this);
        m_clientWriteNotifier->setEnabled(false);
        connect(m_clientWriteNotifier.get(), &QSocketNotifier::activated, this, &ShengHwcBackend::onClientWritable);
    }
}

void ShengHwcBackend::closeClient()
{
    if (m_clientReadNotifier) {
        m_clientReadNotifier->setEnabled(false);
        m_clientReadNotifier.reset();
    }
    if (m_clientWriteNotifier) {
        m_clientWriteNotifier->setEnabled(false);
        m_clientWriteNotifier.reset();
    }
    if (m_clientFd >= 0) {
        ::close(m_clientFd);
        m_clientFd = -1;
    }

    m_rxBuffer.clear();
    m_rxOffset = 0;
    while (!m_rxFds.empty()) {
        ::close(m_rxFds.front());
        m_rxFds.pop_front();
    }
    while (!m_txQueue.empty()) {
        auto &msg = m_txQueue.front();
        while (!msg.fds.empty()) {
            ::close(msg.fds.front());
            msg.fds.pop_front();
        }
        m_txQueue.pop_front();
    }

    if (m_inputBackend) {
        m_inputBackend->releaseAllUnlockedInputs();
    }
    if (m_output) {
        m_output->detachExternalVsync();
    }
    if (m_eglBackend && m_output) {
        m_eglBackend->resetSwapchain(m_output);
    }
}

void ShengHwcBackend::onClientReadable()
{
    uint8_t buf[8192];
    alignas(cmsghdr) uint8_t cmsgBuf[CMSG_SPACE(sizeof(int) * kMaxCmsgFds)];

    bool closed = false;
    while (m_clientFd >= 0) {
        iovec iov{};
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);

        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsgBuf;
        msg.msg_controllen = sizeof(cmsgBuf);

        const ssize_t n = ::recvmsg(m_clientFd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno != EPIPE && errno != ECONNRESET && errno != ENOTCONN) {
                qWarning("ShengHwcBackend: recvmsg failed: %s", std::strerror(errno));
            }
            closed = true;
            break;
        }
        if (n == 0) {
            closed = true;
            break;
        }

        m_rxBuffer.append(reinterpret_cast<const char *>(buf), static_cast<qsizetype>(n));

        for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                const size_t dataLen = cmsg->cmsg_len - CMSG_LEN(0);
                const size_t fdCount = dataLen / sizeof(int);
                const auto *receivedFds = reinterpret_cast<const int *>(CMSG_DATA(cmsg));
                for (size_t i = 0; i < fdCount; ++i) {
                    m_rxFds.push_back(receivedFds[i]);
                }
            }
        }
    }

    processRxBuffer();
    if (closed) {
        closeClient();
    }
}

void ShengHwcBackend::processRxBuffer()
{
    while (m_clientFd >= 0) {
        const size_t avail = static_cast<size_t>(m_rxBuffer.size()) - m_rxOffset;
        if (avail < sizeof(ShwcMsgHeader)) {
            break;
        }

        ShwcMsgHeader hdr{};
        std::memcpy(&hdr, m_rxBuffer.constData() + m_rxOffset, sizeof(hdr));

        if (hdr.magic != kShwcMagic || hdr.payload_len > kMaxRxPayloadBytes || hdr.fd_count > kMaxRxFdsPerMsg) {
            qWarning("ShengHwcBackend: invalid display.sock header (magic=0x%x type=%u fd_count=%u len=%u)",
                     hdr.magic, hdr.type, hdr.fd_count, hdr.payload_len);
            closeClient();
            return;
        }

        const size_t totalNeeded = sizeof(ShwcMsgHeader) + hdr.payload_len;
        if (avail < totalNeeded || m_rxFds.size() < hdr.fd_count) {
            break;
        }

        int fds[kMaxRxFdsPerMsg];
        for (uint16_t i = 0; i < hdr.fd_count; ++i) {
            fds[i] = m_rxFds.front();
            m_rxFds.pop_front();
        }

        const uint8_t *payloadPtr =
            reinterpret_cast<const uint8_t *>(m_rxBuffer.constData() + m_rxOffset + sizeof(ShwcMsgHeader));
        m_rxOffset += totalNeeded;

        dispatchMessage(hdr,
                        payloadPtr,
                        hdr.payload_len,
                        hdr.fd_count > 0 ? fds : nullptr,
                        hdr.fd_count);
    }

    if (m_rxOffset > 0) {
        if (m_rxOffset >= static_cast<size_t>(m_rxBuffer.size())) {
            m_rxBuffer.clear();
            m_rxOffset = 0;
        } else if (m_rxOffset >= 4096) {
            m_rxBuffer.remove(0, static_cast<qsizetype>(m_rxOffset));
            m_rxOffset = 0;
        }
    }
}

void ShengHwcBackend::dispatchMessage(const ShwcMsgHeader &hdr,
                                      const uint8_t *payload,
                                      size_t payloadLen,
                                      const int *fds,
                                      size_t fdCount)
{
    switch (hdr.type) {
    case SHWC_TYPE_SWAPCHAIN_INIT: {
        if (payloadLen == sizeof(ShwcSwapchainInit) || payloadLen == kLegacySwapchainInitSize3) {
            ShwcSwapchainInit init{};
            std::memcpy(&init, payload, payloadLen);
            if (payloadLen == kLegacySwapchainInitSize3 && init.slot_count > 3u) {
                qWarning("ShengHwcBackend: legacy SWAPCHAIN_INIT slot_count=%u > 3", init.slot_count);
                closeFdList(fds, fdCount);
            } else {
                handleSwapchainInit(init, fds, fdCount);
            }
        } else {
            qWarning("ShengHwcBackend: SWAPCHAIN_INIT payload_len=%zu expected %zu or %zu",
                     payloadLen, sizeof(ShwcSwapchainInit), kLegacySwapchainInitSize3);
            closeFdList(fds, fdCount);
        }
        break;
    }
    case SHWC_TYPE_RELEASE_SLOT: {
        int fenceFd = (fdCount >= 1) ? fds[0] : -1;
        if (fdCount > 1) {
            closeFdList(fds + 1, fdCount - 1);
        }
        if (payloadLen == sizeof(ShwcReleaseSlot)) {
            ShwcReleaseSlot rel{};
            std::memcpy(&rel, payload, sizeof(rel));
            handleReleaseSlot(rel.slot_index, fenceFd);
        } else {
            qWarning("ShengHwcBackend: RELEASE_SLOT payload_len=%zu expected %zu", payloadLen, sizeof(ShwcReleaseSlot));
            if (fenceFd >= 0) {
                ::close(fenceFd);
            }
        }
        break;
    }
    case SHWC_TYPE_TOUCH_EVENT: {
        closeFdList(fds, fdCount);
        if (payloadLen == sizeof(ShwcTouchEvent)) {
            ShwcTouchEvent ev{};
            std::memcpy(&ev, payload, sizeof(ev));
            handleTouchEvent(ev);
        }
        break;
    }
    case SHWC_TYPE_CLIPBOARD_SET: {
        closeFdList(fds, fdCount);
        Q_EMIT clipboardSetRequested(QByteArray(reinterpret_cast<const char *>(payload), static_cast<qsizetype>(payloadLen)));
        break;
    }
    case SHWC_TYPE_IME_COMMIT: {
        closeFdList(fds, fdCount);
        if (m_inputBackend) {
            const QString text = QString::fromUtf8(reinterpret_cast<const char *>(payload), static_cast<int>(payloadLen));
            m_inputBackend->commitText(text);
        }
        break;
    }
    case SHWC_TYPE_UNLOCKED_KEY_MOUSE: {
        closeFdList(fds, fdCount);
        if (payloadLen == sizeof(ShwcUnlockedKeyMouse)) {
            ShwcUnlockedKeyMouse ev{};
            std::memcpy(&ev, payload, sizeof(ev));
            handleUnlockedKeyMouse(ev);
        }
        break;
    }
    case SHWC_TYPE_DIRECT_BUF_ACK: {
        closeFdList(fds, fdCount);
        if (payloadLen == sizeof(ShwcDirectBufAck)) {
            ShwcDirectBufAck ack{};
            std::memcpy(&ack, payload, sizeof(ack));
            handleDirectBufAck(ack.buf_id, ack.status);
        }
        break;
    }
    case SHWC_TYPE_RELEASE_DIRECT_BUF: {
        int fenceFd = (fdCount >= 1) ? fds[0] : -1;
        if (fdCount > 1) {
            closeFdList(fds + 1, fdCount - 1);
        }
        if (payloadLen == sizeof(ShwcReleaseDirectBuf)) {
            ShwcReleaseDirectBuf rel{};
            std::memcpy(&rel, payload, sizeof(rel));
            handleReleaseDirectBuf(rel.buf_id, fenceFd);
        } else if (fenceFd >= 0) {
            ::close(fenceFd);
        }
        break;
    }
    case SHWC_TYPE_CURSOR_INIT: {
        if (payloadLen == sizeof(ShwcCursorInit)) {
            ShwcCursorInit init{};
            std::memcpy(&init, payload, sizeof(init));
            handleCursorInit(init, fds, fdCount);
        } else {
            qWarning("ShengHwcBackend: CURSOR_INIT payload_len=%zu expected %zu",
                     payloadLen, sizeof(ShwcCursorInit));
            closeFdList(fds, fdCount);
        }
        break;
    }
    case SHWC_TYPE_CURSOR_RELEASE: {
        int fenceFd = (fdCount >= 1) ? fds[0] : -1;
        if (fdCount > 1) {
            closeFdList(fds + 1, fdCount - 1);
        }
        if (payloadLen == sizeof(ShwcReleaseSlot)) {
            ShwcReleaseSlot rel{};
            std::memcpy(&rel, payload, sizeof(rel));
            handleCursorRelease(rel.slot_index, fenceFd);
        } else if (fenceFd >= 0) {
            ::close(fenceFd);
        }
        break;
    }
    default:
        qWarning("ShengHwcBackend: ignoring unknown display.sock msg type %u", hdr.type);
        closeFdList(fds, fdCount);
        break;
    }
}

void ShengHwcBackend::handleSwapchainInit(const ShwcSwapchainInit &init, const int *fds, size_t fdCount)
{
    if (!m_output || init.slot_count < 2 || init.slot_count > kMaxSwapchainSlots
        || fdCount != static_cast<size_t>(init.slot_count) + 2u) {
        qWarning("ShengHwcBackend: SWAPCHAIN_INIT invalid slot_count=%u fd_count=%zu (expected slot_count+2, max %u)",
                 init.slot_count, fdCount, kMaxSwapchainSlots);
        closeFdList(fds, fdCount);
        return;
    }

    const QSize pixelSize(static_cast<int>(init.width), static_cast<int>(init.height));
    if (pixelSize.width() <= 0 || pixelSize.height() <= 0) {
        qWarning("ShengHwcBackend: SWAPCHAIN_INIT invalid size %ux%u", init.width, init.height);
        closeFdList(fds, fdCount);
        return;
    }

    m_output->discardPendingFrame();

    int slotFds[kMaxSwapchainSlots];
    for (uint32_t i = 0; i < kMaxSwapchainSlots; ++i) {
        slotFds[i] = (i < init.slot_count) ? fds[i] : -1;
    }
    const int vsyncShmFd = fds[init.slot_count];
    const int vsyncEventFd = fds[init.slot_count + 1];

    bool imported = true;
    if (m_eglBackend) {
        imported = m_eglBackend->importSwapchain(m_output, init, slotFds);
    }
    for (uint32_t i = 0; i < init.slot_count; ++i) {
        if (slotFds[i] >= 0) {
            ::close(slotFds[i]);
        }
    }
    if (!imported) {
        qWarning("ShengHwcBackend: SWAPCHAIN_INIT importSwapchain failed for %ux%u", init.width, init.height);
        if (vsyncShmFd >= 0) {
            ::close(vsyncShmFd);
        }
        if (vsyncEventFd >= 0) {
            ::close(vsyncEventFd);
        }
        return;
    }

    qreal requestedScale = 0.0;
    const bool isLegacyBuiltInScale =
        (init.scale_x1000 == 1333u && init.width == 3048u && init.height == 2032u);
    if (!isLegacyBuiltInScale && init.scale_x1000 >= 500u && init.scale_x1000 <= 4000u) {
        requestedScale = static_cast<qreal>(init.scale_x1000) / 1000.0;
    }

    m_output->updateGeometryFromSwapchain(pixelSize, static_cast<int>(init.refresh_mhz), requestedScale);
    m_output->attachExternalVsync(vsyncShmFd, vsyncEventFd, static_cast<int>(init.refresh_mhz));
    m_output->resendNightLightState();
    if (m_eglBackend) {
        m_eglBackend->scheduleFullRepaint(m_output);
    }
}

void ShengHwcBackend::handleReleaseSlot(uint32_t slotIndex, int releaseFenceFd)
{
    if (m_eglBackend && m_output) {
        m_eglBackend->releaseSlot(m_output, slotIndex, KWin::FileDescriptor(releaseFenceFd));
    } else if (releaseFenceFd >= 0) {
        ::close(releaseFenceFd);
    }
}

void ShengHwcBackend::handleDirectBufAck(uint32_t bufId, uint32_t status)
{
    if (m_eglBackend && m_output) {
        m_eglBackend->onDirectBufAck(m_output, bufId, status != 0);
    }
}

void ShengHwcBackend::handleReleaseDirectBuf(uint32_t bufId, int releaseFenceFd)
{
    if (m_eglBackend && m_output) {
        m_eglBackend->releaseDirectBuf(m_output, bufId, KWin::FileDescriptor(releaseFenceFd));
    } else if (releaseFenceFd >= 0) {
        ::close(releaseFenceFd);
    }
}

void ShengHwcBackend::handleCursorInit(const ShwcCursorInit &init, const int *fds, size_t fdCount)
{
    if (!m_output || init.slot_count < 2 || init.slot_count > kMaxCursorSlots
        || fdCount != static_cast<size_t>(init.slot_count)) {
        qWarning("ShengHwcBackend: CURSOR_INIT invalid slot_count=%u fd_count=%zu",
                 init.slot_count, fdCount);
        closeFdList(fds, fdCount);
        return;
    }
    int slotFds[kMaxCursorSlots];
    for (uint32_t i = 0; i < kMaxCursorSlots; ++i) {
        slotFds[i] = (i < init.slot_count) ? fds[i] : -1;
    }
    if (m_eglBackend) {
        m_eglBackend->importCursorSwapchain(m_output, init, slotFds);
    }
    for (uint32_t i = 0; i < init.slot_count; ++i) {
        if (slotFds[i] >= 0) {
            ::close(slotFds[i]);
        }
    }
}

void ShengHwcBackend::handleCursorRelease(uint32_t slotIndex, int releaseFenceFd)
{
    if (m_eglBackend && m_output) {
        m_eglBackend->releaseCursorSlot(m_output, slotIndex, KWin::FileDescriptor(releaseFenceFd));
    } else if (releaseFenceFd >= 0) {
        ::close(releaseFenceFd);
    }
}

void ShengHwcBackend::handleTouchEvent(const ShwcTouchEvent &ev)
{
    if (m_inputBackend) {
        m_inputBackend->handleTouchEvent(ev, m_output);
    }
}

void ShengHwcBackend::handleUnlockedKeyMouse(const ShwcUnlockedKeyMouse &ev)
{
    if (m_inputBackend) {
        m_inputBackend->handleUnlockedKeyMouse(ev, m_output);
    }
}

bool ShengHwcBackend::sendPresentFrame(uint32_t slotIndex, const QRect &damage, KWin::FileDescriptor &&renderFenceFd)
{
    ShwcPresentFrame payload{};
    payload.slot_index = slotIndex;
    payload.dmg_x = damage.x();
    payload.dmg_y = damage.y();
    payload.dmg_w = damage.width();
    payload.dmg_h = damage.height();

    return queueMessageOwnedFd(SHWC_TYPE_PRESENT_FRAME, &payload, sizeof(payload), renderFenceFd.take());
}

bool ShengHwcBackend::sendRegisterDirectBuf(uint32_t bufId, uint32_t width, uint32_t height, uint32_t drmFormat,
                                            uint32_t strideBytes, uint32_t offsetBytes, uint64_t drmModifier, int dmabufFd)
{
    if (dmabufFd < 0) {
        return false;
    }
    ShwcRegisterDirectBuf payload{};
    payload.buf_id = bufId;
    payload.width = width;
    payload.height = height;
    payload.drm_format = drmFormat;
    payload.stride_bytes = strideBytes;
    payload.offset_bytes = offsetBytes;
    payload.drm_modifier = drmModifier;
    return queueMessage(SHWC_TYPE_REGISTER_DIRECT_BUF, &payload, sizeof(payload), &dmabufFd, 1);
}

bool ShengHwcBackend::sendUnregisterDirectBuf(uint32_t bufId)
{
    ShwcUnregisterDirectBuf payload{};
    payload.buf_id = bufId;
    return queueMessage(SHWC_TYPE_UNREGISTER_DIRECT_BUF, &payload, sizeof(payload), nullptr, 0);
}

bool ShengHwcBackend::sendPresentDirectBuf(uint32_t bufId, const QRect &damage)
{
    ShwcPresentDirectBuf payload{};
    payload.buf_id = bufId;
    payload.dmg_x = damage.x();
    payload.dmg_y = damage.y();
    payload.dmg_w = damage.width();
    payload.dmg_h = damage.height();
    return queueMessage(SHWC_TYPE_PRESENT_DIRECT_BUF, &payload, sizeof(payload), nullptr, 0);
}

bool ShengHwcBackend::sendPresentLayers(const ShwcPresentLayers &layers)
{
    return queueMessage(SHWC_TYPE_PRESENT_LAYERS, &layers, sizeof(layers), nullptr, 0);
}

bool ShengHwcBackend::sendCursorUpdate(bool visible, int32_t x, int32_t y, uint32_t slotIndex,
                                       bool hasNewBuffer, KWin::FileDescriptor &&renderFenceFd)
{
    ShwcCursorUpdate payload{};
    payload.visible = visible ? 1u : 0u;
    payload.x = x;
    payload.y = y;
    payload.slot_index = slotIndex;
    payload.has_new_buffer = hasNewBuffer ? 1u : 0u;
    return queueMessageOwnedFd(SHWC_TYPE_CURSOR_UPDATE, &payload, sizeof(payload), renderFenceFd.take());
}

bool ShengHwcBackend::sendSetNightLight(bool active, uint32_t temperature, float r, float g, float b)
{
    ShwcSetNightLight payload{};
    payload.active = active ? 1u : 0u;
    payload.temperature = temperature;
    payload.r = r;
    payload.g = g;
    payload.b = b;
    return queueMessage(SHWC_TYPE_SET_NIGHT_LIGHT, &payload, sizeof(payload), nullptr, 0);
}

bool ShengHwcBackend::sendClipboardNotify(const QByteArray &utf8Text)
{
    if (m_clientFd < 0) {
        return false;
    }
    return queueMessage(SHWC_TYPE_CLIPBOARD_NOTIFY,
                        utf8Text.constData(),
                        static_cast<uint32_t>(utf8Text.size()),
                        nullptr,
                        0);
}

bool ShengHwcBackend::queueMessage(uint16_t type, const void *payload, uint32_t len, const int *fds, size_t fdCount)
{
    if (m_clientFd < 0 || fdCount > kMaxCmsgFds) {
        return false;
    }

    PendingTxMessage msg;
    msg.bytes.resize(static_cast<qsizetype>(sizeof(ShwcMsgHeader) + len));

    ShwcMsgHeader hdr{
        .magic = kShwcMagic,
        .type = type,
        .fd_count = static_cast<uint16_t>(fdCount),
        .payload_len = len,
    };
    std::memcpy(msg.bytes.data(), &hdr, sizeof(hdr));
    if (len > 0 && payload != nullptr) {
        std::memcpy(msg.bytes.data() + sizeof(hdr), payload, len);
    }

    for (size_t i = 0; i < fdCount; ++i) {
        const int dupFd = ::fcntl(fds[i], F_DUPFD_CLOEXEC, 0);
        if (dupFd < 0) {
            while (!msg.fds.empty()) {
                ::close(msg.fds.front());
                msg.fds.pop_front();
            }
            return false;
        }
        msg.fds.push_back(dupFd);
    }

    m_txQueue.push_back(std::move(msg));
    flushTxQueue();
    return true;
}

bool ShengHwcBackend::queueMessageOwnedFd(uint16_t type, const void *payload, uint32_t len, int ownedFd)
{
    if (m_clientFd < 0) {
        if (ownedFd >= 0) {
            ::close(ownedFd);
        }
        return false;
    }

    PendingTxMessage msg;
    msg.bytes.resize(static_cast<qsizetype>(sizeof(ShwcMsgHeader) + len));

    ShwcMsgHeader hdr{
        .magic = kShwcMagic,
        .type = type,
        .fd_count = static_cast<uint16_t>(ownedFd >= 0 ? 1u : 0u),
        .payload_len = len,
    };
    std::memcpy(msg.bytes.data(), &hdr, sizeof(hdr));
    if (len > 0 && payload != nullptr) {
        std::memcpy(msg.bytes.data() + sizeof(hdr), payload, len);
    }
    if (ownedFd >= 0) {
        msg.fds.push_back(ownedFd);
    }

    m_txQueue.push_back(std::move(msg));
    flushTxQueue();
    return true;
}

void ShengHwcBackend::onClientWritable()
{
    flushTxQueue();
}

void ShengHwcBackend::flushTxQueue()
{
    while (m_clientFd >= 0 && !m_txQueue.empty()) {
        PendingTxMessage &front = m_txQueue.front();

        iovec iov{};
        iov.iov_base = front.bytes.data() + front.bytesSent;
        iov.iov_len = static_cast<size_t>(front.bytes.size()) - front.bytesSent;

        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        alignas(cmsghdr) uint8_t cmsgBuf[CMSG_SPACE(sizeof(int) * kMaxCmsgFds)];
        int fdsArr[kMaxCmsgFds];
        if (!front.fdsSent && !front.fds.empty()) {
            const size_t nFds = std::min(front.fds.size(), kMaxCmsgFds);
            for (size_t i = 0; i < nFds; ++i) {
                fdsArr[i] = front.fds[i];
            }
            msg.msg_control = cmsgBuf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * nFds);
            cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int) * nFds);
            std::memcpy(CMSG_DATA(cmsg), fdsArr, sizeof(int) * nFds);
        }

        const ssize_t sent = ::sendmsg(m_clientFd, &msg, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (m_clientWriteNotifier) {
                    m_clientWriteNotifier->setEnabled(true);
                }
                return;
            }
            if (errno != EPIPE && errno != ECONNRESET && errno != ENOTCONN) {
                qWarning("ShengHwcBackend: sendmsg failed: %s", std::strerror(errno));
            }
            closeClient();
            return;
        }

        if (sent == 0) {
            closeClient();
            return;
        }

        if (!front.fdsSent && !front.fds.empty()) {
            front.fdsSent = true;
            while (!front.fds.empty()) {
                ::close(front.fds.front());
                front.fds.pop_front();
            }
        }

        front.bytesSent += static_cast<size_t>(sent);
        if (front.bytesSent >= static_cast<size_t>(front.bytes.size())) {
            m_txQueue.pop_front();
        }
    }

    if (m_clientWriteNotifier) {
        m_clientWriteNotifier->setEnabled(false);
    }
}

void ShengHwcBackend::pingWakeSocket(char marker)
{
    if (m_wakeSockFd < 0) {
        m_wakeSockFd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (m_wakeSockFd < 0) {
            return;
        }
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (sizeof(kWakeSocketPath) > sizeof(addr.sun_path)) {
        return;
    }
    std::memcpy(addr.sun_path, kWakeSocketPath, sizeof(kWakeSocketPath));

    const ssize_t rc = ::sendto(m_wakeSockFd, &marker, sizeof(marker), MSG_DONTWAIT | MSG_NOSIGNAL,
                                reinterpret_cast<const sockaddr *>(&addr),
                                static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sizeof(kWakeSocketPath)));
    (void)rc;
}

} // namespace sheng_hwc
