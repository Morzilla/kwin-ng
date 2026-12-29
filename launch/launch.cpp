// SPDX-License-Identifier: GPL-2.0-or-later
//
// NG Launch inside the compositor.
//
// When a program is started, a window comes up at once where that program's window was last: a window of KWin's own
// (an internal window made here), so it has the real title bar and frame and is moved, resized and stacked by the
// compositor like any other. It shows the shapes of a window's content. When the program's own window is created it is
// told that place and size before it has drawn anything, and when it is ready it takes the pre-screen's place in the
// same moment: to the eye the window was there from the start and then filled in.
//
// What a start is and whose it is: KWin tells its effects the start's token and the program's icon (startupAdded), not
// its name; the program is found from the icon among the installed ones. Several programs can name one icon: see
// started() for what is done then.
// The places are kept in the same file as the first NG Launch's (~/.config/ng-launch/places.conf).
//
// NG_LAUNCH_DEBUG=1 (or a file $XDG_RUNTIME_DIR/ng-launch/debug) tells what it does; NG_LAUNCH_TRIAL=program opens that
// program's pre-screen for a few seconds a moment after the effect is loaded.

#include <effect/effect.h>
#include <effect/effecthandler.h>
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effectwindow.h>
#include <opengl/glframebuffer.h>
#include <opengl/gltexture.h>
#include <opengl/glshader.h>
#include <opengl/glshadermanager.h>
#include <options.h>
#include <wayland/display.h>
#include <wayland_server.h>
#include <window.h>
#include <workspace.h>
#include <xdgactivationv1.h>

#include <KConfigGroup>
#include <KDecoration3/Decoration>
#include <KDecoration3/DecorationButton>
#include <KService>
#include <KShell>
#include <KSharedConfig>

#include "auroralights.h" // (ng/auroralights.h: the lights of a window computed and dithered)

#define NG_CATALOGUE_NO_KI18N
#include "ngcatalogue.h" // (ng/ngcatalogue.h: the languages of the texts)
#include "iconink.h" // (ng/iconink.h: an icon of one fixed colour in another)

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QIcon>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPointer>
#include <QRasterWindow>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QSurfaceFormat>
#include <QTimer>
#include <QVariantAnimation>

#include <epoxy/gl.h>

#include <QRegion>
#include <QResizeEvent>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

namespace KWin
{

namespace
{
// ms before a pre-screen shows: a program that is there sooner shows nothing (NG_LAUNCH_DELAY sets another, for trials)
// What the settings choose (breezengrc, group Launch; Breeze NG's settings, page "Program start"). Read when the
// effect comes, at every start of a program, and when KWin tells this effect to (reconfigureEffect).
//   Feedback        prescreen (the pre-screen), bounce (KWin's own icon by the pointer), none
//   Kind            what the pre-screen is: skeleton (a window with the shapes of its content), splash (a window with
//                   the program's icon and name), outline (a nearly empty sheet with a line round it), tile (a small
//                   card where the window will be), grow (as splash, growing from where the program was started),
//                   discreet (no window: a small pill at the top of the screen). Anything else is skeleton.
//   Entrance        how the pre-screen comes: fade (it fades in where the window will be), zoom (it also grows out of
//                   the point where the program was started, the icon that was clicked, as the kind "grow" does:
//                   for every kind that is a window; asked for 2026-12-15)
//   Style           what moves on the pre-screen: shimmer, pulse, build, line, wave, aurora, still (see
//                   PreScreen::paintEvent);
//                   Shimmer=false, the older switch, is still read as "still"
//   Delay           ms before the pre-screen shows (a program quicker than that has none); NG_LAUNCH_DELAY wins
//   Dissolve        instant, quick, soft: how the pre-screen gives way to the window
//   RememberPlaces  the pre-screen comes where the program's window last was, and as large
//   WaitForContent  the window is held back until it has drawn something
//   Exclude         programs (desktop file names) that get no pre-screen
// and, from the look's own group (Common): whether the look is Aurora, whose windows are glass (see paintScreen)
struct Chosen {
    enum Feedback { PreScreenShown, Bounce, Nothing };
    Feedback feedback = PreScreenShown;
    enum Kind { Skeleton, Splash, Outline, Tile, Grow, Discreet };
    Kind kind = Skeleton;
    enum Style { Shimmer, Pulse, Build, Line, Wave, Aurora, Still };
    Style style = Shimmer;
    int delay = 150;
    int dissolve = 180;
    bool remember = true;
    bool wait = true;
    bool zoom = false; // Entrance=zoom: every pre-screen comes out of the point where the program was started
    QStringList exclude;
    bool glass = false;
};
Chosen s_chosen;
void readChosen()
{
    const KSharedConfig::Ptr file = KSharedConfig::openConfig(QStringLiteral("breezengrc"));
    file->reparseConfiguration();
    const KConfigGroup group = file->group(QStringLiteral("Launch"));
    const QString feedback = group.readEntry("Feedback", QStringLiteral("prescreen"));
    s_chosen.feedback = feedback == QLatin1String("bounce") ? Chosen::Bounce : feedback == QLatin1String("none") ? Chosen::Nothing : Chosen::PreScreenShown;
    const QString kind = group.readEntry("Kind", QStringLiteral("skeleton"));
    s_chosen.kind = kind == QLatin1String("splash") ? Chosen::Splash : kind == QLatin1String("outline") ? Chosen::Outline : kind == QLatin1String("tile") ? Chosen::Tile
        : kind == QLatin1String("grow") ? Chosen::Grow : kind == QLatin1String("discreet") ? Chosen::Discreet : Chosen::Skeleton;
    // (Style; without it the older key Shimmer, a switch: off is "still")
    const QString style = group.readEntry("Style", group.readEntry("Shimmer", true) ? QStringLiteral("shimmer") : QStringLiteral("still"));
    s_chosen.style = style == QLatin1String("pulse") ? Chosen::Pulse : style == QLatin1String("build") ? Chosen::Build : style == QLatin1String("line") ? Chosen::Line
        : style == QLatin1String("wave") ? Chosen::Wave : style == QLatin1String("aurora") ? Chosen::Aurora
        : style == QLatin1String("still") ? Chosen::Still : Chosen::Shimmer;
    s_chosen.delay = qEnvironmentVariableIsSet("NG_LAUNCH_DELAY") ? qEnvironmentVariableIntValue("NG_LAUNCH_DELAY") : qBound(0, group.readEntry("Delay", 150), 2000);
    const QString dissolve = group.readEntry("Dissolve", QStringLiteral("quick"));
    s_chosen.dissolve = dissolve == QLatin1String("instant") ? 1 : dissolve == QLatin1String("soft") ? 320 : 180;
    s_chosen.remember = group.readEntry("RememberPlaces", true);
    s_chosen.wait = group.readEntry("WaitForContent", true);
    s_chosen.zoom = group.readEntry("Entrance", QStringLiteral("fade")) == QLatin1String("zoom");
    s_chosen.exclude = group.readEntry("Exclude", QStringList());
    s_chosen.glass = file->group(QStringLiteral("Common")).readEntry("Variant", QString()) == QLatin1String("Aurora");
}
const int Longest = 15000; // ms a pre-screen is up at most, however the start goes
const int OpaqueWait = 300; // ms a wholly opaque window is given to turn into the look's glass (see paintScreen)
const int Settled = 80; // ms a held window's look has to stay the same before it is shown (a program known to be opaque: not waited for)
const int HoldLongest = 1500; // ms a program's window is held back at most, waiting for it to show something
const int GrowTime = 260; // ms a pre-screen of the kind "grow" takes to come out of the point where the program was started
const int GlideTime = 200; // ms the pre-screen takes to the size of a window that came with its own
const int Refused = 30000; // ms the window of a start is still turned away after its pre-screen was closed: see dismiss()
const int RefusedMore = 3000; // and once one of its windows has come, for a second one
const int Asks = 1200; // ms a window that was told to close is kept unseen: still there then, it has something to ask
const int AfterOver = 2500; // ms a pre-screen stays after a start that was told over without a window

// The debugging aids are switched on by hand, with a file or a folder made in $XDG_RUNTIME_DIR/ng-launch (they can be
// made and removed while KWin runs, whose environment cannot be changed then):
//   debug  a file: the effect tells what it does (as NG_LAUNCH_DEBUG does)
//   looks  a folder, with "debug": what each held window showed, as pictures (see look())
//   film   a folder: the top of the pre-screen's place on the screen, frame by frame (see show())
// They were in /tmp, where any user of the machine can make them: the pictures of this user's windows were then
// written to a folder of somebody else's making (review of 2026-12-15). The runtime folder is the user's alone.
// (no such folder known: an empty name, which no file has, and the aids are off)
QString aid(const QString &name)
{
    static const QString folder = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    return folder.isEmpty() ? QString() : folder + QStringLiteral("/ng-launch/") + name;
}

bool chatty()
{
    static const bool byEnvironment = qEnvironmentVariableIsSet("NG_LAUNCH_DEBUG");
    return byEnvironment || QFileInfo::exists(aid(QStringLiteral("debug")));
}

void tell(const QString &text)
{
    if (chatty()) {
        static QElapsedTimer clock;
        if (!clock.isValid()) {
            clock.start();
        }
        qWarning().noquote() << "ng_launch:" << QStringLiteral("%1 ms").arg(clock.elapsed()) << text;
    }
}

QString rectText(const RectF &r)
{
    return QStringLiteral("%1,%2 %3x%4").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height());
}
}

// what a program's window is made of, roughly: the shapes its pre-screen shows
enum class Shape { SidebarRows, SidebarIcons, SidebarForm, Browser, Cards, Editor, Generic };

Shape shapeOf(const QString &program, const QStringList &categories)
{
    const QString id = program.toLower();
    if (id == QLatin1String("org.kde.dolphin")) {
        return Shape::SidebarIcons; // (KDE's own opens with its folders as icons)
    }
    if (id.contains(QLatin1String("dolphin")) || categories.contains(QLatin1String("FileManager"))) {
        return Shape::SidebarRows;
    }
    if (id.contains(QLatin1String("systemsettings")) || categories.contains(QLatin1String("Settings"))) {
        return Shape::SidebarForm;
    }
    if (categories.contains(QLatin1String("WebBrowser"))) {
        return Shape::Browser;
    }
    if (id.contains(QLatin1String("discover")) || categories.contains(QLatin1String("PackageManager"))) {
        return Shape::Cards;
    }
    if (categories.contains(QLatin1String("TextEditor")) || categories.contains(QLatin1String("TerminalEmulator")) || categories.contains(QLatin1String("WordProcessor"))
        || categories.contains(QLatin1String("IDE"))) {
        return Shape::Editor;
    }
    return Shape::Generic;
}

// The sheet with the shapes of a window's content, and a light running over them while the program loads. It is the
// content only: the title bar and the frame are the decoration's, as on every window (a program that draws its own
// title bar gets a bare sheet, with a title row drawn on it). The sheet is the glass of a Breeze NG Aurora window,
// with the look's own settings, so that the program's window, when it comes, is the same thing filled in.
class PreScreen : public QRasterWindow
{
public:
    // (kind: what it is, as the settings chose when the program was started; see Chosen)
    PreScreen(const QString &name, const QIcon &icon, Shape shape, bool bare, Chosen::Kind kind)
        : m_name(name)
        , m_icon(icon)
        , m_shape(shape)
        , m_bare(bare)
        , m_kind(kind)
    {
        setTitle(name);
        setIcon(icon);
        setFlags(bare ? (Qt::Window | Qt::FramelessWindowHint)
                      : (Qt::Window | Qt::WindowTitleHint | Qt::WindowSystemMenuHint | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint));
        setMinimumSize(kind == Chosen::Tile ? QSize(120, 90) : kind == Chosen::Discreet ? QSize(60, 24) : QSize(240, 160));
        if (kind == Chosen::Discreet) {
            // The pill is not a window to work with: it takes no focus, is in no task bar, stays over the windows
            // and lets the clicks through. It is made as a tool tip is. The compositor's own windows of that kind
            // are neither placed nor moved by it, have no frame and are not given the focus (so the headers and
            // KWin's own tool tips say; what the task bar and the stacking make of one is asked for by name as
            // well, in LaunchEffect::showPill()).
            setFlags(Qt::ToolTip | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus | Qt::WindowStaysOnTopHint | Qt::WindowTransparentForInput);
            // (English and Italian here, the other languages in po/<language>.po, which are put in the plugin)
            static const NgCatalogue texts("kwin-ng", ":/kwin-ng-po");
            m_label = name.isEmpty() ? texts.text("Opening…", "Apro…") : texts.text("Opening %1…", "Apro %1…").arg(name);
        }
        QSurfaceFormat format = requestedFormat();
        format.setAlphaBufferSize(8);
        setFormat(format);
        // (what is behind the glass is blurred, as behind the program's window: the whole of it. Not behind the
        // outline, which is there to let what is behind be seen as it is.)
        // (nor behind the pill: the blur is of the whole rectangle, and would show its corners round the pill)
        // (the region follows the sheet's round corners: see blurRegion(), made again at every size)
        if (kind != Chosen::Outline && kind != Chosen::Discreet) {
            setProperty("kwin_blur", QVariant::fromValue(QRegion()));
        }

        const KSharedConfig::Ptr colours = KSharedConfig::openConfig(QStringLiteral("kdeglobals"));
        m_window = colours->group(QStringLiteral("Colors:Window")).readEntry("BackgroundNormal", QColor(32, 35, 38));
        m_text = colours->group(QStringLiteral("Colors:Window")).readEntry("ForegroundNormal", QColor(252, 252, 252));
        m_highlight = colours->group(QStringLiteral("Colors:Selection")).readEntry("BackgroundNormal", QColor(61, 174, 233));
        m_dark = m_window.lightnessF() < 0.5;
        const QString theme = KConfig(QStringLiteral("kdeglobals"), KConfig::CascadeConfig).group(QStringLiteral("Icons")).readEntry("Theme", QString());
        if (theme.startsWith(QLatin1String("NeoLine-Accent"))) {
            const QString index = QStandardPaths::locate(QStandardPaths::GenericDataLocation, QStringLiteral("icons/") + theme + QStringLiteral("/index.theme"));
            if (!index.isEmpty()) {
                m_ink = QColor(KConfig(index, KConfig::SimpleConfig).group(QStringLiteral("Icon Theme")).readEntry("X-NG-Accent", QString()));
            }
        }

        m_clock.start();
        m_sweep.setInterval(33);
        QObject::connect(&m_sweep, &QTimer::timeout, this, [this] {
            update();
        });
        if (s_chosen.style != Chosen::Still) { // (a still picture needs no clock)
            m_sweep.start();
        }
    }

    // The program's icon. The NeoLine Accent icons have their colour in their files, and KWin goes on drawing the
    // pictures of the theme it read first: after a change of look a light icon lay on the light glass, hardly seen. An
    // icon of one colour takes the colour of the theme in use, or white on the outline, which has the desktop behind it.
    void paintIcon(QPainter *painter, const QRect &where) const
    {
        if (!m_ink.isValid()) {
            m_icon.paint(painter, where);
            return;
        }
        const qreal ratio = painter->device() ? painter->device()->devicePixelRatioF() : 1.0;
        painter->drawPixmap(where, BreezeNg::inkedIcon(m_icon.pixmap(where.size(), ratio), m_kind == Chosen::Outline ? QColor(255, 255, 255) : m_ink));
    }

    std::function<void()> closed; // called when it was closed by the user (KWin hides it; when it is deleted this is not called)

    void hideEvent(QHideEvent *event) override
    {
        QRasterWindow::hideEvent(event);
        if (closed) {
            std::exchange(closed, {})();
        }
    }

    // how large the pill of the kind "discreet" is: the icon, what it says, and no wider than 420
    QSize pillSize() const
    {
        const QFontMetricsF metrics(QGuiApplication::font());
        return QSize(qMin(420, 36 + int(std::ceil(metrics.horizontalAdvance(m_label))) + 16), 34);
    }

