#include "nightlight_tint.h"

#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <effect/globals.h>
#include <opengl/glframebuffer.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <opengl/glvertexbuffer.h>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QMatrix4x4>

#include <algorithm>
#include <array>
#include <epoxy/gl.h>

namespace KWin
{

namespace
{

constexpr quint32 kMinTemp = 1000;
constexpr quint32 kNeutralTemp = 6500;

// 1000K..6500K in 100K increments (matches KWin ColorCorrect / Tanner-Helland whitepoint LUT).
constexpr std::array<std::array<float, 3>, 56> kTempRgbLut = {{
    {1.000000f, 0.181727f, 0.000000f}, // 1000K
    {1.000000f, 0.255037f, 0.000000f}, // 1100K
    {1.000000f, 0.309421f, 0.000000f}, // 1200K
    {1.000000f, 0.353574f, 0.000000f}, // 1300K
    {1.000000f, 0.390915f, 0.000000f}, // 1400K
    {1.000000f, 0.423228f, 0.000000f}, // 1500K
    {1.000000f, 0.451599f, 0.000000f}, // 1600K
    {1.000000f, 0.476759f, 0.000000f}, // 1700K
    {1.000000f, 0.499237f, 0.000000f}, // 1800K
    {1.000000f, 0.519434f, 0.000000f}, // 1900K
    {1.000000f, 0.543601f, 0.086799f}, // 2000K
    {1.000000f, 0.566187f, 0.140655f}, // 2100K
    {1.000000f, 0.587350f, 0.183626f}, // 2200K
    {1.000000f, 0.607245f, 0.221380f}, // 2300K
    {1.000000f, 0.626002f, 0.255919f}, // 2400K
    {1.000000f, 0.643731f, 0.288197f}, // 2500K
    {1.000000f, 0.660523f, 0.318739f}, // 2600K
    {1.000000f, 0.676458f, 0.347868f}, // 2700K
    {1.000000f, 0.691605f, 0.375796f}, // 2800K
    {1.000000f, 0.706024f, 0.402671f}, // 2900K
    {1.000000f, 0.719770f, 0.428602f}, // 3000K
    {1.000000f, 0.732888f, 0.453668f}, // 3100K
    {1.000000f, 0.745421f, 0.477936f}, // 3200K
    {1.000000f, 0.757408f, 0.501457f}, // 3300K
    {1.000000f, 0.768883f, 0.524273f}, // 3400K
    {1.000000f, 0.779877f, 0.546423f}, // 3500K
    {1.000000f, 0.790418f, 0.567937f}, // 3600K
    {1.000000f, 0.800533f, 0.588844f}, // 3700K
    {1.000000f, 0.810246f, 0.609170f}, // 3800K
    {1.000000f, 0.819577f, 0.628937f}, // 3900K
    {1.000000f, 0.828548f, 0.648166f}, // 4000K
    {1.000000f, 0.837177f, 0.666877f}, // 4100K
    {1.000000f, 0.845482f, 0.685088f}, // 4200K
    {1.000000f, 0.853479f, 0.702816f}, // 4300K
    {1.000000f, 0.861182f, 0.720078f}, // 4400K
    {1.000000f, 0.868607f, 0.736888f}, // 4500K
    {1.000000f, 0.875766f, 0.753261f}, // 4600K
    {1.000000f, 0.882672f, 0.769212f}, // 4700K
    {1.000000f, 0.889336f, 0.784752f}, // 4800K
    {1.000000f, 0.895769f, 0.799896f}, // 4900K
    {1.000000f, 0.901982f, 0.814655f}, // 5000K
    {1.000000f, 0.909631f, 0.828382f}, // 5100K
    {1.000000f, 0.917109f, 0.841909f}, // 5200K
    {1.000000f, 0.924418f, 0.855237f}, // 5300K
    {1.000000f, 0.931561f, 0.868369f}, // 5400K
    {1.000000f, 0.938540f, 0.881305f}, // 5500K
    {1.000000f, 0.945357f, 0.894045f}, // 5600K
    {1.000000f, 0.952016f, 0.906590f}, // 5700K
    {1.000000f, 0.958519f, 0.918940f}, // 5800K
    {1.000000f, 0.964871f, 0.931097f}, // 5900K
    {1.000000f, 0.971074f, 0.943060f}, // 6000K
    {1.000000f, 0.977134f, 0.954830f}, // 6100K
    {1.000000f, 0.983052f, 0.966408f}, // 6200K
    {1.000000f, 0.988833f, 0.977795f}, // 6300K
    {1.000000f, 0.994481f, 0.988992f}, // 6400K
    {1.000000f, 1.000000f, 1.000000f}, // 6500K
}};

const QString kService = QStringLiteral("org.kde.KWin");
const QString kPath = QStringLiteral("/org/kde/KWin/NightLight");
const QString kPropsIface = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kNightLightIface = QStringLiteral("org.kde.KWin.NightLight");

} // namespace

NightLightTintEffect::NightLightTintEffect()
{
    m_vertices.reserve(64 * 6);

    QDBusConnection::sessionBus().connect(
        kService,
        kPath,
        kPropsIface,
        QStringLiteral("PropertiesChanged"),
        this,
        SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));

