// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <effect/effect.h>

#include <QColor>
#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QList>
#include <QTimer>

#include <memory>

class QSettings;

namespace KWin
{

class GLFramebuffer;

// Reads a thin strip at the top of each decorated window's content and sets it on the window's decoration as the
// dynamic property "ngTopTone": an image one row high and as wide as the window, the colours of that strip from left
// to right, or a null image when the content there is translucent (a window that already blends with the desktop is
// left alone). The decoration decides what to draw.
class TitleToneEffect : public Effect
{
    Q_OBJECT

public:
    TitleToneEffect();
    ~TitleToneEffect() override;

    static bool supported();

    void prePaintScreen(ScreenPrePaintData &data) override;
    bool paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion, LogicalOutput *screen) override;
    bool isActive() const override;
    int requestedEffectChainPosition() const override
    {
        return 99; // after the others: the strip is read as the window is shown
    }

private:
    struct Strip; // a strip on its way from the graphics card
    struct Watched {
        bool wanted = true; // to be read at the next paint
        qint64 notBefore = 0; // not before this time (ms of m_clock)
        qint64 readAt = -1000000; // when it was last read
        std::shared_ptr<Strip> strip; // the reading on its way
        int failures = 0; // readings in a row that came to nothing
        QImage pixels, row; // the strip as it was last read, and the row made of it
        qreal opacity = -1; // (of the window then)
        QImage last; // what the last reading said
        bool seen = false; // (there was one)
        qint64 seenAt = 0;
        qint64 resizedAt = -1000000; // when it last had another size, or was let go
        qint64 restlessSince = -1; // no two readings in a row have agreed since
        QList<qint64> news; // when the bar was given a new colour, lately (see newOnes())
        qint64 steadySince = -1; // the readings have agreed since
        qint64 followedSince = -1; // the bar has gone along with a slow change since
        qint64 followedAt = 0;
        bool fresh = false, freshAsked = false; // its program's top is another picture each time (TitleToneFresh)
        qint64 followUntil = -1; // its top is on its way to another picture, and is read at each frame until then
        bool dark = false; // taken as moving: the bar is the plain dark one
        QImage calm; // and this is what its top has been since calmSince
        qint64 calmSince = -1;
        QImage tone; // what the decoration was told
        bool told = false;
        bool unkept = false; // told while the window was resized, and not yet written down for its program's next start
        bool trusted = false; // NG Launch said the window's look has settled, and the reading made on that was taken
        qint64 born = 0; // when the window came (ms of m_clock)
        bool fromKept = false; // its tone is the one kept from the program's last start, not yet seen again in a reading
    };
    void watch(EffectWindow *window);
    void want(EffectWindow *window);
    void soon(EffectWindow *window);
    enum Reading {
        Later, // taken up when the graphics card has done it
        AtOnce, // waited for
        Trusted, // waited for, and taken as it is
    };
    void read(EffectWindow *window, Watched &state, Reading how);
    bool live(const EffectWindow *window, const Watched &state) const;
    bool draw(EffectWindow *window, GLFramebuffer *target, const RectF &strip);
    void collect();
    void failed(Watched &state);
    void drop(Watched &state);
    static bool rowOf(EffectWindow *window, Watched &state, const Strip &strip, QImage *row);
    void judge(EffectWindow *window, Watched &state, const QImage &tone, bool trust);
    static int newOnes(Watched &state, qint64 now);
    bool darken(EffectWindow *window, Watched &state);
    void tell(EffectWindow *window, Watched &state, const QImage &tone, bool atOnce);
    bool inHand(const EffectWindow *window, const Watched &state) const;
    bool settled(const EffectWindow *window, const Watched &state) const;
    void keep(EffectWindow *window, const QImage &tone);
    QImage kept(EffectWindow *window);
    void keptWas(EffectWindow *window, bool right);
    void followLook(QSettings &index);

    QHash<EffectWindow *, Watched> m_windows;
    QHash<QString, QImage> m_kept; // by program: what was last written, not to write it again
    QElapsedTimer m_clock;
    QTimer m_ready; // the readings on their way are looked after
    QTimer m_later; // a change that came too soon after a reading is read when the pause is over
};

}
