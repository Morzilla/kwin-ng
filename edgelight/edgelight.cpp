// SPDX-License-Identifier: GPL-2.0-or-later
// NG Edge Light: when a window takes the focus, a light runs once round its edge, from the middle of the top (where
// Breeze NG Aurora's line of light is) all the way round and back, and fades there into that line.
//
// Asked for 2026-12-18, after the outline of light of Aurora's glass (Breeze NG, ng/auroralights.h): "il filo di luce
// lo puoi mettere che corre lungo tutto il perimetro della finestra?", a light that runs round. A window's own program
// paints its sides and its foot, the decoration only the title bar: one light running round both, in step, can only
// be drawn by the compositor, over the window.
//
// The light has the colours of the outline under it, the accent's gradient, whiter towards its head.
// Only with the look Aurora and a glass with thickness (breezengrc [Common] Variant, AuroraThickness), as the outline
// it runs on; [Common] AuroraEdgeLight=false switches it off. Each frame of the run draws the lit part of the edge
// alone into a small picture, over the window, in its place in the stacking order (windows above it cover it).
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effect.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <opengl/gltexture.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <window.h>

#include <KConfigGroup>
#include <KSharedConfig>

#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace KWin
{

class EdgeLightEffect : public Effect
{
public:
    EdgeLightEffect()
    {
        readLook();
        connect(effects, &EffectsHandler::windowActivated, this, [this](EffectWindow *w) {
            run(w);
        });
        connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *w) {
            m_runs.remove(w);
        });
    }

    static bool supported()
    {
        return effects->isOpenGLCompositing();
    }

    bool isActive() const override
    {
        return !m_runs.isEmpty();
    }

    void reconfigure(ReconfigureFlags) override
    {
        readLook();
    }

    bool paintWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, int mask, const Region &deviceRegion, WindowPaintData &data) override
    {
        const bool painted = effects->paintWindow(renderTarget, viewport, w, mask, deviceRegion, data);
        const auto found = m_runs.find(w);
        if (found == m_runs.end()) {
            return painted;
        }
        const qreal t = found->elapsed() / qreal(Length);
        if (t >= 1.0 || w->isDeleted() || w->isMinimized()) {
            m_runs.erase(found);
            QTimer::singleShot(0, this, [w] {
                if (!w->isDeleted()) {
                    w->addRepaintFull();
                }
            });
            return painted;
        }
        // (not over a window that another effect is moving or scaling: the light would run where it is not)
        if (!(mask & PAINT_WINDOW_TRANSFORMED)) {
            light(renderTarget, viewport, w, t, data.opacity());
        }
        QTimer::singleShot(0, this, [this, w] {
            if (m_runs.contains(w)) {
                w->addRepaintFull();
            }
        });
        return painted;
    }

