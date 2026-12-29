// SPDX-License-Identifier: GPL-2.0-or-later
#include "titletone.h"

#include <compositor.h>
#include <core/rendertarget.h>
#include <core/renderviewport.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <opengl/eglcontext.h>
#include <opengl/glframebuffer.h>
#include <opengl/gltexture.h>
#include <scene/itemrenderer.h>
#include <scene/surfaceitem.h>
#include <scene/windowitem.h>
#include <scene/workspacescene.h>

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
#include <cstring>

namespace KWin
{

namespace
{
const int Rows = 3; // how deep the strip is, in logical pixels: the first rows of the content, as they are
const int Spread = 20; // a pixel takes the middle value of the 2 * Spread + 1 around it across the width
const qint64 Pause = 300; // ms between two readings of one window (600 until 2026-12-28, when each still held KWin up)
const qint64 FreshPause = 50; // the same for the programs whose top is another picture each time (TitleToneFresh): a fade is to be seen from its first steps
const qint64 DarkPause = 600; // and of one whose top is taken as moving
const qint64 Settle = 350; // ms a new window is left alone before its first reading
const qint64 Confirm = 220; // ms after which a new reading is read again, to see that it stays
// A window in its first seconds is read at a quicker pace: it is then that it shows its real top (Elisa comes up as
// plain glass and lays its coloured header a tenth of a second later), and at the usual pace, a pause and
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
// When the top of a window is taken as moving (a film), and never in a window's first seconds (Young): when it has been
// changing without a rest for Moving (a slow scene, of which the bar can follow each reading, too), or when it would give
// the bar its third new colour within Lately.
// Three readings in a row that differed were enough, a third of a second in a window just opened: Elisa, whose header
// fades from one cover to the next, had the dark bar of a film over its grey header for seven seconds (2026-12-27).
// The change without a rest alone was not: a film has cuts and still moments, the bar took the colours of each and stood
// wrong over the next shot, all the film long (2026-12-28). A header changes once in a while, and is followed.
const qint64 Moving = 3000; // ms
const qint64 MovingAgain = 1000; // ms, for a top that has given the bar two new colours lately
const qint64 Lately = 10000; // ms
const qint64 Still = 6000; // ms without a change after which it is taken as still again: a film that waits a moment at the end of its loop is not still
const qint64 InHand = 30; // ms between two readings while a window whose bar has no row is resized; one that has is read at each frame
const qint64 Following = 400; // ms after the last change for which a top that is being followed is still read at each frame
const qint64 Retry = 1000; // ms after which a reading that failed is made again, and how many times in a row
const int Retries = 5;
const qint64 AfterHand = 1200; // ms after a change of size in which the readings come at the quick pace

QString programOf(const EffectWindow *window); // (with what is kept of each program, below)
bool readAnew(const QString &program);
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
    m_ready.setInterval(3);
    connect(&m_ready, &QTimer::timeout, this, &TitleToneEffect::collect);
    connect(effects, &EffectsHandler::windowAdded, this, &TitleToneEffect::watch);
    connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *window) {
        auto found = m_windows.find(window);
        if (found != m_windows.end()) {
            drop(*found);
            m_windows.erase(found);
        }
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
        drop(*it);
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
    // in its first moments, and what is read is taken only when a second reading agrees (see judge())
    Watched fresh;
    fresh.notBefore = m_clock.elapsed() + Settle;
    fresh.born = m_clock.elapsed();
    m_windows.insert(window, fresh);
    connect(window, &EffectWindow::windowDamaged, this, &TitleToneEffect::want);
    // (let go after a move or a resize: read now, see paintScreen)
    connect(window, &EffectWindow::windowFinishUserMovedResized, this, &TitleToneEffect::soon);
    connect(window, &EffectWindow::windowFrameGeometryChanged, this, [this](EffectWindow *changed, const RectF &before) {
        // (another size, in the user's hand or not (maximised, laid on a tile): another row, read at once)
        if (before.size() != changed->frameGeometry().size()) {
            soon(changed);
        } else {
            want(changed);
        }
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
                changed->decoration()->setProperty("ngTopToneAtOnce", false);
                changed->decoration()->setProperty("ngTopTone", found->tone);
            } else {
                found->told = false; // (no decoration now, or nothing told yet)
                found->tone = QImage();
            }
            want(changed);
        }
    });
    // (not read while it is minimised, and it may come back without drawing anything: a film paused meanwhile had the dark
    // bar until something moved in it)
    connect(window, &EffectWindow::minimizedChanged, this, &TitleToneEffect::want);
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

