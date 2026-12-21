/*
    SPDX-FileCopyrightText: 2026 Morzilla
    SPDX-License-Identifier: GPL-2.0-or-later
*/
// NG Menus: menus open and close at once.
// KWin's Fading Popups fades every popup in (150 ms) and out (600 ms). Breeze NG joins a menu to the button it comes
// from, and the button takes its joined shape as soon as it is pressed: with the fade the button stood there cut
// open for a moment, the menu coming after it, and running along a menu bar left the menus just left fading on top
// of each other. Here a popup that holds the input (a menu, a combo box's list, not a tooltip) is taken from the fade:
// the effect marks it as its own when it is added and when it is closed, and Fading Popups stops its animation when
// another effect holds the window (or does not start it), so the menu is shown and taken away at once.

#include <effect/effect.h>
#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <window.h>

namespace KWin
{

class MenusEffect : public Effect
{
    Q_OBJECT

public:
    MenusEffect()
    {
        connect(effects, &EffectsHandler::windowAdded, this, [this](EffectWindow *w) {
            hold(w, WindowAddedGrabRole);
        });
        connect(effects, &EffectsHandler::windowClosed, this, [this](EffectWindow *w) {
            hold(w, WindowClosedGrabRole);
        });
    }

    static bool supported()
    {
        return true;
    }

    bool isActive() const override
    {
        return false;
    }

private:
    void hold(EffectWindow *w, DataRole role)
    {
        Window *window = w ? w->window() : nullptr;
        if (!window || !window->isPopupWindow() || !window->hasPopupGrab()) {
            return;
        }
        // (taken over from whichever effect holds it already: Fading Popups is the one that animates popups)
        w->setData(role, QVariant::fromValue(static_cast<void *>(this)));
    }
};

KWIN_EFFECT_FACTORY_SUPPORTED(MenusEffect, "metadata.json", return MenusEffect::supported();)

}

#include "menus.moc"
