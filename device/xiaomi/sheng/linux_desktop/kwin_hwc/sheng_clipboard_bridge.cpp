#include "sheng_clipboard_bridge.h"

#include "sheng_hwc_backend.h"

#include "wayland/abstract_data_source.h"
#include "wayland/display.h"
#include "wayland/seat.h"

#include <QCryptographicHash>
#include <QSocketNotifier>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <unistd.h>

namespace sheng_hwc {

namespace {

constexpr qsizetype kMaxClipboardBytes = 1024 * 1024;

QByteArray sha256Of(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
}

QString pickTextMimeType(const QStringList &mimes)
{
    static const QStringList kPreferred = {
        QStringLiteral("text/plain;charset=utf-8"),
        QStringLiteral("text/plain;charset=UTF-8"),
        QStringLiteral("UTF8_STRING"),
        QStringLiteral("text/plain"),
        QStringLiteral("TEXT"),
    };
    for (const QString &pref : kPreferred) {
        if (mimes.contains(pref)) {
            return pref;
        }
    }
    return QString();
}

class ClipboardPipeReader : public QObject
{
public:
    ClipboardPipeReader(int readFd, std::function<void(QByteArray)> onComplete, QObject *parent)
        : QObject(parent)
        , m_fd(readFd)
        , m_onComplete(std::move(onComplete))
        , m_notifier(m_fd, QSocketNotifier::Read, this)
        , m_timeout(this)
    {
        connect(&m_notifier, &QSocketNotifier::activated, this, &ClipboardPipeReader::onReadable);
        m_timeout.setSingleShot(true);
        m_timeout.setInterval(2000);
        connect(&m_timeout, &QTimer::timeout, this, &ClipboardPipeReader::finishWithoutData);
        m_timeout.start();
    }

    ~ClipboardPipeReader() override
    {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

private:
    void onReadable()
    {
        uint8_t buf[4096];
        bool eof = false;
        while (m_fd >= 0) {
            const ssize_t n = ::read(m_fd, buf, sizeof(buf));
            if (n > 0) {
                const qsizetype allow = std::min<qsizetype>(static_cast<qsizetype>(n), kMaxClipboardBytes - m_acc.size());
                if (allow > 0) {
                    m_acc.append(reinterpret_cast<const char *>(buf), allow);
                }
                if (m_acc.size() >= kMaxClipboardBytes) {
                    eof = true;
                    break;
                }
            } else if (n == 0) {
                eof = true;
                break;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                eof = true;
                break;
            }
        }

        if (eof && !m_finished) {
            m_finished = true;
            m_notifier.setEnabled(false);
            m_timeout.stop();
            ::close(m_fd);
            m_fd = -1;
            if (m_onComplete) {
                m_onComplete(std::move(m_acc));
            }
            deleteLater();
        }
    }

    void finishWithoutData()
    {
        if (m_finished) {
            return;
        }
        m_finished = true;
        m_notifier.setEnabled(false);
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
        deleteLater();
    }

    int m_fd = -1;
    std::function<void(QByteArray)> m_onComplete;
    QByteArray m_acc;
    QSocketNotifier m_notifier;
    QTimer m_timeout;
    bool m_finished = false;
};

} // namespace

class ShengClipboardDataSource : public KWin::AbstractDataSource
{
public:
    explicit ShengClipboardDataSource(QByteArray utf8Data, QObject *parent = nullptr)
        : KWin::AbstractDataSource(parent)
        , m_data(std::move(utf8Data))
        , m_mimes{
              QStringLiteral("text/plain;charset=utf-8"),
              QStringLiteral("text/plain"),
              QStringLiteral("UTF8_STRING"),
              QStringLiteral("TEXT"),
          }
    {
    }

    ~ShengClipboardDataSource() override
    {
        Q_EMIT aboutToBeDestroyed();
    }

    QStringList mimeTypes() const override
    {
        return m_mimes;
    }

    void requestData(const QString &mimeType, qint32 fd) override
    {
        if (fd < 0) {
            return;
        }

        const char *ptr = m_data.constData();
        qsizetype remaining = m_data.size();
        while (remaining > 0) {
            const ssize_t n = ::write(fd, ptr, static_cast<size_t>(remaining));
            if (n > 0) {
                ptr += n;
                remaining -= n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        ::close(fd);
    }

    void cancel() override
    {
    }

private:
    QByteArray m_data;
    QStringList m_mimes;
};

ShengClipboardBridge::ShengClipboardBridge(KWin::SeatInterface *seat, ShengHwcBackend *backend, QObject *parent)
    : QObject(parent)
    , m_seat(seat)
    , m_backend(backend)
{
    connect(m_seat, &KWin::SeatInterface::selectionChanged, this, &ShengClipboardBridge::onWaylandSelectionChanged);
    connect(m_backend, &ShengHwcBackend::clipboardSetRequested, this, &ShengClipboardBridge::setClipboardFromAndroid);
}

ShengClipboardBridge::~ShengClipboardBridge()
{
    if (m_seat && m_seat->selection() == m_localSource.get()) {
        m_seat->setSelection(nullptr, m_seat->display()->nextSerial());
    }
}

void ShengClipboardBridge::setClipboardFromAndroid(const QByteArray &utf8Text)
{
    if (!m_seat || !m_seat->display()) {
        return;
    }

    const QByteArray newHash = sha256Of(utf8Text);
    if (m_localSource && m_seat->selection() == m_localSource.get() && newHash == m_lastFromAndroidHash) {
        m_lastFromAndroidTimer.restart();
        return;
    }

    m_lastFromAndroidHash = newHash;
    m_lastFromAndroidTimer.restart();

    auto prevSource = std::move(m_localSource);
    auto nextSource = std::make_unique<ShengClipboardDataSource>(utf8Text, this);
    const quint32 serial = m_seat->display()->nextSerial();
    m_localSource = std::move(nextSource);
    m_seat->setSelection(m_localSource.get(), serial);
    if (prevSource) {
        prevSource.release()->deleteLater();
    }
}

void ShengClipboardBridge::onWaylandSelectionChanged(KWin::AbstractDataSource *source)
{
    if (!source || source == m_localSource.get()) {
        return;
    }

    const QString mime = pickTextMimeType(source->mimeTypes());
    if (mime.isEmpty()) {
        return;
    }

    int pipeFds[2]{-1, -1};
    if (::pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC) != 0) {
        qWarning("ShengClipboardBridge: pipe2 failed: %s", std::strerror(errno));
        return;
    }

    source->requestData(mime, pipeFds[1]);

    new ClipboardPipeReader(pipeFds[0], [this](QByteArray payload) {
        const QByteArray hash = sha256Of(payload);
        if (hash == m_lastFromAndroidHash && m_lastFromAndroidTimer.isValid() && m_lastFromAndroidTimer.elapsed() < 2000) {
            return;
        }
        if (hash == m_lastSentToAndroidHash && m_lastSentToAndroidTimer.isValid() && m_lastSentToAndroidTimer.elapsed() < 200) {
            return;
        }
        m_lastSentToAndroidHash = hash;
        m_lastSentToAndroidTimer.restart();
        m_backend->sendClipboardNotify(payload);
    }, this);
}

} // namespace sheng_hwc