    // (while the pre-screen glides to another size its glass is stretched: made again at every step it took half the time)
    void setGliding(bool gliding)
    {
        m_gliding = gliding;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(QRect(QPoint(0, 0), size()), Qt::transparent);
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        const QRectF sheetRect(QPointF(0, 0), QSizeF(size()));
        const QColor ink = m_dark ? QColor(255, 255, 255) : QColor(30, 42, 66);
        const auto faded = [&ink](qreal alpha) {
            QColor c = ink;
            c.setAlphaF(alpha);
            return c;
        };
        const qreal radius = 14.0;
        if (m_kind == Chosen::Discreet) {
            // (the pill: the window colour nearly whole, round at both ends, the icon, "Opening …", and under the
            // words a line of the accent that runs as the style "line" does; with "still" it is drawn once)
            const QRectF pill = sheetRect.adjusted(0.5, 0.5, -0.5, -0.5);
            QColor sheet = m_window;
            sheet.setAlphaF(0.94);
            painter.setPen(QPen(faded(m_dark ? 0.16 : 0.12), 1));
            painter.setBrush(sheet);
            painter.drawRoundedRect(pill, pill.height() / 2, pill.height() / 2);
            paintIcon(&painter, QRect(12, (height() - 16) / 2, 16, 16));
            const QRectF words(36, 0, width() - 36 - 16, height() - 4);
            painter.setPen(m_text);
            painter.drawText(words, Qt::AlignLeft | Qt::AlignVCenter, QFontMetricsF(painter.font()).elidedText(m_label, Qt::ElideRight, words.width() + 1));
            runLine(painter, QRectF(words.left(), height() - 8, words.width(), 2));
            return;
        }
        if (m_bare) {
            // (a sheet with no frame round it: its own round corners and hairline)
            QPainterPath clip;
            clip.addRoundedRect(sheetRect.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
            painter.setClipPath(clip);
        }
        if (m_kind == Chosen::Outline) {
            // Almost nothing: the window colour so thin that what is behind shows through nearly as it is, no
            // lights, a line round it that breathes slowly (every 2.6 s; with the style "still" it does not), and
            // who is coming, small, in the middle. Always a bare sheet (see LaunchEffect::show()).
            QColor sheet = m_window;
            sheet.setAlphaF(0.18);
            painter.fillRect(sheetRect, sheet);
            const qreal breath = s_chosen.style == Chosen::Still ? 0.5 : 0.5 + 0.5 * std::sin(m_clock.elapsed() / 2600.0 * 2.0 * M_PI);
            painter.setPen(QPen(faded(0.22 + 0.30 * breath), 1.5));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(sheetRect.adjusted(1.0, 1.0, -1.0, -1.0), radius - 0.5, radius - 0.5);
            paintWho(painter, sheetRect, 40, false);
            return;
        }
        if (m_glass.isNull() || (m_glassFor != size() && !m_gliding)) {
            makeGlass();
        }
        if (m_glass.isNull()) {
            QColor sheet = m_window;
            sheet.setAlphaF(m_dark ? 0.70 : 0.78);
            painter.fillRect(sheetRect, sheet);
        } else {
            painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
            if (s_chosen.style == Chosen::Aurora) {
                // (the picture of the glass a little larger than the sheet, moved round slowly: its lights drift in
                // the corners. A turn takes fourteen seconds; the picture is never made again for it)
                const qreal turn = m_clock.elapsed() / 14000.0 * 2.0 * M_PI;
                const qreal grow = 0.07 + 0.03 * std::sin(turn * 0.5);
                QRectF moved = sheetRect.adjusted(-sheetRect.width() * grow, -sheetRect.height() * grow, sheetRect.width() * grow, sheetRect.height() * grow);
                moved.translate(sheetRect.width() * 0.05 * std::sin(turn), sheetRect.height() * 0.04 * std::cos(turn));
                painter.drawImage(moved, m_glass, QRectF(m_glass.rect()));
            } else {
                painter.drawImage(sheetRect, m_glass, QRectF(m_glass.rect()));
            }
        }
        if (m_bare) {
            painter.setPen(QPen(faded(m_dark ? 0.14 : 0.10), 1));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(sheetRect.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
        }

        if (m_kind == Chosen::Tile) {
            // (a card, not a window: who is coming, and under it a line of the accent that runs as the style "line"
            // does, whatever the style; with "still" it is drawn once and stays)
            paintWho(painter, QRectF(0, 0, width(), height() - 26), 48, false);
            runLine(painter, QRectF(24, height() - 26, width() - 48, 3));
            return;
        }

        // a bare sheet has a title row of its own: the program's icon and name, three dots for the buttons
        qreal top = 10;
        if (m_bare) {
            const int titleHeight = 38;
            paintIcon(&painter, QRect(12, (titleHeight - 20) / 2, 20, 20));
            QFont bold = painter.font();
            bold.setWeight(QFont::DemiBold);
            painter.setFont(bold);
            painter.setPen(m_text);
            painter.drawText(QRect(40, 0, width() - 120, titleHeight), Qt::AlignLeft | Qt::AlignVCenter, m_name);
            painter.setPen(Qt::NoPen);
            painter.setBrush(faded(0.20));
            for (int i = 0; i < 3; ++i) {
                painter.drawEllipse(QRectF(width() - 26 - i * 20, (titleHeight - 12) / 2.0, 12, 12));
            }
            top = titleHeight;
        }

        if (m_kind == Chosen::Splash || m_kind == Chosen::Grow) {
            // (no shapes: who is coming, in the middle of what the title leaves. Of the styles the line runs here as
            // on the skeleton, and the lights of the glass drift, above; the others move shapes, and there are none)
            if (s_chosen.style == Chosen::Line) {
                runLine(painter, QRectF(10, top - 1, width() - 20, 3));
            }
            paintWho(painter, QRectF(0, top, width(), height() - top), 96, true);
            return;
        }

        // the shapes of the window's content
        QList<QPair<QRectF, qreal>> blocks; // rectangle, radius
        const QRectF body(10, top, width() - 20, height() - top - 10);
        const qreal gap = 10;
        const auto pill = [&blocks](const QRectF &r) {
            blocks.append({r, r.height() / 2});
        };
        switch (m_shape) {
        case Shape::SidebarRows: {
            const qreal side = qBound(150.0, body.width() * 0.22, 260.0);
            blocks.append({QRectF(body.left(), body.top(), side, body.height()), 10});
            const qreal x = body.left() + side + gap, w = body.right() - x;
            pill(QRectF(x, body.top(), w * 0.6, 32));
            for (qreal y = body.top() + 32 + gap; y + 34 <= body.bottom(); y += 34 + 6) {
                pill(QRectF(x, y, w, 34));
            }
            break;
        }
        case Shape::SidebarIcons: {
            // (the toolbar over the whole width, under it the places and the icons with their names)
            for (int i = 0; i < 3; ++i) {
                pill(QRectF(body.left() + 4 + i * 34, body.top() + 3, 26, 26));
            }
            const qreal side = qBound(132.0, body.width() * 0.15, 160.0);
            const qreal x = body.left() + side + gap, w = body.right() - x;
            pill(QRectF(x, body.top(), w - 90, 32));
            const qreal y = body.top() + 32 + gap;
            blocks.append({QRectF(body.left(), y, side, body.bottom() - y), 10});
            const int columns = qMax(1, int(w / 140));
            const qreal cell = w / columns;
            for (int i = 0; i < 4 * columns; ++i) {
                const QPointF middle(x + (i % columns + 0.5) * cell, y + 36 + (i / columns) * 101);
                if (middle.y() + 50 > body.bottom()) {
                    break;
                }
                blocks.append({QRectF(middle.x() - 26, middle.y() - 24, 52, 48), 10});
                blocks.append({QRectF(middle.x() - 32, middle.y() + 36, 64, 10), 5});
            }
            break;
        }
        case Shape::SidebarForm: {
            const qreal side = qBound(180.0, body.width() * 0.26, 280.0);
            blocks.append({QRectF(body.left(), body.top(), side, body.height()), 10});
            const qreal x = body.left() + side + 2 * gap, w = body.right() - x - gap;
            blocks.append({QRectF(x, body.top() + 6, w * 0.35, 20), 8});
            for (qreal y = body.top() + 50; y + 30 <= body.bottom() - 10; y += 30 + 16) {
                blocks.append({QRectF(x, y + 8, w * 0.24, 14), 7});
                pill(QRectF(x + w * 0.28, y, w * 0.5, 30));
            }
            break;
        }
        case Shape::Editor: {
            static const qreal widths[] = {0.62, 0.88, 0.74, 0.40, 0.81, 0.66, 0.90, 0.52, 0.70, 0.84, 0.30};
            int i = 0;
            for (qreal y = body.top() + 10; y + 12 <= body.bottom() - 6; y += 12 + 12, ++i) {
                blocks.append({QRectF(body.left() + 10, y, (body.width() - 20) * widths[i % 11], 12), 6});
            }
            break;
        }
        case Shape::Browser: {
            pill(QRectF(body.left(), body.top(), 180, 30));
            pill(QRectF(body.left() + 190, body.top(), 140, 30));
            pill(QRectF(body.left(), body.top() + 30 + gap, body.width(), 34));
            blocks.append({QRectF(body.left(), body.top() + 74 + gap, body.width(), body.height() - 74 - gap), 10});
            break;
        }
        case Shape::Cards: {
            const qreal side = qBound(160.0, body.width() * 0.22, 240.0);
            blocks.append({QRectF(body.left(), body.top(), side, body.height()), 10});
            const qreal x0 = body.left() + side + gap, w = body.right() - x0;
            const int columns = qMax(2, int(w / 240));
            const qreal cardW = (w - (columns - 1) * gap) / columns;
            for (qreal y = body.top(); y + 110 <= body.bottom(); y += 110 + gap) {
                for (int c = 0; c < columns; ++c) {
                    blocks.append({QRectF(x0 + c * (cardW + gap), y, cardW, 110), 12});
                }
            }
            break;
        }
        case Shape::Generic:
            blocks.append({QRectF(body.left(), body.top(), body.width(), 36), 10});
            blocks.append({QRectF(body.left(), body.top() + 36 + gap, body.width(), body.height() - 36 - gap), 10});
            break;
        }
        // The shapes, and what moves while the program loads (the settings' Style):
        //   shimmer  a light runs over the shapes, left to right, every 1.3 s
        //   pulse    the shapes breathe, lighter and fainter, every 1.8 s
        //   build    the shapes come one after the other, each rising a little into its place, then breathe faintly
        //   line     the shapes are still; a line of the accent runs under the title, as a progress bar with no end
        //   wave     the shapes light up in turn, one after the other, round and round
        //   aurora   the shapes are still; the lights of the glass drift slowly (see where the glass is drawn)
        //   still    nothing moves
        const qreal base = m_dark ? 0.09 : 0.07;
        const qint64 now = m_clock.elapsed();
        painter.setPen(Qt::NoPen);
        QPainterPath shapes;
        for (int i = 0; i < blocks.size(); ++i) {
            QRectF rect = blocks.at(i).first;
            const qreal round = blocks.at(i).second;
            qreal alpha = base;
            if (s_chosen.style == Chosen::Pulse) {
                alpha = base * (0.70 + 0.45 * (0.5 + 0.5 * std::sin(now / 1800.0 * 2.0 * M_PI)));
            } else if (s_chosen.style == Chosen::Build) {
                // (all of them within 0.9 s, however many there are; each takes a quarter of a second to come)
                const qreal step = qMin(70.0, 900.0 / qMax(1, int(blocks.size())));
                const qreal t = qBound(0.0, (now - i * step) / 240.0, 1.0);
                const qreal eased = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
                const qreal built = blocks.size() * step + 240.0;
                alpha = base * eased * (now > built ? 0.88 + 0.24 * (0.5 + 0.5 * std::sin((now - built) / 2200.0 * 2.0 * M_PI - M_PI / 2.0)) : 1.0);
                rect.translate(0, (1.0 - eased) * 8.0);
            } else if (s_chosen.style == Chosen::Wave) {
                // (each shape a tenth of a second after the one before; lit for half of a turn of 1.8 s)
                const qreal t = ((now + 1800 * 16 - i * 110) % 1800) / 1800.0;
                alpha = base * (1.0 + 1.3 * (t < 0.5 ? std::sin(t / 0.5 * M_PI) : 0.0));
            }
            if (alpha <= 0.001) {
                continue;
            }
            painter.setBrush(faded(alpha));
            painter.drawRoundedRect(rect, round, round);
            shapes.addRoundedRect(rect, round, round);
        }
        if (s_chosen.style == Chosen::Line) {
            runLine(painter, QRectF(body.left(), top - 1, body.width(), 3));
        }
        if (s_chosen.style != Chosen::Shimmer) {
            return;
        }
        const qreal phase = (now % 1300) / 1300.0;
        const qreal band = width() * 0.45, x = -band + phase * (width() + band);
        QLinearGradient light(x, 0, x + band, 0);
        light.setColorAt(0.0, faded(0.0));
        light.setColorAt(0.5, faded(m_dark ? 0.10 : 0.08));
        light.setColorAt(1.0, faded(0.0));
        painter.setClipPath(shapes, Qt::IntersectClip);
        painter.fillRect(sheetRect, light);
    }

private:
    // the colour things are drawn in on the sheet, as see-through as said
    QColor inked(qreal alpha) const
    {
        QColor c = m_dark ? QColor(255, 255, 255) : QColor(30, 42, 66);
        c.setAlphaF(alpha);
        return c;
    }

    // Who is coming: the program's icon, its name under it, in the middle of a rectangle. With dots: three of them
    // under the name that light up in turn, every 1.2 s (not with the style "still": nothing moves then).
    // (the icon as large as said where there is room: on a small sheet a third of its shorter side)
    void paintWho(QPainter &painter, const QRectF &where, int iconSize, bool dots)
    {
        const int icon = qBound(16, int(qMin(where.width(), where.height()) / 3), iconSize);
        QFont font = painter.font();
        font.setWeight(QFont::DemiBold);
        if (icon >= 64 && font.pointSizeF() > 0) {
            font.setPointSizeF(font.pointSizeF() * 1.35);
        }
        painter.setFont(font);
        const QFontMetricsF metrics(font);
        const qreal gap = icon >= 64 ? 16 : 8, dotsHeight = dots ? 26 : 0;
        const qreal nameHeight = m_name.isEmpty() ? 0 : metrics.height();
        qreal y = where.center().y() - (icon + gap + nameHeight + dotsHeight) / 2;
        paintIcon(&painter, QRect(qRound(where.center().x() - icon / 2.0), qRound(y), icon, icon));
        y += icon + gap;
        if (!m_name.isEmpty()) {
            const QRectF line(where.left() + 12, y, where.width() - 24, nameHeight);
            if (m_kind == Chosen::Outline) { // (on the desktop itself, whatever it is: white with a shadow, as on the desktop)
                painter.setPen(QColor(0, 0, 0, 130));
                painter.drawText(line.translated(0, 1), Qt::AlignHCenter | Qt::AlignVCenter, metrics.elidedText(m_name, Qt::ElideRight, line.width()));
            }
            painter.setPen(m_kind == Chosen::Outline ? QColor(255, 255, 255) : m_text);
            painter.drawText(line, Qt::AlignHCenter | Qt::AlignVCenter, metrics.elidedText(m_name, Qt::ElideRight, line.width()));
            y += nameHeight;
        }
        if (!dots) {
            return;
        }
        painter.setPen(Qt::NoPen);
        const qreal turn = (m_clock.elapsed() % 1200) / 1200.0 * 3.0; // (each dot has a third of the turn)
        for (int i = 0; i < 3; ++i) {
            const qreal mine = std::fmod(turn - i + 3.0, 3.0);
            const qreal lit = (s_chosen.style == Chosen::Still || mine >= 1.0) ? 0.0 : std::sin(mine * M_PI);
            painter.setBrush(inked(0.16 + 0.40 * lit));
            painter.drawEllipse(QPointF(where.center().x() + (i - 1) * 18.0, y + 18), 4.0, 4.0);
        }
    }

    // a track, and on it a stretch of the accent that crosses it, growing and shrinking as it goes, every 1.4 s (the
    // Style "line", across the sheet under the title; some kinds have one of their own)
    void runLine(QPainter &painter, const QRectF &track)
    {
        const qreal round = track.height() / 2;
        painter.setPen(Qt::NoPen);
        painter.setBrush(inked(m_dark ? 0.10 : 0.08));
        painter.drawRoundedRect(track, round, round);
        const qreal phase = (m_clock.elapsed() % 1400) / 1400.0;
        const qreal head = qMin(1.0, phase * 1.5), tail = qMax(0.0, phase * 1.5 - 0.5);
        QColor accent = m_highlight;
        accent.setAlphaF(0.90);
        painter.setBrush(accent);
        painter.drawRoundedRect(QRectF(track.left() + track.width() * tail, track.top(), track.width() * (head - tail), track.height()), round, round);
    }

    // The sheet of a Breeze NG Aurora window, with the look's own settings (breezengrc [Common]): the window colour as
    // see-through as the windows are, the lights of the accent in its corners, the grain. Another look, or no Breeze
    // NG: none (a plain sheet is drawn). Made at half the size and stretched: the lights are soft, and every pixel of
    // them is computed. Made again when the sheet changes size.
    void makeGlass()
    {
        m_glass = QImage();
        m_glassFor = size();
        const KSharedConfig::Ptr look = KSharedConfig::openConfig(QStringLiteral("breezengrc"));
        const KConfigGroup common = look->group(QStringLiteral("Common"));
        if (common.readEntry("Variant", QString()) != QLatin1String("Aurora") || size().isEmpty()) {
            return;
        }
        const int set = common.readEntry("AuroraBodyOpacity", -1);
        const int opacity = set < 0 ? (m_dark ? 60 : 40) : qBound(10, set, 100);
        QColor sheet = m_window;
        sheet.setAlphaF(opacity / 100.0);
        const qreal hue = m_highlight.hslHueF() < 0 ? 0.58 : m_highlight.hslHueF();
        const qreal saturation = m_highlight.hslSaturationF() < 0.15 ? m_highlight.hslSaturationF() : qBound(0.60, m_highlight.hslSaturationF() * 1.4, 0.95);
        const QColor accent = QColor::fromHslF(hue, saturation, m_dark ? 0.62 : 0.76);
        QColor second = QColor::fromHslF(std::fmod(hue + 0.17, 1.0), saturation, m_dark ? 0.64 : 0.78);
        const QString chosenName = common.readEntry("AuroraSecondAccent", QString());
        if (const QColor chosen(chosenName); chosen.isValid() && !chosenName.isEmpty()) {
            second = QColor::fromHslF(chosen.hslHueF() < 0 ? hue : chosen.hslHueF(), chosen.hslSaturationF() < 0.15 ? chosen.hslSaturationF() : qBound(0.60, chosen.hslSaturationF() * 1.4, 0.95),
                                      m_dark ? 0.64 : 0.78);
        }
        const qreal strength = (m_dark ? 1.0 : 0.95) * qBound(0, common.readEntry("AuroraLights", 100), 180) / 100.0;
        const qreal ratio = 0.5;
        QImage image((QSizeF(size()) * ratio).toSize().expandedTo(QSize(1, 1)), QImage::Format_ARGB32_Premultiplied);
        if (image.isNull()) {
            return; // (no memory for it: the plain sheet is drawn, as with another look)
        }
        image.setDevicePixelRatio(ratio);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        const QRectF window(QPointF(0, 0), QSizeF(size()));
        painter.fillRect(window, sheet);
        QList<QColor> washes;
        if (!m_dark) {
            washes.append(QColor(255, 255, 255, qMin(120, 2 * opacity)));
            QColor wash = accent;
            wash.setAlphaF(qMin(1.0, 0.10 * strength));
            washes.append(wash);
        }
        QList<BreezeNg::AuroraLight> lights;
        if (strength > 0 && common.readEntry("AuroraCornerLights", true)) {
            const bool right = common.readEntry("AuroraAccentRight", false);
            const qreal ofAccent = strength * qBound(0, common.readEntry("AuroraAccentStrength", 100), 200) / 100.0;
            const qreal ofSecond = strength * qBound(0, common.readEntry("AuroraSecondStrength", 100), 200) / 100.0;
            const qreal lightRadius = qBound(260.0, window.width() * 0.55, 620.0);
            lights.append({right ? window.topRight() : window.topLeft(), lightRadius, accent, 0.52 * ofAccent});
            lights.append({right ? window.topLeft() : window.topRight(), lightRadius * 0.8, second, 0.36 * ofSecond});
            lights.append({right ? window.bottomLeft() : window.bottomRight(), lightRadius * 0.9, accent, 0.32 * ofAccent});
        }
        BreezeNg::paintAuroraLights(&painter, window, sheet, washes, lights, qBound(0, common.readEntry("AuroraGrain", 30), 100));
        painter.end();
        m_glass = image;
    }

    // The blur behind the glass, the shape of the sheet: with the whole rectangle (an empty region) the blur showed
    // round every round corner, a small square of the desktop blurred and brighter (his screenshot, 2026-12-18). A
    // bare sheet is round at its four corners; under the decoration's title bar, at the two lower ones. (A region has
    // no half pixels: each row of a corner starts where the curve has covered at least half of the pixel.)
    QRegion blurRegion() const
    {
        const int w = width();
        const int h = height();
        const int r = qMin(14, qMin(w, h) / 2);
        QRegion region(0, 0, w, h);
        for (int y = 0; y < r; ++y) {
            const qreal dy = r - y - 0.5;
            const int cut = qCeil(r - std::sqrt(qMax<qreal>(0.0, qreal(r) * r - dy * dy)) - 0.5);
            if (cut <= 0) {
                continue;
            }
            const auto corners = [&](int row) {
                region -= QRegion(0, row, cut, 1);
                region -= QRegion(w - cut, row, cut, 1);
            };
            if (m_bare) {
                corners(y);
            }
            corners(h - 1 - y);
        }
        return region;
    }

    void resizeEvent(QResizeEvent *event) override
    {
        QRasterWindow::resizeEvent(event);
        if (m_kind != Chosen::Outline && m_kind != Chosen::Discreet && width() > 0 && height() > 0) {
            setProperty("kwin_blur", QVariant::fromValue(blurRegion()));
        }
    }

    QString m_name;
    QString m_label; // the kind "discreet": what the pill says
    QIcon m_icon;
    QColor m_ink; // (see paintIcon)
    Shape m_shape;
    bool m_bare;
    Chosen::Kind m_kind;
    QColor m_window, m_text, m_highlight;
    bool m_dark = true;
    QImage m_glass;
    QSize m_glassFor;
    bool m_gliding = false;
    QElapsedTimer m_clock;
    QTimer m_sweep;
};

class LaunchEffect : public Effect
{
    Q_OBJECT

public:
    LaunchEffect()
        : m_places(QStringLiteral("ng-launch"), QStringLiteral("places"))
    {
        // (the pre-screen is the sign that a program is starting: the icon bouncing by the pointer is not shown
        // beside it. It comes back when this effect goes.)
        // (not from inside the loading of this effect, nor from inside its unloading: a moment later)
        readChosen();
        m_bouncing = effects->isEffectLoaded(QStringLiteral("startupfeedback"));
        QTimer::singleShot(0, this, [this] {
            bounce();
        });
        connect(effects, &EffectsHandler::startupAdded, this, &LaunchEffect::started);
        connect(effects, &EffectsHandler::startupRemoved, this, &LaunchEffect::over);
        connect(effects, &EffectsHandler::windowAdded, this, &LaunchEffect::arrived);
        connect(effects, &EffectsHandler::windowClosed, this, [this](EffectWindow *w) {
            remember(w);
            // The window a start was waiting on is gone before the pre-screen went (closed while it was held back:
            // a splash, a program that gave up). The start is open to the program's next window again; if the
            // start was told over already nothing else would end it, and the pre-screen stayed up for the fifteen
            // seconds of the longest wait (found going over the order of events, 2026-12-15): it is given the time
            // a start told over without a window is given.
            for (Start &start : m_starts) {
                if (start.windowCame && w->window() && start.window == w->window()) {
                    start.windowCame = false;
                    start.window = nullptr;
                    start.waiting = nullptr;
                    tell(QStringLiteral("%1: its window closed before the pre-screen went").arg(start.program));
                    const QString token = start.token;
                    QTimer::singleShot(AfterOver, this, [this, token] {
                        for (const Start &known : std::as_const(m_starts)) {
                            if (known.token == token && !known.windowCame) {
                                end(token, QStringLiteral("its window closed and no other came"));
                                return;
                            }
                        }
                    });
                    break;
                }
            }
        });
        // (which window became the active one, and when: see elsewhere())
        connect(workspace(), &Workspace::windowActivated, this, [this](Window *window) {
            if (window && !window->isInternal()) {
                m_activated = window;
                QElapsedTimer now;
                now.start();
                m_activatedAt = now.msecsSinceReference();
                cameForward(window);
            }
            // (a debugging aid, with the file "focus" beside "debug": when the active window changes, and when each
            // window is next damaged, by the system's monotonic clock, to set against what the programs log)
            if (chatty() && QFileInfo::exists(aid(QStringLiteral("focus")))) {
                QElapsedTimer now;
                now.start();
                tell(QStringLiteral("FOCUS %1 active: \"%2\"").arg(now.msecsSinceReference()).arg(window ? window->caption() : QStringLiteral("none")));
                const QList<EffectWindow *> all = effects->stackingOrder();
                for (EffectWindow *w : all) {
                    if (w->isDeleted() || !w->isNormalWindow() || m_focusSeen.contains(w)) {
                        continue;
                    }
                    m_focusSeen.insert(w);
                    connect(w, &EffectWindow::windowDamaged, this, [this](EffectWindow *damaged) {
                        QElapsedTimer at;
                        at.start();
                        if (chatty() && at.msecsSinceReference() - m_activatedAt < 600) {
                            tell(QStringLiteral("FOCUS %1 damaged: \"%2\"").arg(at.msecsSinceReference()).arg(damaged->caption()));
                        }
                    });
                    connect(w, &QObject::destroyed, this, [this, w] {
                        m_focusSeen.remove(w);
                    });
                }
            }
            guard();
        });
        connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *w) {
            m_growing.remove(w);
            m_unseen.remove(w);
            m_held.remove(w);
            m_looking.remove(w);
            m_again.remove(w);
        });
        if (waylandServer()) {
            // (a window that has just been created, before it has drawn or been told a size)
            connect(waylandServer(), &WaylandServer::windowCreated, this, &LaunchEffect::created);
        }
        const QString trial = qEnvironmentVariable("NG_LAUNCH_TRIAL");
        if (!trial.isEmpty()) {
            QTimer::singleShot(1500, this, [this, trial] {
                Start *start = begin(QStringLiteral("trial"), trial, QIcon::fromTheme(trial));
                show(start);
                QTimer::singleShot(4000, this, [this] {
                    end(QStringLiteral("trial"), QStringLiteral("the trial is over"));
                });
            });
        }
    }