// Read in the frame that shows it, and the bar with it (see prePaintScreen): a window being resized whose bar has a row, and one whose top is
// on its way to another picture, of the programs known for it (see judge())
bool TitleToneEffect::live(const EffectWindow *window, const Watched &state) const
{
    return !window->isDeleted() && !state.dark && !window->isUserMove() && ((window->isUserResize() && !state.tone.isNull()) || state.followUntil > m_clock.elapsed());
}

// The bar one to three frames behind the top of the window was seen while Elisa was resized (2026-12-28): read after
// the frame had been painted, told when the graphics card was done, painted with the frame after that. Read here, before
// anything of the frame is painted, the graphics card has only these three rows to draw and is waited for (some tenths of a
// millisecond), and what the decoration is told now is painted in this very frame.
void TitleToneEffect::prePaintScreen(ScreenPrePaintData &data)
{
    const qint64 now = m_clock.elapsed();
    for (auto it = m_windows.begin(); it != m_windows.end(); ++it) {
        if (!it->wanted || now < it->notBefore || !it->told || !live(it.key(), *it)) {
            continue;
        }
        it->strip.reset(); // (one on its way is of an older picture; the context is current here)
        it->wanted = false;
        it->readAt = now;
        it->notBefore = now;
        read(it.key(), *it, AtOnce);
        if (it->wanted) {
            want(it.key());
        }
    }
    effects->prePaintScreen(data);
}

// the window has another size: the next reading comes at once, and those of the next second at the quick pace
void TitleToneEffect::soon(EffectWindow *window)
{
    auto found = m_windows.find(window);
    if (found == m_windows.end()) {
        return;
    }
    const qint64 now = m_clock.elapsed();
    found->resizedAt = now;
    // (not a window in its first moments, nor one taken as moving, whose readings keep their slow pace)
    if (!found->dark && now - found->born >= Settle) {
        found->notBefore = qMin(found->notBefore, live(window, *found) ? now : qMax(now, found->readAt + InHand));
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
        if (inHand(it.key(), *it)) {
            continue; // (not read: see paintScreen)
        }
        if ((it->wanted && now >= it->notBefore) || settled(it.key(), *it)) {
            return true;
        }
    }
    return false;
}

// a window in the user's hand that is not to be read until it is let go
bool TitleToneEffect::inHand(const EffectWindow *window, const Watched &state) const
{
    return !window->isDeleted() && (window->isUserMove() || (window->isUserResize() && state.dark));
}

