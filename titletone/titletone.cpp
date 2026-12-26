// SPDX-License-Identifier: GPL-2.0-or-later
#include "titletone.h"

#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <opengl/glframebuffer.h>
#include <opengl/gltexture.h>
#include <scene/windowitem.h>

#include <KDecoration3/Decoration>
#include <KService>
#include <KShell>

#include <window.h>

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <KConfig>
#include <KConfigGroup>
#include <QCryptographicHash>
#include <QSettings>
#include <QImage>
#include <QStandardPaths>
#include <QVariant>

#include <epoxy/gl.h>

#include <algorithm>
#include <cmath>

namespace KWin
{

namespace
{
const int Rows = 3; // how deep the strip is, in logical pixels: the first rows of the content, as they are
const int Spread = 20; // a pixel takes the middle value of the 2 * Spread + 1 around it across the width
const qint64 Pause = 600; // ms between two readings of one window
const qint64 Settle = 350; // ms a new window is left alone before its first reading
const qint64 Confirm = 220; // ms after which a new reading is read again, to see that it stays
// A window in its first seconds is read at a quicker pace: it is then that it shows its real top (Elisa comes up as
// plain glass and lays its coloured header a tenth of a second later), and at the usual pace, a pause of 600 ms and
// then the confirmation, its title bar kept the theme's colour for most of a second after the header was there
// (filmed 2026-12-15: header at 1.17 s, bar from 1.9 s). A film that starts at once is still told apart: it does not
// confirm, whatever the pace.
const qint64 Young = 4000; // ms a window counts as just opened
const qint64 YoungPause = 90;
const qint64 YoungConfirm = 110;
const bool ChattyByEnvironment = qEnvironmentVariableIsSet("NG_TITLETONE_DEBUG");
// (the file can be made and removed while KWin runs, whose environment cannot be changed then. It is
// $XDG_RUNTIME_DIR/ng-titletone/debug: in the user's own runtime folder, as NG Launch's aids are and for the same
// reason, not in /tmp where anyone can make it. No such folder known: an empty name, which no file has)
QString chattyFile()
{
    static const QString folder = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    return folder.isEmpty() ? QString() : folder + QStringLiteral("/ng-titletone/debug");
}
#define Chatty (ChattyByEnvironment || QFileInfo::exists(chattyFile()))
const int Restless = 3; // after so many readings in a row that did not stay, the top of the window is taken as moving
const int Still = 10; // and after so many in a row that agree (some six seconds), as still again: a film that waits a moment at the end of its loop is not still

}

TitleToneEffect::TitleToneEffect()
{
    m_clock.start();
    if (Chatty) {
        qWarning() << "ng_titletone: loaded";
    }
    m_later.setSingleShot(true);
    connect(&m_later, &QTimer::timeout, this, [this] {
        // the windows whose time has come are read at the next frame, asked for here; the timer is set for the next
        const qint64 now = m_clock.elapsed();
        qint64 next = -1;
        for (auto it = m_windows.begin(); it != m_windows.end(); ++it) {
            if (!it->wanted) {
                continue;
            }
            if (now >= it->notBefore) {
                // (a frame, with nothing in it to paint: the reading draws the window by itself. The whole window was
                // painted again for it, its glass blurred again, every 600 ms for as long as anything moved in it)
                if (it.key()->windowItem()) {
                    it.key()->windowItem()->windowContainer()->scheduleFrame();
                }
            } else if (next < 0 || it->notBefore < next) {
                next = it->notBefore;
            }
        }
        if (next >= 0) {
            m_later.start(next - now + 5);
        }
    });
    connect(effects, &EffectsHandler::windowAdded, this, &TitleToneEffect::watch);
    connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *window) {
        m_windows.remove(window);
    });
    const auto windows = effects->stackingOrder();
    for (EffectWindow *window : windows) {
        watch(window);
    }
}

TitleToneEffect::~TitleToneEffect()
{
    // (the decorations outlive the effect: without this each window kept the last row it was given)
    for (auto it = m_windows.begin(); it != m_windows.end(); ++it) {
        EffectWindow *window = it.key();
        if (it->told && !it->tone.isNull() && !window->isDeleted() && window->decoration()) {
            window->decoration()->setProperty("ngTopTone", QImage());
        }
    }
}