    // KWin was told to read its settings again (Breeze NG's settings do, after Apply)
    void reconfigure(ReconfigureFlags flags) override
    {
        Q_UNUSED(flags)
        readChosen();
        m_places.sync(); // (the settings may have emptied the remembered places)
        bounce();
    }

    ~LaunchEffect() override
    {
        if (m_guarding) {
            options->setFocusStealingPreventionLevel(m_levelBefore);
        }
        // (a window caught in the middle of a fade, or waiting unseen, is left as it was heading for)
        for (auto it = m_fading.constBegin(); it != m_fading.constEnd(); ++it) {
            it.key()->setOpacity(it.value());
        }
        // (each start out of the list before its pre-screen is deleted: see end())
        while (!m_starts.isEmpty()) {
            const Start gone = m_starts.takeFirst();
            delete gone.screen;
        }
        for (const QPointer<PreScreen> &leaving : std::as_const(m_leaving)) {
            delete leaving; // (a pill caught while it fades)
        }
        // KWin's bouncing icon is left as it was found, on or off. (Only "on" was given back: with "bounce" chosen
        // on a system where it was off, this effect loaded it and left it loaded behind itself; review of 2026-12-15.)
        const bool was = m_bouncing;
        QTimer::singleShot(0, effects, [was] {
            const bool is = effects->isEffectLoaded(QStringLiteral("startupfeedback"));
            if (was && !is) {
                effects->loadEffect(QStringLiteral("startupfeedback"));
            } else if (!was && is) {
                effects->unloadEffect(QStringLiteral("startupfeedback"));
            }
        });
    }

private:
    // KWin's own sign of a start, the icon bouncing by the pointer: there only when the settings choose it. (Not
    // beside the pre-screen, which is the sign itself; it is given back as it was when this effect goes, loaded or not.)
    void bounce()
    {
        const bool loaded = effects->isEffectLoaded(QStringLiteral("startupfeedback"));
        if (s_chosen.feedback == Chosen::Bounce && !loaded) {
            effects->loadEffect(QStringLiteral("startupfeedback"));
        } else if (s_chosen.feedback != Chosen::Bounce && loaded) {
            effects->unloadEffect(QStringLiteral("startupfeedback"));
        }
    }

    struct Start {
        QString token;
        QString program; // the desktop file's name, as windows tell it
        QStringList alike; // all the programs that name the start's icon, when they are several: it may be any of them
        bool sure = true; // "program" is the one that is starting, or the likeliest of those (see started())
        bool recognised = false; // of several, the one that is starting was told by its process (see recognise())
        QString entry; // its desktop file, as it is installed ("program" may be spelt as its windows say it)
        QList<uint> tray; // the processes that had an icon in the system tray when the start began: see askTray()
        QString name;
        QIcon icon;
        QPointer<PreScreen> screen;
        bool windowCame = false;
        bool over = false; // the compositor was told the start is over (the program asked to be activated with its token)
        bool maximized = false; // the pre-screen fills the screen, as the program's window did last time
        Shape shape = Shape::Generic;

        QPointer<Window> window; // the program's window this start is for: the first that came, and only that one
        QPointer<Window> waiting; // that window, there but kept unseen until the pre-screen is let go (a resize)
        QElapsedTimer since; // from the moment the start was told
        qint64 lastProcess = 0; // the last process there was at that moment: the program's comes after it (see recognise())
        Chosen::Kind kind = Chosen::Skeleton; // what its pre-screen is: as the settings were when it began
        bool placed = false; // the pre-screen is where the program's window goes: remembered, or put there by the user
        bool byHand = false; // put there by the user
        RectF expected; // the kind "tile": where the program's window is to go, if a place of it is remembered
        QPointF from; // where the pointer was then (the kind "grow" comes out of that point)
        bool serialKnown = false;
        quint32 serial = 0; // the compositor's count of events at that moment: what the user did after it has a later one
        QList<QPointer<Window>> before; // the program's windows that were open when the start began (see cameForward())
    };

    // ---- whose start

    // the name a program is remembered under: its own, or the same name in another case when that is what is there
    QString asRemembered(const QString &program) const
    {
        if (program.isEmpty() || m_places.contains(program)) {
            return program;
        }
        const QStringList known = m_places.childKeys();
        for (const QString &key : known) {
            if (key.compare(program, Qt::CaseInsensitive) == 0) {
                return key;
            }
        }
        return program;
    }

    // the programs an icon stands for: the installed programs that name it (which of them is starting: see started())
    // The program a window is of: its desktop file, as the compositor knows it. An X11 window (through XWayland) that
    // names none has only its class: GridCraft, an egui program, comes up as an X11 window with the class
    // "ai.storyteller.gridcraft" and no desktop file; its window was not known for its start's, and the pre-screen
    // stayed beside it, a second, smaller window (2026-12-18). Such a window is the program whose desktop file has
    // that name, or that says it with StartupWMClass.
    static QString programOf(const Window *window)
    {
        if (!window) {
            return QString();
        }
        if (const QString named = window->desktopFileName(); !named.isEmpty()) {
            return named;
        }
        const QString windowClass = !window->resourceClass().isEmpty() ? window->resourceClass() : window->resourceName();
        if (windowClass.isEmpty()) {
            return QString();
        }
        static QHash<QString, QString> found; // (the list of programs is read once for each class)
        if (const auto known = found.constFind(windowClass.toLower()); known != found.constEnd()) {
            return known.value();
        }
        QString program;
        if (KService::Ptr service = KService::serviceByDesktopName(windowClass)) {
            program = service->desktopEntryName();
        } else {
            const KService::List all = KService::allServices();
            for (const KService::Ptr &one : all) {
                const QString wmClass = one->property<QString>(QStringLiteral("StartupWMClass"));
                if (!wmClass.isEmpty() && wmClass.compare(windowClass, Qt::CaseInsensitive) == 0) {
                    program = one->desktopEntryName();
                    break;
                }
            }
        }
        if (program.isEmpty()) {
            program = windowClass.toLower(); // (as KWin does with a Wayland window's app id: a name to remember it by)
        }
        found.insert(windowClass.toLower(), program);
        return program;
    }

    static KService::List programsOf(const QIcon &icon)
    {
        KService::List found;
        const QString name = icon.name();
        const KService::List all = KService::allServices();
        if (name.isEmpty()) {
            // An icon that is a picture file, not a name of the theme (Slack: Icon=/usr/share/pixmaps/slack.png):
            // the compositor hands the picture over and nothing says which file it was. Such a start had no
            // pre-screen at all, 2026-12-15. The few programs whose icon is a file are looked at: the one whose
            // picture is this picture.
            const QImage wanted = icon.pixmap(QSize(32, 32)).toImage().convertToFormat(QImage::Format_ARGB32);
            if (wanted.isNull()) {
                return found;
            }
            for (const KService::Ptr &service : all) {
                if (service->noDisplay() || !service->icon().startsWith(QLatin1Char('/'))) {
                    continue;
                }
                const QImage theirs = QIcon(service->icon()).pixmap(QSize(32, 32)).toImage().convertToFormat(QImage::Format_ARGB32);
                if (!theirs.isNull() && theirs == wanted) {
                    found.append(service);
                }
            }
            return found;
        }
        for (const KService::Ptr &service : all) {
            if (service->icon() == name && !service->noDisplay()) {
                found.append(service);
            }
        }
        return found;
    }

    // the start a window of that program belongs to: the start of the program, or of one that has the same icon (the
    // start may have been that one's: see started())
    Start *find(const QString &program)
    {
        for (Start &start : m_starts) {
            if (start.program.compare(program, Qt::CaseInsensitive) == 0) {
                return &start;
            }
        }
        for (Start &start : m_starts) {
            if (start.alike.contains(program, Qt::CaseInsensitive)) {
                return &start;
            }
        }
        return nullptr;
    }

    // The start a window belongs to. A program started with a token hands it on to the window it opens, which asks
    // with it to be activated, and KWin keeps it on the window when that comes before the window has drawn
    // (Window::activationToken): then that start is the window's, whatever the window is called. Slack's launcher is
    // "slack" and its window "Slack", a program can open its window under another desktop file, two programs can name
    // one icon: by the token none of that matters. A window with no token (an X11 one, a program that does not pass
    // it on, a window that asked after it had drawn) is taken by its program's name, as before.
    Start *startOf(const Window *window)
    {
        if (!window) {
            return nullptr;
        }
        if (const QString token = window->activationToken(); !token.isEmpty()) {
            for (Start &start : m_starts) {
                if (start.token == token) {
                    return &start;
                }
            }
        }
        return find(programOf(window));
    }

    Start *begin(const QString &token, const QString &program, const QIcon &icon, const QString &name = QString(), const QStringList &categories = {})
    {
        end(token, QString());
        Start start;
        start.token = token;
        // (by the name its windows give, when one of them was seen before: a program is remembered under that name,
        // and it is not always spelt as its desktop file. Slack's file is "slack" and its windows say "Slack": its
        // start found no place and no habits of its own, 2026-12-15)
        start.program = asRemembered(program);
        start.name = name.isEmpty() ? program : name;
        start.icon = icon;
        start.shape = shapeOf(program, categories);
        start.since.start();
        start.kind = s_chosen.kind;
        start.from = effects->cursorPos();
        if (waylandServer() && waylandServer()->display()) {
            start.serial = waylandServer()->display()->serial();
            start.serialKnown = true;
        }
        m_starts.append(start);
        return &m_starts.last();
    }

    // A program that was open already, and keeps to one window: its start opens nothing, the window it has comes
    // forward. Nothing told this effect so: the pre-screen came up beside the window, or over it, and stayed until
    // the start was told over and two and a half seconds more (seen 2026-12-15, Discover started again while open).
    // The windows a program has when its start begins are kept; when one of them is made the active one, or is the
    // active one when the start is told over, and no new window has come, the start was for that window: it ends.
    void keepBefore(Start *start)
    {
        const QList<EffectWindow *> all = effects->stackingOrder();
        for (EffectWindow *w : all) {
            Window *window = w->window();
            if (!window || w->isDeleted() || window->isInternal() || !w->isNormalWindow()) {
                continue;
            }
            const QString theirs = programOf(window);
            if (!theirs.isEmpty() && (start->program.compare(theirs, Qt::CaseInsensitive) == 0 || start->alike.contains(theirs, Qt::CaseInsensitive))) {
                start->before.append(window);
            }
        }
    }
    bool cameForward(Window *active)
    {
        if (!active) {
            return false;
        }
        for (const Start &start : std::as_const(m_starts)) {
            if (!start.windowCame && start.before.contains(QPointer<Window>(active))) {
                tell(QStringLiteral("%1: it was open already, its window came forward").arg(start.program));
                end(start.token, QStringLiteral("the start was for a window that was there"));
                return true; // (the list has changed: one at a time)
            }
        }
        return false;
    }

    void started(const QString &token, const QIcon &icon)
    {
        // (the settings as they are now: KWin's general "read your settings again" does not reach the effects, only
        // a call for this one by name does; the file is small, and a start is a rare thing)
        readChosen();
        m_places.sync();
        bounce();
        const KService::List named = programsOf(icon);
        if (named.isEmpty()) {
            tell(QStringLiteral("a start with the icon \"%1\": no program found for it").arg(icon.name()));
            return;
        }
        // Which program it is. The icon is all that KWin tells an effect of a start (the application's name stays
        // inside KWin's handling of the start: nothing an effect can ask, KWin 6.8), and several installed programs
        // can name the same icon. The first of them with a remembered place used to be taken for the one starting:
        // the other then came up as that one, with its name, place and exclusion, and its window was not known for
        // the start's when it came (review of 2026-12-15). Now:
        //   one program names the icon: it is that one;
        //   several do, and only one of them has ever had a window here: taken for that one, the likeliest;
        //   otherwise it is not known which: the pre-screen is a plain one, of the default size where KWin places
        //   it, with the name only if they all have the same, and nothing remembered of any of them is used.
        // In every case the window of any of them is the start's when it comes (see find() and arrived()), and a
        // program that the settings exclude gets no pre-screen also when it is only one of the possible ones: an
        // exclusion is something the user asked for, a pre-screen missing for the other program is the smaller harm.
        KService::Ptr service = named.first();
        QStringList alike;
        bool sure = true;
        bool sameName = true;
        if (named.size() > 1) {
            int known = 0;
            for (const KService::Ptr &one : named) {
                const QString entry = one->desktopEntryName();
                alike.append(entry);
                sameName = sameName && one->name() == named.first()->name();
                if (m_places.contains(entry) || m_places.contains(QStringLiteral("Bare/") + entry)) {
                    if (++known == 1) {
                        service = one;
                    }
                }
            }
            sure = known == 1;
            if (!sure) {
                service = named.first();
            }
        }
        const QString program = service->desktopEntryName();
        bool excluded = s_chosen.exclude.contains(program, Qt::CaseInsensitive);
        for (const QString &entry : std::as_const(alike)) {
            excluded = excluded || s_chosen.exclude.contains(entry, Qt::CaseInsensitive);
        }
        if (s_chosen.feedback != Chosen::PreScreenShown || excluded) {
            tell(QStringLiteral("%1 is starting: no pre-screen, by the settings").arg(alike.isEmpty() ? program : alike.join(QStringLiteral(" or "))));
            return;
        }
        if (alike.isEmpty()) {
            tell(QStringLiteral("%1 is starting").arg(program));
        } else {
            tell(QStringLiteral("a start with the icon \"%1\", which %2 name: %3").arg(icon.name(), alike.join(QStringLiteral(", ")), sure ? QStringLiteral("taken for %1, the only one seen here before").arg(program) : QStringLiteral("not known which, a plain pre-screen")));
        }
        // (a window of it that is open already: the start brings that one forward, or opens another beside it; a
        // pre-screen is for a program that is not there yet)
        Start *start = begin(token, program, icon, service->name(), sure ? service->categories() : QStringList());
        start->alike = alike;
        start->sure = sure;
        start->entry = program;
        start->lastProcess = alike.isEmpty() ? 0 : lastProcess();
        keepBefore(start);
        askTray(token);
        if (!sure) {
            start->name = sameName ? service->name() : QString();
            start->shape = Shape::Generic;
        }
        // A program whose window came soon after the moment of the pre-screen the last time would have its
        // pre-screen up for an instant only, a flash before the window (Konsole: there after 260 ms, the pre-screen
        // from 150: a tenth of a second of it, 2026-12-15). For such a program the pre-screen waits a quarter of a
        // second longer than the program took: it shows only if this start is slower than the last, the first after
        // a login for one.
        const int took = sure ? m_places.value(QStringLiteral("Took/") + program, -1).toInt() : -1;
        int wait = (took >= 0 && took < s_chosen.delay + 350) ? qMax(s_chosen.delay, took + 250) : s_chosen.delay;
        if (!start->before.isEmpty()) {
            // (the program is running: a new window of it comes at once, or none does and the one it has comes
            // forward; the pre-screen is for the case that neither has happened in a while. Shown at its usual
            // moment it flashed for half a second over a Discover that was open, 2026-12-15)
            wait = qMax(wait, 600);
        }
        QTimer::singleShot(wait, this, [this, token] {
            moment(token);
        });
        QTimer::singleShot(Longest, this, [this, token] {
            end(token, QStringLiteral("up for too long"));
        });
    }

