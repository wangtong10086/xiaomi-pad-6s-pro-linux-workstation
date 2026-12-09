#include "sheng_hwc_input.h"

#include "sheng_hwc_backend.h"
#include "sheng_hwc_output.h"

#include "core/output.h"
#include "cursor.h"
#include "input.h"
#include "keyboard_input.h"
#include "wayland/clientconnection.h"
#include "wayland/seat.h"
#include "wayland/surface.h"
#include "wayland/textinput_v1.h"
#include "wayland/textinput_v2.h"
#include "wayland/textinput_v3.h"
#include "wayland_server.h"
#include "xkb.h"

#include <QSocketNotifier>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <linux/input-event-codes.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace sheng_hwc {

namespace {

uint64_t steadyNowUs()
{
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch());
    return static_cast<uint64_t>(std::max<int64_t>(0, us.count()));
}

} // namespace

class ShengTabletTool : public KWin::InputDeviceTabletTool
{
public:
    explicit ShengTabletTool(QObject *parent = nullptr)
        : KWin::InputDeviceTabletTool(parent)
    {
    }

    quint64 serialId() const override
    {
        return 1;
    }

    quint64 uniqueId() const override
    {
        return 1;
    }

    Type type() const override
    {
        return Pen;
    }

    QList<Capability> capabilities() const override
    {
        return {Tilt, Pressure};
    }
};

class ShengInputDevice : public KWin::InputDevice
{
public:
    enum Capability {
        CapKeyboard = 1 << 0,
        CapPointer = 1 << 1,
        CapTouch = 1 << 2,
        CapTabletTool = 1 << 3,
    };

    ShengInputDevice(QString name, quint32 caps, QObject *parent = nullptr)
        : KWin::InputDevice(parent)
        , m_name(std::move(name))
        , m_caps(caps)
    {
    }

    QString name() const override
    {
        return m_name;
    }

    bool isEnabled() const override
    {
        return m_enabled;
    }

    void setEnabled(bool enabled) override
    {
        m_enabled = enabled;
    }

    bool isKeyboard() const override
    {
        return (m_caps & CapKeyboard) != 0;
    }

    bool isPointer() const override
    {
        return (m_caps & CapPointer) != 0;
    }

    bool isTouchpad() const override
    {
        return false;
    }

    bool isTouch() const override
    {
        return (m_caps & CapTouch) != 0;
    }

    bool isTabletTool() const override
    {
        return (m_caps & CapTabletTool) != 0;
    }

    bool isTabletPad() const override
    {
        return false;
    }

    bool isTabletModeSwitch() const override
    {
        return false;
    }

    bool isLidSwitch() const override
    {
        return false;
    }

private:
    QString m_name;
    quint32 m_caps = 0;
    bool m_enabled = true;
};

ShengHwcInputBackend::ShengHwcInputBackend(ShengHwcBackend *backend, QObject *parent)
    : KWin::InputBackend(parent)
    , m_backend(backend)
    , m_keyboard(std::make_unique<ShengInputDevice>(QStringLiteral("Sheng Virtual Keyboard"), ShengInputDevice::CapKeyboard))
    , m_pointer(std::make_unique<ShengInputDevice>(QStringLiteral("Sheng Virtual Pointer"), ShengInputDevice::CapPointer))
    , m_touch(std::make_unique<ShengInputDevice>(QStringLiteral("Sheng Virtual Touch"), ShengInputDevice::CapTouch))
    , m_tablet(std::make_unique<ShengInputDevice>(QStringLiteral("Sheng Virtual Stylus"), ShengInputDevice::CapTabletTool))
    , m_tabletTool(std::make_unique<ShengTabletTool>())
{
    m_reconnectTimer.setSingleShot(false);
    m_reconnectTimer.setInterval(1000);
    connect(&m_reconnectTimer, &QTimer::timeout, this, &ShengHwcInputBackend::tryConnectInputMux);
}