bool TitleToneEffect::supported()
{
    return effects->isOpenGLCompositing();
}

void TitleToneEffect::watch(EffectWindow *window)
{
    if (m_windows.contains(window)) {
        return;
    }
    // a window that has just opened shows nothing of its own yet (a black or a white sheet, a splash): it is not read
    // in its first moments, and what is read is taken only when a second reading agrees (see read())
    Watched fresh;
    fresh.notBefore = m_clock.elapsed() + Settle;
    fresh.born = m_clock.elapsed();
    m_windows.insert(window, fresh);
    connect(window, &EffectWindow::windowDamaged, this, &TitleToneEffect::want);
    // (let go after a move or a resize: read now, see paintScreen)
    connect(window, &EffectWindow::windowFinishUserMovedResized, this, &TitleToneEffect::want);
    connect(window, &EffectWindow::windowFrameGeometryChanged, this, [this](EffectWindow *changed) {
        want(changed);
    });
    connect(window, &EffectWindow::windowDecorationChanged, this, [this](EffectWindow *changed) {
        auto found = m_windows.find(changed);
        if (found != m_windows.end()) {
            // A new decoration knows nothing yet: it is told at once what the old one had been told, the top of the
            // window being what it was. (What had been told was forgotten here instead, for the next reading to tell
            // it anew. But a window taken as moving is told nothing while its readings agree, until ten of them
            // have, some six seconds: for that long the new decoration had no tone, where the old one had the dark
            // bar; review of 2026-12-15.) The readings go on as they were.
            if (found->told && !changed->isDeleted() && changed->decoration()) {
                changed->decoration()->setProperty("ngTopTone", found->tone);
            } else {
                found->told = false; // (no decoration now, or nothing told yet)
                found->tone = QImage();
            }
            want(changed);
        }
    });
    // what its program's title bar was the last time, at once (see keep()): the readings correct it if need be
    auto watched = m_windows.find(window);
    const QImage before = kept(window);
    if (!before.isNull() && watched != m_windows.end()) {
        watched->told = true;
        watched->tone = before;
        watched->fromKept = true;
        if (!window->isDeleted() && window->decoration()) {
            window->decoration()->setProperty("ngTopTone", before);
        }
    }
    want(window);
}

void TitleToneEffect::want(EffectWindow *window)
{
    auto found = m_windows.find(window);
    if (found == m_windows.end()) {
        return;
    }
    // (nobody to tell: panels, popups, the desktop, programs with a title bar of their own. With a decoration it is asked
    // again)
    if (window->isDeleted() || !window->hasDecoration()) {
        found->wanted = false;
        return;
    }
    found->wanted = true;
    const qint64 wait = found->notBefore - m_clock.elapsed();
    if (wait > 0 && (!m_later.isActive() || m_later.remainingTime() > wait)) {
        m_later.start(wait + 5);
    }
}

bool TitleToneEffect::isActive() const
{
    const qint64 now = m_clock.elapsed();
    for (auto it = m_windows.constBegin(); it != m_windows.constEnd(); ++it) {
        if (!it.key()->isDeleted() && (it.key()->isUserMove() || it.key()->isUserResize())) {
            continue; // (not read while it is in the user's hand: see paintScreen)
        }
        if ((it->wanted && now >= it->notBefore) || settled(it.key(), *it)) {
            return true;
        }
    }
    return false;
}