    // The moment of the pre-screen has come. When several programs name the icon, by now the one that is starting can
    // be told: its process is there.
    void moment(const QString &token, bool again = false)
    {
        tell(QStringLiteral("the moment has passed for %1 (%2 starts known)").arg(token).arg(m_starts.size()));
        for (Start &start : m_starts) {
            if (start.token != token || start.windowCame || start.screen) {
                continue;
            }
            // (also when one of them was taken for the likeliest: the one never seen before may be the one starting)
            if (!start.alike.isEmpty() && !start.recognised) {
                int more = 0;
                if (recognise(&start)) {
                    // (its habits are known only now: the waits are those of started())
                    const int took = m_places.value(QStringLiteral("Took/") + start.program, -1).toInt();
                    int wait = (took >= 0 && took < s_chosen.delay + 350) ? qMax(s_chosen.delay, took + 250) : s_chosen.delay;
                    if (!start.before.isEmpty()) {
                        wait = qMax(wait, 600);
                    }
                    more = wait - int(start.since.elapsed());
                } else if (!again) {
                    more = 100; // (a slow machine: the process may not be there yet; looked for once more)
                }
                if (more > 0) {
                    QTimer::singleShot(more, this, [this, token] {
                        moment(token, true);
                    });
                    return;
                }
            }
            if (inTray(start)) {
                end(token, QStringLiteral("it is running already, in the system tray"));
                return;
            }
            show(&start);
            return;
        }
    }

    // ---- a program that is running with no window

