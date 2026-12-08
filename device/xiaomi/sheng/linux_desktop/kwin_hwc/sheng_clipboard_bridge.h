#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>

#include <memory>

namespace KWin
{

class AbstractDataSource;
class SeatInterface;

} // namespace KWin

namespace sheng_hwc
{

class ShengClipboardDataSource;
class ShengHwcBackend;

class ShengClipboardBridge : public QObject
{
    Q_OBJECT

public:
    ShengClipboardBridge(KWin::SeatInterface *seat, ShengHwcBackend *backend, QObject *parent = nullptr);
    ~ShengClipboardBridge() override;

public Q_SLOTS:
    void setClipboardFromAndroid(const QByteArray &utf8Text);

private:
    void onWaylandSelectionChanged(KWin::AbstractDataSource *source);

    KWin::SeatInterface *const m_seat;
    ShengHwcBackend *const m_backend;

    std::unique_ptr<ShengClipboardDataSource> m_localSource;
    QByteArray m_lastFromAndroidHash;
    QElapsedTimer m_lastFromAndroidTimer;
    QByteArray m_lastSentToAndroidHash;
    QElapsedTimer m_lastSentToAndroidTimer;
};

} // namespace sheng_hwc
