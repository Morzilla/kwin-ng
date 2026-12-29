// SPDX-License-Identifier: GPL-2.0-or-later
// NG Edge Light: when a window opens, a light runs once round its edge, from the middle of the top (where Breeze NG
// Aurora's line of light is) all the way round and back; then, for as long as the window is the one in front, a softer
// glow goes on running round it, slowly. A window that takes the focus later gets the glow alone, coming up slowly
// ("non ripetere l'effetto al focus delle finestre, solo all'apertura e se sono in primo piano").
//
// Asked for 2026-12-18, after the outline of light of Aurora's glass (Breeze NG, ng/auroralights.h): "il filo di luce
// lo puoi mettere che corre lungo tutto il perimetro della finestra?", a light that runs round; then "puoi farlo
// continuare anche dopo che è stata aperta la finestra, più lentamente e tipo a glow sui bordi". A window's own program
// paints its sides and its foot, the decoration only the title bar: one light running round both, in step, can only
// be drawn by the compositor, over the window.
//
// The light has the colours of Aurora's outline, the accent's gradient (from the accent on the left to the second
// colour on the right), whiter towards its head. Only with the look Aurora (breezengrc [Common] Variant), with or
// without the glass's thickness and its outline; [Common] AuroraEdgeLight=false switches it off,
// AuroraEdgeLightAnimated=false keeps the still glow round the window in front alone, without the lap and the moving
// light (which keep the compositor painting a little all the time). Both are in Breeze NG's settings, "Windows". Each frame draws only the lit part into a small picture, over the window in its place in the
// stacking order (windows above it cover it), and asks for that part of the screen alone to be painted again.
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effect.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <opengl/glframebuffer.h>
#include <opengl/gltexture.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <scene/backgroundeffectitem.h>
#include <scene/surfaceitem.h>
#include <scene/windowitem.h>
#include <window.h>

#include <KConfigGroup>
#include <KSharedConfig>

#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QTransform>
#include <QFileInfo>
#include <QStandardPaths>

#include <epoxy/gl.h>

#include <memory>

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
        // (maximised or made full screen: its glow goes; back to its own size while in front: it comes again)
        const auto watch = [this](EffectWindow *w) {
            const auto changed = [this, w] {
                if (effects->activeWindow() != w) {
                    return;
                }
                if (filling(w)) {
                    stop(w);
                } else {
                    run(w);
                }
            };
            connect(w, &EffectWindow::windowMaximizedStateChanged, this, changed);
            connect(w, &EffectWindow::windowFullScreenChanged, this, changed);
            // (let go after a resize: the glow it had meanwhile, an older size's drawn out, is made for the size it has)
            connect(w, &EffectWindow::windowFinishUserMovedResized, this, [this](EffectWindow *let) {
                const auto found = m_runs.find(let);
                if (found != m_runs.end() && found->drawnOut) {
                    found->drawnOut = false;
                    askFor(let, band(let->frameGeometry()));
                }
            });
        };
        connect(effects, &EffectsHandler::windowAdded, this, [this, watch](EffectWindow *w) {
            m_new.insert(w); // (its first lap comes when it is first the window in front)
            watch(w);
            if (effects->activeWindow() == w) {
                run(w);
            }
        });
        connect(effects, &EffectsHandler::windowActivated, this, [this](EffectWindow *w) {
            run(w);
        });
        connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *w) {
            if (m_runs.contains(w)) {
                effects->makeOpenGLContextCurrent(); // (its pictures go with it)
                m_runs.remove(w);
            }
            m_new.remove(w);
        });
        m_clock.start();
        m_tick.setSingleShot(true);
        connect(&m_tick, &QTimer::timeout, this, &EdgeLightEffect::ask);
        // (switched on with windows open already: they are watched too, and the one in front has its glow at once)
        const QList<EffectWindow *> open = effects->stackingOrder();
        for (EffectWindow *w : open) {
            watch(w);
        }
        if (EffectWindow *front = effects->activeWindow()) {
            run(front);
        }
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
        // (switched off, or the animation off: what was drawn goes; the window in front gets the new kind of light.
        // Before the new settings are read: what is cleared is the place the old light had)
        const QList<EffectWindow *> running = m_runs.keys();
        for (EffectWindow *w : running) {
            stop(w);
        }
        readLook();
        if (EffectWindow *front = effects->activeWindow()) {
            run(front);
        }
    }

    // the window's colours read after the screen is painted (see sample()): when the glow starts and every 2.5 s
    bool paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion, LogicalOutput *screen) override
    {
        if (!effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen)) {
            return false;
        }
        if (m_windowColours) {
            for (auto it = m_runs.begin(); it != m_runs.end(); ++it) {
                EffectWindow *w = it.key();
                if (w->isDeleted() || w->isMinimized() || it->fadeStart >= 0) {
                    continue; // (nor for a window whose light is fading out: it no longer has the focus)
                }
                // (only from its own screen, the one its middle is on or nearest to: the turn was taken by whichever screen was painted, and with
                // something moving on the other one the window's colours were hardly ever read)
                if (w->screen() != screen) {
                    continue;
                }
                // (while the window is moved or resized: what shows through its glass changes as it goes, "si può far
                // ricalcolare in tempo reale allo spostamento della finestra?". Not while it is on the move: a reading
                // stops the graphics card to read the screen back and the glow is drawn again, and every 150 ms on a
                // large window at 125 % the drag went in jerks, 2026-12-19. The glow it has goes along with it; the
                // colours are read again when the window is held still a moment, and when it is let go)
                const bool moving = w->isUserMove() || w->isUserResize();
                const qint64 t = m_clock.elapsed();
                const RectF place = w->frameGeometry();
                if (moving && place != it->placeSeen) {
                    it->placeSeen = place;
                    it->movedAt = t;
                    it->dirty = true;
                    // (a frame a moment later: held still, nothing else asks for one)
                    QTimer::singleShot(StillFor + 20, this, [moved = QPointer<EffectWindow>(w)] {
                        if (moved && moved->windowItem()) {
                            moved->windowItem()->windowContainer()->scheduleFrame(); // (nothing to paint in it)
                        }
                    });
                    continue;
                }
                if (moving) {
                    if (!it->dirty || t - it->movedAt < StillFor) {
                        continue;
                    }
                } else if (!it->dirty && it->sampledAt >= 0 && (!it->touched || t - it->sampledAt < 2500)) {
                    continue; // (nor when nothing of the window has been painted since: its colours are what they were)
                }
                it->dirty = false;
                it->touched = false;
                it->placeSeen = place;
                it->sampledAt = t;
                sample(renderTarget, viewport, w, *it, !moving);
            }
        }
        return true;
    }

    bool paintWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, int mask, const Region &deviceRegion, WindowPaintData &data) override
    {
        const bool painted = effects->paintWindow(renderTarget, viewport, w, mask, deviceRegion, data);
        const auto found = m_runs.find(w);
        if (found == m_runs.end()) {
            return painted;
        }
        // (The moment to be drawn is the one ask() last asked the screen for, not the present one: a frame that comes in
        // between, for a video or the pointer on a button, paints a part of the light only, and that part has to match
        // the rest, which stays as it was.)
        if (found->at < 0) {
            found->at = found->since.elapsed() + found->skip;
        }
        if (m_animated && found->litFrame != w->frameGeometry()) {
            // (before it was asked for, or with the window moved since: ask() has to know of this place too)
            found->lit |= litPlace(w, *found);
            found->litFrame = w->frameGeometry();
        }
        const qint64 now = found->at;
        const qreal fade = found->fade;
        if (w->isDeleted() || w->isMinimized() || w->isFullScreen() || (now >= Lap && filling(w)) || fade <= 0.0) {
            const Region last = found->lit;
            m_runs.erase(found);
            QTimer::singleShot(0, this, [last] {
                if (!last.isEmpty()) {
                    effects->addRepaint(last);
                }
            });
            return painted;
        }
        if (m_windowColours && !found->touched) {
            const RectF inside = unlit(w->frameGeometry());
            found->touched = inside.isEmpty() || deviceRegion.intersects(viewport.mapToDeviceCoordinatesAligned(inside));
        }
        // (not over a window that another effect is moving or scaling: the light would run where it is not)
        if (!(mask & PAINT_WINDOW_TRANSFORMED)) {
            if (now >= Lap) {
                const qreal rise = std::min(1.0, (now - Lap) / qreal(Rise));
                halo(viewport, deviceRegion, w, *found, rise * rise * (3.0 - 2.0 * rise) * data.opacity() * fade);
            }
            if (m_animated) {
                light(viewport, deviceRegion, w, *found, data.opacity() * fade);
            }
        }
        // (the glow alone is still once it has come up: nothing to paint again until something else asks)
        if (!m_tick.isActive() && (m_animated || m_pulse || now < Lap + Rise + 100 || found->fadeStart >= 0)) {
            // (the first lap and a light fading out at every refresh; the moving light a little less often. The pulse
            // alone ten times a second: it changes by a fifth in two seconds, about one level of colour at each step)
            const bool pulseAlone = !m_animated && now >= Lap + Rise + 100;
            m_tick.start(now < Lap || found->fadeStart >= 0 ? 0 : (m_animated ? 33 : pulseAlone ? 100 : 50));
        }
        return painted;
    }

