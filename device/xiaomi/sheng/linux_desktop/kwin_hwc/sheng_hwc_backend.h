#pragma once

#include "core/outputbackend.h"
#include "opengl/egldisplay.h"

#include <QByteArray>
#include <QList>
#include <QRect>
#include <QSize>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>

class QSocketNotifier;

namespace KWin
{

class DrmDevice;
class FileDescriptor;
class OutputConfiguration;

} // namespace KWin

namespace sheng_hwc
{

class ShengHwcEglBackend;
class ShengHwcInputBackend;
class ShengHwcOutput;
struct ShwcCursorInit;
struct ShwcMsgHeader;
struct ShwcPresentLayers;
struct ShwcSwapchainInit;
struct ShwcTouchEvent;
struct ShwcUnlockedKeyMouse;

class ShengHwcBackend : public KWin::OutputBackend
{
    Q_OBJECT

public:
    ShengHwcBackend(const QSize &initialSize, qreal initialScale, int initialRefreshMhz, QObject *parent = nullptr);
    ~ShengHwcBackend() override;

    bool initialize() override;
    bool applyOutputChanges(const KWin::OutputConfiguration &config) override;
    std::unique_ptr<KWin::InputBackend> createInputBackend() override;
    std::unique_ptr<KWin::OpenGLBackend> createOpenGLBackend() override;

    KWin::EglDisplay *sceneEglDisplayObject() const override;
    QList<KWin::CompositingType> supportedCompositors() const override;
    KWin::Outputs outputs() const override;

    KWin::DrmDevice *drmDevice() const;
    void setEglDisplay(std::unique_ptr<KWin::EglDisplay> &&display);

    ShengHwcOutput *primaryOutput() const;
    void discardPendingOutputFrame();
    ShengHwcEglBackend *eglBackend() const;
    void clearEglBackend(ShengHwcEglBackend *backend);
    ShengHwcInputBackend *inputBackend() const;
    void clearInputBackend(ShengHwcInputBackend *backend);

    bool sendPresentFrame(uint32_t slotIndex, const QRect &damage, KWin::FileDescriptor &&renderFenceFd);
    bool sendRegisterDirectBuf(uint32_t bufId, uint32_t width, uint32_t height, uint32_t drmFormat,
                               uint32_t strideBytes, uint32_t offsetBytes, uint64_t drmModifier, int dmabufFd);
    bool sendUnregisterDirectBuf(uint32_t bufId);
    bool sendPresentDirectBuf(uint32_t bufId, const QRect &damage);
    bool sendPresentLayers(const ShwcPresentLayers &layers);
    bool sendCursorUpdate(bool visible, int32_t x, int32_t y, uint32_t slotIndex,
                          bool hasNewBuffer, KWin::FileDescriptor &&renderFenceFd);
    bool sendSetNightLight(bool active, uint32_t temperature, float r, float g, float b);
    bool sendClipboardNotify(const QByteArray &utf8Text);
    void pingWakeSocket(char marker = 'W');
    void notifyUserActivity();

Q_SIGNALS:
    void clipboardSetRequested(const QByteArray &utf8Text);

private:
    struct PendingTxMessage {
        QByteArray bytes;
        size_t bytesSent = 0;
        std::deque<int> fds;
        bool fdsSent = false;
    };

    bool startDisplaySocket();
    void stopDisplaySocket();
    void acceptClient();
    void closeClient();
    void onClientReadable();
    void onClientWritable();
    void processRxBuffer();
    void dispatchMessage(const ShwcMsgHeader &hdr, const uint8_t *payload, size_t payloadLen, const int *fds, size_t fdCount);

    void handleSwapchainInit(const ShwcSwapchainInit &init, const int *fds, size_t fdCount);
    void handleReleaseSlot(uint32_t slotIndex, int releaseFenceFd);
    void handleDirectBufAck(uint32_t bufId, uint32_t status);
    void handleReleaseDirectBuf(uint32_t bufId, int releaseFenceFd);
    void handleCursorInit(const ShwcCursorInit &init, const int *fds, size_t fdCount);
    void handleCursorRelease(uint32_t slotIndex, int releaseFenceFd);
    void handleTouchEvent(const ShwcTouchEvent &ev);
    void handleUnlockedKeyMouse(const ShwcUnlockedKeyMouse &ev);

    bool queueMessage(uint16_t type, const void *payload, uint32_t len, const int *fds, size_t fdCount);
    bool queueMessageOwnedFd(uint16_t type, const void *payload, uint32_t len, int ownedFd);
    void flushTxQueue();

    QSize m_initialSize;
    qreal m_initialScale;
    int m_initialRefreshMhz;

    std::unique_ptr<KWin::DrmDevice> m_drmDevice;
    std::unique_ptr<KWin::EglDisplay> m_eglDisplay;

    ShengHwcOutput *m_output = nullptr;
    QList<KWin::Output *> m_outputs;
    ShengHwcEglBackend *m_eglBackend = nullptr;
    ShengHwcInputBackend *m_inputBackend = nullptr;

    int m_listenFd = -1;
    std::unique_ptr<QSocketNotifier> m_listenNotifier;

    int m_clientFd = -1;
    std::unique_ptr<QSocketNotifier> m_clientReadNotifier;
    std::unique_ptr<QSocketNotifier> m_clientWriteNotifier;

    QByteArray m_rxBuffer;
    size_t m_rxOffset = 0;
    std::deque<int> m_rxFds;
    std::deque<PendingTxMessage> m_txQueue;
    int m_wakeSockFd = -1;
};

} // namespace sheng_hwc
