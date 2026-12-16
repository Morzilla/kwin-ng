// SPDX-License-Identifier: LGPL-2.0-or-later
// Breeze NG: an icon drawn in one colour that is written in its file (NeoLine Accent, see make-accent.py of
// neoline-icons) does not take the colour of the text beside it as the icon loader's do. Where it has to, it is given
// it here; an icon of several colours is left as it is.
#pragma once

#include <QColor>
#include <QImage>
#include <QPainter>
#include <QPixmap>

namespace BreezeNg
{
inline QPixmap inkedIcon(const QPixmap &icon, const QColor &ink)
{
    if (icon.isNull() || !ink.isValid()) {
        return icon;
    }
    const QImage image = icon.toImage().convertToFormat(QImage::Format_ARGB32);
    bool first = true;
    int low[3] = {0, 0, 0}, high[3] = {0, 0, 0};
    for (int y = 0; y < image.height(); ++y) {
        const QRgb *line = reinterpret_cast<const QRgb *>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            if (qAlpha(line[x]) < 100) {
                continue; // (the colour of a faint pixel is rounded, it tells nothing)
            }
            const int colour[3] = {qRed(line[x]), qGreen(line[x]), qBlue(line[x])};
            for (int c = 0; c < 3; ++c) {
                low[c] = first ? colour[c] : qMin(low[c], colour[c]);
                high[c] = first ? colour[c] : qMax(high[c], colour[c]);
                if (high[c] - low[c] > 16) {
                    return icon;
                }
            }
            first = false;
        }
    }
    if (first) {
        return icon;
    }
    QPixmap inked(icon);
    QPainter painter(&inked);
    painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
    painter.fillRect(inked.rect(), ink);
    painter.end();
    return inked;
}
}