private:
    static constexpr int Lap = 1300; // ms for the first lap
    static constexpr int Slow = 9000; // ms for a lap of the glow after it
    static constexpr int Rise = 1200; // ms for the glow to come up once the first lap has faded
    static constexpr int StillFor = 250; // ms a window being moved is held still before its colours are read again
    static constexpr int Fade = 700; // ms for the light of a window that lost the focus to fade out

    // A light's picture in pieces, along the window's edges only: a picture of the whole window was drawn, sent to the
    // graphics card and kept there, nearly all of it empty.
    struct Piece {
        Rect place; // (in the whole picture)
        std::shared_ptr<GLTexture> picture;
    };
    struct Glow {
        QSize size;
        QColor left;
        QColor right;
        qint64 field = 0; // (the colour field the glow was made with: see sample())
        qreal reach = 0;
        qreal gain = 1.0;
        int shape = -1;
        qreal scale = 1; // (of the screen it was made for)
        QList<Piece> pieces;
        bool operator==(const Glow &other) const
        {
            return size == other.size && sameLook(other);
        }
        bool sameLook(const Glow &other) const
        {
            return left == other.left && right == other.right && field == other.field && reach == other.reach && gain == other.gain && shape == other.shape;
        }
    };
    struct Lit {
        qint64 at = -1;
        Rect device;
        qreal scale = 0;
        qreal opacity = 0;
        QList<Piece> pieces;
    };
    // the points of the lit part, tail to head, each with the way straight out of the window there
    struct Point {
        QPointF at;
        QPointF out;
        qreal f; // (0 at the tail's end, 1 at the head)
    };
    struct Course {
        QList<Point> points;
        QRectF outline;
        QRectF box; // (in the window's own coordinates; none: nothing is lit)
        qreal strength = 0;
        bool glow = false;
        bool maximized = false;
        qreal radius = 0;
    };
    struct Run {
        QElapsedTimer since;
        qint64 skip = 0; // (Lap: no first lap, the glow from the start: a window that was open already)
        // what is being drawn, set in ask() with the part of the screen asked for: see paintWindow()
        qint64 at = -1; // the moment (-1: not asked yet)
        qreal fade = 1.0; // how much of the light is left
        qreal level = 1.0; // the breath
        Region still; // where the breath holds still: the glass of the other windows
        Region lit; // where the moving light is
        RectF litFrame; // (and the window's place it goes with)
        QList<Glow> halos; // the still glow round the window, made once for its size and colours on each screen
        Lit light; // the moving light's own picture, kept for the frames that come before it moves on
        // the outline the light runs on, kept while the window keeps its size
        QPainterPath path;
        QSizeF pathSize;
        qreal pathRadius = -1;
        qreal start = 0; // where the laps start: the middle of the top
        // where the light is, worked out once for each step (a quarter of its work: it is asked for, then drawn)
        Course course;
        qint64 courseAt = -1;
        RectF courseFrame;
        // the window's own colours, when the glow takes them ("Colours: window"): a small picture of the colours along
        // its edges, spread outwards past them, made livelier; window pixels x sx (and y sy), past a band of pad
        QImage field;
        qreal sx = 1, sy = 1;
        int pad = 0;
        qint64 sampledAt = -1;
        RectF placeSeen; // (where the window was at the last reading or the last move seen)
        qint64 movedAt = -1;
        bool dirty = false; // (moved since its colours were read)
        bool touched = true; // (painted since its colours were read)
        bool drawnOut = false; // (its glow is an older size's, see halo())
        qint64 fadeStart = -1; // (m_clock's time the window lost the focus: its light fades out, see fadeLevel())
    };
    // (how far the still glow reaches out of the window, in px, is a member now: m_reach, from the settings)

    void readLook()
    {
        KSharedConfig::Ptr config = KSharedConfig::openConfig(QStringLiteral("breezengrc"));
        config->reparseConfiguration();
        const KConfigGroup common = config->group(QStringLiteral("Common"));
        // (2026-12-18: no longer tied to the glass's thickness, which draws the outline it ran on: "provi a mettere il
        // filo di luce mobile senza quello fisso?")
        m_on = common.readEntry("Variant", QString()) == QLatin1String("Aurora") && common.readEntry("AuroraEdgeLight", true);
        // (the settings of Breeze NG, "Windows" › "Light round the window": the glow alone, or animated too)
        m_animated = common.readEntry("AuroraEdgeLightAnimated", true);
        m_pulse = common.readEntry("AuroraEdgeLightPulse", true); // ("puoi aggiungere anche un leggero effetto pulse?")
        // ("metti una opzione anche per l'intensità del glow": 25 to 200 %)
        m_gain = std::clamp(common.readEntry("AuroraEdgeLightStrength", 100), 25, 200) / 100.0;
        // ("puoi anche mettere una opzione per il blur/sfumatura del bagliore?": 0 to 100 %, how far the glow spreads and
        // how slowly it fades, from about 4 px to about 24 px; 50 % is the 14 px it had)
        const qreal before = m_reach;
        const Shape shapeBefore = m_shape;
        m_reach = 4.0 + 20.0 * std::clamp(common.readEntry("AuroraEdgeLightSoftness", 50), 0, 100) / 100.0;
        // the light's shape ("prova A+B, come effetto aggiuntivo", 2026-12-19, mock-up G): "halo" round the window, as it
        // was; "glass", inside the glass: a line on the edge, a light coming a little way in, and light coming down into
        // the title bar from its top edge; "both"
        const QString shape = common.readEntry("AuroraEdgeLightShape", QStringLiteral("halo"));
        m_shape = shape == QLatin1String("glass") ? Glass : shape == QLatin1String("both") ? Both : Halo;
        if (m_reach < before || m_shape != shapeBefore) {
            // (what the wider or the other glow painted goes: from here on only the new one's place is asked for)
            for (auto it = m_runs.keyBegin(); it != m_runs.keyEnd(); ++it) {
                effects->addRepaint((*it)->frameGeometry().adjusted(-before - 4, -before - 4, before + 4, before + 4));
            }
        }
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
        m_dark = dark;
        // ("oltre che al colore dell'accent, possiamo fare il glow con i colori della finestra?")
        m_windowColours = common.readEntry("AuroraEdgeLightColours", QString()) == QLatin1String("window");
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

    // the light's colour at p (in the window's own coordinates), towards white by t: the window's colours there when the
    // glow takes them and they have been read, else the accent's gradient across the window
    QColor colourAt(const Run *run, const QPointF &p, qreal width, qreal t, qreal alpha) const
    {
        if (m_windowColours && run && !run->field.isNull()) {
            const int x = std::clamp(int(p.x() * run->sx + run->pad), 0, run->field.width() - 1);
            const int y = std::clamp(int(p.y() * run->sy + run->pad), 0, run->field.height() - 1);
            const QColor c = run->field.pixelColor(x, y);
            return QColor::fromRgbF(c.redF() + (1 - c.redF()) * t, c.greenF() + (1 - c.greenF()) * t, c.blueF() + (1 - c.blueF()) * t, std::clamp(alpha, 0.0, 1.0));
        }
        return tone(std::clamp(p.x() / std::max(1.0, width), 0.0, 1.0), t, alpha);
    }

    // The window's own colours: drawn once more, off screen, a few dozen pixels wide, through the effects before
    // this one, as NG Title Tone reads the top of a window; then smoothed, spread out past its edges and made as
    // lively and as light as Aurora's lights; a grey window gets a silver light, never the accent's. Read after the screen is painted (see paintScreen()), not while the window is moved or
    // resized when it has to be drawn on its own: the reading paints it through the blur once more, which had the wrong
    // picture behind it then. Read from the screen, it is read while it moves too, every 150 ms.
    void sample(const RenderTarget &screenTarget, const RenderViewport &screenViewport, EffectWindow *w, Run &run, bool mayDraw)
    {
        const RectF frame = w->frameGeometry();
        if (frame.width() < 40 || frame.height() < 40) {
            return;
        }
        // (160 px on its long side: "puoi campionare il bagliore più precisamente?" At 48, smoothed down to 12 by 8,
        // the colours of a whole stretch of the window ran into each other)
        const qreal s = 160.0 / std::max(frame.width(), frame.height());
        const QSize size(std::max(4, int(std::ceil(frame.width() * s))), std::max(4, int(std::ceil(frame.height() * s))));
        std::unique_ptr<GLTexture> texture = GLTexture::allocate(GL_RGBA8, size);
        if (!texture) {
            return;
        }
        GLFramebuffer target(texture.get());
        if (!target.valid()) {
            return;
        }
        // As the window is seen: what was just painted on the screen, scaled down by the graphics card. An Aurora
        // window is glass, whose colour is mostly what is behind it: drawn on its own, off screen, it was a light grey
        // sheet, and the glow stayed the accent's (2026-12-18, "mi pare siano sempre i colori accent"). If the screen
        // cannot be copied, the window drawn on its own, as NG Title Tone does.
        bool taken = target.blitFromRenderTarget(screenTarget, screenViewport, frame.toAlignedRect(), Rect(0, 0, size.width(), size.height()));
        const bool fromScreen = taken;
        // (never while the window is moved or resized: drawn once more through the blur then, it flickered, as NG
        // Title Tone found)
        if (!taken && mayDraw) {
            RenderTarget renderTarget(&target);
            RenderViewport viewport(frame, s, renderTarget, QPoint());
            GLFramebuffer::pushFramebuffer(&target);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            WindowPaintData data;
            taken = effects->drawWindow(renderTarget, viewport, w, PAINT_WINDOW_TRANSFORMED | PAINT_WINDOW_TRANSLUCENT, Region::infinite(), data);
            GLFramebuffer::popFramebuffer();
        }
        if (!taken) {
            return;
        }
        // (a texture's rows run from the bottom up: the picture comes upside down. What is copied from the screen has no
        // alpha of its own, a screen being opaque: taken as opaque, or every colour counted as see-through)
        QImage shot = texture->toImage().convertToFormat(QImage::Format_ARGB32).flipped(Qt::Vertical);
        if (fromScreen) {
            shot = shot.convertToFormat(QImage::Format_RGB32).convertToFormat(QImage::Format_ARGB32);
        }
        if (shot.isNull()) {
            return;
        }
        if (const QString dump = qEnvironmentVariable("NG_EDGELIGHT_DUMP"); !dump.isEmpty()) {
            shot.save(dump + QStringLiteral("/edgelight-window.png"));
        }
        // (to see what was read in a running session: with the folder $XDG_RUNTIME_DIR/ng-edgelight there, each reading
        // is kept in it, by the window's class, with the colours made of it)
        const QString debug = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + QStringLiteral("/ng-edgelight");
        const bool keep = QFileInfo(debug).isDir();
        const QString name = QString(w->windowClass()).replace(QLatin1Char(' '), QLatin1Char('_')).replace(QLatin1Char('/'), QLatin1Char('_'));
        if (keep) {
            shot.save(debug + QStringLiteral("/") + name + QStringLiteral("-window.png"));
        }
        // smoothed a little: the colours of regions, not of single letters and icons (a third of the reading's size)
        const QImage smooth = shot.scaled(std::max(4, shot.width() / 3), std::max(4, shot.height() / 3), Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                                  .scaled(shot.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const int pad = std::max(1, int(std::ceil(m_reach * s)));
        QImage field(smooth.width() + 2 * pad, smooth.height() + 2 * pad, QImage::Format_ARGB32);
        for (int y = 0; y < field.height(); ++y) {
            for (int x = 0; x < field.width(); ++x) {
                // (past the edges, the edge's colour: the glow outside the window takes the colour beside it)
                // (a pixel in from the window's own last row, which is its frame's darker edge, or what lies under it)
                const QColor c = smooth.pixelColor(std::clamp(x - pad, 1, smooth.width() - 2), std::clamp(y - pad, 1, smooth.height() - 2));
                // The window's own colour there, as light as Aurora's lights, its saturation raised; a grey window a silver
                // light, never the accent ("mi sembra sia sempre il colore accent": a window with a faint tint, Dolphin's
                // slate glass at a saturation of 0.11, was taken for grey and given the accent's gradient, the same as
                // the choice "Accent")
                const qreal hue = c.hslHueF();
                const qreal saturation = hue < 0 ? 0.0 : c.hslSaturationF();
                const qreal weight = std::clamp(saturation * 8.0, 0.0, 1.0);
                const QColor silver = QColor::fromHslF(0.0, 0.0, m_dark ? 0.80 : 0.62);
                const QColor lively = hue < 0 ? silver : QColor::fromHslF(hue, std::clamp(saturation * 2.2, 0.0, 0.90), m_dark ? 0.66 : 0.52);
                field.setPixelColor(x, y, QColor::fromRgbF(silver.redF() + (lively.redF() - silver.redF()) * weight, silver.greenF() + (lively.greenF() - silver.greenF()) * weight,
                                                           silver.blueF() + (lively.blueF() - silver.blueF()) * weight));
            }
        }
        if (keep) {
            field.save(debug + QStringLiteral("/") + name + QStringLiteral("-colours.png"));
        }
        if (!run.field.isNull() && run.field.size() == field.size()) {
            // (the same to the eye: kept, so that the glow is not made again for nothing)
            bool same = true;
            for (int y = 0; y < field.height() && same; y += 2) {
                for (int x = 0; x < field.width() && same; x += 2) {
                    const QRgb a = run.field.pixel(x, y), b = field.pixel(x, y);
                    same = qAbs(qRed(a) - qRed(b)) <= 6 && qAbs(qGreen(a) - qGreen(b)) <= 6 && qAbs(qBlue(a) - qBlue(b)) <= 6;
                }
            }
            if (same) {
                return;
            }
        }
        run.field = field;
        run.sx = smooth.width() / frame.width();
        run.sy = smooth.height() / frame.height();
        run.pad = pad;
        askFor(w, band(frame));
    }

    // the next frame: the parts of the screen where the lights are
    void ask()
    {
        // (a window minimised or gone is not painted, and would not end its run there)
        const QList<EffectWindow *> running = m_runs.keys();
        for (EffectWindow *w : running) {
            const auto found = m_runs.constFind(w);
            if (w->isDeleted() || w->isMinimized() || !w->isOnCurrentDesktop()
                || (found->fadeStart >= 0 && m_clock.elapsed() - found->fadeStart > Fade + 100)) {
                stop(w);
            }
        }
        // What is painted again must hold where the light was and where it will be: the light and the still glow are
        // drawn only inside the part of the screen KWin paints (see light()), and what is left out keeps, in each of
        // the buffers KWin goes round, whatever that buffer last held. With only the light's last place asked for,
        // its new end was cut off and its old one stayed in some buffers and not in others: it flashed on and off
        // (2026-12-18). So: the band along the window's edges while the glow comes up or goes, and for the moving
        // light the place it had and the one it will have. Never the whole window.
        bool again = false;
        for (auto it = m_runs.begin(); it != m_runs.end(); ++it) {
            EffectWindow *w = it.key();
            const RectF frame = w->frameGeometry();
            const qint64 now = it->since.elapsed() + it->skip;
            const bool fading = it->fadeStart >= 0;
            // (by what was painted last: a late step must not go past the last one of the coming up, or what the pulse
            // holds still would stay a little below its full light)
            const bool rising = !fading && it->at < Lap + Rise;
            it->at = now;
            it->fade = fadeLevel(*it);
            Region where;
            if (fading || (rising && now >= Lap)) {
                where = band(frame);
            }
            if (m_pulse && now >= Lap + Rise) {
                // (the glow breathes: its band round the window, not the window's inside)
                const Region before = it->still;
                it->level = breath(now);
                it->still = outside() ? still(w) : Region();
                // (where a window's glass has come or gone since: a pixel or two round it is not painted with it, and
                // kept the light it had)
                where |= outside() ? (Region(band(frame).boundingRect()) - edges(frame) - it->still) | (band(frame) & (before ^ it->still)) : band(frame);
            }
            if (m_animated) {
                const Region next = litPlace(w, *it);
                where |= it->lit | next;
                it->lit = next;
                it->litFrame = frame;
            }
            askFor(w, where);
            // (a window wholly covered is not painted and would not ask again itself: its fade still has to end; and
            // nothing is lit in the first moment of the lap)
            again = again || fading || (rising && where.isEmpty());
        }
        if (again && !m_tick.isActive()) {
            m_tick.start(16);
        }
    }

    // Painted again from the window up. Asked of the whole screen, as effects->addRepaint() does, KWin blurs all the
    // glass there is under that place again, the window's own first; what is on the window (a letter typed in it) does
    // not change what is behind its glass, and neither does the light.
    static void askFor(EffectWindow *w, const Region &region)
    {
        for (const Rect &r : region.rects()) {
            w->addLayerRepaint(RectF(r));
        }
    }

    // the part of the window no light comes to
    RectF unlit(const RectF &frame) const
    {
        const qreal in = std::max(16.0, 3.0 * glassIn() + 2), top = std::max(in, topLight(frame) + 2);
        return frame.width() > 2 * in && frame.height() > top + in ? frame.adjusted(in, top, -in, -in) : RectF();
    }
    // where the lights are: along the window's edges, inside and outside
    Region band(const RectF &frame) const
    {
        const qreal m = m_reach + 4;
        const Region whole(frame.adjusted(-m, -m, m, m).roundedOut());
        const RectF inside = unlit(frame);
        return inside.isEmpty() ? whole : whole - Region(inside.roundedIn());
    }

    // the pulse is of the light outside the window only (the glass shape has next to none there)
    bool outside() const
    {
        return m_shape != Glass;
    }
    // the window with a pixel round it
    static Rect edges(const RectF &frame)
    {
        return frame.roundedOut().adjusted(-1, -1, 1, 1);
    }
    // Where the pulse holds still: over the window itself and the glass of the others, with a pixel round them. One pixel of
    // a glass painted again and KWin blurs all of it again: the pulse of a large window kept the graphics card 12%
    // busy for as long as it was in front, against 0.15% (2026-12-26, "non si può cercare di ottimizzare l'effetto
    // senza che occupi così tanta GPU?").
    // (Which windows have glass is asked of what KWin's blur leaves in the scene, the very thing that has it blur again:
    // an X11 program's glass and the pre-screens' are known too, and with a title bar of glass it is the whole window.)
    Region still(EffectWindow *front) const
    {
        Region region;
        Region hidden; // (under an opaque window behind the one in front: not seen, not blurred)
        bool below = false;
        const QList<EffectWindow *> all = effects->stackingOrder();
        for (auto it = all.crbegin(); it != all.crend(); ++it) {
            EffectWindow *w = *it;
            if (w == front) {
                below = true;
                continue;
            }
            const WindowItem *item = w->windowItem();
            if (!item || !item->isVisible() || w->isDesktop()) {
                continue;
            }
            const QList<Item *> parts = item->childItems();
            for (const Item *part : parts) {
                if (qobject_cast<const BackgroundEffectItem *>(part) && !part->rect().isEmpty()) {
                    const Region glass(edges(part->mapToScene(part->rect())));
                    region |= below ? glass - hidden : glass;
                }
            }
            const SurfaceItem *content = item->surfaceItem();
            if (below && content && item->opacity() >= 1.0) {
                hidden |= content->mapToScene(content->opaque()).roundedIn();
            }
        }
        return region;
    }
    qreal glassIn() const
    {
        return m_shape == Halo ? 0.0 : 5.0 + 0.5 * m_reach;
    }
    qreal topLight(const RectF &frame) const
    {
        return m_shape == Halo ? 0.0 : std::min(44.0, 0.22 * frame.height());
    }

    // how much of the light is left, 1 to 0, of a window that lost the focus ("quando una finestra passa in secondo piano,
    // il filo di luce possiamo farlo sfumare?", 2026-12-19: it went out at once)
    qreal fadeLevel(const Run &run) const
    {
        if (run.fadeStart < 0) {
            return 1.0;
        }
        const qreal t = std::clamp(1.0 - (m_clock.elapsed() - run.fadeStart) / qreal(Fade), 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    }

    // the window lost the focus: its light fades out, then its run ends (in paintWindow(), or in ask() if it is not seen)
    void fadeOut(EffectWindow *w)
    {
        const auto found = m_runs.find(w);
        if (found == m_runs.end() || found->fadeStart >= 0) {
            return;
        }
        if (w->isDeleted() || w->isMinimized() || !w->isOnCurrentDesktop()) {
            stop(w);
            return;
        }
        found->fadeStart = m_clock.elapsed();
        if (!m_tick.isActive()) {
            m_tick.start(0);
        }
    }

    // the still glow's breath (AuroraEdgeLightPulse): between 80 and 100 % of it, a breath every 4 s, after it has come up
    qreal breath(qint64 now) const
    {
        if (!m_pulse || now < Lap + Rise) {
            return 1.0;
        }
        const qreal t = (now - Lap - Rise) / 4000.0;
        return 0.80 + 0.20 * (0.5 + 0.5 * std::cos(2.0 * M_PI * t));
    }

    // a window that fills the screen, maximised or full screen: no glow round it ("il bagliore ovviamente mettilo solo
    // se la finestra non è a tutto schermo")
    static bool filling(EffectWindow *w)
    {
        return w->isFullScreen() || (w->window() && w->window()->maximizeMode() == MaximizeFull);
    }

    void stop(EffectWindow *w)
    {
        const auto found = m_runs.find(w);
        if (found == m_runs.end()) {
            return;
        }
        Region last = found->lit;
        if (!found->halos.isEmpty() && !w->isDeleted()) {
            last |= band(w->frameGeometry());
        }
        effects->makeOpenGLContextCurrent(); // (its pictures go with it)
        m_runs.erase(found);
        effects->addRepaint(last); // (of the screen: the window itself may not be seen any more)
    }

    // A picture laid at `device`, only inside the part of the screen being painted. KWin paints again only what changed
    // (a title bar button under the pointer, say), over what the buffer held a few frames before, the light included:
    // laid over the whole of its place it doubled where the old light was, and the glow flickered while the pointer was
    // on the title bar's buttons (2026-12-18). Cut here, piece by piece, from the picture: clipping with the graphics
    // card's scissor came out right in a nested KWin and wrong on the screen (the light flashed on and off).
    void clipped(GLTexture *texture, const Rect &device, const Region &deviceRegion, const RenderViewport &viewport, ShaderBinder &binder)
    {
        clipped(texture, RectF(0, 0, device.width(), device.height()), device, deviceRegion, viewport, binder);
    }
    // (from: the part of the picture that is laid there, drawn out to its size)
    void clipped(GLTexture *texture, const RectF &from, const Rect &device, const Region &deviceRegion, const RenderViewport &viewport, ShaderBinder &binder)
    {
        const Region parts = deviceRegion.intersected(device);
        if (parts.isEmpty()) {
            return;
        }
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        // (the projection works in the scaled coordinates of the whole desktop, device ones are the output's own: the
        // output's place is added, as KWin's own effects do. Missing, the light was drawn far from its window on a
        // second screen and with a display scale, 2026-12-19; one screen at 0,0 hid it)
        const QPoint origin = viewport.scaledRenderRect().topLeft() - viewport.renderOffset();
        const qreal kx = from.width() / device.width(), ky = from.height() / device.height();
        for (const Rect &r : parts.rects()) {
            QMatrix4x4 mvp = viewport.projectionMatrix();
            mvp.translate(r.x() + origin.x(), r.y() + origin.y());
            binder.shader()->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, mvp);
            texture->render(RectF(from.x() + (r.x() - device.x()) * kx, from.y() + (r.y() - device.y()) * ky, r.width() * kx, r.height() * ky), Region::infinite(), QSizeF(r.width(), r.height()));
        }
        glDisable(GL_BLEND);
    }

    // The still glow round the window in front, under the moving light: a soft light just outside its edge and a
    // little inside, in the outline's colours, coming up with the moving glow. (2026-12-18: "il filo fisso non era
    // glow ed in effetti era brutto... prova a farlo fisso glow, con il filo di luce più spesso che scorre intorno".
    // The fixed outline was the widget style's line, Aurora's glass thickness; this one is the compositor's, so it
    // can reach out of the window.) Drawn once into a picture for the window's size and kept.
    void halo(const RenderViewport &viewport, const Region &deviceRegion, EffectWindow *w, Run &run, qreal strength)
    {
        const RectF frame = w->frameGeometry();
        if (strength <= 0.01 || frame.width() < 40 || frame.height() < 40) {
            return;
        }
        const qreal M = m_reach;
        const RectF place(frame.x() - M, frame.y() - M, frame.width() + 2 * M, frame.height() + 2 * M);
        const Rect device = viewport.mapToDeviceCoordinatesAligned(place);
        const QSize size(device.width(), device.height());
        if (size.isEmpty()) {
            return;
        }
        const qint64 fieldKey = m_windowColours ? run.field.cacheKey() : 0;
        const Glow wanted{size, m_left, m_right, fieldKey, m_reach, m_gain, int(m_shape), viewport.scale(), {}};
        auto kept = std::find(run.halos.begin(), run.halos.end(), wanted);
        // While the window is resized, the glow of the size it had is drawn out along its edges, the corners as they are:
        // along an edge it is the same light all the way, and only its colours run. It was painted anew for every size,
        // in the main memory and then sent to the graphics card: 7 to 10 ms of KWin's own time at each, more than half
        // of a frame's (2026-12-27, "se provo a ridimensionare Elisa, va a scatti").
        QSize cut; // (how much of its corners stays as it is)
        if (kept == run.halos.end() && w->isUserResize()) {
            const RectF inside = unlit(frame);
            if (!inside.isEmpty()) {
                const QSize corner(std::ceil((inside.x() - place.x()) * viewport.scale()) + 2, std::ceil((inside.y() - place.y()) * viewport.scale()) + 2);
                kept = std::find_if(run.halos.begin(), run.halos.end(), [&](const Glow &one) {
                    const auto room = [&corner](const QSize &of) {
                        return of.width() > 2 * corner.width() + 8 && of.height() > 2 * corner.height() + 8;
                    };
                    return one.sameLook(wanted) && one.scale == viewport.scale() && room(one.size) && room(size);
                });
                if (kept != run.halos.end()) {
                    cut = corner;
                    run.drawnOut = true;
                }
            }
        }
        if (kept == run.halos.end()) {
            const auto paint = [&](QPainter &painter) {
                painter.setRenderHint(QPainter::Antialiasing, true);
                painter.scale(size.width() / place.width(), size.height() / place.height());
                painter.translate(M, M);
                const QRectF outline(0.5, 0.5, frame.width() - 1.0, frame.height() - 1.0);
                QLinearGradient colours(QPointF(0, 0), QPointF(frame.width(), 0));
                colours.setColorAt(0, tone(0.0, 0.15, 1.0));
                colours.setColorAt(1, tone(1.0, 0.15, 1.0));
                // (the window's colours: the glow is drawn in white and coloured after, below)
                const bool fielded = m_windowColours && !run.field.isNull();
                const QBrush brush = fielded ? QBrush(Qt::white) : QBrush(colours);
                painter.setBrush(Qt::NoBrush);
                // One light across the edge, at its brightest on it and fading out of the window and, less far, into it:
                // rings a pixel apart, each as round as the outline at its distance. ("adesso è come se ci fosse un
                // doppio bordo": the glow outside, a line on the edge and a light inside were drawn apart and did not
                // meet, a dark pixel between them.) Sharp: a narrow bright line; soft: a wide faint one.
                const qreal soft = std::clamp((M - 4.0) / 20.0, 0.0, 1.0);
                const qreal peak = std::min(1.0, (0.42 - 0.22 * soft) * m_gain);
                const qreal outward = std::max(1.0, M / 2.4); // (how fast it fades out of the window)
                const qreal inward = 0.8 + 2.2 * soft; // (and into it)
                const int in = int(std::ceil(inward * 2.5));
                if (m_shape != Glass) {
                    for (int d = -in; d <= int(M); ++d) {
                        const qreal spread = d < 0 ? inward : outward;
                        const qreal a = peak * std::exp(-(d * d) / (2.0 * spread * spread));
                        if (a < 0.004) {
                            continue;
                        }
                        painter.setOpacity(a);
                        painter.setPen(QPen(brush, 1.0));
                        const qreal r = std::max(0.0, 14.0 + d);
                        painter.drawRoundedRect(outline.adjusted(-d, -d, d, d), r, r);
                    }
                }
                if (m_shape != Halo) {
                    // The glass shape (mock-up G, "più integrato nella finestra"): the light lives in the glass's
                    // thickness, not round it. A line on the edge, a light fading a little way into the window, nothing
                    // outside but a pixel; and the light of the top edge coming down into the title bar, at its
                    // brightest in the middle, as light through glass.
                    const qreal gin = glassIn();
                    const qreal line = std::min(1.0, 0.42 * m_gain);
                    const qreal glow = std::min(1.0, 0.18 * m_gain);
                    for (int d = -int(std::ceil(gin * 3.0)); d <= 1; ++d) {
                        const qreal a = d == 1 ? 0.12 * line : d >= -1 ? line * (d == 0 ? 1.0 : 0.35) : glow * std::exp(-(d * d) / (2.0 * gin * gin));
                        if (a < 0.004) {
                            continue;
                        }
                        painter.setOpacity(a);
                        painter.setPen(QPen(brush, 1.0));
                        const qreal r = std::max(0.0, 14.0 + d);
                        painter.drawRoundedRect(outline.adjusted(-d, -d, d, d), r, r);
                    }
                    const qreal h = topLight(frame);
                    if (h > 4) {
                        painter.save();
                        QPainterPath inside;
                        inside.addRoundedRect(QRectF(0, 0, frame.width(), frame.height()), 14, 14);
                        painter.setClipPath(inside);
                        painter.setPen(Qt::NoPen);
                        const qreal rx = 0.42 * frame.width();
                        // (an ellipse: a round gradient squeezed to the light's height)
                        painter.save();
                        painter.translate(frame.width() / 2, 0);
                        painter.scale(1.0, h / rx);
                        QRadialGradient fall(QPointF(0, 0), rx);
                        const QColor middle = fielded ? QColor(Qt::white) : tone(0.5, 0.0, 1.0);
                        QColor clear = middle;
                        clear.setAlphaF(0);
                        fall.setColorAt(0, middle);
                        fall.setColorAt(0.45, QColor::fromRgbF(middle.redF(), middle.greenF(), middle.blueF(), 0.35));
                        fall.setColorAt(1, clear);
                        painter.setOpacity(std::min(1.0, (fielded ? 0.20 : 0.26) * m_gain));
                        painter.setBrush(fall);
                        painter.drawRect(QRectF(-rx, 0, 2 * rx, rx));
                        painter.restore();
                        // the top edge's own line: bright in the middle, gone at the ends
                        QLinearGradient edge(QPointF(0, 0), QPointF(frame.width(), 0));
                        const QColor l = fielded ? QColor(Qt::white) : tone(0.0, 0.0, 1.0);
                        const QColor r = fielded ? QColor(Qt::white) : tone(1.0, 0.0, 1.0);
                        edge.setColorAt(0.04, QColor::fromRgbF(l.redF(), l.greenF(), l.blueF(), 0));
                        edge.setColorAt(0.28, l);
                        edge.setColorAt(0.50, fielded ? QColor(Qt::white) : tone(0.5, 0.0, 1.0));
                        edge.setColorAt(0.72, r);
                        edge.setColorAt(0.96, QColor::fromRgbF(r.redF(), r.greenF(), r.blueF(), 0));
                        painter.setOpacity(std::min(1.0, 0.45 * m_gain));
                        painter.setBrush(edge);
                        painter.drawRect(QRectF(0, 0, frame.width(), 1.5));
                        painter.restore();
                    }
                }
                if (fielded) {
                    // the window's colours laid into the white glow, keeping its strength: the field over the glow's
                    // place, smoothly scaled up (a texture as the pens' brush left the glow round it nearly empty)
                    painter.setOpacity(1.0);
                    painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
                    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
                    painter.drawImage(QRectF(-run.pad / run.sx, -run.pad / run.sy, run.field.width() / run.sx, run.field.height() / run.sy), run.field);
                }
            };
            const auto drawn = [&](const Rect &part) {
                QImage picture(part.width(), part.height(), QImage::Format_ARGB32_Premultiplied);
                picture.fill(Qt::transparent);
                QPainter painter(&picture);
                painter.translate(-part.x(), -part.y());
                paint(painter);
                return picture;
            };
            if (const QString dump = qEnvironmentVariable("NG_EDGELIGHT_DUMP"); !dump.isEmpty()) {
                drawn(Rect(QPoint(0, 0), size)).save(dump + QStringLiteral("/edgelight-halo.png"));
            }
            // (one for each size: a window across two screens of different scales had its glow made anew for one and
            // then for the other at every step of the pulse. Those of another look, or of a size it no longer has, go)
            run.halos.removeIf([&wanted](const Glow &one) {
                return !one.sameLook(wanted);
            });
            while (run.halos.size() > 2) {
                run.halos.removeFirst();
            }
            Glow made = wanted;
            const QList<Rect> parts = along(size, unlit(frame).translated(-place.topLeft()), size.width() / place.width(), size.height() / place.height());
            for (const Rect &part : parts) {
                if (std::shared_ptr<GLTexture> texture = GLTexture::upload(drawn(part))) {
                    made.pieces.append({part, texture});
                }
            }
            run.halos.append(made);
            kept = std::prev(run.halos.end());
        }
        const QList<Piece> pieces = kept->pieces;
        const QSize madeFor = kept->size;
        ShaderBinder binder(ShaderTrait::MapTexture | ShaderTrait::Modulate);
        // (only inside the part of the screen being painted: see clipped())
        const auto draw = [&](const Region &where, qreal level) {
            if (where.isEmpty()) {
                return;
            }
            const float a = float(std::clamp(level, 0.0, 1.0));
            binder.shader()->setUniform(GLShader::Vec4Uniform::ModulationConstant, QVector4D(a, a, a, a));
            for (const Piece &piece : pieces) {
                if (cut.isEmpty()) {
                    clipped(piece.picture.get(), piece.place.translated(device.topLeft()), where, viewport, binder);
                    continue;
                }
                // (three stretches each way: a corner, what lies between, a corner)
                const int fromX[4] = {0, cut.width(), madeFor.width() - cut.width(), madeFor.width()}, toX[4] = {0, cut.width(), size.width() - cut.width(), size.width()};
                const int fromY[4] = {0, cut.height(), madeFor.height() - cut.height(), madeFor.height()}, toY[4] = {0, cut.height(), size.height() - cut.height(), size.height()};
                for (int row = 0; row < 3; ++row) {
                    for (int column = 0; column < 3; ++column) {
                        const Rect part = piece.place & Rect(QPoint(fromX[column], fromY[row]), QPoint(fromX[column + 1], fromY[row + 1]));
                        if (part.isEmpty()) {
                            continue;
                        }
                        const auto onto = [](int at, const int *from, const int *to, int i) {
                            return to[i] + qRound((at - from[i]) * (to[i + 1] - to[i]) / qreal(from[i + 1] - from[i]));
                        };
                        const Rect there(QPoint(onto(part.left(), fromX, toX, column), onto(part.top(), fromY, toY, row)),
                                         QPoint(onto(part.right(), fromX, toX, column), onto(part.bottom(), fromY, toY, row)));
                        if (!there.isEmpty()) {
                            clipped(piece.picture.get(), RectF(part.translated(-piece.place.topLeft())), there.translated(device.topLeft()), where, viewport, binder);
                        }
                    }
                }
            }
        };
        const qreal breath = run.level;
        if (!outside() || breath >= 1.0) {
            draw(deviceRegion, strength * breath);
            return;
        }
        // The pulse is of the light outside the window alone: the line on its edge and its corners hold still, and the
        // pulse comes in over a few pixels. One pixel of the window painted again, and all its glass is blurred again.
        // (nor over another window's glass; and what is asked for in ask() holds all that changes here)
        Region held;
        const Region holds = run.still | edges(frame); // (the window where it is now: it may have moved since ask())
        for (const Rect &r : holds.rects()) {
            const Rect one = viewport.mapToDeviceCoordinatesAligned(RectF(r)).adjusted(-1, -1, 1, 1);
            if (one.intersects(device)) {
                held |= Region(one);
            }
        }
        draw(deviceRegion & held, strength);
        const Rect edge = viewport.mapToDeviceCoordinatesAligned(frame.adjusted(-1, -1, 1, 1)).adjusted(-1, -1, 1, 1);
        Region left = deviceRegion - held;
        for (int step = 1; step <= 3; ++step) {
            const Rect ring = edge.adjusted(-step, -step, step, step);
            draw(left & ring, strength * (1.0 - (1.0 - breath) * step / 4.0));
            left = left - Region(ring);
        }
        draw(left, strength * breath);
    }

    // the parts of a picture of `size` that are not inside `empty` (the window's inside, scaled by sx and sy)
    static QList<Rect> along(const QSize &size, const RectF &empty, qreal sx, qreal sy)
    {
        Region parts(Rect(QPoint(0, 0), size));
        if (!empty.isEmpty()) {
            parts -= RectF(empty.x() * sx, empty.y() * sy, empty.width() * sx, empty.height() * sy).roundedIn();
        }
        const QSpan<const Rect> rects = parts.rects();
        return QList<Rect>(rects.begin(), rects.end());
    }

    void run(EffectWindow *w)
    {
        // the light of the window that had the focus fades out
        const QList<EffectWindow *> running = m_runs.keys();
        for (EffectWindow *other : running) {
            if (other != w) {
                fadeOut(other);
            }
        }
        readLook(); // (cheap, and the settings may have changed since)
        if (!m_on || !w || w->isDeleted() || !(w->isNormalWindow() || w->isDialog()) || w->isFullScreen() || w->isMinimized()) {
            return;
        }
        // (only a program's own window. When a window was closed the focus went to Plasma's desktop or to its panel,
        // and the light ran round the whole screen or along the panel's edge: on Wayland those are layer-shell
        // surfaces, which KWin may count as normal windows; and never KWin's own windows, the popups or the panels'
        // popups either)
        Window *window = w->window();
        if (!window || window->isInternal() || window->inherits("KWin::LayerShellV1Window") || !w->isManaged() || w->isDesktop() || w->isDock()
            || w->isSpecialWindow() || w->isPopupWindow() || w->isAppletPopup() || w->isOnScreenDisplay()) {
            return;
        }
        // (nor a window that is not a program's to switch to, or not seen: the XWayland video bridge is a normal X11
        // window, 640x360 in the middle of the screen and see-through, kept out of the switcher; when it took the
        // focus after a window was closed, the light ran round an empty rectangle in the middle of the desktop,
        // 2026-12-19)
        if (w->isSkipSwitcher() || w->opacity() < 0.05 || w->windowClass().contains(QLatin1String("xwaylandvideobridge"), Qt::CaseInsensitive)) {
            return;
        }
        const bool opening = m_new.remove(w);
        if (filling(w) && !(opening && m_animated)) {
            return; // (the glow only round a window of its own size; the first lap for a window just opened)
        }
        if (const auto back = m_runs.find(w); back != m_runs.end() && back->fadeStart >= 0 && !opening) {
            // back in front while its light was fading: it comes up again from where it had got to
            const qreal left = fadeLevel(*back);
            back->fadeStart = -1;
            back->since.start();
            back->skip = Lap + qint64(left * Rise);
            back->at = -1;
            back->litFrame = RectF();
            back->fade = 1.0;
            back->level = 1.0;
            w->addRepaintFull();
            return;
        }
        if (m_runs.contains(w) && !opening) {
            return; // (already lit: told twice. A window just opened is told it is in front before it is told it has
                    // come, and had the glow at once without its first lap: it starts again with the lap)
        }
        Run run;
        run.since.start();
        run.skip = opening && m_animated ? 0 : Lap; // (without the animation, the still glow alone, coming up)
        m_runs.insert(w, run);
        w->addRepaintFull();
    }

    // where the light is at the moment run.at
    const Course &course(EffectWindow *w, Run &run) const
    {
        const RectF frame = w->frameGeometry();
        if (run.courseAt != run.at || run.courseFrame != frame) {
            run.course = courseNow(w, run);
            run.courseAt = run.at;
            run.courseFrame = frame;
        }
        return run.course;
    }
    Course courseNow(EffectWindow *w, Run &run) const
    {
        const qint64 now = run.at;
        const RectF frame = w->frameGeometry();
        if (frame.width() < 40 || frame.height() < 40) {
            return Course();
        }
        const bool maximized = w->window() && w->window()->maximizeMode() == MaximizeFull;
        const qreal radius = maximized ? 0.0 : 14.0; // (Breeze NG's windows, as the outline of ng/auroralights.h)
        const QRectF outline(0.5, 0.5, frame.width() - 1.0, frame.height() - 1.0);
        if (outline.size() != run.pathSize || radius != run.pathRadius) {
            run.path = QPainterPath();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
            run.path.setCachingEnabled(true); // (its length, or it is measured again for each point)
#endif
            run.path.addRoundedRect(outline, radius, radius);
            run.pathSize = outline.size();
            run.pathRadius = radius;
            qreal best = 1e9;
            for (int i = 0; i < 400; ++i) {
                const QPointF p = run.path.pointAtPercent(i / 400.0);
                const qreal d = std::abs(p.y() - outline.top()) * 10 + std::abs(p.x() - outline.center().x());
                if (d < best) {
                    best = d;
                    run.start = i / 400.0;
                }
            }
        }
        // the first lap: quick off and slowing into its end, the light coming up at the start and fading at the end.
        // Then the glow: a lap every 9 s, on from where the first lap ended, coming up slowly, softer and longer
        qreal head;
        qreal tail;
        qreal strength;
        bool glow;
        if (now < Lap) {
            const qreal t = now / qreal(Lap);
            head = run.start + (1.0 - std::pow(1.0 - t, 2.2));
            tail = 0.20 * (0.4 + 0.6 * std::sin(t * M_PI)); // (of the lap; longest half-way)
            strength = std::min(1.0, t / 0.08) * std::min(1.0, (1.0 - t) / 0.30);
            glow = false;
        } else {
            const qreal after = (now - Lap) / qreal(Slow);
            head = run.start + after;
            tail = 0.28;
            const qreal rise = std::min(1.0, (now - Lap) / qreal(Rise));
            strength = 0.55 * rise * rise * (3.0 - 2.0 * rise);
            glow = true;
        }
        strength *= m_gain; // (the layers' alphas are kept within 1 by tone())
        if (strength <= 0.01) {
            return Course();
        }
        // (where the way out of the window turns, at the corners, the points are closer to each other)
        const qreal corner = std::max(radius, 1.0);
        const QRectF inner = outline.adjusted(corner, corner, -corner, -corner);
        const auto pointAt = [&](qreal f) {
            qreal at = head - tail + tail * f;
            at -= std::floor(at);
            const QPointF p = run.path.pointAtPercent(at);
            const QPointF out = p - QPointF(std::clamp(p.x(), inner.left(), inner.right()), std::clamp(p.y(), inner.top(), inner.bottom()));
            return Point{p, out / std::max(0.01, std::hypot(out.x(), out.y())), f};
        };
        const int count = glow ? 120 : 90;
        const int closer = std::clamp(int(std::ceil(run.path.length() * tail / count / 2.0)), 2, 16);
        QList<Point> points{pointAt(0)};
        points.reserve(count + 8 * closer);
        for (int i = 1; i <= count; ++i) {
            const Point next = pointAt(i / qreal(count));
            if (QPointF::dotProduct(points.last().out, next.out) < 0.9999) {
                for (int k = 1; k < closer; ++k) {
                    points.append(pointAt((i - 1 + k / qreal(closer)) / count));
                }
            }
            points.append(next);
        }
        QRectF box;
        for (const Point &p : std::as_const(points)) {
            box = box.isNull() ? QRectF(p.at, QSizeF(1, 1)) : box.united(QRectF(p.at, QSizeF(1, 1)));
        }
        const qreal margin = glow ? std::max(12.0, 18.0 * m_reach / 14.0) : 12;
        box.adjust(-margin, -margin, margin, margin);
        return Course{points, outline, box, strength, glow, maximized, radius};
    }

    // the part of the screen the light is on at the moment run.at, to be asked for
    Region litPlace(EffectWindow *w, Run &run) const
    {
        const QRectF box = course(w, run).box;
        const RectF frame = w->frameGeometry();
        return box.isNull() ? Region() : band(frame) & RectF(box.translated(frame.x(), frame.y())).adjusted(-1, -1, 1, 1).roundedOut();
    }

    // the light at the moment run.at, drawn over the window
    void light(const RenderViewport &viewport, const Region &deviceRegion, EffectWindow *w, Run &run, qreal opacity)
    {
        const RectF frame = w->frameGeometry();
        const auto &[points, outline, box, strongest, glow, maximized, radius] = course(w, run);
        const qreal strength = strongest * opacity;
        if (box.isNull() || strength <= 0.01) {
            return;
        }
        const RectF place(frame.x() + box.x(), frame.y() + box.y(), box.width(), box.height());
        const Rect device = viewport.mapToDeviceCoordinatesAligned(place);
        if (device.width() < 1 || device.height() < 1) {
            return;
        }
        if (run.light.at != run.at || run.light.device != device || run.light.scale != viewport.scale() || run.light.opacity != opacity) {
            run.light = Lit{run.at, device, viewport.scale(), opacity, {}};
            const qreal sx = device.width() / box.width(), sy = device.height() / box.height();
            const QList<Rect> parts = along(QSize(device.width(), device.height()), unlit(frame).translated(-place.topLeft()), sx, sy);
            const auto drawn = [&, &points = points, &outline = outline, &box = box, glow = glow, maximized = maximized, radius = radius](const Rect &part) {
                return lightPicture(part, points, outline, box, strength, glow, maximized, radius, sx, sy, run);
            };
            for (const Rect &part : parts) {
                if (std::shared_ptr<GLTexture> texture = GLTexture::upload(drawn(part))) {
                    run.light.pieces.append({part, texture});
                }
            }
            // (for tests: NG_EDGELIGHT_DUMP=folder keeps a picture of the first lap half-way round, and one of the glow)
            if (const QString dump = qEnvironmentVariable("NG_EDGELIGHT_DUMP"); !dump.isEmpty()) {
                if (!glow && run.at > Lap * 0.45 && !m_dumped) {
                    m_dumped = true;
                    drawn(Rect(0, 0, device.width(), device.height())).save(dump + QStringLiteral("/edgelight.png"));
                } else if (glow && run.at > Lap + Rise + 500 && !m_dumpedGlow) {
                    m_dumpedGlow = true;
                    drawn(Rect(0, 0, device.width(), device.height())).save(dump + QStringLiteral("/edgelight-glow.png"));
                }
            }
        }
        ShaderBinder binder(ShaderTrait::MapTexture);
        for (const Piece &piece : std::as_const(run.light.pieces)) {
            clipped(piece.picture.get(), piece.place.translated(device.topLeft()), deviceRegion, viewport, binder);
        }
    }

    // one part of the light's picture (part: in the picture of the whole box, sx by sy pixels to one of the window's)
    QImage lightPicture(const Rect &part, const QList<Point> &points, const QRectF &outline, const QRectF &box, qreal strength, bool glow, bool maximized, qreal radius, qreal sx,
                        qreal sy, const Run &run) const
    {
        QImage picture(part.width(), part.height(), QImage::Format_ARGB32_Premultiplied);
        picture.fill(Qt::transparent);
        // (the pieces of the light that come into this part, with room for the widest layer and the longest piece)
        const QRectF near = QRectF(part.x() / sx + box.x(), part.y() / sy + box.y(), part.width() / sx, part.height() / sy).adjusted(-60, -60, 60, 60);
        // Each layer of the light (the wide soft glow, the narrower one, the line) is drawn on its own, as short pieces
        // that keep the light's colour and strength at each point: with flat ends, added up, so that where two pieces
        // meet their edges' part-covered pixels make one whole pixel. With round ends laid one over the other they
        // doubled the light where they met: a line of beads, "seghettato", not a gradient (2026-12-18); with "lighten"
        // the beads were still there. Then the layers over each other.
        // (Two pieces that meet share the edge they meet at, straight out of the window. As lines, each with ends of its
        // own direction, they opened like a fan round the corners, dark spokes between them.)
        struct Layer {
            qreal width;
            qreal white; // (towards white; at the head of the first lap more)
            qreal alpha;
        };
        // ("più sfumato, che stacchi meno con la finestra": the glow wider and its line softer and fainter; it was
        // 12 / 5 / 1.3 px at 10 / 20 / 75 %)
        // (then "con il filo di luce più spesso che scorre intorno": its line 2.2 px, its lights wider)
        // (the soft lights round the line as wide as the glow's softness asks: m_reach / 14, 1 at 50 %)
        const qreal wide = m_reach / 14.0;
        const QList<Layer> layers = glow ? QList<Layer>{{22.0 * wide, 0.10, 0.10}, {10.0 * wide, 0.12, 0.17}, {std::max(2.6, 4.5 * wide), 0.25, 0.36}, {2.2, 0.40, 0.55}}
                                         : QList<Layer>{{9.0, 0.20, 0.18}, {3.0, 0.22, 0.40}, {1.4, 0.25, 0.75}};
        for (const Layer &layer : layers) {
            QImage sheet(picture.size(), QImage::Format_ARGB32_Premultiplied);
            sheet.fill(Qt::transparent);
            {
                QPainter painter(&sheet);
                painter.setRenderHint(QPainter::Antialiasing, true);
                painter.setCompositionMode(QPainter::CompositionMode_Plus);
                painter.translate(-part.x(), -part.y());
                painter.scale(sx, sy);
                painter.translate(-box.topLeft());
                painter.setPen(Qt::NoPen);
                const qreal half = layer.width / 2.0;
                const qreal in = maximized ? half : std::min(half, radius); // (past the corner's middle they would cross)
                for (int i = 1; i < points.size(); ++i) {
                    const Point &from = points[i - 1];
                    const Point &to = points[i];
                    if (!near.contains(from.at) && !near.contains(to.at)) {
                        continue;
                    }
                    const qreal f = to.f;
                    // the glow swells to its middle and dies away at both ends; the first lap grows to its head
                    const qreal a = glow ? strength * std::sin(f * M_PI) : strength * f * f;
                    const qreal white = glow || layer.width > 2.0 ? layer.white : layer.white + 0.6 * f * f;
                    painter.setBrush(colourAt(&run, to.at, outline.width(), white, layer.alpha * a));
                    painter.drawConvexPolygon(QPolygonF{from.at + from.out * half, to.at + to.out * half, to.at - to.out * in, from.at - from.out * in});
                }
            }
            QPainter over(&picture);
            over.drawImage(0, 0, sheet);
        }
        if (!glow) {
            // the head: a small bloom
            QPainter painter(&picture);
            painter.setRenderHint(QPainter::Antialiasing, true);
            painter.translate(-part.x(), -part.y());
            painter.scale(sx, sy);
            painter.translate(-box.topLeft());
            QRadialGradient bloom(points.last().at, 7.0);
            bloom.setColorAt(0, colourAt(&run, points.last().at, outline.width(), 0.6, 0.60 * strength));
            bloom.setColorAt(1, colourAt(&run, points.last().at, outline.width(), 0.6, 0));
            painter.setPen(Qt::NoPen);
            painter.setBrush(bloom);
            painter.drawEllipse(points.last().at, 7.0, 7.0);
        }
        return picture;
    }

    bool m_on = false;
    bool m_animated = true;
    bool m_pulse = true;
    bool m_windowColours = false;
    bool m_dark = true;
    QElapsedTimer m_clock;
    qreal m_gain = 1.0;
    qreal m_reach = 14; // px the still glow reaches out of the window (AuroraEdgeLightSoftness)
    enum Shape { Halo, Glass, Both };
    Shape m_shape = Halo;
    bool m_dumped = false;
    bool m_dumpedGlow = false;
    QColor m_left = QColor(61, 174, 233);
    QColor m_right = QColor(61, 174, 233);
    QHash<EffectWindow *, Run> m_runs;
    QSet<EffectWindow *> m_new; // windows opened and not yet in front
    QTimer m_tick;
};

KWIN_EFFECT_FACTORY_SUPPORTED(EdgeLightEffect, "metadata.json", return EdgeLightEffect::supported();)

}

#include "edgelight.moc"