    // A program closed into its icon in the system tray (Slack, Telegram, Teams) is running: its start only brings the
    // window back, at once, and the pre-screen of a loading program is wrong there. It has no window to know it by, as
    // keepBefore() does. So the tray is asked, at every start, which processes have an icon in it: a few calls, none of
    // them waited for, answered long before the moment of the pre-screen. (His find, 2026-12-28.)
    void askTray(const QString &token)
    {
        QDBusMessage items = QDBusMessage::createMethodCall(QStringLiteral("org.kde.StatusNotifierWatcher"), QStringLiteral("/StatusNotifierWatcher"),
                                                            QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
        items << QStringLiteral("org.kde.StatusNotifierWatcher") << QStringLiteral("RegisteredStatusNotifierItems");
        items.setAutoStartService(false);
        auto *asked = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(items, 2000), this);
        connect(asked, &QDBusPendingCallWatcher::finished, this, [this, token](QDBusPendingCallWatcher *answer) {
            answer->deleteLater();
            const QDBusPendingReply<QDBusVariant> reply = *answer;
            if (reply.isError()) {
                return; // (no tray)
            }
            QStringList owners;
            const QStringList icons = reply.value().variant().toStringList();
            for (const QString &icon : icons) {
                const QString owner = icon.section(QLatin1Char('/'), 0, 0); // (":1.60/StatusNotifierItem")
                if (!owner.isEmpty() && !owners.contains(owner)) {
                    owners.append(owner);
                }
            }
            for (const QString &owner : std::as_const(owners)) {
                QDBusMessage process = QDBusMessage::createMethodCall(QStringLiteral("org.freedesktop.DBus"), QStringLiteral("/org/freedesktop/DBus"),
                                                                      QStringLiteral("org.freedesktop.DBus"), QStringLiteral("GetConnectionUnixProcessID"));
                process << owner;
                auto *whose = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(process, 2000), this);
                connect(whose, &QDBusPendingCallWatcher::finished, this, [this, token](QDBusPendingCallWatcher *answer) {
                    answer->deleteLater();
                    const QDBusPendingReply<uint> pid = *answer;
                    if (!pid.isError()) {
                        hasIcon(token, pid.value());
                    }
                });
            }
        });
    }
    void hasIcon(const QString &token, uint pid)
    {
        for (Start &start : m_starts) {
            if (start.token == token) {
                start.tray.append(pid);
                if (start.screen && !start.windowCame && inTray(start)) { // (an answer that came late)
                    end(token, QStringLiteral("it is running already, in the system tray"));
                }
                return;
            }
        }
    }
    bool inTray(const Start &start) const
    {
        const KService::Ptr service = start.sure && !start.tray.isEmpty() ? KService::serviceByDesktopName(start.entry) : KService::Ptr();
        return service && std::any_of(start.tray.cbegin(), start.tray.cend(), [&](uint pid) {
            return isOf(pid, service, start.token);
        });
    }
    // Whether a process is of a program: by the unit of systemd it runs in, or by its command (a program started by a
    // script or by a panel outside systemd is in no unit of its own). Not the process of this very start.
    static bool isOf(uint pid, const KService::Ptr &service, const QString &token)
    {
        const auto contents = [pid](const char *name) {
            QFile file(QStringLiteral("/proc/%1/%2").arg(pid).arg(QLatin1String(name)));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        if (!token.isEmpty() && contents("environ").split('\0').contains("XDG_ACTIVATION_TOKEN=" + token.toUtf8())) {
            return false;
        }
        const QString entry = service->desktopEntryName();
        QString unit = QString::fromUtf8(contents("cgroup")).trimmed().section(QLatin1Char('/'), -1);
        unit.replace(QLatin1String("\\x2d"), QLatin1String("-"));
        for (const QString &before : {QStringLiteral("app-"), QStringLiteral("app-flatpak-")}) {
            const QString named = before + entry;
            if (!unit.startsWith(named, Qt::CaseInsensitive)) {
                continue;
            }
            const QString rest = unit.mid(named.size()); // ("@ID.service", "-PID.scope")
            if (rest.startsWith(QLatin1Char('@')) || rest == QLatin1String(".service") || (rest.startsWith(QLatin1Char('-')) && rest.size() > 1 && rest.at(1).isDigit())) {
                return true;
            }
        }
        const auto last = [](const QString &path) {
            return path.section(QLatin1Char('/'), -1);
        };
        // (what stands before a program's own command says nothing of which program it is)
        static const QStringList carriers{QStringLiteral("env"), QStringLiteral("sh"), QStringLiteral("bash"), QStringLiteral("flatpak"), QStringLiteral("snap"), QStringLiteral("bwrap"),
                                          QStringLiteral("java"), QStringLiteral("node"), QStringLiteral("perl"), QStringLiteral("gjs"), QStringLiteral("electron"), QStringLiteral("wine")};
        const auto carries = [](const QString &command) {
            return command.isEmpty() || carriers.contains(command) || command.startsWith(QLatin1String("python"));
        };
        QStringList words = KShell::splitArgs(service->exec());
        while (!words.isEmpty() && (last(words.constFirst()) == QLatin1String("env") || (words.constFirst().contains(QLatin1Char('=')) && !words.constFirst().startsWith(QLatin1Char('/'))))) {
            words.removeFirst();
        }
        const QString command = last(words.value(0));
        if (carries(command)) {
            return false;
        }
        const QList<QByteArray> arguments = contents("cmdline").split('\0');
        const QString own = last(QString::fromUtf8(arguments.value(0)));
        return own == command || last(QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid))) == command
            || (carries(own) && last(QString::fromUtf8(arguments.value(1))) == command);
    }

    // ---- a pre-screen closed by the user

    // Closed while the program loads, the pre-screen went and the program's window came up all the same, some seconds
    // later (his find, 2026-12-28). It is that window the user closes, before it is there: when it comes it is told to
    // close, as its own button would, and is not painted meanwhile. Not the process ended: a program is not cut off in
    // the middle of its start, and one that stays in the tray when it is closed does so. A window still there a second
    // later has something to ask, and is shown.
    struct Dismissed {
        QString token;
        QStringList programs;
        QElapsedTimer since;
        qint64 until = Refused;
    };
    void dismiss(const QString &token)
    {
        for (const Start &start : std::as_const(m_starts)) {
            if (start.token != token) {
                continue;
            }
            const QPointer<Window> its = start.windowCame ? start.window : nullptr;
            Dismissed gone;
            gone.token = token;
            if (start.sure) {
                gone.programs = {start.program, start.entry};
            } else {
                gone.programs = start.alike;
            }
            gone.programs.removeAll(QString());
            gone.since.start();
            m_dismissed.append(gone);
            end(token, QStringLiteral("it was closed by the user"));
            if (its && !its->isDeleted()) {
                refuse(its); // (it was there already, held back)
            }
            return;
        }
    }
    // whether a window that has just come is one the user closed before it was there
    bool dismissed(Window *window)
    {
        m_dismissed.removeIf([](const Dismissed &gone) {
            return gone.since.elapsed() > gone.until;
        });
        const QString token = window->activationToken(), program = programOf(window);
        for (Dismissed &gone : m_dismissed) {
            // (by its token; by its name only if there is none, and the program was not started again meanwhile)
            const bool named = !program.isEmpty() && gone.programs.contains(program, Qt::CaseInsensitive);
            if (token.isEmpty() ? named && !find(program) : token == gone.token) {
                gone.until = qMin(gone.until, gone.since.elapsed() + RefusedMore);
                return true;
            }
        }
        return false;
    }
    void refuse(Window *window)
    {
        EffectWindow *w = window->effectWindow();
        if (!w) {
            return;
        }
        tell(QStringLiteral("%1: its pre-screen was closed, so is its window").arg(programOf(window)));
        w->setData(WindowAddedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
        w->setData(WindowClosedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
        m_unseen.insert(w);
        w->addRepaintFull();
        const bool inTaskbar = !window->skipTaskbar();
        if (inTaskbar) {
            window->setSkipTaskbar(true);
        }
        const QPointer<Window> kept(window);
        QTimer::singleShot(Asks, this, [this, kept, inTaskbar] {
            EffectWindow *still = kept && !kept->isDeleted() ? kept->effectWindow() : nullptr;
            if (!still) {
                return;
            }
            tell(QStringLiteral("%1: told to close, it is still there: shown").arg(programOf(kept)));
            if (inTaskbar) {
                kept->setSkipTaskbar(false);
            }
            still->setData(WindowClosedGrabRole, QVariant());
            m_unseen.remove(still);
            still->addRepaintFull();
        });
        window->closeWindow();
    }

    // Which of the programs with one icon this start is of. The process that was started has the start's token in its
    // environment, and runs in a unit of systemd named after its desktop file (app-NAME@ID.service, app-NAME-PID.scope);
    // without systemd its command is compared with those of the programs. Settings NG and System Monitor NG have the
    // icons of KDE's own: with both seen here before, their pre-screen was always the plain one, 900x600, and jumped to
    // the size of the window when that came (his find, 2026-12-24).
    // (Only the processes made since the start are looked at: read whole, the environments of all there are kept the
    // compositor for a fifth of a second on a busy machine, 600 of them, 2026-12-26.)
    static qint64 lastProcess()
    {
        QFile file(QStringLiteral("/proc/loadavg"));
        return file.open(QIODevice::ReadOnly) ? file.readAll().trimmed().split(' ').last().toLongLong() : 0;
    }
    bool recognise(Start *start)
    {
        const QByteArray wanted = "XDG_ACTIVATION_TOKEN=" + start->token.toUtf8();
        if (start->token.isEmpty()) {
            return false;
        }
        const auto contents = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        // (the numbers begin again at their highest: then all are looked at)
        const qint64 after = lastProcess() >= start->lastProcess ? start->lastProcess : 0;
        QList<qint64> processes;
        const QStringList entries = QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Unsorted);
        for (const QString &entry : entries) {
            bool number = false;
            const qint64 pid = entry.toLongLong(&number);
            if (number && pid > after) {
                processes.append(pid);
            }
        }
        std::sort(processes.begin(), processes.end(), std::greater<>()); // (the newest first, as a rule)
        for (const qint64 pid : std::as_const(processes)) {
            const QString folder = QStringLiteral("/proc/%1/").arg(pid);
            if (!contents(folder + QStringLiteral("environ")).split('\0').contains(wanted)) {
                continue;
            }
            QString unit = QString::fromUtf8(contents(folder + QStringLiteral("cgroup"))).trimmed().section(QLatin1Char('/'), -1);
            unit.replace(QLatin1String("\\x2d"), QLatin1String("-"));
            const QString command = QString::fromUtf8(contents(folder + QStringLiteral("cmdline")).split('\0').value(0)).section(QLatin1Char('/'), -1);
            KService::Ptr found;
            int byCommand = 0;
            for (const QString &entry : std::as_const(start->alike)) {
                const KService::Ptr service = KService::serviceByDesktopName(entry);
                if (!service) {
                    continue;
                }
                if (unit.startsWith(QStringLiteral("app-%1@").arg(entry)) || unit.startsWith(QStringLiteral("app-%1-%2.").arg(entry).arg(pid))) {
                    found = service;
                    byCommand = 1;
                    break;
                }
                if (!command.isEmpty() && KShell::splitArgs(service->exec()).value(0).section(QLatin1Char('/'), -1) == command) {
                    found = service;
                    ++byCommand;
                }
            }
            if (!found || byCommand != 1) {
                continue; // (a helper on the way to the program, or two programs with one command)
            }
            start->program = asRemembered(found->desktopEntryName());
            start->entry = found->desktopEntryName();
            start->name = found->name();
            start->shape = shapeOf(found->desktopEntryName(), found->categories());
            start->sure = true;
            start->recognised = true;
            // (the windows open before are looked at again: those of the other programs do not count)
            const QStringList alike = std::exchange(start->alike, {});
            start->before.clear();
            keepBefore(start);
            start->alike = alike;
            tell(QStringLiteral("%1: known by its process %2, after %3 ms").arg(start->program).arg(pid).arg(start->since.elapsed()));
            return true;
        }
        return false;
    }

    void over(const QString &token)
    {
        for (const Start &start : std::as_const(m_starts)) {
            if (start.token == token && !start.windowCame && cameForward(workspace()->activeWindow())) {
                return; // (its window was open and is the one in front: nothing more is coming)
            }
        }
        for (Start &start : m_starts) {
            if (start.token == token) {
                start.over = true;
            }
            if (start.token == token && !start.windowCame) {
                tell(QStringLiteral("%1: the start is told over, no window yet").arg(start.program));
                // (a program that had a window open: told over with no new one, the start was most likely for that
                // window, which comes forward when the compositor lets it; not the two and a half seconds of a
                // program that is still loading)
                QTimer::singleShot(start.before.isEmpty() ? AfterOver : 200, this, [this, token] {
                    end(token, QStringLiteral("the start was over and no window came"));
                });
            }
        }
    }

    void end(const QString &token, const QString &why)
    {
        for (int i = 0; i < m_starts.size(); ++i) {
            if (m_starts.at(i).token == token) {
                if (!why.isEmpty()) {
                    tell(QStringLiteral("%1: the pre-screen goes (%2)").arg(m_starts.at(i).program, why));
                }
                if (Window *waiting = m_starts.at(i).waiting) {
                    if (EffectWindow *held = waiting->effectWindow()) {
                        release(held); // (never left unseen, however the pre-screen went)
                    }
                }
                // The start is taken out of the list before its pre-screen is deleted. A pre-screen deleted while it
                // is being resized tells that the resize is finished from inside the delete; whoever listens (see
                // arrived()) looked the start up, found it still listed with no pre-screen left and ended it a second
                // time, in here: the entry was removed there, and then once more below with a place in the list
                // that was no longer its own, another start's or none (found reading the code, review of 2026-12-15;
                // not seen happening).
                const Start gone = m_starts.takeAt(i);
                guard(); // (one start fewer to keep the focus from)
                if (gone.kind == Chosen::Discreet && gone.screen) {
                    // (the pill does not vanish, it fades: however its start ended, the window there or not)
                    if (Window *pill = windowOf(gone)) {
                        const QPointer<PreScreen> leaving = gone.screen;
                        m_leaving.removeAll(QPointer<PreScreen>()); // (those that are gone already)
                        m_leaving.append(leaving);
                        fade(pill, pill->opacity(), 0.0, 220, [leaving] {
                            delete leaving;
                        });
                        return;
                    }
                }
                delete gone.screen;
                return;
            }
        }
    }

    // ---- the pre-screen

    // The kind "discreet": no window where the program's is going to be, a small pill at the top of the screen in
    // use, in the middle, 14 px under the top of the room the panels leave (under a panel at the top, not over it).
    // The program's window is not this effect's business then: it is not told a place or a size, not held, not
    // moved, and opens as it does without NG Launch, with the compositor's own animation. The pill fades when the
    // window is there or the start ends (see arrived() and end()).
    void showPill(Start *start)
    {
        auto *screen = new PreScreen(start->name, start->icon, start->shape, true, Chosen::Discreet);
        start->screen = screen;
        const QSize size = screen->pillSize();
        screen->resize(size);
        screen->show();
        Window *window = workspace()->findInternal(screen);
        if (!window) {
            tell(QStringLiteral("%1: the pill is not a window of the compositor's").arg(start->program));
            return;
        }
        LogicalOutput *output = workspace()->activeOutput();
        const RectF area = output ? workspace()->clientArea(MaximizeArea, output) : workspace()->clientArea(MaximizeArea, window);
        window->moveResize(RectF(area.x() + (area.width() - size.width()) / 2, area.y() + 14, size.width(), size.height()));
        window->setKeepAbove(true);
        window->setSkipTaskbar(true);
        window->setSkipPager(true);
        window->setSkipSwitcher(true);
        if (EffectWindow *effect = window->effectWindow()) {
            effect->setData(WindowAddedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
            effect->setData(WindowClosedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
        }
        window->setOpacity(0.0);
        fade(window, 0.0, 1.0, 140);
        tell(QStringLiteral("%1: a pill at %2").arg(start->program, rectText(window->frameGeometry())));
    }

    void show(Start *start)
    {
        if (start->kind == Chosen::Discreet) {
            showPill(start);
            return;
        }
        // (a program that draws its own title bar, as its last window had no frame of the compositor's: a bare sheet)
        // (of a start that may be any of several programs nothing remembered is used: see started())
        // (the outline is always one: a title bar over a sheet that is nearly not there would be the only thing
        // seen of it. As any bare sheet it has no frame to be held by, and is moved the way a window without a title
        // bar is, with Meta and the mouse; the hand-over of a drag is the same.)
        // The tile is a small card and not the window to come: it is as large as a card, it stands in the middle of
        // the place where the window is expected, and that place is kept in the start (expected) for the window,
        // which must not be given the card's. With no place remembered the card is where KWin puts a new window of
        // its size, nothing is expected, and the program's window is left where KWin and the program put it and as
        // large: the 900x600 of the other kinds is the pre-screen's own size, which the window then continues; a
        // card has no size to continue.
        const bool small = start->kind == Chosen::Tile;
        const auto cardAt = [](const RectF &place) {
            return RectF(place.x() + (place.width() - 220) / 2, place.y() + (place.height() - 150) / 2, 220, 150);
        };
        const bool bare = (start->sure && m_places.value(QStringLiteral("Bare/") + start->program).toBool()) || start->kind == Chosen::Outline || small;
        auto *screen = new PreScreen(start->name, start->icon, start->shape, bare, start->kind);
        start->screen = screen;
        if (const QString title = titleOf(*start); !title.isEmpty() && !bare) {
            screen->setTitle(title);
        }
        const QRect known = (s_chosen.remember && start->sure) ? m_places.value(start->program).toRect() : QRect();
        screen->resize(small ? QSize(220, 150) : known.isValid() ? known.size() : QSize(900, 600));
        screen->show();
        Window *window = workspace()->findInternal(screen);
        if (!window) {
            tell(QStringLiteral("%1: the pre-screen is not a window of the compositor's").arg(start->program));
            return;
        }
        start->placed = known.isValid();
        // (told from inside KWin's closing of it: the start is ended, and the pre-screen deleted, when that is done)
        screen->closed = [this, token = start->token] {
            QTimer::singleShot(0, this, [this, token] {
                dismiss(token);
            });
        };
        connect(window, &Window::interactiveMoveResizeFinished, this, [this, token = start->token] {
            for (Start &moved : m_starts) {
                if (moved.token == token) {
                    moved.placed = true;
                    moved.byHand = true;
                }
            }
        });
        if (known.isValid()) {
            // (the place remembered is the whole frame's, title bar included)
            window->moveResize(small ? cardAt(RectF(known)) : RectF(known));
            if (small) {
                start->expected = RectF(known);
            }
        }
        // A program whose window was maximized last time: its pre-screen is maximized too. The place kept for it is
        // the one it goes back to when it is no longer maximized; shown there, the pre-screen of a maximized Firefox
        // came up small in a corner (2026-12-14).
        // (Also a place that is as large as the room the panels leave, or larger: what some programs give as the place
        // to go back to when they are maximized, Firefox for one, is the whole screen set off to a corner. And a
        // place that hangs out of that room is brought back into it.)
        const RectF area = workspace()->clientArea(MaximizeArea, window);
        const bool fills = known.isValid() && known.width() >= area.width() - 2 && known.height() >= area.height() - 2;
        if ((s_chosen.remember && start->sure && m_places.value(QStringLiteral("Maximized/") + start->program).toBool()) || fills) {
            // (a window of the compositor's own cannot be maximized as a program's can, the request does nothing: it
            // is given the room a maximized window fills)
            start->maximized = true;
            window->moveResize(small ? cardAt(area) : area);
            if (small) {
                start->expected = area;
            }
        } else if (known.isValid() && area.isValid()) {
            RectF inside = small ? RectF(known) : window->frameGeometry();
            inside.setWidth(qMin(inside.width(), area.width()));
            inside.setHeight(qMin(inside.height(), area.height()));
            inside.moveLeft(qBound(area.left(), inside.left(), area.right() - inside.width()));
            inside.moveTop(qBound(area.top(), inside.top(), area.bottom() - inside.height()));
            if (small) {
                start->expected = inside;
                window->moveResize(cardAt(inside));
            } else if (inside != window->frameGeometry()) {
                window->moveResize(inside);
            }
        }
        // It comes in with a short fade of its own, and is kept from the effects that animate new windows.
        // (It is not made the active window: the first NG Launch found that a pre-screen with the focus made the
        // compositor take the program's start for over.)
        if (EffectWindow *effect = window->effectWindow()) {
            effect->setData(WindowAddedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
            effect->setData(WindowClosedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
        }
        // (its frame is drawn as an active window's: it never has the focus, and a dimmed title bar over a body that
        // is not dimmed made two different glasses of one window. Breeze NG's decoration reads this; others ignore it.)
        if (KDecoration3::Decoration *decoration = window->decoration()) {
            decoration->setProperty("ngShowActive", true);
            QMetaObject::invokeMethod(decoration, "updateShadow", Qt::DirectConnection); // (the active window's shadow too)
            decoration->update();
        }
        dress(start, window);
        window->setOpacity(0.0);
        fade(window, 0.0, 1.0, 140);
        if (start->kind == Chosen::Grow || (s_chosen.zoom && start->kind != Chosen::Tile)) {
            // (it comes out of the point where the program was started, while it fades in: see paintWindow())
            if (EffectWindow *effect = window->effectWindow()) {
                // (what is behind it is blurred while it grows too: the blur leaves a window painted smaller than it
                // is alone, unless asked; the glass was clear for the quarter of a second, then frosted at a stroke)
                effect->setData(WindowForceBlurRole, true);
                Growing growing;
                growing.from = start->from;
                growing.since.start();
                m_growing.insert(effect, growing);
                effects->addRepaintFull();
            }
        }
        if (QFileInfo(aid(QStringLiteral("film"))).isDir() && !m_film.running && !QFileInfo::exists(aid(QStringLiteral("film/full")))) {
            // (a debugging aid: with that folder there, the top of this place on the screen is kept frame by frame
            // for four seconds, as it is really shown, and written there at the end)
            m_film.running = true;
            m_film.frames.clear();
            const RectF frame = window->frameGeometry();
            m_film.area = RectF(frame.x() - 10, frame.y() - 10, frame.width() + 20, 190);
            m_film.length = 4000;
            m_film.since.start();
            effects->addRepaintFull();
        }
        tell(QStringLiteral("%1: pre-screen at %2%3%4")
                 .arg(start->program, rectText(window->frameGeometry()), known.isValid() ? QString() : QStringLiteral(" (no place known)"), start->maximized ? QStringLiteral(" (filling the screen)") : QString()));
    }

    // The pre-screen's title bar is the one the program's window is going to have, as far as it can be known: the
    // hand-over is a title bar dissolving into another in the same place, and whatever differs is seen changing.
    // In the film of a hand-over (Discover, 2026-12-15) three things did: the icon (a window of the compositor's own
    // shows KWin's, whatever icon its QWindow has), the buttons (such a window cannot be minimized or maximized, and
    // had the close button only: the other two came up with the window), and the title ("Discover", then "Home —
    // Discover" written over it).
    //   the icon: the start's, given to KWin's window itself;
    //   the buttons: those of a window that can be minimized and maximized are shown (they do nothing here);
    //   the title: the one the program's window had when it took the pre-screen's place the last two times, when
    //   it was the same both times (a program that opens a document has another title each time: its name then).
    void dress(Start *start, Window *window)
    {
        struct Open : Window {
            using Window::setIcon; // (protected in Window: reached through a class of its own that names it)
        };
        if (!start->icon.isNull()) {
            (window->*(&Open::setIcon))(start->icon);
        }
        if (KDecoration3::Decoration *decoration = window->decoration()) {
            const auto buttons = decoration->findChildren<KDecoration3::DecorationButton *>();
            for (KDecoration3::DecorationButton *button : buttons) {
                if (button->type() == KDecoration3::DecorationButtonType::Minimize || button->type() == KDecoration3::DecorationButtonType::Maximize) {
                    button->setVisible(true);
                }
            }
            // (Breeze's and Breeze NG's lay their buttons out when the window changes, not when a button shows:
            // asked by name; a decoration that has no such thing keeps the buttons where its own layout puts them)
            QMetaObject::invokeMethod(decoration, "updateButtonsGeometry", Qt::DirectConnection);
            decoration->update();
        }
    }
    // (the title is given before the pre-screen is shown: KWin takes its window's title when it makes the window)
    QString titleOf(const Start &start) const
    {
        if (start.sure && m_places.value(QStringLiteral("TitleTwice/") + start.program).toBool()) {
            return m_places.value(QStringLiteral("Title/") + start.program).toString();
        }
        return QString();
    }

    Window *windowOf(const Start &start) const
    {
        return start.screen ? workspace()->findInternal(start.screen) : nullptr;
    }

    // Whether the user has gone to another window since the start began: the active window is neither the pre-screen
    // nor the program's own, and the user has clicked or typed in it after the start. KWin keeps for each window
    // the serial of the last thing the user did in it (it is what KWin's own guard against stolen focus goes by), and
    // the start keeps the serial of its beginning. A window that is active only because the compositor made it so
    // (the launcher's menu closed and the window under it got the focus back) has an older one, and is not a choice
    // of the user's.
    bool elsewhere(const Start &start, Window *itsWindow) const
    {
        Window *active = workspace()->activeWindow();
        if (!active || active == itsWindow || active == windowOf(start)) {
            return false;
        }
        // (A window that became the active one well after the start began: the user opened it or went to it. The
        // menu of the panel, opened while a program was loading, was closed by the program's window when it came:
        // the menu had been opened with a click on the panel, not on itself, and had no "use" of its own later than
        // the start, 2026-12-15. Not in the start's first moments: the launcher the program was started from closes
        // then, and the window that was active before it becomes active again without anyone choosing it.)
        if (m_activated == active && m_activatedAt > start.since.msecsSinceReference() + 400) {
            return true;
        }
        if (!start.serialKnown) {
            return false;
        }
        return qint32(active->lastUsageSerial() - start.serial) > 0; // (serials wrap round: later, not larger)
    }

    // ---- the program's own window

    // The start was taken for one of several programs with its icon, and the window is another's: the place the
    // pre-screen has is not this program's, unless the user put it there.
    void notTheOneGuessed(Start *start, const Window *window)
    {
        if (!start->alike.isEmpty() && !start->byHand && start->program.compare(asRemembered(programOf(window)), Qt::CaseInsensitive) != 0) {
            start->placed = false;
            start->maximized = false;
        }
    }

    // The pre-screen goes to the place remembered for the program whose window this is. False if there is none.
    bool putAtOwnPlace(Start *start, Window *screen, const Window *window)
    {
        const QString own = asRemembered(programOf(window));
        const QRect last = s_chosen.remember ? m_places.value(own).toRect() : QRect();
        // (the screen the place is on, not the one the pre-screen is on; the nearest, when that is no longer there)
        LogicalOutput *output = last.isValid() ? workspace()->outputAt(QRectF(last).center()) : nullptr;
        const RectF area = output ? workspace()->clientArea(MaximizeArea, output) : RectF();
        if (!area.isValid()) {
            return false;
        }
        start->placed = true;
        start->maximized = m_places.value(QStringLiteral("Maximized/") + own).toBool() || (last.width() >= area.width() - 2 && last.height() >= area.height() - 2);
        RectF inside = start->maximized ? area : RectF(last);
        inside.setWidth(qMin(inside.width(), area.width()));
        inside.setHeight(qMin(inside.height(), area.height()));
        inside.moveLeft(qBound(area.left(), inside.left(), area.right() - inside.width()));
        inside.moveTop(qBound(area.top(), inside.top(), area.bottom() - inside.height()));
        screen->moveResize(inside);
        return true;
    }

    // just created, nothing drawn: once it says whose it is, it is told the pre-screen's size, so that the first
    // thing it draws is already that large
    void created(Window *window)
    {
        if (!window || window->isInternal()) {
            return;
        }
        auto early = [this, window] {
            Start *start = startOf(window);
            Window *screen = start ? windowOf(*start) : nullptr;
            if (!screen || window->readyForPainting() || m_early.contains(window)) {
                return;
            }
            if (start->kind == Chosen::Discreet) {
                return; // (the window is left to itself: see showPill())
            }
            if (start->window && start->window != window && !start->window->isDeleted()) {
                return; // (the start has its window already: see arrived())
            }
            m_early.insert(window);
            connect(window, &QObject::destroyed, this, [this, window] {
                m_early.remove(window);
            });
            // Whose window it is, is known now: of several programs with one icon, this one. Its own place is what counts,
            // and with none remembered the window opens as large and where it wants to: a program that keeps its place
            // itself (through KWin, xdg-session-management) was given the default size of the pre-screen at every start
            // (Settings NG and System Monitor NG, whose icons are also those of KDE's own; his find, 2026-12-23)
            if (start->kind != Chosen::Tile && !screen->isInteractiveMove() && !screen->isInteractiveResize()) {
                notTheOneGuessed(start, window);
                if (!start->placed && !putAtOwnPlace(start, screen, window)) {
                    tell(QStringLiteral("%1: its window is being made, no place known: left to itself").arg(programOf(window)));
                    return;
                }
            }
            // (the tile is not the size of a window: the window is told the place expected for it, if there is one)
            const RectF told = start->kind == Chosen::Tile ? start->expected : screen->frameGeometry();
            if (start->kind == Chosen::Tile && !told.isValid()) {
                return;
            }
            tell(QStringLiteral("%1: its window is being made, told %2").arg(start->program, rectText(told)));
            window->moveResize(told);
            // The pre-screen moved or resized by hand after this, while the program is still loading: the window
            // is told again. What it was told here stays with it as something to do when it has drawn; told a
            // place and then put in another at the hand-over, it went back to the first the moment its content
            // came (he dragged a pre-screen and the window, when it showed, was where the pre-screen had been;
            // 2026-12-15).
            if (start->kind != Chosen::Tile) {
                const QString token = start->token;
                const QPointer<Window> made(window);
                connect(screen, &Window::interactiveMoveResizeFinished, this, [this, token, made] {
                    for (const Start &known : std::as_const(m_starts)) {
                        Window *moved = known.token == token ? windowOf(known) : nullptr;
                        if (moved && made && !known.windowCame) {
                            tell(QStringLiteral("%1: the pre-screen was moved while its window is being made: told %2").arg(known.program, rectText(moved->frameGeometry())));
                            made->moveResize(moved->frameGeometry());
                        }
                    }
                });
            }
        };
        connect(window, &Window::desktopFileNameChanged, this, early);
        connect(window, &Window::windowClassChanged, this, early); // (an X11 window without a desktop file: see programOf())
        early();
    }

    // ready to be shown
    // While a program is loading and the user has gone to another window (the panel's menu, another program), the
    // program's window must not take the focus when it comes. KWin gives it the focus itself, as the window is
    // mapped, before any effect hears of it (seen in the trace, 2026-12-15: active 1 ms before the hand-over, the
    // menu closed by that): nothing done at the hand-over can prevent it. So for as long as that is the case KWin's
    // own guard against windows that take the focus is set to its strictest, and put back the moment the window has
    // come or the start has ended. The window then comes up without the focus, asking for attention in the task bar.
    void guard()
    {
        bool wanted = false;
        Window *active = workspace()->activeWindow();
        for (const Start &start : std::as_const(m_starts)) {
            // (not the program's own window, made the active one as it is mapped, a moment before this effect hears
            // of it: it was taken for another window the user had gone to, and the guard went up and down again
            // at every start; seen in the trace, 2026-12-15)
            const QString theirs = programOf(active);
            const bool own = !theirs.isEmpty() && (start.program.compare(theirs, Qt::CaseInsensitive) == 0 || start.alike.contains(theirs, Qt::CaseInsensitive)) && !start.before.contains(QPointer<Window>(active));
            if (!start.windowCame && !own && elsewhere(start, nullptr)) {
                wanted = true;
            }
        }
        if (wanted && !m_guarding) {
            m_guarding = true;
            m_levelBefore = options->focusStealingPreventionLevel();
            options->setFocusStealingPreventionLevel(FocusStealingPreventionLevel::Extreme);
            tell(QStringLiteral("the user went to another window while a program loads: its window will not take the focus"));
        } else if (!wanted && m_guarding) {
            m_guarding = false;
            options->setFocusStealingPreventionLevel(m_levelBefore);
            tell(QStringLiteral("windows may take the focus again, as before"));
        }
    }

    void arrived(EffectWindow *w)
    {
        Window *window = w->window();
        if (!window || window->isInternal() || !w->isNormalWindow()) {
            return;
        }
        // (whatever window it is: by the end of this call the start it belongs to, if any, counts its window as come)
        QTimer::singleShot(0, this, [this] {
            guard();
        });
        tell(QStringLiteral("a window: desktop file \"%1\", class \"%2\", caption \"%3\", %4, taken for %5, token \"%6\"").arg(window->desktopFileName(), w->windowClass(), w->caption(), rectText(w->frameGeometry()), programOf(window), window->activationToken()));
        if (dismissed(window)) {
            refuse(window);
            return;
        }
        Start *start = startOf(window);
        if (!start) {
            return;
        }
        // One start is for one window. A program that opens two at once (or a second one while the first is still
        // held back) had both taken for the start's: the second took the first one's place in "waiting" during a
        // resize of the pre-screen, and the first, parked unseen with nobody left to show it, stayed invisible (found
        // reading the code, review of 2026-12-15; not seen happening). The second window is left alone: it opens as
        // any window does. Should the first be gone before it was shown (a splash), the next one is the start's.
        if (start->window && start->window != window && !start->window->isDeleted()) {
            tell(QStringLiteral("%1: another window of it, the start has one already: left alone").arg(start->program));
            return;
        }
        start->window = window;
        start->windowCame = true;
        notTheOneGuessed(start, window);
        if (start->program.compare(programOf(window), Qt::CaseInsensitive) != 0) {
            // (the start of an icon that several programs name, and it was another of them: from here on the start is
            // that program's, so that what is learnt of this window, how long it took, whether it is opaque, is kept
            // under its own name)
            tell(QStringLiteral("%1: the start taken for it was of %2, which has the same icon").arg(start->program, programOf(window)));
            start->program = programOf(window);
        }
        start->alike.clear();
        start->sure = true;
        // (how long the program took, for the next time: see started())
        m_places.setValue(QStringLiteral("Took/") + start->program, int(start->since.elapsed()));
        const QString token = start->token;
        Window *screen = windowOf(*start);
        if (!screen) {
            // (a quick program: there before its pre-screen)
            tell(QStringLiteral("%1: its window is there before the pre-screen").arg(start->program));
            end(token, QString());
            return;
        }
        if (start->kind == Chosen::Discreet) {
            // (nothing to take the place of: the window opens by itself, the pill goes)
            end(token, QStringLiteral("its window is there"));
            return;
        }
        w->setData(WindowAddedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
        if (screen->isInteractiveResize() && start->kind != Chosen::Tile) {
            // (not the tile: its size is not the window's, there is nothing of a resize to carry over; see take())
            // The pre-screen is being resized by an edge or a corner. The window cannot take that up as it takes up
            // a drag: its size changes only when the program has drawn it anew, so for a moment it is not where the
            // pointer holds it, and the resize went on from the wrong place (2026-12-14). It waits unseen instead,
            // while the pre-screen goes on being resized; let go, the window is given that place and size and shown.
            start->waiting = window;
            hold(w, QString(), {});
            tell(QStringLiteral("%1: its window is there while the pre-screen is being resized: it waits unseen").arg(start->program));
            connect(screen, &Window::interactiveMoveResizeFinished, this, [this, token] {
                for (Start &known : m_starts) {
                    if (known.token == token && known.waiting) {
                        Window *waiting = known.waiting;
                        known.waiting = nullptr;
                        tell(QStringLiteral("%1: the pre-screen was let go, its window is shown").arg(known.program));
                        take(&known, waiting, true); // (may end the start: nothing of it is touched after this)
                        return;
                    }
                }
            });
            return;
        }
        take(start, window, false);
    }

    // The pre-screen goes to the place and size of a window that came with its own, in a fifth of a second: at the first
    // start of a program it jumped from 900x600 to the window's size at a stroke (2026-12-25). Handed back: whether it is
    // still on its way. That is until it has drawn itself at the size, which is when KWin gives it that size: the last
    // step may come late, with KWin busy at that moment. (Not waited for longer than GlideTime after the last step.)
    std::function<bool()> glide(PreScreen *sheet, Window *screen, const RectF &to)
    {
        const RectF from = screen->frameGeometry();
        auto *animation = new QVariantAnimation(screen);
        animation->setStartValue(0.0);
        animation->setEndValue(1.0);
        animation->setDuration(GlideTime);
        animation->setEasingCurve(QEasingCurve::InOutCubic);
        connect(animation, &QAbstractAnimation::stateChanged, sheet, [sheet](QAbstractAnimation::State state) {
            sheet->setGliding(state == QAbstractAnimation::Running);
        });
        connect(animation, &QVariantAnimation::valueChanged, screen, [screen, animation, from, to](const QVariant &value) {
            if (screen->isDeleted() || screen->isInteractiveMove() || screen->isInteractiveResize()) {
                animation->stop(); // (gone, or the user has it in hand)
                return;
            }
            const qreal t = value.toReal();
            const auto between = [t](qreal a, qreal b) {
                return std::round(a + (b - a) * t);
            };
            const qreal left = between(from.left(), to.left()), top = between(from.top(), to.top());
            screen->moveResize(RectF(left, top, between(from.right(), to.right()) - left, between(from.bottom(), to.bottom()) - top));
        });
        animation->start(QAbstractAnimation::DeleteWhenStopped);
        const QPointer<QVariantAnimation> running(animation);
        const QPointer<Window> guarded(screen);
        return [running, guarded, to, last = QElapsedTimer()]() mutable {
            if (!guarded || guarded->isDeleted()) {
                return false;
            }
            const RectF is = guarded->frameGeometry();
            if (qAbs(is.left() - to.left()) <= 1 && qAbs(is.top() - to.top()) <= 1 && qAbs(is.right() - to.right()) <= 1 && qAbs(is.bottom() - to.bottom()) <= 1) {
                tell(QStringLiteral("the pre-screen has come to its window's size"));
                return false;
            }
            if (running && running->state() == QAbstractAnimation::Running) {
                return true;
            }
            if (!last.isValid()) {
                last.start();
            }
            if (last.elapsed() < GlideTime) {
                return true;
            }
            tell(QStringLiteral("the pre-screen stays at %1, short of %2: not waited for any longer").arg(rectText(is), rectText(to)));
            return false;
        };
    }

    // The program's window takes the pre-screen's place, as it is now (it may have been moved or resized meanwhile),
    // with no animation of its own: it does not open, it is what was there
    void take(Start *start, Window *window, bool unseen)
    {
        const QString token = start->token;
        Window *screen = windowOf(*start);
        EffectWindow *w = window->effectWindow();
        if (!screen || !w) {
            if (unseen && w) {
                release(w);
            }
            end(token, QStringLiteral("nothing to take the place of"));
            return;
        }
        // (held by the pointer at this moment: the pre-screen is let go where it is, and the program's window is taken
        // up in its place under the same pointer, so the drag goes on with the real window. Before, the pre-screen
        // went away under the hand and the drag ended there)
        // (The tile is a card that stands for the window, not the window to come: one that is being moved, or
        // resized, is let go and nothing is handed over; the window goes where it is expected, not where the card
        // is or was taken to, and not at the card's size. With no place expected it is not moved at all.)
        const bool small = start->kind == Chosen::Tile;
        const bool dragged = !small && screen->isInteractiveMove();
        if (dragged || (small && (screen->isInteractiveMove() || screen->isInteractiveResize()))) {
            screen->endInteractiveMoveResize();
        }
        // (its place may not have been asked for yet: the window can say whose it is before the pre-screen is there)
        if (!small && !dragged && !unseen && !start->placed) {
            putAtOwnPlace(start, screen, window);
        }
        // (no place known: the window stays where it came, and the pre-screen goes there to dissolve into it)
        const bool own = !small && !dragged && !unseen && !start->placed && !start->maximized;
        const RectF place = small ? start->expected : own ? RectF() : screen->frameGeometry();
        std::function<bool()> gliding;
        if (own) {
            gliding = glide(start->screen, screen, window->frameGeometry());
        }
        // The start is ended here when the program's own request did not end it. That request is refused while the
        // user is moving a window, the pre-screen in this case: the start then stayed open, and the task manager kept
        // a starting entry in place of the program's icon for seconds after the window was closed (2026-12-14). The
        // pre-screen has been let go just above, so the same request, made for the window with the start's own token,
        // goes through now: it makes the window the active one and ends the start.
        // (not when the user has gone to another window meanwhile, unless the pre-screen is in the hand: the request
        // would take the focus from where the user is; the program's own request, when it comes, is KWin's to judge)
        if (!start->over && (dragged || unseen || !elsewhere(*start, window)) && waylandServer() && waylandServer()->xdgActivationIntegration() && window->surface()) {
            waylandServer()->xdgActivationIntegration()->activateSurface(window->surface(), token);
            tell(QStringLiteral("%1: the start had not been ended, ended here (now told over: %2)").arg(start->program).arg(startOf(window) && startOf(window)->over));
        }
        // The window is made the active one here, before the drag is handed to it: a window that is being moved
        // cannot be given the focus (tried four times in a second during a drag, 2026-12-14: none took, the one at
        // the button's release did), so asked after the hand-over it stayed unfocused for as long as the drag went on.
        // Only once the start is over (by the program's request, or by the one made just above): made active
        // earlier, the program's request would find nothing to do and the start would stay open.
        // And not when the user has gone to another window meanwhile. A start is also told over when KWin refuses
        // the program's request, which it does when the user has worked in another window since: made active here
        // all the same, a slow program's window took the keys from the window the user was typing in (found reading
        // the code, review of 2026-12-15). With the pre-screen in the hand (dragged, or let go of a resize just now)
        // the pre-screen is what the user chose, whichever window is the active one: its window is made active.
        if (chatty()) {
            Window *active = workspace()->activeWindow();
            QElapsedTimer now;
            now.start();
            tell(QStringLiteral("%1: at the hand-over the active window is \"%2\" (%3), last activated \"%4\" %5 ms ago, the start began %6 ms ago, elsewhere %7")
                     .arg(start->program, active ? active->caption() : QStringLiteral("none"), active ? active->resourceClass() : QString(),
                          m_activated ? m_activated->caption() : QStringLiteral("none"))
                     .arg(now.msecsSinceReference() - m_activatedAt)
                     .arg(start->since.elapsed())
                     .arg(elsewhere(*start, window)));
            const QList<EffectWindow *> order = effects->stackingOrder();
            for (EffectWindow *other : order) {
                if (!other->isDeleted() && other->isOnCurrentDesktop() && !other->isMinimized()) {
                    tell(QStringLiteral("   stacked: \"%1\" class %2 dock %3 appletPopup %4 popup %5 keepAbove %6 internal %7")
                             .arg(other->caption(), other->windowClass())
                             .arg(other->isDock())
                             .arg(other->isAppletPopup())
                             .arg(other->isPopupWindow())
                             .arg(other->keepAbove())
                             .arg(other->window() && other->window()->isInternal()));
                }
            }
        }
        if (start->over && (dragged || unseen || !elsewhere(*start, window))) {
            workspace()->activateWindow(window, true);
        } else if (start->over) {
            tell(QStringLiteral("%1: the user is in another window, its window is not made the active one").arg(start->program));
        }
        if (start->maximized && !dragged && !window->isFullScreen()) {
            // (the pre-screen fills the screen, by what was remembered or by the user's hand meanwhile: so does the window)
            if (window->maximizeMode() != MaximizeFull) {
                window->setMaximize(true, true);
            }
        } else if (window->maximizeMode() == MaximizeRestore && !window->isFullScreen() && place.isValid()) {
            window->moveResize(place);
            if (!dragged) {
                // (and kept there for its first moments: a place it was told earlier, see created(), is still taken
                // when the program answers that request, after this one. Not once the user has it in hand.)
                const QPointer<Window> kept(window);
                const QPointF where = place.topLeft();
                const QSizeF size = place.size();
                const QString name = start->program;
                auto since = std::make_shared<QElapsedTimer>();
                since->start();
                auto watch = std::make_shared<QMetaObject::Connection>();
                *watch = connect(window, &Window::frameGeometryChanged, this, [this, kept, where, size, name, since, watch] {
                    // (only a move by itself, the size as it was. A window maximized in its first moments, by a
                    // double click on its title bar, was put back with its corner where it had been, as large as
                    // the screen and hanging out of it: his find, 2026-12-15. Any other size ends the watch.)
                    if (!kept || since->elapsed() > 1500 || kept->isInteractiveMove() || kept->isInteractiveResize()
                        || qAbs(kept->frameGeometry().width() - size.width()) > 1 || qAbs(kept->frameGeometry().height() - size.height()) > 1) {
                        disconnect(*watch);
                        return;
                    }
                    if (kept->maximizeMode() == MaximizeRestore && !kept->isFullScreen() && kept->frameGeometry().topLeft() != where) {
                        tell(QStringLiteral("%1: its window went to %2 by itself, put back at %3,%4").arg(name, rectText(kept->frameGeometry())).arg(where.x()).arg(where.y()));
                        kept->move(where);
                    }
                });
            }
            if (dragged) {
                const bool taken = window->performMousePressCommand(Options::MouseUnrestrictedMove, effects->cursorPos());
                tell(QStringLiteral("%1: the pre-screen was being dragged, the drag %2").arg(start->program, taken ? QStringLiteral("goes on with the window") : QStringLiteral("could not be handed over")));
            }
        }
        tell(QStringLiteral("%1: its window is there, %2 (it came at %3)").arg(start->program, place.isValid() ? QStringLiteral("put at ") + rectText(place) : QStringLiteral("left where it came"), rectText(w->frameGeometry())));
        if (EffectWindow *screenEffect = screen->effectWindow()) {
            screenEffect->setData(WindowClosedGrabRole, QVariant::fromValue(static_cast<void *>(this)));
        }
        // The pre-screen dissolves into the window: over a fifth of a second the window comes up as the pre-screen
        // fades, each as much as the other, so that what is seen is the shapes filling in. A window that is being
        // dragged takes the place at once: the pre-screen stays where it was let go, and would be left behind as a
        // ghost. Should the focus have gone elsewhere with the pre-screen, the window gets it back: not when it is
        // the user who took it elsewhere, by a click on another window while this one was held or coming up (see
        // elsewhere(); asked before the start is ended, which is where the pre-screen goes). A window that was
        // handed a drag is in the user's hand, and gets it in any case.
        const QPointer<Window> arrivedWindow(window);
        const auto finish = [this, token, arrivedWindow, dragged] {
            const bool wanted = [this, &token, &arrivedWindow, dragged] {
                for (const Start &known : std::as_const(m_starts)) {
                    if (known.token == token) {
                        return known.over && (dragged || !elsewhere(known, arrivedWindow));
                    }
                }
                return false;
            }();
            if (arrivedWindow) {
                // (its title, for the next pre-screen: see dress())
                for (const Start &known : std::as_const(m_starts)) {
                    if (known.token == token && !known.program.isEmpty()) {
                        const QString title = arrivedWindow->captionNormal();
                        m_places.setValue(QStringLiteral("TitleTwice/") + known.program, title == m_places.value(QStringLiteral("Title/") + known.program).toString());
                        m_places.setValue(QStringLiteral("Title/") + known.program, title);
                    }
                }
            }
            end(token, QStringLiteral("its window took its place"));
            if (wanted && arrivedWindow && workspace()->activeWindow() != arrivedWindow) {
                workspace()->activateWindow(arrivedWindow, true);
                tell(QStringLiteral("the focus had gone elsewhere with the pre-screen: given to the window"));
            }
        };
        if (dragged) {
            release(w);
            QTimer::singleShot(60, this, finish);
            return;
        }
        // The pre-screen taken by the pointer after this moment, while its window is held back or the one is fading
        // into the other (a third of a second or so: with a program that loads in under a second, just when the
        // hand gets there). The pre-screen was on its way out: the drag stopped under the hand when it was deleted,
        // and the window was where the pre-screen had been (he found it with Discover every time, 2026-12-15).
        // The window is shown at once in the pre-screen's place and takes the drag up, as when the pre-screen is
        // already in the hand at the hand-over. A resize begun then is ended: the window keeps its size.
        {
            const QPointer<Window> grabbed(screen);
            const QPointer<Window> coming(window);
            auto once = std::make_shared<bool>(false);
            connect(screen, &Window::interactiveMoveResizeStarted, this, [this, token, grabbed, coming, w, finish, once, own] {
                if (*once || !grabbed || !coming) {
                    return;
                }
                bool known = false;
                for (const Start &start : std::as_const(m_starts)) {
                    known = known || start.token == token;
                }
                if (!known) {
                    return;
                }
                *once = true;
                const bool moving = grabbed->isInteractiveMove();
                grabbed->endInteractiveMoveResize();
                if (m_shot.wanted) {
                    // (the picture of the hand-over was not taken yet: there is none)
                    m_shot.wanted = false;
                    m_shot.taken = {};
                    m_shot.then = {};
                }
                if (EffectWindow *gone = grabbed->effectWindow()) {
                    m_unseen.insert(gone);
                    gone->addRepaintFull();
                }
                release(w);
                if (moving && coming->maximizeMode() == MaximizeRestore && !coming->isFullScreen()) {
                    // (its own size, when the pre-screen was only on its way to it)
                    coming->moveResize(own ? RectF(grabbed->frameGeometry().topLeft(), coming->frameGeometry().size()) : grabbed->frameGeometry());
                    const bool taken = coming->performMousePressCommand(Options::MouseUnrestrictedMove, effects->cursorPos());
                    tell(QStringLiteral("the pre-screen was taken by the pointer during the hand-over: the drag %1").arg(taken ? QStringLiteral("goes on with the window") : QStringLiteral("could not be handed over")));
                } else {
                    tell(QStringLiteral("the pre-screen was taken by the pointer during the hand-over: let go, the window is shown"));
                }
                QTimer::singleShot(60, this, finish);
            });
        }
        // Not at once. A window's first pictures are often an empty sheet, black or white, and what it really shows
        // comes some moments later (Discover, System Settings, most programs made with QML). Shown then, that sheet
        // was what stood behind the pre-screen's glass, in place of the desktop: a dark window with a title bar of
        // another shade, until the content came (2026-12-14). So the window is held, not painted at all, while the
        // effect looks at what it has drawn each time it draws; the pre-screen stays as it is, over the desktop.
        // When the window has something to show and its look has settled, the pre-screen dissolves into it: the
        // window comes up, on top, as the pre-screen underneath goes, by as much as keeps the two together as
        // see-through as one window is on the way from the pre-screen's glass to the window's own. (Brought up whole
        // under the pre-screen first, as tried before, the two glasses one on the other were a darker, nearly opaque
        // window for a moment between the pre-screen and the content. The earlier cross-fade flashed because the
        // window was shown too soon, still in its first opaque look: that is what the holding is for.)
        if (QFileInfo::exists(aid(QStringLiteral("film/full"))) && !m_film.running) {
            // (a debugging aid: with a file "full" in the folder "film", the film is of the whole place with its
            // shadow, from this moment, the program's window taking the pre-screen's place, for a second and a half)
            m_film.running = true;
            m_film.frames.clear();
            m_film.area = RectF(place.isValid() ? place : screen->frameGeometry()).adjusted(-70, -70, 70, 70).intersected(workspace()->clientArea(FullScreenArea, window));
            m_film.length = 1600;
            m_film.since.start();
            effects->addRepaintFull();
        }
        const QPointer<Window> screenWindow(screen);
        const QString program = start->program;
        const bool thin = start->kind == Chosen::Outline; // (its sheet hides far less than the glass: see PreScreen)
        hold(w, program, [this, w, screenWindow, finish, program, thin](bool content, qint64 waited, int cover) {
            tell(QStringLiteral("%1: its window %2 after %3 ms (it hides %4/16 of the desktop): the pre-screen dissolves into it")
                     .arg(program, content ? QStringLiteral("has settled") : QStringLiteral("still shows nothing"))
                     .arg(waited)
                     .arg(cover));
            // The hand-over is a picture fading over another. What is on the screen with the pre-screen up is kept as
            // a picture; the pre-screen goes at once and the window is painted whole in its place; the picture is
            // drawn over it, fading. Every pixel goes in a straight line from what it was to what it is to be:
            // nothing gets dimmer or denser on the way. (The two windows faded against each other before: a title
            // bar half gone over one half come let the desktop through, and the icon, the title and the buttons,
            // the same in both, dimmed and came back; seen in the film of a hand-over, 2026-12-15.)
            if (screenWindow && !m_shot.wanted && !m_shot.picture && !qEnvironmentVariableIsSet("NG_LAUNCH_NO_SHOT")) {
                m_shot.wanted = true;
                m_shot.area = screenWindow->effectWindow() ? screenWindow->effectWindow()->expandedGeometry() : screenWindow->frameGeometry();
                m_shot.area = m_shot.area.united(w->expandedGeometry()).adjusted(-2, -2, 2, 2).intersected(workspace()->clientArea(FullScreenArea, screenWindow));
                m_shot.length = s_chosen.dissolve;
                m_shot.taken = [this, w, screenWindow] {
                    if (screenWindow && screenWindow->effectWindow()) {
                        // (not painted from here on, nor what the compositor draws for it, its shadow and the blur
                        // behind it. Its opacity set to nothing left the window under it darker until it was deleted:
                        // 8 levels of 255, and a jump when the fade ended, measured in the film)
                        m_unseen.insert(screenWindow->effectWindow());
                        screenWindow->effectWindow()->addRepaintFull();
                    }
                    release(w);
                };
                m_shot.then = finish;
                m_shot.asked.start();
                effects->addRepaintFull();
                // (no frame came to take the picture in: the window is shown all the same)
                QTimer::singleShot(400, this, [this] {
                    if (m_shot.wanted) {
                        m_shot.wanted = false;
                        const auto taken = m_shot.taken, then = m_shot.then;
                        m_shot.taken = {};
                        m_shot.then = {};
                        taken();
                        then();
                    }
                });
                return;
            }
            if (screenWindow) {
                const qreal ofScreen = qBound(0.10, thin ? 0.18 : sheetAlpha(), 0.98);
                const qreal ofWindow = qBound(0.10, cover / 16.0, 1.0);
                fade(screenWindow, screenWindow->opacity(), 0.0, s_chosen.dissolve, {}, [ofScreen, ofWindow](qreal t) {
                    // (together: from the pre-screen's glass to the window's, in a straight line)
                    const qreal together = ofScreen + (ofWindow - ofScreen) * t;
                    const qreal under = 1.0 - ofWindow * t;
                    return under <= 0.001 ? 1.0 : qBound(0.0, (1.0 - (1.0 - together) / under) / ofScreen, 1.0);
                });
            }
            reveal(w, s_chosen.dissolve, finish);
        });
        m_held[w].gliding = gliding;
        if (!s_chosen.wait) {
            // (the settings say not to wait for the window to draw: it comes up as it is)
            QTimer::singleShot(0, this, [this, w] {
                ready(w, true);
            });
        }
    }

    // how much of what is behind it the pre-screen's glass hides (the body of a Breeze NG Aurora window, by the look's
    // settings; a plain sheet otherwise)
    static qreal sheetAlpha()
    {
        const KConfigGroup common = KSharedConfig::openConfig(QStringLiteral("breezengrc"))->group(QStringLiteral("Common"));
        const KConfigGroup colours = KSharedConfig::openConfig(QStringLiteral("kdeglobals"))->group(QStringLiteral("Colors:Window"));
        const bool dark = colours.readEntry("BackgroundNormal", QColor(32, 35, 38)).lightnessF() < 0.5;
        if (common.readEntry("Variant", QString()) != QLatin1String("Aurora")) {
            return dark ? 0.70 : 0.78;
        }
        const int set = common.readEntry("AuroraBodyOpacity", -1);
        return (set < 0 ? (dark ? 60 : 40) : qBound(10, set, 100)) / 100.0;
    }

    // ---- a program's window held back

    // Held: not painted, though it is there, active and in its place. onReady is called once, when what the window
    // has drawn is no longer an empty sheet, or after HoldLongest however it looks (a window that really is one flat
    // colour). Without onReady it is only parked (a resize of the pre-screen is going on) until hold() or release().
    void hold(EffectWindow *w, const QString &program, const std::function<void(bool, qint64, int)> &onReady)
    {
        Held held;
        held.onReady = onReady;
        held.program = program;
        // (what the program's window was the last time: see paintScreen)
        held.opaque = !program.isEmpty() && m_places.value(QStringLiteral("Opaque/") + program).toBool();
        held.since.start();
        const bool known = m_held.contains(w);
        m_held.insert(w, held);
        if (!known) {
            connect(w, &EffectWindow::windowDamaged, this, [this](EffectWindow *damaged) {
                auto found = m_held.find(damaged);
                if (found != m_held.end()) {
                    found->dirty = true;
                }
            });
        }
        w->addRepaintFull();
        if (onReady) {
            QTimer::singleShot(HoldLongest, this, [this, w] {
                ready(w, false);
            });
        }
    }

    void ready(EffectWindow *w, bool content)
    {
        auto found = m_held.find(w);
        if (found == m_held.end() || found->told || !found->onReady) {
            return;
        }
        if (found->gliding && found->gliding()) {
            // (asked again shortly, by one timer however often this is called meanwhile. Counted from the window's
            // coming, 200 ms, before: the picture of the hand-over could be taken with the pre-screen still short of
            // its size, and what was round it showed sharp through the window while the picture faded, 2026-12-25)
            if (!found->asked) {
                found->asked = true;
                QTimer::singleShot(8, this, [this, w, content] {
                    if (auto again = m_held.find(w); again != m_held.end()) {
                        again->asked = false;
                        ready(w, content);
                    }
                });
            }
            return;
        }
        found->told = true;
        if (chatty() && QFileInfo(aid(QStringLiteral("looks"))).isDir()) {
            QElapsedTimer since;
            since.start();
            m_looking.insert(w, since);
        }
        if (content) {
            // (for NG Title Tone, which reads the top of the window for its title bar: this look is the one to take,
            // now, without its own waits. See TitleToneEffect::settled)
            w->setProperty("ngContentSettled", true);
            w->addRepaintFull();
        }
        if (found->opaque && content) {
            Again again;
            again.program = found->program;
            again.since.start();
            m_again.insert(w, again);
            QTimer::singleShot(650, this, [this, w] {
                if (m_again.contains(w)) {
                    w->addRepaintFull(); // (a frame to look at it in)
                }
            });
        }
        const auto onReady = found->onReady;
        const qint64 waited = found->since.elapsed();
        onReady(content, waited, found->sameSince >= 0 ? found->cover : 16);
    }

    // shown again at once, as any window
    void release(EffectWindow *w)
    {
        if (m_held.remove(w)) {
            w->addRepaintFull();
        }
    }

    // a held window comes up: from not painted to painted whole
    void reveal(EffectWindow *w, int milliseconds, const std::function<void()> &then)
    {
        if (!m_held.contains(w)) {
            then();
            return;
        }
        auto *animation = new QVariantAnimation(this);
        animation->setStartValue(0.0);
        animation->setEndValue(1.0);
        animation->setDuration(milliseconds);
        animation->setEasingCurve(QEasingCurve::InOutCubic);
        connect(animation, &QVariantAnimation::valueChanged, this, [this, w](const QVariant &value) {
            auto found = m_held.find(w);
            if (found != m_held.end()) {
                found->shown = value.toReal();
                w->addRepaintFull();
            }
        });
        connect(animation, &QVariantAnimation::finished, this, [this, w, then] {
            release(w);
            then();
        });
        animation->start(QAbstractAnimation::DeleteWhenStopped);
    }

    // What a held window has drawn, looked at small: an empty sheet is one colour all over (the lights of a themed
    // window, a row of writing, a picture are not). The content only, not the frame.
    // (seen: whether there was anything to look at; content: not one colour all over; cover: how much of the desktop
    // the window hides, 0 to 16; share: how much of it is of its commonest colour)
    struct Look {
        bool seen = false;
        bool content = true;
        int cover = 16;
        double share = 0;
    };
    Look look(EffectWindow *w)
    {
        Look result;
        const RectF client = w->clientGeometry();
        if (client.width() < 64 || client.height() < 64) {
            return result;
        }
        const double scale = qMin(1.0, 480.0 / client.width());
        const QSize size(qMax(1, int(client.width() * scale)), qMax(1, int(client.height() * scale)));
        std::unique_ptr<GLTexture> texture = GLTexture::allocate(GL_RGBA8, size);
        if (!texture) {
            return result;
        }
        GLFramebuffer target(texture.get());
        if (!target.valid()) {
            return result;
        }
        RenderTarget renderTarget(&target);
        RenderViewport viewport(client, scale, renderTarget, QPoint());
        GLFramebuffer::pushFramebuffer(&target);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        WindowPaintData data;
        const bool drawn = effects->drawWindow(renderTarget, viewport, w, PAINT_WINDOW_TRANSFORMED | PAINT_WINDOW_TRANSLUCENT, Region::infinite(), data);
        GLFramebuffer::popFramebuffer();
        if (!drawn) {
            return result;
        }
        const QImage image = texture->toImage().convertToFormat(QImage::Format_RGBA8888);
        if (image.isNull()) {
            return result;
        }
        if (chatty() && QFileInfo(aid(QStringLiteral("looks"))).isDir()) {
            // (for looking at what a window showed and when: a folder made by hand turns this on)
            static QElapsedTimer clock;
            static int number = 0;
            if (!clock.isValid()) {
                clock.start();
            }
            image.save(aid(QStringLiteral("looks/%1-%2ms.png")).arg(++number, 4, 10, QLatin1Char('0')).arg(clock.elapsed()));
        }
        // (colours told apart by their upper four bits a channel; how many pixels are not of the commonest one)
        QHash<quint32, int> seen;
        int total = 0;
        qint64 alpha = 0;
        for (int y = 0; y < image.height(); y += 2) {
            const uchar *line = image.constScanLine(y);
            for (int x = 0; x < image.width(); x += 2) {
                const uchar *pixel = line + x * 4;
                ++seen[(quint32(pixel[0] >> 4) << 12) | (quint32(pixel[1] >> 4) << 8) | (quint32(pixel[2] >> 4) << 4) | quint32(pixel[3] >> 4)];
                alpha += pixel[3];
                ++total;
            }
        }
        int commonest = 0;
        for (auto it = seen.constBegin(); it != seen.constEnd(); ++it) {
            commonest = qMax(commonest, it.value());
        }
        if (total > 0) {
            result.seen = true;
            result.content = (total - commonest) > total * 0.004;
            result.cover = int(alpha * 16 / (255 * qint64(total)));
            result.share = double(commonest) / total;
        }
        return result;
    }

public:
    bool isActive() const override
    {
        // (also while a pre-screen is up: what belongs above it is painted over it at every frame, see paintOver())
        for (const Start &start : m_starts) {
            if (start.screen) {
                return true;
            }
        }
        if (chatty() && QFileInfo::exists(aid(QStringLiteral("film-active")))) {
            return true;
        }
        return !m_held.isEmpty() || !m_looking.isEmpty() || !m_again.isEmpty() || m_film.running || !m_growing.isEmpty() || !m_unseen.isEmpty() || m_shot.wanted || m_shot.picture;
    }

    void prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data) override
    {
        if (m_held.contains(w) || m_unseen.contains(w)) {
            data.setTranslucent();
        }
        if (m_growing.contains(w)) {
            data.setTransformed(); // (painted elsewhere and smaller than it is: KWin has to know)
        }
        effects->prePaintWindow(view, w, data);
    }

    bool paintWindow(const RenderTarget &renderTarget, const RenderViewport &viewport, EffectWindow *w, int mask, const Region &deviceRegion, WindowPaintData &data) override
    {
        if (m_unseen.contains(w)) {
            return true; // (a pre-screen whose window has taken its place: see take())
        }
        const auto found = m_held.constFind(w);
        if (found != m_held.constEnd()) {
            if (found->shown <= 0.0) {
                return true; // (held: nothing of it is painted)
            }
            data.multiplyOpacity(found->shown);
        }
        // The kind "grow": for a quarter of a second the pre-screen is painted smaller than it is, from a tenth of
        // its size at the point where the program was started to its whole size in its place, quickly at first and
        // slowing down as it gets there. Only the painting: the window itself is in its place from the start. (The
        // scale is about the window's top left corner; the shift puts the middle of what is painted on the way from
        // that point to the middle of the window.)
        const auto growing = m_growing.constFind(w);
        if (growing != m_growing.constEnd()) {
            const qreal t = qBound(0.0, growing->since.elapsed() / qreal(GrowTime), 1.0);
            if (t < 1.0) {
                const qreal eased = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
                const qreal scale = 0.10 + 0.90 * eased;
                const RectF frame = w->frameGeometry();
                const QPointF middle(frame.x() + frame.width() / 2, frame.y() + frame.height() / 2);
                const QPointF now = growing->from + (middle - growing->from) * eased;
                data.setXScale(data.xScale() * scale);
                data.setYScale(data.yScale() * scale);
                data.translate(now.x() - frame.width() * scale / 2 - frame.x(), now.y() - frame.height() * scale / 2 - frame.y());
            }
        }
        // A pre-screen's shadow is not painted over a window that belongs above the pre-screen (a panel, the panel's
        // menu, a popup): only the shadow, the part outside the pre-screen's own frame. Inside the frame such a
        // window is painted again over the pre-screen: see paintOver().
        for (const Start &start : std::as_const(m_starts)) {
            Window *screen = windowOf(start);
            if (!screen || screen->effectWindow() != w || start.kind == Chosen::Discreet) {
                continue;
            }
            Region cut;
            const RectF reach = w->expandedGeometry();
            const QList<EffectWindow *> order = effects->stackingOrder();
            for (EffectWindow *other : order) {
                if (standsAbove(start, w, other)) {
                    const RectF strip = reach.intersected(other->frameGeometry());
                    if (!strip.isEmpty()) {
                        cut = cut.united(viewport.mapToDeviceCoordinatesAligned(strip));
                    }
                }
            }
            if (!cut.isEmpty()) {
                cut = cut.subtracted(viewport.mapToDeviceCoordinatesAligned(screen->frameGeometry()));
                return effects->paintWindow(renderTarget, viewport, w, mask, deviceRegion.subtracted(cut), data);
            }
            break;
        }
        return effects->paintWindow(renderTarget, viewport, w, mask, deviceRegion, data);
    }

    // What belongs above a pre-screen is drawn once more, over it. A pre-screen is a window of the compositor's own,
    // and those stand above every other window, whatever is opened later: the panel's menu, opened while a program
    // was loading, came up under the pre-screen (2026-12-15), and so did the panels when a pre-screen was dragged
    // over them. There is no saying to KWin which layer such a window is in. So, after the screen is painted, the
    // windows a program's window would be under are painted again where a pre-screen covers them: the panels, the
    // menus and popups, the notifications, the windows kept above, and the window the user went to after the start.
    // whether a window belongs above a start's pre-screen (see paintOver())
    bool standsAbove(const Start &start, EffectWindow *shown, EffectWindow *w) const
    {
        // (not one that is hidden: an auto-hidden panel was painted over the pre-screen, where it seemed to stay
        // out, and could not be clicked since it was not there, 2026-12-18)
        if (w == shown || w->isDeleted() || w->isMinimized() || !w->isOnCurrentDesktop() || m_held.contains(w) || !w->window() || w->window()->isInternal()
            || !w->window()->isShown()) {
            return false;
        }
        return w->isDock() || w->isAppletPopup() || w->isPopupWindow() || w->isTooltip() || w->isMenu() || w->isPopupMenu() || w->isDropdownMenu()
            || w->isComboBox() || w->isNotification() || w->isCriticalNotification() || w->isOnScreenDisplay() || w->keepAbove()
            || (w->window() == workspace()->activeWindow() && w->window() != start.window && (w->isNormalWindow() || w->isDialog()) && elsewhere(start, start.window));
    }

    void paintOver(const RenderTarget &renderTarget, const RenderViewport &viewport, const Region &deviceRegion)
    {
        if (m_starts.isEmpty()) {
            return;
        }
        const QList<EffectWindow *> order = effects->stackingOrder();
        for (const Start &start : std::as_const(m_starts)) {
            Window *screen = windowOf(start);
            EffectWindow *shown = screen ? screen->effectWindow() : nullptr;
            if (!shown || shown->isDeleted() || start.kind == Chosen::Discreet) {
                continue; // (the pill of "discreet" is meant to be above everything)
            }
            // (Where the pre-screen itself is, not its shadow. Under the shadow the window was painted a second time
            // over itself with only the shadow between: on the panel's menu, a paler rectangle as wide as the shadow
            // beside the pre-screen, that is not there (his screenshot, 2026-12-15). The shadow is not painted over
            // such a window in the first place: see paintWindow().)
            const RectF covered = screen->frameGeometry();
            // (where such a window is, the pre-screen lets the pointer through to it: the panel, painted over the
            // pre-screen, could not be clicked, and an auto-hidden one stayed out, 2026-12-18. KWin asks an internal
            // window's mask whether a point is its own; the mask is in the window's own coordinates, where the title
            // bar is above 0, so it is all the frame less those windows, or empty, all of it, when none is there.)
            QRegion through;
            for (EffectWindow *w : order) {
                if (standsAbove(start, shown, w)) {
                    through += QRectF(covered.intersected(w->frameGeometry())).toAlignedRect();
                }
            }
            const QPointF origin = screen->bufferGeometry().topLeft();
            const QRegion mask = through.isEmpty() ? QRegion() : (QRegion(QRectF(covered).toAlignedRect()) - through).translated(-origin.toPoint());
            if (start.screen->mask() != mask) {
                start.screen->setMask(mask);
            }
            for (EffectWindow *w : order) {
                const bool above = standsAbove(start, shown, w);
                // (not the start's own window: once it had come and was the active one it counted as "another window
                // the user went to", and was painted a second time over itself for as long as the pre-screen lasted:
                // a denser, greyer glass, and a jump of 8 levels of 255 when the pre-screen went; measured in the film)
                // (a window to work in, not the desktop: a click on the desktop made it the active "window", it was
                // painted over the whole pre-screen, and only the frame of the pre-screen was left to see, 2026-12-15)
                if (!above) {
                    continue;
                }
                const RectF both = covered.intersected(w->expandedGeometry());
                // (only in the part of the screen being painted: elsewhere the window is there already, over the
                // pre-screen, and drawn once more over itself its glass and its shadow became denser)
                const Region part = deviceRegion & viewport.mapToDeviceCoordinatesAligned(both);
                if (part.isEmpty()) {
                    continue;
                }
                WindowPaintData data;
                // (not said to be transformed: the blur leaves out a window painted so, and the panel's menu came up over
                // the pre-screen as clear glass, with nothing behind it blurred, 2026-12-15)
                (void)effects->drawWindow(renderTarget, viewport, w, PAINT_WINDOW_TRANSLUCENT, qEnvironmentVariableIsSet("NG_LAUNCH_OVER_ALL") ? Region::infinite() : part, data); if (chatty()) { tell(QStringLiteral("   painted over: %1 %2,%3 %4x%5").arg(w->windowClass()).arg(both.x()).arg(both.y()).arg(both.width()).arg(both.height())); }
            }
        }
    }

    // The picture of a hand-over: taken from what has just been painted, then drawn over it, fading (see take()).
    void shot(const RenderTarget &renderTarget, const RenderViewport &viewport)
    {
        if (!m_shot.wanted && !m_shot.picture) {
            return;
        }
        const Rect device = viewport.mapToDeviceCoordinatesAligned(m_shot.area);
        const bool inside = !device.isEmpty() && renderTarget.transformedRect().contains(device);
        if (m_shot.wanted) {
            if (!inside) {
                return; // (another screen's painting, or a place that is on none: the timer in take() shows the window)
            }
            // (copied by the graphics card, turned as the screen's own picture is: read back and sent up again it held
            // the compositor up, and on a turned screen it was another place's, lying on its side. Kept without its
            // alpha: what is on the screen hides what is under it wholly.)
            const OutputTransform turned = renderTarget.transform();
            const Rect from = turned.map(device, renderTarget.transformedSize());
            m_shot.picture = GLTexture::allocate(renderTarget.texture() ? renderTarget.texture()->internalFormat() : GL_RGBA8, from.size());
            if (m_shot.picture) {
                GLFramebuffer copy(m_shot.picture.get());
                if (copy.valid()) {
                    copy.blitFromFramebuffer(from, Rect(QPoint(0, 0), from.size()), GL_NEAREST);
                    m_shot.picture->setContentTransform(turned);
                    m_shot.picture->bind();
                    m_shot.picture->setSwizzle(GL_RED, GL_GREEN, GL_BLUE, GL_ONE);
                    m_shot.picture->unbind();
                } else {
                    m_shot.picture.reset();
                }
            }
            m_shot.wanted = false;
            if (!m_shot.picture) {
                const auto taken = m_shot.taken, then = m_shot.then;
                m_shot.taken = {};
                m_shot.then = {};
                QTimer::singleShot(0, this, [taken, then] {
                    taken();
                    then();
                });
                return;
            }
            m_shot.picture->setFilter(GL_NEAREST);
            m_shot.since.start();
            const auto taken = m_shot.taken;
            m_shot.taken = {};
            QTimer::singleShot(0, this, [taken] {
                taken();
                effects->addRepaintFull();
            });
            return; // (this frame shows the pre-screen itself)
        }
        qreal t = m_shot.length <= 1 ? 1.0 : qBound(0.0, m_shot.since.elapsed() / qreal(m_shot.length), 1.0);
        if (m_shot.taken) {
            t = 0.0; // (not reached: the pre-screen is still there)
        }
        if (t >= 1.0) {
            m_shot.picture.reset();
            const auto then = m_shot.then;
            m_shot.then = {};
            QTimer::singleShot(0, this, [then] {
                if (then) {
                    then();
                }
                effects->addRepaintFull();
            });
            return;
        }
        if (inside) {
            const qreal eased = t * t * (3.0 - 2.0 * t);
            const float left = float(1.0 - eased);
            ShaderBinder binder(ShaderTrait::MapTexture | ShaderTrait::Modulate);
            // (device coordinates are the output's own, the projection the whole desktop's, scaled: see NG Edge Light)
            const QPoint origin = viewport.scaledRenderRect().topLeft() - viewport.renderOffset();
            QMatrix4x4 mvp = viewport.projectionMatrix();
            mvp.translate(device.x() + origin.x(), device.y() + origin.y());
            binder.shader()->setUniform(GLShader::Mat4Uniform::ModelViewProjectionMatrix, mvp);
            binder.shader()->setUniform(GLShader::Vec4Uniform::ModulationConstant, QVector4D(left, left, left, left));
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            m_shot.picture->render(QSizeF(device.width(), device.height()));
            glDisable(GL_BLEND);
        }
        // (a frame at every refresh while it fades; asked a moment later, as for the film)
        QTimer::singleShot(0, this, [] {
            effects->addRepaintFull();
        });
    }

    bool paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion, LogicalOutput *screen) override
    {
        if (!effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen)) {
            return false;
        }
        paintOver(renderTarget, viewport, deviceRegion);
        shot(renderTarget, viewport);
        // (a pre-screen that is growing is painted anew at every frame, the whole screen with it: it is not where its
        // window is; done growing, it is forgotten here, and one more frame shows it as it is)
        bool grows = !m_growing.isEmpty();
        for (auto it = m_growing.begin(); it != m_growing.end();) {
            if (it->since.elapsed() >= GrowTime) {
                // (in its place and whole, it is blurred as any window. Asked for longer, the blur also went along with
                // whoever draws the window off screen, NG Title Tone at every reading: on a screen of 10 bits a colour
                // the blur then threw away what it knew of the background, and until all of it was painted again the
                // desktop showed clear through the glass, time after time, 2026-12-25)
                it.key()->setData(WindowForceBlurRole, QVariant());
                it = m_growing.erase(it);
            } else {
                ++it;
            }
        }
        if (grows) {
            effects->addRepaintFull();
        }
        // (a debugging aid: a file "film-active" beside the folder "film" starts a film of the top of the window that
        // is the active one now, to see a title bar and a body change when the focus goes and comes back)
        if (!m_film.running && chatty() && QFileInfo::exists(aid(QStringLiteral("film-active"))) && QFileInfo(aid(QStringLiteral("film"))).isDir()) {
            QFile::remove(aid(QStringLiteral("film-active")));
            if (Window *active = workspace()->activeWindow()) {
                const RectF frame = active->frameGeometry();
                m_film.running = true;
                m_film.frames.clear();
                m_film.area = RectF(frame.x() - 10, frame.y() - 10, frame.width() + 20, 190);
                m_film.length = 4000;
                m_film.since.start();
            }
        }
        if (m_film.running) {
            // (a frame at every refresh while the film runs, also when nothing changes; asked for a moment later:
            // a repaint asked for from inside the painting did not come)
            QTimer::singleShot(0, this, [] {
                effects->addRepaintFull();
            });
            const Rect device = viewport.mapToDeviceCoordinatesAligned(m_film.area);
            const QSize whole = renderTarget.size();
            if (device.width() > 0 && device.height() > 0 && device.x() >= 0 && device.y() >= 0 && device.x() + device.width() <= whole.width()
                && device.y() + device.height() <= whole.height() && m_film.frames.size() < (m_film.length < 4000 ? 130 : 400)) {
                QImage frame(device.width(), device.height(), QImage::Format_RGBA8888);
                // (Read with the rectangle's top as it is and kept without turning it over. OpenGL counts rows from
                // the bottom, and the review of 2026-12-15 took this for the wrong strip, upside down; the films kept
                // on the workstation showed the right strip the right way up, so what KWin paints the screen into
                // there has its top row first. Not tried on a turned screen or on another kind of output.)
                if (!frame.isNull()) { // (no memory for it: this frame is not kept)
                    glReadPixels(device.x(), device.y(), device.width(), device.height(), GL_RGBA, GL_UNSIGNED_BYTE, frame.bits()); // (the screen is kept top row first)
                    m_film.frames.append({m_film.since.elapsed(), frame});
                }
            }
            if (m_film.since.elapsed() > m_film.length) {
                m_film.running = false;
                int number = 0;
                for (const auto &frame : std::as_const(m_film.frames)) {
                    frame.second.save(aid(QStringLiteral("film/%1-%2ms.png")).arg(++number, 4, 10, QLatin1Char('0')).arg(frame.first));
                }
                m_film.frames.clear();
            } else {
                effects->addRepaintFull();
            }
        }
        // The held windows that have drawn since they were last looked at (not more than every 40 ms each). A window
        // is ready when it has something to show and its look has stayed the same for a moment: a window often shows
        // one thing first and another right after (Discover with Breeze NG: a dark opaque sheet for a fifth of a
        // second, then its see-through glass; seen 2026-12-14 from the looks kept of it), and shown at the first
        // the change was seen as a flash. "The same" is a matter of the whole: how much of the desktop it hides and
        // how much of it is one colour; a spinner turning in it is the same look.
        QList<EffectWindow *> withContent;
        for (auto it = m_held.begin(); it != m_held.end(); ++it) {
            const qint64 now = it->since.elapsed();
            if (!it->onReady || it->told || !it->dirty || (it->lookedAt >= 0 && now - it->lookedAt < 40)) {
                continue;
            }
            it->dirty = false;
            it->lookedAt = now;
            const Look seen = look(it.key());
            if (!seen.seen) {
                withContent.append(it.key()); // (nothing to look at: not held for that)
                continue;
            }
            // (With Breeze NG Aurora most windows are see-through glass, but they are not from their first picture:
            // for about a quarter of a second they are a dark opaque sheet, long enough to pass for a settled look.
            // A window that hides the desktop wholly is given that long to turn into glass; one that stays opaque
            // is a program that does not follow the look, and is shown as it is.)
            // (Whether the look is Aurora is read with the other settings, at every start. It was read once here and
            // kept for as long as KWin ran: after a change of look the wait went on, or never came; review of
            // 2026-12-15.)
            const bool glassLook = s_chosen.glass;
            // (A program whose window stayed opaque is remembered, and the next time its window is shown at its first
            // look with something in it: waited for as the others, Konsole came up most of a second after its start,
            // where it used to be there at once, 2026-12-15. Seen as glass one day, it is forgotten again.)
            const bool opaqueNow = seen.cover >= 14; // (14 of 16: a round corner or two let a little through)
            const bool mayTurnToGlass = glassLook && opaqueNow && !it->opaque && now < OpaqueWait;
            if (seen.content && !mayTurnToGlass && !it->program.isEmpty() && glassLook && opaqueNow != m_places.value(QStringLiteral("Opaque/") + it->program).toBool()) {
                if (opaqueNow) {
                    m_places.setValue(QStringLiteral("Opaque/") + it->program, true);
                } else {
                    m_places.remove(QStringLiteral("Opaque/") + it->program);
                }
            }
            if (seen.content && it->opaque && opaqueNow) {
                // (what was measured goes with it: ready() tells the dissolve how much the window hides, and without
                // a look kept here it said "wholly", 16, also for a window measured at 14; review of 2026-12-15)
                it->cover = seen.cover;
                it->share = seen.share;
                it->sameSince = now;
                withContent.append(it.key());
                continue;
            }
            if (!seen.content || mayTurnToGlass) {
                it->sameSince = -1;
                if (mayTurnToGlass) {
                    EffectWindow *again = it.key();
                    QTimer::singleShot(60, this, [this, again] {
                        auto found = m_held.find(again);
                        if (found != m_held.end() && !found->told) {
                            found->dirty = true;
                            again->addRepaintFull();
                        }
                    });
                }
                continue;
            }
            const bool same = it->sameSince >= 0 && qAbs(seen.cover - it->cover) <= 1 && qAbs(seen.share - it->share) <= 0.2;
            if (!same) {
                it->cover = seen.cover;
                it->share = seen.share;
                it->sameSince = now;
            } else if (now - it->sameSince >= Settled) {
                withContent.append(it.key());
                continue;
            }
            // (looked at again shortly, also if it draws nothing more: a window that is done is the same look twice)
            EffectWindow *w = it.key();
            QTimer::singleShot(80, this, [this, w] {
                auto found = m_held.find(w);
                if (found != m_held.end() && !found->told) {
                    found->dirty = true;
                    w->addRepaintFull();
                }
            });
        }
        // A program remembered as opaque was shown at its first look: looked at once more a little later, and
        // forgotten as such if its window is glass by then. Kontact was taken for opaque once and from then on came
        // up at its first frame, a solid one, a tenth of a second before it turned into glass: nothing looked at it
        // again to find out (2026-12-15).
        for (auto it = m_again.begin(); it != m_again.end();) {
            if (it->since.elapsed() < 600) {
                ++it;
                continue;
            }
            const Look later = look(it.key());
            if (later.seen && later.cover < 14 && !it->program.isEmpty()) {
                m_places.remove(QStringLiteral("Opaque/") + it->program);
                tell(QStringLiteral("%1: its window is glass after all (it hides %2/16): no longer taken for opaque").arg(it->program).arg(later.cover));
            }
            it = m_again.erase(it);
        }
        // (with the looks being kept: the windows go on being looked at for three seconds after they were shown)
        for (auto it = m_looking.begin(); it != m_looking.end();) {
            if (it->elapsed() > 3000) {
                it = m_looking.erase(it);
                continue;
            }
            look(it.key());
            it.key()->addRepaintFull();
            ++it;
        }
        for (EffectWindow *w : std::as_const(withContent)) {
            // (not from inside the painting: a moment later)
            QTimer::singleShot(0, this, [this, w] {
                ready(w, true);
            });
        }
        return true;
    }

private:
    // ---- fades

    // A window's opacity taken from one value to another. What each fade is heading for is kept, so that no window is
    // left half seen if this effect goes in the middle of one.
    // (curve: the opacity at each moment of the fade, 0 to 1 of the time, in place of the straight way from one to the other)
    void fade(Window *window, qreal from, qreal to, int milliseconds, const std::function<void()> &then = {}, const std::function<qreal(qreal)> &curve = {})
    {
        auto *animation = new QVariantAnimation(this);
        const QPointer<Window> guarded(window);
        m_fading.insert(window, to);
        connect(window, &QObject::destroyed, this, [this, window] {
            m_fading.remove(window);
        });
        // (with a curve the animation runs the time, 0 to 1, and the curve says the opacity)
        animation->setStartValue(curve ? 0.0 : from);
        animation->setEndValue(curve ? 1.0 : to);
        animation->setDuration(milliseconds);
        animation->setEasingCurve(QEasingCurve::InOutCubic);
        connect(animation, &QVariantAnimation::valueChanged, this, [guarded, curve](const QVariant &value) {
            if (guarded) {
                guarded->setOpacity(curve ? curve(value.toReal()) : value.toReal());
            }
        });
        connect(animation, &QVariantAnimation::finished, this, [this, guarded, window, to, then] {
            if (guarded) {
                guarded->setOpacity(to);
            }
            m_fading.remove(window);
            if (then) {
                then();
            }
        });
        animation->start(QAbstractAnimation::DeleteWhenStopped);
    }

    // ---- where each program's window is

    void remember(EffectWindow *w)
    {
        Window *window = w ? w->window() : nullptr;
        if (!window || window->isInternal() || !w->isNormalWindow() || window->isFullScreen()) {
            return;
        }
        const QString program = programOf(window);
        const RectF g = window->maximizeMode() == MaximizeRestore ? window->frameGeometry() : window->geometryRestore();
        if (program.isEmpty() || g.width() < 200 || g.height() < 150) {
            return;
        }
        m_places.setValue(QStringLiteral("Bare/") + program, !w->hasDecoration());
        if (!s_chosen.remember) {
            return; // (what kind of window it is, yes; where it was, no)
        }
        m_places.setValue(program, QRect(qRound(g.x()), qRound(g.y()), qRound(g.width()), qRound(g.height())));
        m_places.setValue(QStringLiteral("Maximized/") + program, window->maximizeMode() == MaximizeFull);
        tell(QStringLiteral("%1: place remembered %2").arg(program, rectText(g)));
    }

    QList<Start> m_starts;
    QList<QPointer<PreScreen>> m_leaving; // pills whose start is over, while they fade (see end())
    QSet<Window *> m_early;
    QHash<Window *, qreal> m_fading; // windows in a fade, and the opacity each is heading for
    struct Held {
        qreal shown = 0.0; // 0: not painted; up to 1 as it comes up
        bool dirty = true; // it has drawn since it was last looked at
        bool told = false; // onReady was called
        std::function<bool()> gliding; // whether the pre-screen is still on its way to the window's size: held until then (see glide)
        bool asked = false; // a timer is on to ask that again
        qint64 lookedAt = -1;
        int cover = 0; // the look it had when it last changed, and since when it has been that
        double share = 0;
        qint64 sameSince = -1;
        QElapsedTimer since;
        std::function<void(bool, qint64, int)> onReady;
        QString program;
        bool opaque = false; // the program's window was opaque the last time: not waited for to turn into glass
    };
    struct Film {
        bool running = false;
        RectF area;
        QElapsedTimer since;
        QList<QPair<qint64, QImage>> frames;
        int length = 4000; // ms
    };
    struct Growing {
        QPointF from; // where the program was started
        QElapsedTimer since;
    };
    QHash<EffectWindow *, Growing> m_growing; // pre-screens of the kind "grow" that are still growing
    Film m_film; // (a debugging aid: see show())
    struct Shot {
        bool wanted = false; // to be taken at the next painting of the screen
        RectF area;
        std::unique_ptr<GLTexture> picture;
        int length = 180;
        QElapsedTimer asked;
        QElapsedTimer since;
        std::function<void()> taken; // once the picture is there: the pre-screen goes, the window is painted
        std::function<void()> then; // once it has faded
    };
    QSet<EffectWindow *> m_unseen; // pre-screens no longer painted, until they are deleted; and windows told to close: see refuse()
    QList<Dismissed> m_dismissed; // starts whose pre-screen was closed: their windows are not wanted
    Shot m_shot; // the hand-over of a pre-screen to its window: see take()
    QHash<EffectWindow *, QElapsedTimer> m_looking; // (a debugging aid: see look())
    struct Again {
        QString program;
        QElapsedTimer since;
    };
    QSet<EffectWindow *> m_focusSeen; // (debugging: the windows whose damage is told, see the constructor)
    bool m_guarding = false; // KWin's guard against focus stealing is raised by this effect: see guard()
    FocusStealingPreventionLevel m_levelBefore = FocusStealingPreventionLevel::Low;
    QPointer<Window> m_activated; // the window that last became the active one, and when (ms of the monotonic clock)
    qint64 m_activatedAt = 0;
    QHash<EffectWindow *, Again> m_again; // shown as opaque, by what is remembered: to be looked at once more
    QHash<EffectWindow *, Held> m_held; // programs' windows held back until they have something to show
    QSettings m_places;
    bool m_bouncing = false; // KWin's own start feedback was on when this effect came
};

KWIN_EFFECT_FACTORY(LaunchEffect, "metadata.json")

}

#include "launch.moc"
