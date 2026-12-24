// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <effect/effect.h>

#include <QColor>
#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QList>
#include <QTimer>

class QSettings;

namespace KWin
{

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

    bool paintScreen(const RenderTarget &renderTarget, const RenderViewport &viewport, int mask, const Region &deviceRegion, LogicalOutput *screen) override;
    bool isActive() const override;
    int requestedEffectChainPosition() const override
    {
        return 99; // after the others: the strip is read as the window is shown
    }

private:
    struct Watched {
        bool wanted = true; // to be read at the next paint
        qint64 notBefore = 0; // not before this time (ms of m_clock)
        QImage unsure; // a reading that differs from what the decoration was told, waiting for the next to agree
        bool confirming = false;
        int misses = 0; // readings in a row that the next one did not confirm
        int calm = 0; // while taken as moving: readings in a row that agreed
        QImage tone;
        bool told = false;
        bool trusted = false; // NG Launch said the window's look has settled, and the reading made on that was taken
        bool trustNow = false; // the reading being made is that one
        qint64 born = 0; // when the window came (ms of m_clock)
        bool fromKept = false; // its tone is the one kept from the program's last start, not yet seen again in a reading
    };
    void watch(EffectWindow *window);
    void want(EffectWindow *window);
    void read(EffectWindow *window, Watched &state);
    void tell(EffectWindow *window, Watched &state, const QImage &tone);
    bool settled(const EffectWindow *window, const Watched &state) const;
    void keep(EffectWindow *window, const QImage &tone);
    QImage kept(EffectWindow *window);
    void judge(EffectWindow *window, bool right);
    void followLook(QSettings &index);

    QHash<EffectWindow *, Watched> m_windows;
    QHash<QString, QImage> m_kept; // by program: what was last written, not to write it again
    QElapsedTimer m_clock;
    QTimer m_later; // a change that came too soon after a reading is read when the pause is over
};

}
