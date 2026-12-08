#pragma once

#include <effect/effect.h>

#include <QDBusVariant>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>
#include <QVector2D>
#include <QVector3D>
#include <QVector4D>

#include <vector>

namespace KWin
{

class NightLightTintEffect : public Effect
{
    Q_OBJECT

public:
    NightLightTintEffect();
    ~NightLightTintEffect() override = default;

    static bool supported();

    void paintScreen(const RenderTarget &renderTarget,
                     const RenderViewport &viewport,
                     int mask,
                     const QRegion &region,
                     Output *screen) override;

    bool isActive() const override;
    int requestedEffectChainPosition() const override;

    static QVector3D temperatureToRgbFactors(quint32 temperature);

private Q_SLOTS:
    void onPropertiesChanged(const QString &interfaceName,
                             const QVariantMap &changedProperties,
                             const QStringList &invalidatedProperties);
    void queryCurrentState();

private:
    void setTemperature(quint32 temperature);
    void updateActiveState(bool running, bool inhibited, quint32 temperature, bool hasTemp);

    quint32 m_temperature = 6500;
    bool m_running = false;
    bool m_inhibited = false;
    bool m_stateSynced = false;
    QVector4D m_tintColor{1.0f, 1.0f, 1.0f, 1.0f};
    QTimer m_initRetryTimer;
    std::vector<QVector2D> m_vertices;
};

} // namespace KWin
