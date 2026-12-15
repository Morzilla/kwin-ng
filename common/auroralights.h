// SPDX-License-Identifier: LGPL-2.0-or-later
// (A copy of ng/auroralights.h of Breeze NG, github.com/Morzilla/breeze-ng: the pre-screen of NG Launch paints the
// glass of a Breeze NG Aurora window with it. Changed there first.)
// (A copy of ng/auroralights.h of Breeze NG, github.com/Morzilla/breeze-ng: the pre-screen of NG Launch paints the
// glass of a Breeze NG Aurora window with it. Changed there first.)
// Breeze NG Aurora: the lights in a window's corners, one way to paint them, shared by the widget style, the window
// decoration and the Kirigami plugin.
//
// The lights are faint: a few levels of alpha over hundreds of pixels. Filled as gradients over the window's sheet
// they showed rings, and rings of different hues (2026-12-03, seen in the user's screenshots with the contrast
// stretched): every step of the light's alpha is one level, and what is left of the sheet under it, (1 - alpha) x
// sheet, rounded to 8 bits, steps once every 14 to 18 levels of alpha, at different places for red, green and blue,
// since the sheet has a different amount of each. The grain laid over hid some of it and took nothing away (noise
// over a step leaves the step). Dithering the lights alone is not enough either, measured: the rounding happens
// after them, when they are laid on the sheet.
// So here every pixel is computed as a real number, the sheet, the washes, the lights and the grain one over the
// other, and brought to 8 bits with a dither; and when the caller says which flat colour is already painted under
// (the sheet), what is drawn is exactly what, laid over it by the painter, gives that dithered result.
#pragma once

#include <QCache>
#include <QColor>
#include <QImage>
#include <QList>
#include <QMutex>
#include <QMutexLocker>
#include <QPaintDevice>
#include <QPainter>
#include <QRadialGradient>
#include <QRgba64>
#include <algorithm>
#include <cmath>
#include <vector>

namespace BreezeNg
{
// a light: full strength (alpha) at its centre, 46 % of it at 45 % of the radius, nothing at the radius
struct AuroraLight {
    QPointF centre;
    qreal radius = 0;
    QColor colour;
    qreal alpha = 0;
};

// The grain's values, -reach..reach, on a tile of 128 x 128: white above zero, black below, as levels of alpha (the
// sequence of the tile the style lays over its menus, ngGrainTile: a menu and a window have the same grain)
inline const qint8 *auroraGrainValues(int grain)
{
    static std::vector<qint8> values;
    static int valuesGrain = -1;
    if (valuesGrain != grain) {
        valuesGrain = grain;
        values.resize(128 * 128);
        const int reach = 2 + grain / 10;
        quint32 seed = 0x9e3779b9u;
        for (qint8 &value : values) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            value = qint8(int(seed % quint32(2 * reach + 1)) - reach);
        }
    }
    return values.data();
}

// The quick way to paint one light, for the paints that cannot wait for the fine picture below: a window being
// resized has another size at every step. A light is a quarter of a disc in a corner of rect: kept as a small picture
// of its own, which depends on its radius and colour and not on the window's size, and copied into its corner. Filled
// as a gradient over the whole window at every step, the lights took most of the time of a resize (2026-12-10). It
// has the rings the fine way is there to avoid: for the moments of a resize only.
// alpha is the light's strength at its centre, as AuroraLight's. Pictures of images, and a lock: a Qt Quick item is
// painted on the thread that renders.
inline void paintAuroraLightQuick(QPainter *painter, const QRectF &rect, const QPointF &centre, qreal radius, QColor colour, qreal alpha)
{
    if (radius <= 0 || alpha <= 0) {
        return;
    }
    const qreal scale = (painter->device() ? painter->device()->devicePixelRatioF() : 1.0) * qMax(0.01, std::abs(painter->worldTransform().m11()));
    // (1536 at most, 9 MiB: a larger light is the same picture enlarged, and a gradient this soft does not show it.
    // Without the limit the three lights of one window outgrew the cache below on a very dense screen and threw each
    // other out at every paint, a review's finding)
    const int side = qBound(1, int(std::ceil(radius * scale)), 1536);
    const bool left = centre.x() <= rect.center().x(), top = centre.y() <= rect.center().y();
    const qreal full = qMin(1.0, alpha), half = qMin(1.0, alpha * 0.46);
    const QString key = QStringLiteral("%1 %2 %3 %4 %5 %6").arg(side).arg(colour.rgb(), 0, 16).arg(full).arg(half).arg(left ? 1 : 0).arg(top ? 1 : 0);
    static QMutex lock;
    static QCache<QString, QImage> quarters(64 * 1024); // (in KiB: the lights of two windows at the largest size, active and not)
    QImage quarter;
    {
        QMutexLocker locker(&lock);
        if (const QImage *kept = quarters.object(key)) {
            quarter = *kept; // (shares the pixels)
        }
    }
    if (quarter.isNull()) {
        quarter = QImage(side, side, QImage::Format_ARGB32_Premultiplied);
        quarter.fill(Qt::transparent);
        QRadialGradient gradient(QPointF(left ? 0 : side, top ? 0 : side), side);
        colour.setAlphaF(full);
        gradient.setColorAt(0.0, colour);
        colour.setAlphaF(half);
        gradient.setColorAt(0.45, colour);
        colour.setAlphaF(0.0);
        gradient.setColorAt(1.0, colour);
        QPainter own(&quarter);
        own.fillRect(quarter.rect(), gradient);
        own.end();
        QMutexLocker locker(&lock);
        quarters.insert(key, new QImage(quarter), qMax(1, side * side * 4 / 1024)); // (too large to keep: drawn all the same)
    }
    painter->drawImage(QRectF(left ? centre.x() : centre.x() - radius, top ? centre.y() : centre.y() - radius, radius, radius), quarter, QRectF(quarter.rect()));
}