bool TitleToneEffect::paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion, LogicalOutput *screen)
{
    if (!effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen)) {
        return false;
    }
    const qint64 now = m_clock.elapsed();
    for (auto it = m_windows.begin(); it != m_windows.end(); ++it) {
        const bool isSettled = settled(it.key(), *it);
        // A window in the user's hand, being moved or resized, is not read: its top is what it was, and the reading
        // draws the window once more, off screen, through the other effects, the blur among them, which then has the
        // wrong picture behind the window for the frame on the screen: the window flickered between see-through and
        // opaque while it was dragged, at every reading (Kontact, 2026-12-15; a window just opened is read every
        // 90 ms). It is read when it is let go.
        if (!it.key()->isDeleted() && (it.key()->isUserMove() || it.key()->isUserResize())) {
            if (it->wanted || isSettled) {
                it->wanted = true;
                it->notBefore = qMax(it->notBefore, now + 150);
            }
            continue;
        }
        if ((it->wanted && now >= it->notBefore) || isSettled) {
            it->wanted = false;
            it->notBefore = now + (now - it->born < Young ? YoungPause : Pause);
            it->trustNow = isSettled;
            read(it.key(), *it);
            if (isSettled) {
                // (once, whatever the reading came to: a window that cannot be read is not asked again at every frame)
                it->trusted = true;
                it->trustNow = false;
            }
            if (it->wanted) {
                want(it.key()); // (a reading to be confirmed: the timer brings the window back)
            }
        }
    }
    return true;
}

// NG Launch marks a window whose look has settled while it held it back (the property ngContentSettled): to be read
// now, once, whatever its waits say
bool TitleToneEffect::settled(const EffectWindow *window, const Watched &state) const
{
    return !state.trusted && window->property("ngContentSettled").toBool();
}