ShengHwcInputBackend::~ShengHwcInputBackend()
{
    releaseAllUnlockedInputs();
    setTouchCursorHidden(false);
    disconnectInputMux();
    if (m_backend) {
        m_backend->clearInputBackend(this);
    }

    Q_EMIT deviceRemoved(m_tablet.get());
    Q_EMIT deviceRemoved(m_touch.get());
    Q_EMIT deviceRemoved(m_pointer.get());
    Q_EMIT deviceRemoved(m_keyboard.get());
}

void ShengHwcInputBackend::initialize()
{
    if (auto *out = m_backend->primaryOutput()) {
        m_touch->setOutputName(out->name());
        m_tablet->setOutputName(out->name());
    }

    Q_EMIT deviceAdded(m_keyboard.get());
    Q_EMIT deviceAdded(m_pointer.get());
    Q_EMIT deviceAdded(m_touch.get());
    Q_EMIT deviceAdded(m_tablet.get());

    tryConnectInputMux();
    if (m_inputFd < 0) {
        m_reconnectTimer.start();
    }
}

void ShengHwcInputBackend::tryConnectInputMux()
{
    if (m_inputFd >= 0) {
        return;
    }

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (std::strlen(kInputSocketPath) >= sizeof(addr.sun_path)) {
        ::close(fd);
        return;
    }
    std::strcpy(addr.sun_path, kInputSocketPath);

    if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return;
    }

    const char role = 'K';
    if (::send(fd, &role, 1, MSG_NOSIGNAL) != 1) {
        ::close(fd);
        return;
    }

    m_inputFd = fd;
    m_reconnectTimer.stop();
    m_inputNotifier = std::make_unique<QSocketNotifier>(m_inputFd, QSocketNotifier::Read, this);
    connect(m_inputNotifier.get(), &QSocketNotifier::activated, this, &ShengHwcInputBackend::onInputMuxReadable);
}

void ShengHwcInputBackend::disconnectInputMux()
{
    m_rxBuffer.clear();
    if (m_inputNotifier) {
        m_inputNotifier->setEnabled(false);
        m_inputNotifier.reset();
    }
    if (m_inputFd >= 0) {
        ::close(m_inputFd);
        m_inputFd = -1;
    }
    releaseAllMuxInputs();
}

void ShengHwcInputBackend::onInputMuxReadable()
{
    uint8_t buf[4096];
    bool closed = false;

    while (m_inputFd >= 0) {
        const ssize_t n = ::recv(m_inputFd, buf, sizeof(buf), 0);
        if (n > 0) {
            m_rxBuffer.append(reinterpret_cast<const char *>(buf), static_cast<qsizetype>(n));
        } else if (n == 0) {
            closed = true;
            break;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            closed = true;
            break;
        }
    }

    qsizetype offset = 0;
    const qsizetype pktSize = static_cast<qsizetype>(sizeof(ShwcInputPacket));
    bool pointerFrameDirty = false;
    bool dispatchedAny = false;

    while (m_rxBuffer.size() - offset >= pktSize) {
        ShwcInputPacket pkt{};
        std::memcpy(&pkt, m_rxBuffer.constData() + offset, sizeof(pkt));
        if (pkt.magic != kInputMagic) {
            qWarning("ShengHwcInputBackend: bad ShwcInputPacket magic 0x%x; reconnecting input.sock", pkt.magic);
            closed = true;
            break;
        }
        offset += pktSize;
        dispatchedAny = true;
        dispatchInputPacket(pkt, true, &pointerFrameDirty);
    }

    if (offset > 0) {
        if (offset >= m_rxBuffer.size()) {
            m_rxBuffer.clear();
        } else {
            m_rxBuffer.remove(0, offset);
        }
    }

    if (pointerFrameDirty && m_pointer) {
        Q_EMIT m_pointer->pointerFrame(m_pointer.get());
    }

    if (dispatchedAny && m_backend) {
        m_backend->notifyUserActivity();
        const uint64_t nowUs = steadyNowUs();
        if (nowUs >= m_lastInputBoostPingUs + 100'000ULL) {
            m_lastInputBoostPingUs = nowUs;
            m_backend->pingWakeSocket('I');
        }
    }

    if (closed) {
        disconnectInputMux();
        m_reconnectTimer.start();
    }
}