private:
    static constexpr int Length = 1300; // ms for the lap

    void readLook()
    {
        KSharedConfig::Ptr config = KSharedConfig::openConfig(QStringLiteral("breezengrc"));
        config->reparseConfiguration();
        const KConfigGroup common = config->group(QStringLiteral("Common"));
        m_on = common.readEntry("Variant", QString()) == QLatin1String("Aurora") && common.readEntry("AuroraThickness", 0) > 0
            && common.readEntry("AuroraEdgeLight", true);
        // the colours of the outline it runs on (Breeze NG, ng/auroralights.h, auroraEdgeColours): the accent on the
        // left, the second colour on the right
        KSharedConfig::Ptr globals = KSharedConfig::openConfig(QStringLiteral("kdeglobals"));
        globals->reparseConfiguration();
        QColor accent = globals->group(QStringLiteral("General")).readEntry("AccentColor", QColor());
        if (!accent.isValid()) {
            accent = globals->group(QStringLiteral("Colors:Selection")).readEntry("BackgroundNormal", QColor(61, 174, 233));
        }
        const QColor window = globals->group(QStringLiteral("Colors:Window")).readEntry("BackgroundNormal", QColor(32, 35, 38));
        const bool dark = window.lightnessF() < 0.5;
        const QColor chosen(common.readEntry("AuroraSecondAccent", QString()));
        const qreal hue = accent.hslHueF() < 0 ? 0.58 : accent.hslHueF();
        const qreal saturation = accent.hslSaturationF() < 0.15 ? accent.hslSaturationF() : std::clamp(accent.hslSaturationF() * 1.3, 0.55, 0.90);
        const qreal lightness = dark ? 0.68 : 0.52;
        qreal other = std::fmod(hue + 0.17, 1.0);
        if (chosen.isValid() && chosen.hslHueF() >= 0) {
            const qreal apart = std::abs(chosen.hslHueF() - hue);
            if (std::min(apart, 1.0 - apart) > 0.05) {
                other = chosen.hslHueF();
            }
        }
        m_left = QColor::fromHslF(hue, saturation, lightness);
        m_right = QColor::fromHslF(other, saturation, lightness);
    }

    // the outline's colour at x (0 to 1 across the window), towards white by t
    QColor tone(qreal x, qreal t, qreal alpha) const
    {
        const qreal r = m_left.redF() + (m_right.redF() - m_left.redF()) * x;
        const qreal g = m_left.greenF() + (m_right.greenF() - m_left.greenF()) * x;
        const qreal b = m_left.blueF() + (m_right.blueF() - m_left.blueF()) * x;
        return QColor::fromRgbF(r + (1 - r) * t, g + (1 - g) * t, b + (1 - b) * t, std::clamp(alpha, 0.0, 1.0));
    }

    void run(EffectWindow *w)
    {
        readLook(); // (cheap, and the settings may have changed since)
        if (!m_on || !w || w->isDeleted() || !(w->isNormalWindow() || w->isDialog()) || w->isFullScreen() || w->isMinimized()) {
            return;
        }
        QElapsedTimer since;
        since.start();
        m_runs.insert(w, since);
        w->addRepaintFull();
    }

    // the lit part of the edge at t (0 to 1 of the lap), drawn over the window
    void light(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, qreal t, qreal opacity)
    {
        Q_UNUSED(renderTarget)
        const RectF frame = w->frameGeometry();
        if (frame.width() < 40 || frame.height() < 40) {
            return;
        }
        const bool maximized = w->window() && w->window()->maximizeMode() == MaximizeFull;
        const qreal radius = maximized ? 0.0 : 14.0; // (Breeze NG's windows, as the outline of ng/auroralights.h)
        const QRectF outline(0.5, 0.5, frame.width() - 1.0, frame.height() - 1.0);
        QPainterPath path;
        path.addRoundedRect(outline, radius, radius);
        // where the lap starts: the middle of the top
        qreal start = 0;
        qreal best = 1e9;
        for (int i = 0; i < 400; ++i) {
            const QPointF p = path.pointAtPercent(i / 400.0);
            const qreal d = std::abs(p.y() - outline.top()) * 10 + std::abs(p.x() - outline.center().x());
            if (d < best) {
                best = d;
                start = i / 400.0;
            }
        }
        // the run: quick off and slowing into its end; the light comes up at the start and fades into the top's line
        const qreal eased = 1.0 - std::pow(1.0 - t, 2.2);
        const qreal head = start + eased;
        const qreal tail = 0.20 * (0.4 + 0.6 * std::sin(std::min(t, 1.0) * M_PI)); // (of the lap; longest half-way)
        const qreal strength = std::min(1.0, t / 0.08) * std::min(1.0, (1.0 - t) / 0.30) * opacity;
        if (strength <= 0.01) {
            return;
        }
        // the points of the lit part, tail to head
        const int count = 90;
        QList<QPointF> points;
        points.reserve(count + 1);
        for (int i = 0; i <= count; ++i) {
            qreal at = head - tail + tail * i / count;
            at -= std::floor(at);
            points.append(path.pointAtPercent(at));
        }
        QRectF box;
        for (const QPointF &p : std::as_const(points)) {
            box = box.isNull() ? QRectF(p, QSizeF(1, 1)) : box.united(QRectF(p, QSizeF(1, 1)));
        }
        const qreal margin = 10;
        box.adjust(-margin, -margin, margin, margin);
        const RectF place(frame.x() + box.x(), frame.y() + box.y(), box.width(), box.height());
        const Rect device = viewport.mapToDeviceCoordinatesAligned(place);
        if (device.width() < 1 || device.height() < 1) {
            return;
        }
        const qreal scale = viewport.scale();
        QImage picture(device.width(), device.height(), QImage::Format_ARGB32_Premultiplied);
        picture.fill(Qt::transparent);
        {
            QPainter painter(&picture);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.scale(device.width() / box.width(), device.height() / box.height());
            painter.translate(-box.topLeft());
            const auto across = [&](const QPointF &p) {
                return std::clamp((p.x() - outline.left()) / std::max(1.0, outline.width()), 0.0, 1.0);
            };
            for (int i = 1; i < points.size(); ++i) {
                const qreal f = i / qreal(count); // (0 at the tail's end, 1 at the head)
                const qreal a = strength * f * f;
                const qreal x = across(points[i]);
                // a soft glow round it in the outline's colour, and the bright line, whiter towards the head
                painter.setPen(QPen(tone(x, 0.2, 0.22 * a), 6.0, Qt::SolidLine, Qt::RoundCap));
                painter.drawLine(points[i - 1], points[i]);
                painter.setPen(QPen(tone(x, 0.25 + 0.6 * f * f, 0.95 * a), 1.4, Qt::SolidLine, Qt::RoundCap));
                painter.drawLine(points[i - 1], points[i]);
            }
            // the head: a small bloom
            QRadialGradient bloom(points.last(), 7.0);
            bloom.setColorAt(0, tone(across(points.last()), 0.6, 0.60 * strength));
            bloom.setColorAt(1, tone(across(points.last()), 0.6, 0));
            painter.setPen(Qt::NoPen);
            painter.setBrush(bloom);
            painter.drawEllipse(points.last(), 7.0, 7.0);
        }
        Q_UNUSED(scale)
        // (for tests: NG_EDGELIGHT_DUMP=folder keeps a picture of the light half-way round)
        if (const QString dump = qEnvironmentVariable("NG_EDGELIGHT_DUMP"); !dump.isEmpty() && t > 0.45 && !m_dumped) {
            m_dumped = true;
            picture.save(dump + QStringLiteral("/edgelight.png"));
        }
        std::unique_ptr<GLTexture> texture = GLTexture::upload(picture);
        if (!texture) {
            return;
        }
        ShaderBinder binder(ShaderTrait::MapTexture);
        QMatrix4x4 mvp = viewport.projectionMatrix();
        mvp.translate(device.x(), device.y());
        binder.shader()->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, mvp);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        texture->render(QSizeF(device.width(), device.height()));
        glDisable(GL_BLEND);
    }

    bool m_on = false;
    bool m_dumped = false;
    QColor m_left = QColor(61, 174, 233);
    QColor m_right = QColor(61, 174, 233);
    QHash<EffectWindow *, QElapsedTimer> m_runs;
};

KWIN_EFFECT_FACTORY_SUPPORTED(EdgeLightEffect, "metadata.json", return EdgeLightEffect::supported();)

}

#include "edgelight.moc"