namespace
{
// a row at another width
QImage fitted(const QImage &tone, int width)
{
    return tone.isNull() || tone.width() == width ? tone : tone.scaled(width, tone.height(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}

// two readings that say the same: both nothing, or the same width and nearly the same colours
bool agree(const QImage &a, const QImage &b)
{
    if (a.isNull() || b.isNull()) {
        return a.isNull() && b.isNull();
    }
    if (a.width() != b.width()) {
        return false; // (also a plain bar against a real row: the row has to be confirmed by a second one)
    }
    const QRgb *one = reinterpret_cast<const QRgb *>(a.constScanLine(0));
    const QRgb *other = reinterpret_cast<const QRgb *>(b.constScanLine(0));
    qint64 apart = 0;
    int count = 0;
    for (int x = 0; x < a.width(); x += 3, ++count) {
        apart += qAbs(qRed(one[x]) - qRed(other[x])) + qAbs(qGreen(one[x]) - qGreen(other[x])) + qAbs(qBlue(one[x]) - qBlue(other[x]));
    }
    return count > 0 && apart <= qint64(count) * 9;
}

// the same to the eye, column by column: two levels, the grain of a dither
bool same(const QImage &a, const QImage &b)
{
    if (a.isNull() || b.isNull() || a.width() != b.width()) {
        return a.isNull() && b.isNull();
    }
    const QRgb *one = reinterpret_cast<const QRgb *>(a.constScanLine(0));
    const QRgb *other = reinterpret_cast<const QRgb *>(b.constScanLine(0));
    for (int x = 0; x < a.width(); x += 3) {
        if (qAbs(qRed(one[x]) - qRed(other[x])) > 2 || qAbs(qGreen(one[x]) - qGreen(other[x])) > 2 || qAbs(qBlue(one[x]) - qBlue(other[x])) > 2) {
            return false;
        }
    }
    return true;
}
}

void TitleToneEffect::read(EffectWindow *window, Watched &state)
{
    if (window->isDeleted() || !window->hasDecoration() || !window->decoration() || window->isMinimized()) {
        if (Chatty) {
            qWarning().noquote() << "ng_titletone: skipped" << window->windowClass() << "decorated" << window->hasDecoration();
        }
        return;
    }
    const RectF client = window->clientGeometry();
    if (client.width() < 48 || client.height() < Rows + 8) {
        return;
    }
    // the first rows of the content, right under the title bar
    const RectF strip(client.x(), client.y(), client.width(), Rows);
    const QSize size(std::ceil(strip.width()), Rows);
    std::unique_ptr<GLTexture> texture = GLTexture::allocate(GL_RGBA8, size);
    if (!texture) {
        return;
    }
    GLFramebuffer target(texture.get());
    if (!target.valid()) {
        return;
    }
    RenderTarget stripTarget(&target);
    RenderViewport stripViewport(strip, 1.0, stripTarget, QPoint());
    GLFramebuffer::pushFramebuffer(&target);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    WindowPaintData data;
    // (Drawn as a transformed window, the blur leaves it alone, unless another effect asked for it always: then it kept
    // this strip for the background of the window, and the window flickered. Not asked for while it is read.)
    const QVariant blurred = window->data(WindowForceBlurRole);
    if (blurred.toBool()) {
        window->setData(WindowForceBlurRole, QVariant());
    }
    const bool drawn = effects->drawWindow(stripTarget, stripViewport, window, PAINT_WINDOW_TRANSFORMED | PAINT_WINDOW_TRANSLUCENT, Region::infinite(), data);
    if (blurred.toBool()) {
        window->setData(WindowForceBlurRole, blurred);
    }
    GLFramebuffer::popFramebuffer();
    if (!drawn) {
        return;
    }
    const QImage image = texture->toImage().convertToFormat(QImage::Format_RGBA8888);
    if (image.isNull() || image.width() < 2 * Spread + 1 || image.height() < Rows) {
        return;
    }

    // One row of colours as wide as the window, for the decoration to draw down its title bar: the bar then meets the
    // content pixel for pixel. Each pixel is the middle value of its column (a border of one row does not count) and
    // then of a wide stretch of its neighbours across the width: a smooth picture and an edge come through as they
    // are, while letters and icons in the strip, narrower than half the stretch, leave no stripes in the bar. A strip
    // that lets the desktop through is not a colour to continue.
    const int width = image.width();
    QList<uchar> column(width * 3);
    qint64 alphaSum = 0;
    bool holes = false;
    for (int x = 0; x < width && !holes; ++x) {
        int channel[3][Rows];
        for (int y = 0; y < Rows; ++y) {
            const uchar *pixel = image.constScanLine(y) + x * 4;
            const int alpha = pixel[3];
            alphaSum += alpha;
            if (alpha == 0) {
                holes = true;
                break;
            }
            for (int c = 0; c < 3; ++c) {
                channel[c][y] = pixel[c]; // (Format_RGBA8888 holds the colours as they are, not multiplied by alpha)
            }
        }
        if (holes) {
            break;
        }
        for (int c = 0; c < 3; ++c) {
            std::sort(channel[c], channel[c] + Rows);
            column[x * 3 + c] = uchar(channel[c][Rows / 2]);
        }
    }
    const double alpha = double(alphaSum) / (255.0 * Rows * width);
    QImage tone;
    if (!holes && alpha >= 0.97) {
        // (the outermost pixels belong to the window's edge, an outline or a rounded corner: the colour beside them)
        for (int c = 0; c < 3; ++c) {
            column[c] = column[3 + c] = column.at(2 * 3 + c);
            column[(width - 1) * 3 + c] = column[(width - 2) * 3 + c] = column.at((width - 3) * 3 + c);
        }
        tone = QImage(width, 1, QImage::Format_RGB32);
        if (tone.isNull()) {
            return; // (no memory for it: its row cannot be written; the decoration keeps what it was told)
        }
        QRgb *out = reinterpret_cast<QRgb *>(tone.scanLine(0));
        int around[2 * Spread + 1];
        for (int x = 0; x < width; ++x) {
            int value[3];
            for (int c = 0; c < 3; ++c) {
                for (int i = -Spread; i <= Spread; ++i) {
                    around[i + Spread] = column.at(qBound(0, x + i, width - 1) * 3 + c);
                }
                std::nth_element(around, around + Spread, around + 2 * Spread + 1);
                value[c] = around[Spread];
            }
            out[x] = qRgb(value[0], value[1], value[2]);
        }
        // Where the strip is busy (several sharp changes close together: writing, a row of icons) even the middle
        // value is not the background. Such a stretch is bridged from the calm pixel before it to the calm pixel
        // after it. One sharp change alone is an edge of the picture and stays.
        QList<bool> busy(width, false);
        QList<int> jumps(width + 1, 0); // how many sharp changes up to each column
        for (int x = 1; x < width; ++x) {
            int change = 0;
            for (int c = 0; c < 3; ++c) {
                change = qMax(change, qAbs(int(column.at(x * 3 + c)) - int(column.at((x - 1) * 3 + c))));
            }
            jumps[x + 1] = jumps.at(x) + (change > 12 ? 1 : 0);
        }
        for (int x = 0; x < width; ++x) {
            busy[x] = jumps.at(qMin(width, x + Spread + 1)) - jumps.at(qMax(0, x - Spread)) >= 4;
        }
        for (int x = 0; x < width;) {
            if (!busy.at(x)) {
                ++x;
                continue;
            }
            int end = x;
            while (end < width && busy.at(end)) {
                ++end;
            }
            const bool before = x > 0, after = end < width;
            if (before || after) {
                const QColor from(out[before ? x - 1 : end]), to(out[after ? end : x - 1]);
                for (int i = x; i < end; ++i) {
                    const double t = double(i - x + 1) / (end - x + 1);
                    out[i] = qRgb(qRound(from.red() + (to.red() - from.red()) * t), qRound(from.green() + (to.green() - from.green()) * t),
                                  qRound(from.blue() + (to.blue() - from.blue()) * t));
                }
            }
            x = end;
        }
    }
    if (Chatty) {
        qWarning().noquote() << "ng_titletone:" << window->windowClass() << QStringLiteral("alpha %1").arg(alpha, 0, 'f', 2)
                             << (tone.isNull() ? QStringLiteral("no tone") : QStringLiteral("%1 px, left %2, middle %3, right %4")
                                                                                .arg(width)
                                                                                .arg(QColor(tone.pixel(0, 0)).name(), QColor(tone.pixel(width / 2, 0)).name(), QColor(tone.pixel(width - 1, 0)).name()));
    }
    // A window that NG Launch has been holding back until its look settled is about to be shown: this reading is
    // of that settled look, and is taken at once. Waiting for the first moments to pass and for a second reading to
    // agree, as below, the window came up under a title bar still in the theme's colour, the pre-screen's, and took
    // its own some hundreds of milliseconds later (Elisa, 2026-12-15).
    // A window that was told the tone kept from its program's last start: in its first seconds a reading that says
    // otherwise is not believed. It is then that a window shows what it is not yet (Elisa: plain glass before its
    // header), and each such reading took the title bar back to the theme's colour and up again, 2026-12-15. A reading
    // that agrees with what was kept settles it; after those seconds the readings decide, as for any window.
    if (state.fromKept) {
        // (a window made larger since it came, maximized for one, has the same row at another width)
        if (agree(tone, tone.isNull() ? state.tone : fitted(state.tone, tone.width()))) {
            state.fromKept = false;
            judge(window, true);
        } else if (m_clock.elapsed() - state.born < Young) {
            state.unsure = QImage();
            state.confirming = false;
            state.wanted = true;
            state.notBefore = m_clock.elapsed() + 2 * YoungPause;
            return;
        } else {
            state.fromKept = false;
            judge(window, false);
        }
    }
    if (state.trustNow) {
        state.unsure = QImage();
        state.confirming = false;
        state.misses = 0;
        state.calm = 0;
        tell(window, state, tone);
        return;
    }
    // A new reading is taken only when the next one, a moment later, agrees with it: a window is often on its way to
    // something else (the empty sheet before its first picture, a page that is loading, a fade), and a bar that
    // followed each step flashed
    if (state.told && agree(tone, state.tone)) {
        // Nearly what the bar has. The little that is left is taken too, once it stays: a header that fades in was
        // read a moment before its end, the last steps were "the same", and the bar stopped six levels short of the
        // window under it, a line to the eye in the dark part of Elisa's header (2026-12-16)
        state.misses = 0;
        if (same(tone, state.tone)) {
            state.unsure = QImage();
            state.confirming = false;
            return;
        }
        if (state.confirming && same(tone, state.unsure)) {
            state.unsure = QImage();
            state.confirming = false;
            tell(window, state, tone);
            return;
        }
        state.notBefore = m_clock.elapsed() + (state.confirming ? Pause : Confirm);
        state.confirming = true;
        state.unsure = tone;
        state.wanted = true;
        return;
    }
    if (state.confirming && agree(tone, state.unsure)) {
        // (a window taken as moving needs more than one pair that agrees to be taken as still again: two frames of
        // a slow scene are alike, and the bar went back and forth)
        if (state.misses >= Restless && ++state.calm < Still) {
            state.unsure = tone;
            state.wanted = true;
            state.notBefore = m_clock.elapsed() + Pause;
            return;
        }
        state.confirming = false;
        state.unsure = QImage();
        state.misses = 0;
        state.calm = 0;
        tell(window, state, tone);
        return;
    }
    state.calm = 0;
    // The top of the window does not stay (a film, an animation right under the title bar): a bar that took a frame
    // now and then would be a stale stripe of the picture. It becomes a plain dark bar, as players have around a
    // film, until two readings agree again (the film paused or ended). Then the readings also come at the slow pace.
    const bool again = state.confirming; // this reading was itself the confirming one, and it did not agree
    if (again) {
        ++state.misses;
    }
    const bool moving = state.misses >= Restless;
    if (moving) {
        QImage dark(2, 1, QImage::Format_RGB32);
        dark.fill(QColor(14, 15, 18));
        tell(window, state, dark);
    }
    state.confirming = true;
    state.unsure = tone;
    state.wanted = true;
    // (one short wait for the reading that confirms; a reading that failed to confirm waits the usual pause, or a
    // window that changes at every frame would be read at the short pace for as long as it does)
    const bool young = m_clock.elapsed() - state.born < Young;
    state.notBefore = m_clock.elapsed() + (moving ? Pause : again ? (young ? YoungPause : Pause) : young ? YoungConfirm : Confirm);
}

void TitleToneEffect::tell(EffectWindow *window, Watched &state, const QImage &tone)
{
    if (state.told && state.tone == tone) {
        return;
    }
    state.told = true;
    state.tone = tone;
    window->decoration()->setProperty("ngTopTone", tone);
    keep(window, tone);
}

// ---- what each program's title bar was, kept from one start to the next
//
// A window's top can only be read once the window has drawn it, and then confirmed: its title bar is the theme's for
// the first tenths of a second, whatever is done about the pace. So the last tone told for a program is kept (a
// picture of one row under ~/.cache/ng-titletone/, by the name of the program's desktop file) and told to its next
// window the moment it comes; the readings then go on as ever and correct it if the program has changed its look.
// What is kept is thrown away after thirty days, and when the program's own files are newer than it (an update of the
// program: its executable or its desktop file changed), asked for 2026-12-15.
// All of it is thrown away when the look changes (colours, accent, style, Breeze NG's settings): a program's row under
// the dark theme is wrong under the light one. And nothing is kept for a program whose top is another at every start
// (Elisa's header takes the colours of the cover), where the old row stood for seconds over the new header: those in
// the list TitleToneFresh, and those whose kept row was found wrong twice in a row. Asked for 2026-12-22.

namespace
{
QString toneFolder()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + QStringLiteral("/ng-titletone");
}

// the program a window belongs to, as a file name: its desktop file's name, with nothing in it that a path could use
QString programOf(const EffectWindow *window)
{
    const Window *of = window ? window->window() : nullptr;
    QString name = of ? of->desktopFileName() : QString();
    if (name.isEmpty() || name.contains(QLatin1Char('/')) || name.startsWith(QLatin1Char('.'))) {
        return QString();
    }
    return name;
}

// The row of a program is that of its main window: a dialog's top is often another one, and was kept in its place.
bool speaksForProgram(EffectWindow *window)
{
    return window && window->isNormalWindow() && !window->isModal() && !window->transientFor();
}

const int Unsteady = 2; // so many starts in a row with the wrong row kept, and the program is taken as changing each time

// the programs always read anew: breezengrc, [Common] TitleToneFresh, by the names of their desktop files
bool readAnew(const QString &program)
{
    const KConfig look(QStringLiteral("breezengrc"), KConfig::SimpleConfig);
    const QStringList names = look.group(QStringLiteral("Common")).readEntry("TitleToneFresh", QStringList{QStringLiteral("org.kde.elisa")});
    return names.contains(program, Qt::CaseInsensitive);
}

// what the colours of the programs depend on, as one short text: another look, another text
QString presentLook()
{
    QCryptographicHash hash(QCryptographicHash::Sha1);
    const auto add = [&hash](const QString &text) {
        hash.addData(text.toUtf8());
        hash.addData(QByteArrayView("\n"));
    };
    const auto addAll = [&add](const KConfigGroup &group, const QString &except = QString()) {
        const QMap<QString, QString> entries = group.entryMap();
        for (auto it = entries.constBegin(); it != entries.constEnd(); ++it) {
            if (it.key() != except) {
                add(group.name() + QLatin1Char('/') + it.key() + QLatin1Char('=') + it.value());
            }
        }
    };
    const KConfig globals(QStringLiteral("kdeglobals"), KConfig::CascadeConfig);
    const KConfigGroup general = globals.group(QStringLiteral("General"));
    add(general.readEntry("ColorScheme", QString()));
    add(general.readEntry("AccentColor", QString()));
    const KConfigGroup kde = globals.group(QStringLiteral("KDE"));
    add(kde.readEntry("widgetStyle", QString()));
    add(kde.readEntry("LookAndFeelPackage", QString()));
    for (const char *name : {"Colors:Window", "Colors:View", "Colors:Header"}) {
        addAll(globals.group(QString::fromLatin1(name)));
    }
    const KConfig ng(QStringLiteral("breezengrc"), KConfig::SimpleConfig);
    addAll(ng.group(QStringLiteral("Common")), QStringLiteral("TitleToneFresh"));
    return QString::fromLatin1(hash.result().toHex());
}

// when the program's own files last changed: its executable, or its desktop file (seconds; 0 when neither is found)
qint64 programChanged(const QString &program)
{
    KService::Ptr service = KService::serviceByDesktopName(program);
    if (!service) {
        service = KService::serviceByDesktopName(program.toLower());
    }
    if (!service) {
        return 0;
    }
    qint64 latest = QFileInfo(service->entryPath()).lastModified().toSecsSinceEpoch();
    const QStringList words = KShell::splitArgs(service->exec());
    if (!words.isEmpty()) {
        const QString binary = words.constFirst().startsWith(QLatin1Char('/')) ? words.constFirst() : QStandardPaths::findExecutable(words.constFirst());
        if (!binary.isEmpty()) {
            latest = qMax(latest, QFileInfo(binary).lastModified().toSecsSinceEpoch());
        }
    }
    return qMax<qint64>(0, latest);
}
}

// With another look than the one the rows were read under, none of them is good any more. Asked when a row is to be
// used or written, not at the moment of the change: nothing is needed before that.
void TitleToneEffect::followLook(QSettings &index)
{
    const QString look = presentLook();
    if (index.value(QStringLiteral("look")).toString() == look) {
        return;
    }
    if (Chatty) {
        qWarning() << "ng_titletone: another look, nothing kept is used";
    }
    // (which programs change at every start does not depend on the look: that much stays known, as long as it would have)
    QHash<QString, QVariant> unsteady;
    const QStringList programs = index.childGroups();
    for (const QString &program : programs) {
        if (index.value(program + QStringLiteral("/wrong"), 0).toInt() >= Unsteady) {
            unsteady.insert(program, index.value(program + QStringLiteral("/kept")));
        }
    }
    index.clear();
    index.setValue(QStringLiteral("look"), look);
    for (auto it = unsteady.constBegin(); it != unsteady.constEnd(); ++it) {
        index.setValue(it.key() + QStringLiteral("/kept"), it.value());
        index.setValue(it.key() + QStringLiteral("/wrong"), Unsteady);
    }
    m_kept.clear();
    QDir folder(toneFolder());
    const QStringList rows = folder.entryList({QStringLiteral("*.png")}, QDir::Files);
    for (const QString &row : rows) {
        folder.remove(row);
    }
    for (Watched &state : m_windows) {
        state.fromKept = false; // (what they were told was of the look before: the readings decide)
    }
}

// whether the row kept from the program's last start was right for this one
void TitleToneEffect::judge(EffectWindow *window, bool right)
{
    const QString program = programOf(window);
    if (program.isEmpty()) {
        return;
    }
    QSettings index(toneFolder() + QStringLiteral("/index.conf"), QSettings::IniFormat);
    const QString key = program + QStringLiteral("/wrong");
    const int before = index.value(key, 0).toInt();
    const int wrong = right ? 0 : before + 1;
    if (wrong != before) {
        index.setValue(key, wrong);
    }
    if (Chatty) {
        qWarning().noquote() << "ng_titletone:" << program << (right ? QStringLiteral("the row kept was right") : QStringLiteral("the row kept was wrong, %1 in a row").arg(wrong));
    }
    if (wrong >= Unsteady) {
        // (for as long as the entry lasts: thirty days, or until the program or the look changes)
        QFile::remove(toneFolder() + QLatin1Char('/') + program + QStringLiteral(".png"));
        m_kept.remove(program);
    }
}

void TitleToneEffect::keep(EffectWindow *window, const QImage &tone)
{
    if (!speaksForProgram(window)) {
        return;
    }
    // (not the plain dark bar of a window that is showing a film: that is a state of the moment, not the program's look)
    if (!tone.isNull() && tone.width() < 8) {
        return;
    }
    const QString program = programOf(window);
    if (program.isEmpty()) {
        return;
    }
    const QString folder = toneFolder();
    if (!QDir().mkpath(folder)) {
        return;
    }
    QSettings index(folder + QStringLiteral("/index.conf"), QSettings::IniFormat);
    followLook(index);
    if ((m_kept.contains(program) && m_kept.value(program) == tone) || readAnew(program) || index.value(program + QStringLiteral("/wrong"), 0).toInt() >= Unsteady) {
        return;
    }
    m_kept.insert(program, tone);
    const QString file = folder + QLatin1Char('/') + program + QStringLiteral(".png");
    if (tone.isNull()) {
        QFile::remove(file); // (a see-through window: the theme's own bar, which is what "nothing kept" gives too)
        index.setValue(program + QStringLiteral("/none"), true);
    } else if (tone.save(file, "PNG")) {
        index.setValue(program + QStringLiteral("/none"), false);
    } else {
        return;
    }
    index.setValue(program + QStringLiteral("/kept"), QDateTime::currentSecsSinceEpoch());
}

// the tone kept for the window's program, as wide as the window is now; null when there is none to use
QImage TitleToneEffect::kept(EffectWindow *window)
{
    const QString program = programOf(window);
    if (program.isEmpty() || !speaksForProgram(window)) {
        return QImage();
    }
    const QString folder = toneFolder();
    QSettings index(folder + QStringLiteral("/index.conf"), QSettings::IniFormat);
    followLook(index);
    const qint64 when = index.value(program + QStringLiteral("/kept"), 0).toLongLong();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (when <= 0) {
        return QImage();
    }
    const bool fresh = readAnew(program);
    if (fresh || now - when > 30 * 24 * 3600 || programChanged(program) > when) {
        index.remove(program); // (with what was learnt about it: it starts anew)
        QFile::remove(folder + QLatin1Char('/') + program + QStringLiteral(".png"));
        m_kept.remove(program);
        return QImage();
    }
    if (index.value(program + QStringLiteral("/none")).toBool() || index.value(program + QStringLiteral("/wrong"), 0).toInt() >= Unsteady) {
        return QImage();
    }
    QImage tone(folder + QLatin1Char('/') + program + QStringLiteral(".png"));
    const int width = qRound(window->clientGeometry().width());
    if (tone.isNull() || tone.height() < 1 || width < 8) {
        return QImage();
    }
    tone = tone.convertToFormat(QImage::Format_RGB32);
    tone = fitted(tone, width);
    m_kept.insert(program, tone);
    return tone;
}

KWIN_EFFECT_FACTORY_SUPPORTED(TitleToneEffect, "metadata.json", return TitleToneEffect::supported();)

}

#include "titletone.moc"