QPointF ShengHwcInputBackend::normToOutputGlobal(KWin::Output *output, float xNorm, float yNorm) const
{
    KWin::Output *effectiveOutput = output ? output : m_backend->primaryOutput();
    const QRectF geo = effectiveOutput ? effectiveOutput->geometryF() : QRectF(0.0, 0.0, 1524.0, 1016.0);
    const qreal nx = std::clamp(static_cast<qreal>(xNorm), 0.0, 1.0);
    const qreal ny = std::clamp(static_cast<qreal>(yNorm), 0.0, 1.0);
    const qreal maxX = std::max(geo.left(), geo.right() - 0.5);
    const qreal maxY = std::max(geo.top(), geo.bottom() - 0.5);
    return QPointF(std::clamp(geo.left() + nx * geo.width(), geo.left(), maxX),
                   std::clamp(geo.top() + ny * geo.height(), geo.top(), maxY));
}

void ShengHwcInputBackend::setTouchCursorHidden(bool hidden)
{
    if (m_cursorHiddenByTouch == hidden) {
        return;
    }
    KWin::Cursors *cursors = KWin::Cursors::self();
    if (!cursors) {
        return;
    }
    if (hidden) {
        cursors->hideCursor();
        m_cursorHiddenByTouch = true;
    } else {
        m_cursorHiddenByTouch = false;
        cursors->showCursor();
    }
}

std::chrono::microseconds ShengHwcInputBackend::resolveTimeUs(uint64_t timeUsec) const
{
    const uint64_t nowUs = steadyNowUs();
    uint64_t us = nowUs;
    if (timeUsec > 0) {
        const uint64_t diff = (timeUsec > nowUs) ? (timeUsec - nowUs) : (nowUs - timeUsec);
        if (diff <= 1'000'000ULL) {
            us = timeUsec;
        }
    }
    if (us < m_lastInputTimeUs) {
        us = m_lastInputTimeUs;
    } else {
        m_lastInputTimeUs = us;
    }
    return std::chrono::microseconds(static_cast<int64_t>(us));
}

bool ShengHwcInputBackend::isModifierKeyCode(quint32 code)
{
    switch (code) {
    case KEY_LEFTCTRL:
    case KEY_RIGHTCTRL:
    case KEY_LEFTALT:
    case KEY_RIGHTALT:
    case KEY_LEFTMETA:
    case KEY_RIGHTMETA:
    case KEY_LEFTSHIFT:
    case KEY_RIGHTSHIFT:
        return true;
    default:
        return false;
    }
}

bool ShengHwcInputBackend::isKeyDownUnified(quint32 code) const
{
    return m_muxKeysDown.count(code) > 0 || m_unlockedKeysDown.count(code) > 0;
}

bool ShengHwcInputBackend::isButtonDownUnified(quint32 btn) const
{
    return m_muxButtonsDown.count(btn) > 0 || m_unlockedButtonsDown.count(btn) > 0;
}

void ShengHwcInputBackend::resyncClearedXkbModifiersIfIdle()
{
    if (!m_muxKeysDown.empty() || !m_unlockedKeysDown.empty()) {
        return;
    }
    if (!KWin::input() || !KWin::input()->keyboard() || !KWin::input()->keyboard()->xkb()) {
        return;
    }
    KWin::Xkb *xkb = KWin::input()->keyboard()->xkb();
    if (xkb->depressedModifiers() != KWin::Xkb::NoModifier ||
        xkb->latchedModifiers() != KWin::Xkb::NoModifier) {
        xkb->updateModifiers(0, 0, xkb->modifierState().locked, xkb->currentLayout());
    }
}