bool TitleToneEffect::paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion, LogicalOutput *screen)
{
    if (!effects->paintScreen(renderTarget, viewport, mask, deviceRegion, screen)) {
        return false;
    }
    const qint64 now = m_clock.elapsed();
    for (auto it = m_windows.begin(); it != m_windows.end(); ++it) {
        const bool isSettled = settled(it.key(), *it);
        // A window being moved is not read: its top is what it was. One being resized is: its program draws a new top
        // for each size, and the bar kept the old one, stretched, until some hundreds of milliseconds after it was let
        // go (2026-12-27). It was not read then because the reading drew the window once more through the other
        // effects, the blur among them, which then had the wrong picture behind the window for the frame on the screen:
        // the window flickered between see-through and opaque (Kontact, 2026-12-15). Now what the program drew is read
        // by itself, without them (see draw()), and without waiting for the graphics card (see judge()).
        if (inHand(it.key(), *it)) {
            if (it->wanted || isSettled) {
                it->wanted = true;
                it->notBefore = qMax(it->notBefore, now + 150);
            }
            continue;
        }
        if (!isSettled && it->told && live(it.key(), *it)) {
            continue; // (read before the frame: see prePaintScreen)
        }
        if (it->strip && !isSettled) {
            continue; // (one is on its way; what it says decides when the next is wanted)
        }
        if ((it->wanted && now >= it->notBefore) || isSettled) {
            const bool resized = !it.key()->isDeleted() && it.key()->isUserResize();
            it->wanted = false;
            it->readAt = now;
            it->notBefore = now + (resized ? InHand : now - it->born < Young ? YoungPause : it->fresh ? FreshPause : Pause);
            read(it.key(), *it, isSettled ? Trusted : Later);
            if (isSettled) {
                // (once, whatever the reading came to: a window that cannot be read is not asked again at every frame)
                it->trusted = true;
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

// Two readings that say the same: both nothing, or nearly the same colours (apart: levels of a channel, as a mean). Read
// at two sizes of the window, they are compared at the width of one of them: they never agreed before, and each size a
// window was given counted as a change of its top.
bool agree(const QImage &a, const QImage &other, int apart = 3)
{
    if (a.isNull() || other.isNull()) {
        return a.isNull() && other.isNull();
    }
    if ((a.width() < 8) != (other.width() < 8)) {
        return false; // (the plain dark bar against a real row)
    }
    const QImage b = fitted(other, a.width());
    if (b.isNull()) {
        return false;
    }
    const QRgb *one = reinterpret_cast<const QRgb *>(a.constScanLine(0));
    const QRgb *two = reinterpret_cast<const QRgb *>(b.constScanLine(0));
    qint64 sum = 0;
    int count = 0;
    for (int x = 0; x < a.width(); x += 3, ++count) {
        sum += qAbs(qRed(one[x]) - qRed(two[x])) + qAbs(qGreen(one[x]) - qGreen(two[x])) + qAbs(qBlue(one[x]) - qBlue(two[x]));
    }
    return count > 0 && sum <= qint64(count) * 3 * apart;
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

struct TitleToneEffect::Strip
{
    GLuint buffer = 0;
    GLsync fence = nullptr;
    QSize size;
    ~Strip() // (with the context current)
    {
        if (fence) {
            glDeleteSync(fence);
        }
        if (buffer) {
            glDeleteBuffers(1, &buffer);
        }
    }
};

void TitleToneEffect::drop(Watched &state)
{
    if (state.strip) {
        effects->makeOpenGLContextCurrent();
        state.strip.reset();
    }
}

// What the program itself has drawn, at the top of its window: its surface alone, by the scene's own renderer. Not
// through the effects, which take a second drawing of the window for one more frame of it.
bool TitleToneEffect::draw(EffectWindow *window, GLFramebuffer *target, const RectF &strip)
{
    RenderTarget stripTarget(target);
    const WindowItem *item = window->windowItem();
    SurfaceItem *surface = item ? item->surfaceItem() : nullptr;
    RenderDevice *device = Compositor::self() ? Compositor::self()->primaryDevice() : nullptr;
    ItemRenderer *renderer = surface && device && effects->scene() ? effects->scene()->renderer(device) : nullptr;
    bool drawn = false;
    GLFramebuffer::pushFramebuffer(target);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    if (renderer && renderer->context() == EglContext::currentContext()) {
        // (the surface's place is told from the window's own corner)
        const RenderViewport viewport(strip.translated(-window->frameGeometry().topLeft()), 1.0, stripTarget, QPoint());
        drawn = renderer->renderItem(stripTarget, viewport, surface, 0, Region::infinite(), WindowPaintData(), {}, {});
    } else if (!window->isUserMove() && !window->isUserResize()) {
        // (a screen of another graphics card: as it was done before, and never with the window in the user's hand.
        // Drawn as a transformed window, the blur leaves it alone, unless another effect asked for it always: then it
        // kept this strip for the background of the window, and the window flickered. Not asked for while it is read.)
        const RenderViewport viewport(strip, 1.0, stripTarget, QPoint());
        WindowPaintData data;
        const QVariant blurred = window->data(WindowForceBlurRole);
        if (blurred.toBool()) {
            window->setData(WindowForceBlurRole, QVariant());
        }
        drawn = effects->drawWindow(stripTarget, viewport, window, PAINT_WINDOW_TRANSFORMED | PAINT_WINDOW_TRANSLUCENT, Region::infinite(), data);
        if (blurred.toBool()) {
            window->setData(WindowForceBlurRole, blurred);
        }
    }
    GLFramebuffer::popFramebuffer();
    return drawn;
}

// The strip is drawn and its copying to the main memory begun; collect() takes it up when the graphics card has done it,
// some milliseconds later. Waited for here, KWin stood still until the whole frame had been painted, glass and all.
void TitleToneEffect::read(EffectWindow *window, Watched &state, Reading how)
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
        failed(state);
        return;
    }
    GLFramebuffer target(texture.get());
    if (!target.valid()) {
        failed(state);
        return;
    }
    if (!draw(window, &target, strip)) {
        failed(state);
        return;
    }
    state.strip = std::make_shared<Strip>();
    state.strip->size = size;
    GLFramebuffer::pushFramebuffer(&target);
    glGenBuffers(1, &state.strip->buffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, state.strip->buffer);
    glBufferData(GL_PIXEL_PACK_BUFFER, size.width() * size.height() * 4, nullptr, GL_STREAM_READ);
    glReadPixels(0, 0, size.width(), size.height(), GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    GLFramebuffer::popFramebuffer();
    state.strip->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (how != Later) {
        const std::shared_ptr<Strip> done = std::move(state.strip);
        QImage tone;
        if (rowOf(window, state, *done, &tone)) {
            state.failures = 0;
            judge(window, state, tone, how == Trusted);
        }
    } else if (!m_ready.isActive()) {
        m_ready.start();
    }
}

// A reading that came to nothing (a graphics card that was busy for a second) is made again, a few times: nothing else
// may ask for one, in a window where nothing moves, and the bar stayed as it was, the dark one too.
void TitleToneEffect::failed(Watched &state)
{
    if (state.failures < Retries) {
        ++state.failures;
        state.wanted = true;
        state.notBefore = qMax(state.notBefore, m_clock.elapsed() + Retry);
    }
}

// the strips the graphics card has finished
void TitleToneEffect::collect()
{
    bool waiting = false, current = false;
    for (auto it = m_windows.begin(); it != m_windows.end(); ++it) {
        if (!it->strip) {
            continue;
        }
        if (!current) {
            effects->makeOpenGLContextCurrent();
            current = true;
        }
        const GLenum state = glClientWaitSync(it->strip->fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
        if (state == GL_TIMEOUT_EXPIRED && m_clock.elapsed() - it->readAt < 1000) {
            waiting = true;
            continue;
        }
        const std::shared_ptr<Strip> done = std::move(it->strip);
        EffectWindow *window = it.key();
        QImage tone;
        if (state == GL_TIMEOUT_EXPIRED || state == GL_WAIT_FAILED) {
            failed(*it);
        } else if (!window->isDeleted() && window->decoration() && rowOf(window, *it, *done, &tone)) {
            it->failures = 0;
            judge(window, *it, tone, false);
        }
        if (it->wanted) {
            want(window); // (to be read again, or it was painted again meanwhile)
        }
    }
    if (!waiting) {
        m_ready.stop();
    }
}

// the row of colours in a strip that has been read, null when there is none to continue; false: it cannot be told
bool TitleToneEffect::rowOf(EffectWindow *window, Watched &state, const Strip &strip, QImage *row)
{
    QImage image(strip.size, QImage::Format_RGBA8888);
    if (image.isNull() || image.width() < 2 * Spread + 1 || image.height() < Rows) {
        return false;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, strip.buffer);
    const void *data = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, image.sizeInBytes(), GL_MAP_READ_BIT);
    if (data) {
        std::memcpy(image.bits(), data, image.sizeInBytes());
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (!data) {
        return false;
    }
    // (most readings find what the one before found: something else in the window moved)
    const qreal opacity = window->opacity();
    if (state.opacity == opacity && state.pixels == image) {
        *row = state.row;
        return true;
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
    const double alpha = double(alphaSum) / (255.0 * Rows * width) * opacity;
    QImage tone;
    if (!holes && alpha >= 0.97) {
        // (the outermost pixels belong to the window's edge, an outline or a rounded corner: the colour beside them)
        for (int c = 0; c < 3; ++c) {
            column[c] = column[3 + c] = column.at(2 * 3 + c);
            column[(width - 1) * 3 + c] = column[(width - 2) * 3 + c] = column.at((width - 3) * 3 + c);
        }
        tone = QImage(width, 1, QImage::Format_RGB32);
        if (tone.isNull()) {
            return false; // (no memory for it: its row cannot be written; the decoration keeps what it was told)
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
    state.pixels = image;
    state.opacity = opacity;
    state.row = tone;
    *row = tone;
    return true;
}

// what a reading means for the bar
void TitleToneEffect::judge(EffectWindow *window, Watched &state, const QImage &tone, bool trust)
{
    const qint64 now = m_clock.elapsed();
    const bool young = now - state.born < Young;
    const bool resized = window->isUserResize();
    const bool steady = state.seen && agree(tone, state.last); // (as the reading before it)
    const bool alike = steady && same(tone, state.last);
    const qint64 lastAt = state.seenAt;
    state.last = tone;
    state.seen = true;
    state.seenAt = now;
    const auto again = [&](qint64 wait) {
        state.wanted = true;
        state.notBefore = now + wait;
    };
    const auto atRest = [&] {
        state.restlessSince = -1;
        state.steadySince = -1;
    };
    // A window that NG Launch has been holding back until its look settled is about to be shown: this reading is
    // of that settled look, and is taken at once. Waiting for the first moments to pass and for a second reading to
    // agree, as below, the window came up under a title bar still in the theme's colour, the pre-screen's, and took
    // its own some hundreds of milliseconds later (Elisa, 2026-12-15).
    // A window that was told the tone kept from its program's last start: in its first seconds a reading that says
    // otherwise is not believed. It is then that a window shows what it is not yet (Elisa: plain glass before its
    // header), and each such reading took the title bar back to the theme's colour and up again, 2026-12-15. A reading
    // that agrees with what was kept settles it; after those seconds the readings decide, as for any window. The reading
    // of the settled look decides at once: it is asked for one time only, and was lost here (2026-12-28).
    if (state.fromKept) {
        // (a window made larger since it came, maximized for one, has the same row at another width)
        if (agree(tone, state.tone)) {
            state.fromKept = false;
            keptWas(window, true);
        } else if (young && !trust) {
            again(2 * YoungPause);
            return;
        } else {
            state.fromKept = false;
            keptWas(window, false);
        }
    }
    if (trust) {
        atRest();
        state.dark = false;
        state.followedSince = -1;
        tell(window, state, tone, false);
        return;
    }

    // The bar is the plain dark one of a window whose top does not stay: until it has been the same for a while. Compared
    // with the first of that while, not each with the one before: two frames of a slow scene are alike, and the bar went
    // back and forth.
    if (state.dark) {
        if (state.calmSince < 0 || !agree(tone, state.calm)) {
            state.calmSince = now;
            state.calm = tone;
        } else if (now - state.calmSince >= Still) {
            state.dark = false;
            state.calm = QImage();
            state.followedSince = -1;
            state.news = {now, now}; // (a film that had only paused is known again at once)
            atRest();
            tell(window, state, tone, false);
            return;
        }
        again(DarkPause);
        return;
    }

    if (!young && !state.freshAsked) {
        state.freshAsked = true; // (once for a window: it reads a file)
        state.fresh = readAnew(programOf(window));
    }
    const bool rows = state.told && !tone.isNull() && !state.tone.isNull(); // (from colours to colours)
    // While it is resized, and for a moment after, the bar goes along with the top of the window, reading by reading and
    // without the fade: each differs little from the one before. A top that is suddenly another one (a film, a
    // page that came just then) has to stay, as ever.
    if (resized || now - state.resizedAt < AfterHand) {
        if (rows && agree(tone, state.tone, 14)) {
            tell(window, state, tone, true);
            if (!resized) {
                atRest();
                if (!alike) {
                    again(YoungConfirm);
                }
            }
            return;
        }
        if (resized && !steady) {
            again(4 * InHand); // (nor does it count as moving: it is the hand that changes it)
            return;
        }
    }

    if (state.told && same(tone, state.tone)) {
        // (what the bar has)
        atRest();
        state.followedSince = -1;
        if (state.followUntil > now) {
            tell(window, state, tone, true); // (the last little steps of a fade)
        }
        return;
    }
    // The programs whose top is another picture each time (Elisa, whose header fades from one cover to the next): the
    // bar goes along with the fade, frame by frame. It waited for the fade to end, then for a second reading, and then
    // faded by itself: 0.6 s behind (2026-12-28). Not in a window's first seconds, which show what it is not yet.
    if (rows && !young && state.fresh) {
        state.followUntil = now + Following;
        atRest();
        tell(window, state, tone, true);
        state.notBefore = now;
        want(window);
        return;
    }
    if (steady) {
        // A new top is taken only when the next reading, a moment later, agrees with it: a window is often on its way to
        // something else (the empty sheet before its first picture, a page that is loading, a fade), and a bar that
        // followed each step flashed. The longer it had been changing, the longer it has to stay.
        if (state.steadySince < 0) {
            state.steadySince = lastAt;
        }
        const qint64 hold = state.restlessSince < 0 ? 0 : qMin<qint64>(250, (state.steadySince - state.restlessSince) / 2);
        if (now - state.steadySince < hold) {
            again(YoungConfirm);
            return;
        }
        const bool near = rows && agree(tone, state.tone, 14);
        // (a slow scene: each reading nearly the one before, and the bar after it for as long as it plays)
        if (!near || state.followedSince < 0 || now - state.followedAt > 1200) {
            state.followedSince = now;
        }
        state.followedAt = now;
        if (now - state.followedSince >= Moving && !young && darken(window, state)) {
            return;
        }
        // (what a window shows at another size is no news, but one just opened is given its size then)
        if (!near && !tone.isNull() && (young || now - state.resizedAt >= AfterHand)) {
            if (newOnes(state, now) >= 2 && !young && darken(window, state)) {
                return;
            }
            state.news.append(now);
        }
        atRest();
        tell(window, state, tone, near && now - state.followedSince > 0);
        if (!alike) {
            // (The little that is left is taken too, once it stays: a header that fades in was read a moment before its
            // end, the last steps were "the same", and the bar stopped six levels short of the window under it, a line
            // to the eye in the dark part of Elisa's header, 2026-12-16)
            again(Confirm);
        }
        return;
    }
    state.steadySince = -1;
    if (state.restlessSince < 0) {
        state.restlessSince = now;
    }
    // The top of the window does not stay (a film, an animation right under the title bar): a bar that took a frame
    // now and then would be a stale stripe of the picture. It becomes a plain dark bar, as players have around a
    // film, until the film has stopped. Then the readings also come at the slow pace.
    if (now - state.restlessSince >= (newOnes(state, now) >= 2 ? MovingAgain : Moving) && !young && darken(window, state)) {
        return;
    }
    again(young || now - state.resizedAt < AfterHand ? YoungConfirm : Confirm);
}

// how many new colours the bar has been given lately
int TitleToneEffect::newOnes(Watched &state, qint64 now)
{
    state.news.removeIf([now](qint64 at) {
        return now - at > Lately;
    });
    return state.news.size();
}

// The plain dark bar, for a top that is taken as moving. Not for the programs whose top is known to be another picture
// each time (TitleToneFresh, Elisa): it is a cover that fades, not a film, and somebody who goes quickly through the
// tracks is to get the last one's colours, not a black bar.
bool TitleToneEffect::darken(EffectWindow *window, Watched &state)
{
    if (readAnew(programOf(window))) {
        state.news.clear(); // (and asked again when it has changed as much again)
        state.restlessSince = -1;
        state.followedSince = -1;
        return false;
    }
    QImage dark(2, 1, QImage::Format_RGB32);
    dark.fill(QColor(14, 15, 18));
    state.dark = true;
    state.news.clear();
    state.calmSince = -1;
    state.restlessSince = -1;
    state.steadySince = -1;
    state.wanted = true;
    state.notBefore = m_clock.elapsed() + DarkPause;
    tell(window, state, dark, false);
    return true;
}

// atOnce: without the decoration's fade from one row to the other (Breeze NG; a decoration that does not know of it
// fades each time)
void TitleToneEffect::tell(EffectWindow *window, Watched &state, const QImage &tone, bool atOnce)
{
    if (state.told && state.tone == tone) {
        if (state.unkept && !window->isUserResize()) {
            state.unkept = false;
            keep(window, tone);
        }
        return;
    }
    state.told = true;
    state.tone = tone;
    window->decoration()->setProperty("ngTopToneAtOnce", atOnce);
    window->decoration()->setProperty("ngTopTone", tone);
    state.unkept = window->isUserResize(); // (it writes files: not at every step of a resize, but once it is let go)
    if (!state.unkept) {
        keep(window, tone);
    }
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
void TitleToneEffect::keptWas(EffectWindow *window, bool right)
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