// The grain as a tile to lay over a rectangle, for the quick way (the fine way computes it with the rest)
inline QImage auroraGrainImage(int grain)
{
    static QMutex lock;
    static QImage tile;
    static int tileGrain = -1;
    QMutexLocker locker(&lock);
    if (tile.isNull() || tileGrain != grain) {
        tileGrain = grain;
        const int reach = 2 + grain / 10;
        tile = QImage(128, 128, QImage::Format_ARGB32_Premultiplied);
        quint32 seed = 0x9e3779b9u; // (the sequence of auroraGrainValues)
        for (int y = 0; y < tile.height(); ++y) {
            QRgb *line = reinterpret_cast<QRgb *>(tile.scanLine(y));
            for (int x = 0; x < tile.width(); ++x) {
                seed ^= seed << 13;
                seed ^= seed >> 17;
                seed ^= seed << 5;
                const int value = int(seed % quint32(2 * reach + 1)) - reach;
                line[x] = value >= 0 ? qPremultiply(qRgba(255, 255, 255, value)) : qPremultiply(qRgba(0, 0, 0, -value));
            }
        }
    }
    return tile;
}

// Over rect, in the painter's coordinates: the washes (flat colours with their alpha, the first at the bottom), the
// lights, the grain (0-100, 0 for none). under: the flat colour the caller has already painted there, with its alpha
// (the window's sheet), or an invalid colour when what is under is not known or not flat. The painter must be laying
// things over (SourceOver). Only the part inside the painter's clip is computed. The grain and the dither are tied to
// the pixel's place from rect's corner: a part painted again matches what is around it.
inline void paintAuroraLights(QPainter *painter, const QRectF &rect, const QColor &under, const QList<QColor> &washes, const QList<AuroraLight> &lights, int grain)
{
    // pixels to a unit of the painter: the device's ratio and the painter's own scale (a painted Qt Quick item's)
    const qreal scale = (painter->device() ? painter->device()->devicePixelRatioF() : 1.0) * qMax(0.01, std::abs(painter->worldTransform().m11()));
    QRectF part = rect;
    if (painter->hasClipping()) {
        part &= painter->clipBoundingRect();
    }
    if (part.isEmpty()) {
        return;
    }
    const int x0 = qMax(0, int(std::floor((part.left() - rect.left()) * scale))), y0 = qMax(0, int(std::floor((part.top() - rect.top()) * scale)));
    const int x1 = qMin(int(std::ceil(rect.width() * scale)), int(std::ceil((part.right() - rect.left()) * scale)));
    const int y1 = qMin(int(std::ceil(rect.height() * scale)), int(std::ceil((part.bottom() - rect.top()) * scale)));
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    // what is under, as the painter holds it: 8 bits, the colours multiplied by alpha
    const bool known = under.isValid();
    const QRgb held = known ? qPremultiply(under.rgba64()).toArgb32() : 0u; // (the way QPainter turns a colour into a pixel)
    const int heldOf[4] = {qRed(held), qGreen(held), qBlue(held), qAlpha(held)};
    // what the painter leaves of it under a pixel of alpha a (Qt's own rounding, BYTE_MUL)
    auto left = [](int value, int a) {
        const int t = value * (255 - a) + 0x80;
        return (t + (t >> 8)) >> 8;
    };
    // the washes: one flat layer over it (red, green, blue multiplied by alpha, and alpha: 0..1)
    float wash[4] = {0, 0, 0, 0};
    for (const QColor &colour : washes) {
        const float a = colour.alphaF(), k = 1.0f - a;
        wash[0] = float(colour.redF()) * a + k * wash[0];
        wash[1] = float(colour.greenF()) * a + k * wash[1];
        wash[2] = float(colour.blueF()) * a + k * wash[2];
        wash[3] = a + k * wash[3];
    }
    const bool bare = wash[3] <= 0.0f;
    struct Spot {
        float x, y, r2, perRadius, alpha, red, green, blue;
    };
    std::vector<Spot> spots;
    for (const AuroraLight &light : lights) {
        if (light.radius > 0 && light.alpha > 0) {
            spots.push_back({float(light.centre.x() - rect.left()), float(light.centre.y() - rect.top()), float(light.radius * light.radius), float(1.0 / light.radius),
                             float(light.alpha), float(light.colour.redF()), float(light.colour.greenF()), float(light.colour.blueF())});
        }
    }
    const qint8 *specks = grain > 0 ? auroraGrainValues(grain) : nullptr;
    const float perPixel = float(1.0 / scale);
    QImage image(x1 - x0, y1 - y0, QImage::Format_ARGB32_Premultiplied);
    if (image.isNull()) {
        return; // (no memory for it: its rows cannot be written; what is under stays as it is, without the lights)
    }
    for (int y = y0; y < y1; ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(image.scanLine(y - y0));
        const float fy = (y + 0.5f) * perPixel;
        const qint8 *row = specks ? specks + 128 * (int(y * perPixel) & 127) : nullptr;
        for (int x = x0; x < x1; ++x) {
            const float fx = (x + 0.5f) * perPixel;
            // the layer: washes, lights, grain (multiplied by alpha)
            float red = wash[0], green = wash[1], blue = wash[2], alpha = wash[3];
            bool empty = bare;
            for (const Spot &spot : spots) {
                const float dx = fx - spot.x, dy = fy - spot.y, d2 = dx * dx + dy * dy;
                if (d2 >= spot.r2) {
                    continue;
                }
                const float t = std::sqrt(d2) * spot.perRadius;
                // (capped after the falloff, as the stops of the gradient this replaces were: a light stronger than
                // full at its centre stays full further out, it is not the same light scaled down)
                const float a = std::min(1.0f, t < 0.45f ? spot.alpha * (1.0f - 1.2f * t) : spot.alpha * 0.46f * (1.0f - t) / 0.55f), k = 1.0f - a;
                red = spot.red * a + k * red;
                green = spot.green * a + k * green;
                blue = spot.blue * a + k * blue;
                alpha = a + k * alpha;
                empty = false;
            }
            const int speck = row ? row[int(x * perPixel) & 127] : 0;
            if (empty) { // (nothing but the grain there, over a flat colour: whole levels, nothing to dither)
                line[x - x0] = speck >= 0 ? qRgba(speck, speck, speck, speck) : qRgba(0, 0, 0, -speck);
                continue;
            }
            if (speck > 0) { // a speck of white over it
                const float a = speck / 255.0f, k = 1.0f - a;
                red = a + k * red;
                green = a + k * green;
                blue = a + k * blue;
                alpha = a + k * alpha;
            } else if (speck < 0) { // a speck of black
                const float a = -speck / 255.0f, k = 1.0f - a;
                red *= k;
                green *= k;
                blue *= k;
                alpha = a + k * alpha;
            }
            // the dither: a noise of one level either way, triangular (the sum of two even ones), the same for the
            // four channels of a pixel and always the same at the same place
            quint32 h = quint32(x) * 0x9e3779b1u ^ quint32(y) * 0x85ebca77u;
            h ^= h >> 16;
            h *= 0x7feb352du;
            h ^= h >> 15;
            h *= 0x846ca68bu;
            h ^= h >> 16;
            const float noise = ((h & 0xffffu) + (h >> 16)) * (1.0f / 65536.0f) - 0.5f;
            const int a8 = qBound(0, int(std::floor(alpha * 255.0f + noise)), 255);
            if (!known) {
                // (a colour never above its alpha: that is what "multiplied by alpha" promises to whoever reads it)
                line[x - x0] = qRgba(qBound(0, int(std::floor(red * 255.0f + noise)), a8), qBound(0, int(std::floor(green * 255.0f + noise)), a8),
                                     qBound(0, int(std::floor(blue * 255.0f + noise)), a8), a8);
                continue;
            }
            // over the colour that is under: the result as a real number, dithered, less what the painter will leave
            // of that colour under this pixel
            const float k = 1.0f - alpha;
            const float layer[3] = {red, green, blue};
            int out[3];
            for (int c = 0; c < 3; ++c) {
                const int wanted = int(std::floor(layer[c] * 255.0f + k * heldOf[c] + noise));
                out[c] = qBound(0, wanted - left(heldOf[c], a8), a8);
            }
            line[x - x0] = qRgba(out[0], out[1], out[2], a8);
        }
    }
    image.setDevicePixelRatio(scale);
    painter->drawImage(QPointF(rect.left() + x0 / scale, rect.top() + y0 / scale), image);
}
}