    m_initRetryTimer.setSingleShot(true);
    m_initRetryTimer.setInterval(500);
    connect(&m_initRetryTimer, &QTimer::timeout, this, &NightLightTintEffect::queryCurrentState);

    queryCurrentState();
    m_initRetryTimer.start();
}

bool NightLightTintEffect::supported()
{
    return effects && effects->isOpenGLCompositing();
}

bool NightLightTintEffect::isActive() const
{
    // When hardware Night Light (SurfaceFlinger color transform via sysctrl_helper) is enabled,
    // keep this GL tint pass inactive so KWin emits zero shader passes and keeps direct scanout active.
    static const bool hwNightLight =
        qEnvironmentVariableIntValue("SHENG_HW_NIGHTLIGHT") == 1
        && qEnvironmentVariableIntValue("SHENG_SW_NIGHTLIGHT") != 1;
    if (hwNightLight) {
        return false;
    }

    // Short-circuit completely at neutral temperature, while stopped, or while inhibited
    // so KWin emits zero shader pushes, zero VBO uploads, and zero GL draw calls.
    return m_running && !m_inhibited && m_temperature < kNeutralTemp;
}

int NightLightTintEffect::requestedEffectChainPosition() const
{
    return 10;
}

QVector3D NightLightTintEffect::temperatureToRgbFactors(quint32 temperature)
{
    if (temperature >= kNeutralTemp) {
        return QVector3D(1.0f, 1.0f, 1.0f);
    }
    if (temperature <= kMinTemp) {
        return QVector3D(kTempRgbLut[0][0], kTempRgbLut[0][1], kTempRgbLut[0][2]);
    }
    const quint32 offset = temperature - kMinTemp;
    const size_t idx = std::min<size_t>(offset / 100, kTempRgbLut.size() - 2);
    const float frac = static_cast<float>(offset % 100) / 100.0f;
    const auto &lo = kTempRgbLut[idx];
    const auto &hi = kTempRgbLut[idx + 1];
    return QVector3D(
        lo[0] + (hi[0] - lo[0]) * frac,
        lo[1] + (hi[1] - lo[1]) * frac,
        lo[2] + (hi[2] - lo[2]) * frac);
}

void NightLightTintEffect::setTemperature(quint32 temperature)
{
    const quint32 clamped = std::clamp(temperature, kMinTemp, kNeutralTemp);
    if (m_temperature == clamped) {
        return;
    }
    const bool wasActive = isActive();
    m_temperature = clamped;
    const QVector3D rgb = temperatureToRgbFactors(clamped);
    m_tintColor = QVector4D(rgb.x(), rgb.y(), rgb.z(), 1.0f);
    if (effects && (wasActive || isActive())) {
        effects->addRepaintFull();
    }
}

void NightLightTintEffect::updateActiveState(bool running, bool inhibited, quint32 temperature, bool hasTemp)
{
    const bool wasActive = isActive();
    bool changed = false;

    if (m_running != running) {
        m_running = running;
        changed = true;
    }
    if (m_inhibited != inhibited) {
        m_inhibited = inhibited;
        changed = true;
    }
    if (hasTemp) {
        const quint32 clamped = std::clamp(temperature, kMinTemp, kNeutralTemp);
        if (m_temperature != clamped) {
            m_temperature = clamped;
            const QVector3D rgb = temperatureToRgbFactors(clamped);
            m_tintColor = QVector4D(rgb.x(), rgb.y(), rgb.z(), 1.0f);
            changed = true;
        }
    }

    if (changed && effects && (wasActive || isActive())) {
        effects->addRepaintFull();
    }
}

void NightLightTintEffect::queryCurrentState()
{
    QDBusMessage msg = QDBusMessage::createMethodCall(
        kService, kPath, kPropsIface, QStringLiteral("GetAll"));
    msg << kNightLightIface;

    QDBusPendingCall call = QDBusConnection::sessionBus().asyncCall(msg);
    auto *watcher = new QDBusPendingCallWatcher(call, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        QDBusPendingReply<QVariantMap> reply = *w;
        w->deleteLater();
        if (!reply.isValid()) {
            return;
        }
        m_stateSynced = true;
        m_initRetryTimer.stop();
        const QVariantMap props = reply.value();
        const bool running = props.value(QStringLiteral("running"), m_running).toBool();
        const bool inhibited = props.value(QStringLiteral("inhibited"), m_inhibited).toBool();
        bool ok = false;
        const quint32 temp = props.value(QStringLiteral("currentTemperature")).toUInt(&ok);
        updateActiveState(running, inhibited, temp, ok);
    });
}