void ShengHwcInputBackend::handleKeyEventFromSource(std::set<quint32> &sourceSet,
                                                    std::set<quint32> &otherSet,
                                                    quint32 code,
                                                    int32_t value,
                                                    std::chrono::microseconds ts)
{
    if (code == 0 || !m_keyboard) {
        return;
    }
    if (value == 1) {
        const bool wasDown = isKeyDownUnified(code);
        sourceSet.insert(code);
        if (!wasDown) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
        }
    } else if (value == 0) {
        bool erased = (sourceSet.erase(code) > 0);
        if (!erased) {
            // Cross-path release recovery: if a key/modifier was pressed on path A and released
            // on path B across a grab/focus transition, still release it so XKB never sticks.
            erased = (otherSet.erase(code) > 0);
        }
        if (erased && !isKeyDownUnified(code)) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
            resyncClearedXkbModifiersIfIdle();
        }
    } else if (value == 2) {
        if (isKeyDownUnified(code)) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Repeated, ts, m_keyboard.get());
        }
    }
}

void ShengHwcInputBackend::handleButtonEventFromSource(std::set<quint32> &sourceSet,
                                                       std::set<quint32> &otherSet,
                                                       quint32 btn,
                                                       bool pressed,
                                                       std::chrono::microseconds ts)
{
    if (btn == 0 || !m_pointer) {
        return;
    }
    if (pressed) {
        const bool wasDown = isButtonDownUnified(btn);
        sourceSet.insert(btn);
        if (!wasDown) {
            Q_EMIT m_pointer->pointerButtonChanged(btn, KWin::PointerButtonState::Pressed, ts, m_pointer.get());
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
    } else {
        bool erased = (sourceSet.erase(btn) > 0);
        if (!erased) {
            erased = (otherSet.erase(btn) > 0);
        }
        if (erased && !isButtonDownUnified(btn)) {
            Q_EMIT m_pointer->pointerButtonChanged(btn, KWin::PointerButtonState::Released, ts, m_pointer.get());
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
    }
}

void ShengHwcInputBackend::releaseKeySetOrdered(std::set<quint32> &sourceSet,
                                                const std::set<quint32> &otherSet,
                                                std::chrono::microseconds ts)
{
    if (sourceSet.empty() || !m_keyboard) {
        return;
    }
    const auto keys = sourceSet;
    sourceSet.clear();
    // Pass 1: release non-modifier keys first so modifiers stay intact during chord teardown.
    for (quint32 code : keys) {
        if (!isModifierKeyCode(code) && otherSet.count(code) == 0) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
        }
    }
    // Pass 2: release modifier keys last.
    for (quint32 code : keys) {
        if (isModifierKeyCode(code) && otherSet.count(code) == 0) {
            Q_EMIT m_keyboard->keyChanged(code, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
        }
    }
    resyncClearedXkbModifiersIfIdle();
}

void ShengHwcInputBackend::releaseAllMuxInputs()
{
    const auto ts = resolveTimeUs(0);
    releaseKeySetOrdered(m_muxKeysDown, m_unlockedKeysDown, ts);

    if (!m_muxButtonsDown.empty() && m_pointer) {
        const auto buttons = m_muxButtonsDown;
        m_muxButtonsDown.clear();
        bool emitted = false;
        for (quint32 btn : buttons) {
            if (m_unlockedButtonsDown.count(btn) == 0) {
                Q_EMIT m_pointer->pointerButtonChanged(btn, KWin::PointerButtonState::Released, ts, m_pointer.get());
                emitted = true;
            }
        }
        if (emitted) {
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
    }

    if (m_tablet && m_tabletTool &&
        (m_tabletBtn1 || m_tabletBtn2 || m_tabletTipDown || m_tabletInProximity)) {
        const QPointF pos = normToOutputGlobal(m_backend ? m_backend->primaryOutput() : nullptr, 0.5f, 0.5f);
        if (m_tabletBtn1) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS, false, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn1 = false;
        }
        if (m_tabletBtn2) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS2, false, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn2 = false;
        }
        if (m_tabletTipDown) {
            Q_EMIT m_tablet->tabletToolTipEvent(pos, 0.0, 0.0, 0.0, 0.0, 0.0, false, m_tabletInProximity, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletTipDown = false;
        }
        if (m_tabletInProximity) {
            Q_EMIT m_tablet->tabletToolProximityEvent(pos, 0.0, 0.0, 0.0, 0.0, 0.0, false, false, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletInProximity = false;
        }
    }
}

void ShengHwcInputBackend::dispatchInputPacket(const ShwcInputPacket &pkt, bool deferPointerFrame, bool *pointerFrameDirty)
{
    const auto ts = resolveTimeUs(pkt.time_usec);
    KWin::Output *output = m_backend->primaryOutput();

    auto markPointerFrame = [&]() {
        if (deferPointerFrame && pointerFrameDirty) {
            *pointerFrameDirty = true;
        } else if (m_pointer) {
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
    };
    auto flushPendingPointerFrame = [&]() {
        if (deferPointerFrame && pointerFrameDirty && *pointerFrameDirty && m_pointer) {
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
            *pointerFrameDirty = false;
        }
    };

    switch (pkt.type) {
    case SHWC_INPUT_KEY: {
        flushPendingPointerFrame();
        handleKeyEventFromSource(m_muxKeysDown, m_unlockedKeysDown, pkt.code, pkt.value, ts);
        break;
    }
    case SHWC_INPUT_REL_MOTION: {
        setTouchCursorHidden(false);
        const QPointF delta(static_cast<qreal>(pkt.x), static_cast<qreal>(pkt.y));
        Q_EMIT m_pointer->pointerMotion(delta, delta, ts, m_pointer.get());
        markPointerFrame();
        break;
    }
    case SHWC_INPUT_POINTER_BTN: {
        flushPendingPointerFrame();
        setTouchCursorHidden(false);
        handleButtonEventFromSource(m_muxButtonsDown, m_unlockedButtonsDown, pkt.code, pkt.value != 0, ts);
        break;
    }
    case SHWC_INPUT_SCROLL: {
        setTouchCursorHidden(false);
        const auto axis = (pkt.code == 1) ? KWin::PointerAxis::Horizontal : KWin::PointerAxis::Vertical;
        const qreal delta = (axis == KWin::PointerAxis::Horizontal) ? static_cast<qreal>(pkt.x) : static_cast<qreal>(pkt.y);
        const auto source = (pkt.flags == 1) ? KWin::PointerAxisSource::Finger : KWin::PointerAxisSource::Wheel;
        Q_EMIT m_pointer->pointerAxisChanged(axis, delta, pkt.value, source, false, ts, m_pointer.get());
        markPointerFrame();
        break;
    }
    case SHWC_INPUT_ABS_MOTION: {
        setTouchCursorHidden(false);
        const QPointF pos = normToOutputGlobal(output, pkt.x, pkt.y);
        Q_EMIT m_pointer->pointerMotionAbsolute(pos, ts, m_pointer.get());
        markPointerFrame();
        break;
    }
    case SHWC_INPUT_TABLET_TOOL: {
        const QPointF pos = normToOutputGlobal(output, pkt.x, pkt.y);
        const qreal pressure = std::clamp(static_cast<qreal>(pkt.pressure), 0.0, 1.0);
        const qreal tiltX = static_cast<qreal>(pkt.tilt_x);
        const qreal tiltY = static_cast<qreal>(pkt.tilt_y);
        const bool inProx = (pkt.flags & SHWC_TABLET_IN_PROXIMITY) != 0;
        const bool tipDown = (pkt.flags & SHWC_TABLET_TIP_DOWN) != 0;
        const bool btn1 = (pkt.flags & SHWC_TABLET_BTN1) != 0;
        const bool btn2 = (pkt.flags & SHWC_TABLET_BTN2) != 0;

        if (inProx && !m_tabletInProximity) {
            Q_EMIT m_tablet->tabletToolProximityEvent(pos, pressure, tiltX, tiltY, 0.0, 0.0, tipDown, true, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletInProximity = true;
        }
        if (tipDown != m_tabletTipDown) {
            Q_EMIT m_tablet->tabletToolTipEvent(pos, pressure, tiltX, tiltY, 0.0, 0.0, tipDown, inProx, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletTipDown = tipDown;
        }
        if (inProx) {
            Q_EMIT m_tablet->tabletToolAxisEvent(pos, pressure, tiltX, tiltY, 0.0, 0.0, tipDown, inProx, m_tabletTool.get(), ts, m_tablet.get());
        }
        if (btn1 != m_tabletBtn1) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS, btn1, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn1 = btn1;
        }
        if (btn2 != m_tabletBtn2) {
            Q_EMIT m_tablet->tabletToolButtonEvent(BTN_STYLUS2, btn2, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletBtn2 = btn2;
        }
        if (!inProx && m_tabletInProximity) {
            Q_EMIT m_tablet->tabletToolProximityEvent(pos, 0.0, tiltX, tiltY, 0.0, 0.0, false, false, m_tabletTool.get(), ts, m_tablet.get());
            m_tabletInProximity = false;
        }
        break;
    }
    default:
        qWarning("ShengHwcInputBackend: unknown input packet type %u", pkt.type);
        break;
    }
}

void ShengHwcInputBackend::handleTouchEvent(const ShwcTouchEvent &ev, KWin::Output *output)
{
    if (m_backend) {
        m_backend->notifyUserActivity();
    }
    const auto ts = resolveTimeUs(ev.time_ns / 1000ULL);
    switch (ev.action) {
    case SHWC_TOUCH_DOWN:
        setTouchCursorHidden(true);
        m_activeTouchIds.insert(ev.pointer_id);
        Q_EMIT m_touch->touchDown(ev.pointer_id, normToOutputGlobal(output, ev.x_norm, ev.y_norm), ts, m_touch.get());
        break;
    case SHWC_TOUCH_MOVE:
        Q_EMIT m_touch->touchMotion(ev.pointer_id, normToOutputGlobal(output, ev.x_norm, ev.y_norm), ts, m_touch.get());
        break;
    case SHWC_TOUCH_UP:
        m_activeTouchIds.erase(ev.pointer_id);
        Q_EMIT m_touch->touchUp(ev.pointer_id, ts, m_touch.get());
        break;
    case SHWC_TOUCH_CANCEL:
        m_activeTouchIds.clear();
        Q_EMIT m_touch->touchCanceled(m_touch.get());
        break;
    case SHWC_TOUCH_FRAME:
        Q_EMIT m_touch->touchFrame(m_touch.get());
        break;
    default:
        break;
    }
}

void ShengHwcInputBackend::releaseAllUnlockedInputs()
{
    const auto ts = resolveTimeUs(0);
    releaseKeySetOrdered(m_unlockedKeysDown, m_muxKeysDown, ts);

    if (!m_unlockedButtonsDown.empty() && m_pointer) {
        const auto buttons = m_unlockedButtonsDown;
        m_unlockedButtonsDown.clear();
        bool emitted = false;
        for (quint32 btn : buttons) {
            if (m_muxButtonsDown.count(btn) == 0) {
                Q_EMIT m_pointer->pointerButtonChanged(btn, KWin::PointerButtonState::Released, ts, m_pointer.get());
                emitted = true;
            }
        }
        if (emitted) {
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
    }
    if (!m_activeTouchIds.empty() && m_touch) {
        m_activeTouchIds.clear();
        Q_EMIT m_touch->touchCanceled(m_touch.get());
        Q_EMIT m_touch->touchFrame(m_touch.get());
    }
}

void ShengHwcInputBackend::handleUnlockedKeyMouse(const ShwcUnlockedKeyMouse &ev, KWin::Output *output)
{
    if (m_backend) {
        m_backend->notifyUserActivity();
    }
    const auto ts = resolveTimeUs(0);
    switch (ev.kind) {
    case SHWC_UNLOCKED_KEY: {
        if (ev.code_or_btn <= 0) {
            break;
        }
        const quint32 code = static_cast<quint32>(ev.code_or_btn);
        if (ev.state == 1 || ev.state == 0) {
            handleKeyEventFromSource(m_unlockedKeysDown, m_muxKeysDown, code, ev.state, ts);
        }
        break;
    }
    case SHWC_UNLOCKED_ABS_MOTION: {
        setTouchCursorHidden(false);
        const QPointF pos = normToOutputGlobal(output, ev.x_norm, ev.y_norm);
        Q_EMIT m_pointer->pointerMotionAbsolute(pos, ts, m_pointer.get());
        Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        break;
    }
    case SHWC_UNLOCKED_BTN: {
        if (ev.code_or_btn <= 0) {
            break;
        }
        setTouchCursorHidden(false);
        const quint32 btn = static_cast<quint32>(ev.code_or_btn);
        handleButtonEventFromSource(m_unlockedButtonsDown, m_muxButtonsDown, btn, ev.state != 0, ts);
        break;
    }
    case SHWC_UNLOCKED_SCROLL: {
        if (ev.axis_v != 0.0f || ev.axis_h != 0.0f) {
            setTouchCursorHidden(false);
        }
        if (ev.axis_v != 0.0f) {
            const qint32 v120 = static_cast<qint32>(std::lround((static_cast<double>(ev.axis_v) / 15.0) * 120.0));
            Q_EMIT m_pointer->pointerAxisChanged(KWin::PointerAxis::Vertical, static_cast<qreal>(ev.axis_v), v120, KWin::PointerAxisSource::Wheel, false, ts, m_pointer.get());
        }
        if (ev.axis_h != 0.0f) {
            const qint32 h120 = static_cast<qint32>(std::lround((static_cast<double>(ev.axis_h) / 15.0) * 120.0));
            Q_EMIT m_pointer->pointerAxisChanged(KWin::PointerAxis::Horizontal, static_cast<qreal>(ev.axis_h), h120, KWin::PointerAxisSource::Wheel, false, ts, m_pointer.get());
        }
        if (ev.axis_v != 0.0f || ev.axis_h != 0.0f) {
            Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        }
        break;
    }
    case SHWC_UNLOCKED_REL_MOTION: {
        setTouchCursorHidden(false);
        const QPointF delta(static_cast<qreal>(ev.x_norm), static_cast<qreal>(ev.y_norm));
        Q_EMIT m_pointer->pointerMotion(delta, delta, ts, m_pointer.get());
        Q_EMIT m_pointer->pointerFrame(m_pointer.get());
        break;
    }
    default:
        break;
    }
}

void ShengHwcInputBackend::emitSyntheticKeyCombo(quint32 evdevCode, bool wantShift, std::chrono::microseconds ts)
{
    if (evdevCode == 0 || !m_keyboard) {
        return;
    }
    const bool leftShiftDown = isKeyDownUnified(KEY_LEFTSHIFT);
    const bool rightShiftDown = isKeyDownUnified(KEY_RIGHTSHIFT);
    const bool anyShiftDown = leftShiftDown || rightShiftDown;
    const bool codeAlreadyDown = isKeyDownUnified(evdevCode);

    bool pressedTempShift = false;
    bool releasedLeftShift = false;
    bool releasedRightShift = false;

    if (wantShift && !anyShiftDown) {
        Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
        pressedTempShift = true;
    } else if (!wantShift && anyShiftDown) {
        // Temporarily unshift held Shift keys so level-0 characters are not mis-mapped to level-1.
        if (leftShiftDown) {
            Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
            releasedLeftShift = true;
        }
        if (rightShiftDown) {
            Q_EMIT m_keyboard->keyChanged(KEY_RIGHTSHIFT, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
            releasedRightShift = true;
        }
    }

    if (codeAlreadyDown) {
        Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
    }
    Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
    if (codeAlreadyDown) {
        Q_EMIT m_keyboard->keyChanged(evdevCode, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    }

    if (pressedTempShift) {
        Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Released, ts, m_keyboard.get());
    }
    if (releasedLeftShift) {
        Q_EMIT m_keyboard->keyChanged(KEY_LEFTSHIFT, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    }
    if (releasedRightShift) {
        Q_EMIT m_keyboard->keyChanged(KEY_RIGHTSHIFT, KWin::KeyboardKeyState::Pressed, ts, m_keyboard.get());
    }
}

void ShengHwcInputBackend::commitText(const QString &text)
{
    if (text.isEmpty()) {
        return;
    }
    if (m_backend) {
        m_backend->notifyUserActivity();
    }

    if (KWin::waylandServer() && KWin::waylandServer()->seat()) {
        KWin::SeatInterface *seat = KWin::waylandServer()->seat();
        KWin::SurfaceInterface *focused = seat->focusedTextInputSurface();
        if (KWin::ClientConnection *client = focused ? focused->client() : nullptr) {
            auto *t3 = seat->textInputV3();
            if (t3 && t3->isEnabled() && t3->clientSupportsTextInput(client)) {
                t3->sendPreEditString(QString(), 0, 0);
                t3->commitString(text);
                t3->done();
                return;
            }
            auto *t2 = seat->textInputV2();
            if (t2 && t2->isEnabled() && t2->clientSupportsTextInput(client)) {
                t2->commitString(text);
                return;
            }
            auto *t1 = seat->textInputV1();
            if (t1 && t1->isEnabled() && t1->clientSupportsTextInput(client)) {
                t1->commitString(text);
                return;
            }
        }
    }

    if (!KWin::input() || !KWin::input()->keyboard() || !KWin::input()->keyboard()->xkb()) {
        qWarning("ShengHwcInputBackend: commitText fallback dropped (%d chars), no xkb", static_cast<int>(text.size()));
        return;
    }

    KWin::Xkb *xkb = KWin::input()->keyboard()->xkb();
    const bool capsLocked = (xkb->lockedModifiers() & KWin::Xkb::Lock) != KWin::Xkb::NoModifier;
    const auto ts = resolveTimeUs(0);

    const QList<uint> ucs4 = text.toUcs4();
    for (uint cp : ucs4) {
        xkb_keysym_t sym = XKB_KEY_NoSymbol;
        if (cp == '\n' || cp == '\r') {
            sym = XKB_KEY_Return;
        } else if (cp == '\t') {
            sym = XKB_KEY_Tab;
        } else if (cp == '\b') {
            sym = XKB_KEY_BackSpace;
        } else if (cp >= 0x20u && cp <= 0x7Eu) {
            sym = static_cast<xkb_keysym_t>(cp);
        } else {
            sym = static_cast<xkb_keysym_t>(0x01000000u | cp);
        }

        if (const auto kc = xkb->keycodeFromKeysym(sym)) {
            const bool isAsciiLetter = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
            const bool wantShift = isAsciiLetter ? ((kc->second == 1) != capsLocked) : (kc->second == 1);
            emitSyntheticKeyCombo(static_cast<quint32>(kc->first), wantShift, ts);
        } else {
            qWarning("ShengHwcInputBackend: unmapped UCS-4 codepoint U+%04X for XKB key fallback", cp);
        }
    }
}

} // namespace sheng_hwc