void NightLightTintEffect::onPropertiesChanged(const QString &interfaceName,
                                               const QVariantMap &changedProperties,
                                               const QStringList &invalidatedProperties)
{
    if (interfaceName != kNightLightIface) {
        return;
    }

    bool running = m_running;
    bool inhibited = m_inhibited;
    quint32 temp = m_temperature;
    bool hasTemp = false;
    bool needRefresh = !m_stateSynced;

    const auto itRunning = changedProperties.constFind(QStringLiteral("running"));
    if (itRunning != changedProperties.constEnd()) {
        running = itRunning.value().toBool();
    }
    const auto itInhibited = changedProperties.constFind(QStringLiteral("inhibited"));
    if (itInhibited != changedProperties.constEnd()) {
        inhibited = itInhibited.value().toBool();
    }
    const auto itTemp = changedProperties.constFind(QStringLiteral("currentTemperature"));
    if (itTemp != changedProperties.constEnd()) {
        bool ok = false;
        const quint32 v = itTemp.value().toUInt(&ok);
        if (ok) {
            temp = v;
            hasTemp = true;
            // KWin preview() can lower currentTemperature while running is still false.
            if (v < kNeutralTemp && itRunning == changedProperties.constEnd() && !running && !inhibited) {
                running = true;
            }
        }
    } else if (itRunning != changedProperties.constEnd()
               || itInhibited != changedProperties.constEnd()
               || changedProperties.contains(QStringLiteral("enabled"))
               || invalidatedProperties.contains(QStringLiteral("currentTemperature"))) {
        needRefresh = true;
    }

    updateActiveState(running, inhibited, temp, hasTemp);

    if (needRefresh) {
        queryCurrentState();
    }
}

void NightLightTintEffect::paintScreen(const RenderTarget &renderTarget,
                                       const RenderViewport &viewport,
                                       int mask,
                                       const QRegion &region,
                                       Output *screen)
{
    effects->paintScreen(renderTarget, viewport, mask, region, screen);

    if (!isActive() || region.isEmpty()) {
        return;
    }

    GLFramebuffer *fbo = renderTarget.framebuffer();
    if (!fbo) {
        return;
    }
    const QSize fbSize = fbo->size();
    if (fbSize.isEmpty()) {
        return;
    }

    const bool fullScreen = (region == infiniteRegion());
    QRegion mapped;
    if (!fullScreen) {
        mapped = viewport.mapToRenderTarget(region) & QRect(QPoint(0, 0), fbSize);
        if (mapped.isEmpty()) {
            return;
        }
    }

    ShaderBinder binder(ShaderTrait::UniformColor);
    if (!binder.shader()) {
        return;
    }

    static const QMatrix4x4 kIdentity;
    binder.shader()->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, kIdentity);
    binder.shader()->setUniform(GLShader::ColorUniform::Color, m_tintColor);

    GLVertexBuffer *vbo = GLVertexBuffer::streamingBuffer();
    vbo->reset();
    if (fullScreen) {
        static constexpr std::array<QVector2D, 6> kFullscreenQuad = {
            QVector2D(-1.0f, -1.0f), QVector2D( 1.0f, -1.0f), QVector2D( 1.0f,  1.0f),
            QVector2D(-1.0f, -1.0f), QVector2D( 1.0f,  1.0f), QVector2D(-1.0f,  1.0f),
        };
        vbo->setVertices(kFullscreenQuad);
    } else {
        const float invW = 2.0f / static_cast<float>(fbSize.width());
        const float invH = 2.0f / static_cast<float>(fbSize.height());
        m_vertices.clear();
        m_vertices.reserve(static_cast<size_t>(mapped.rectCount()) * 6);
        for (const QRect &r : mapped) {
            const float x0 = static_cast<float>(r.x()) * invW - 1.0f;
            const float x1 = static_cast<float>(r.x() + r.width()) * invW - 1.0f;
            const float yTop = 1.0f - static_cast<float>(r.y()) * invH;
            const float yBot = 1.0f - static_cast<float>(r.y() + r.height()) * invH;
            m_vertices.emplace_back(x0, yBot);
            m_vertices.emplace_back(x1, yBot);
            m_vertices.emplace_back(x1, yTop);
            m_vertices.emplace_back(x0, yBot);
            m_vertices.emplace_back(x1, yTop);
            m_vertices.emplace_back(x0, yTop);
        }
        vbo->setVertices(m_vertices);
    }

    // Single batched multiplicative pass (RGB *= tint, alpha preserved).
    // Avoids glIsEnabled() pipeline state queries and per-rect glScissor draw loops.
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_DST_COLOR, GL_ZERO, GL_ZERO, GL_ONE);
    vbo->render(GL_TRIANGLES);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_BLEND);
}

KWIN_EFFECT_FACTORY_SUPPORTED(NightLightTintEffect,
                              "metadata.json",
                              return NightLightTintEffect::supported();)

} // namespace KWin

#include "nightlight_tint.moc"
