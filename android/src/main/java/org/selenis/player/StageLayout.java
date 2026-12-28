// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

/** The dock and wordmark reserve their own space. Only the middle pane scrolls. */
final class StageLayout {
    final int outerStart, outerEnd, outerTop, outerBottom;
    final int columnWidth, columnHeight, logoHeight, logoGap, dockHeight, dockGap;
    final int bodyHeight, panelHeight;
    final boolean compact, stackedTools;

    StageLayout(int width, int height, int left, int top, int right, int bottom,
                float density, float fontScale, boolean wide) {
        int w = Math.max(1, width - left - right);
        int h = Math.max(1, height - top - bottom);
        compact = h < Math.round((wide ? 460 : 575) * density);
        int gutter = Math.round(density * (w < 360 * density ? 14 :
                wide ? (compact ? 27 : 38) : 20));
        gutter = Math.min(gutter, Math.max(0, (w - Math.round(216 * density)) / 2));
        outerStart = left + gutter;
        outerEnd = right + gutter;
        int v = Math.round(density * (compact ? 9 : wide ? 18 : 20));
        outerTop = Math.max(top, v);
        outerBottom = Math.max(bottom, v);
        int room = Math.max(1, height - outerTop - outerBottom);
        columnHeight = wide ? Math.min(room, Math.round(562 * density)) : room;
        int idealWidth = wide ? Math.max(Math.round(252 * density),
                Math.round(w * .447f) - gutter) : w;
        columnWidth = Math.max(1, Math.min(w - 2 * gutter,
                Math.min(idealWidth, Math.round((wide ? 462 : 438) * density))));
        stackedTools = columnWidth < density * 284 * Math.max(1f, Math.min(1.32f, fontScale));
        dockHeight = Math.round(density * (stackedTools ? 58 : 54));
        dockGap = Math.round(density * (compact ? 9 : 13));
        boolean logo = columnHeight >= density * 313;
        logoHeight = logo ? Math.round(density * (compact ? 29 : wide ? 36 : 38)) : 0;
        logoGap = logo ? Math.round(density * (compact ? 6 : 10)) : 0;
        bodyHeight = Math.max(1, columnHeight - logoHeight - logoGap - dockHeight - dockGap);
        int desired = wide ? Math.round(408 * density)
                : Math.max(Math.round(317 * density), Math.min(Math.round(421 * density),
                        Math.round(columnHeight * .468f)));
        panelHeight = Math.max(Math.round(207 * density), Math.min(bodyHeight, desired));
    }

    /** Project all planes from the same visible card edge. No frame-by-frame bitmap work. */
    static final class Framing {
        float x, y, radius, panX, panY, veilDrift;
        float skyLeft, skyTop, skyRight, skyBottom;
        private float zoom;

        void frameSky(int width, int height, int textureWidth, int textureHeight) {
            float scale = Math.max(width / (float) textureWidth, height / (float) textureHeight) * zoom;
            float sw = textureWidth * scale, sh = textureHeight * scale;
            skyLeft = (width - sw) * .5f + panX;
            skyTop = (height - sh) * .5f + panY;
            skyRight = skyLeft + sw;
            skyBottom = skyTop + sh;
        }

        private static float clamp(float n) { return Math.max(0f, Math.min(1f, n)); }

        void fit(int width, int height, int left, int top, int bottom, int right,
                 int cardTop, float density, boolean wide) {
            float w = Math.max(1, width - right - left);
            float h = Math.max(1, bottom - top);
            if (wide) {
                float lift = clamp((.44f - (cardTop - top) / h) / .34f);
                x = left + w * (.515f + .026f * lift);
                y = top + h * (.477f - .012f * lift);
                radius = Math.min(w * .404f, h * .386f) * (1f - .034f * lift);
                // Use the actual displacement in the art region, not the full
                // window width. The far layer must never outrun the crescent.
                zoom = 1.028f - lift * .006f;
                float dx = x - (left + .528f * w);
                panX = .52f * dx;
                panY = .52f * (y - (top + .471f * h));
                veilDrift = 1.08f * dx;
                return;
            }

            // Move towards the horizon when space is tight. Ease into the height
            // constraint so the crescent never changes speed at the width limit.
            float available = Math.max(1, height - top);
            float openness = clamp((h / available - .32f) / .35f);
            float radiusCap = w * .38f;
            float fitted = h * .429f;
            float band = Math.min(38f * density, Math.min(radiusCap, fitted) * .42f);
            float gap = Math.max(0, band - Math.abs(fitted - radiusCap));
            radius = Math.min(fitted, radiusCap) - gap * gap / (4f * band);
            x = left + w * .5f;
            y = top + h * (.494f - openness * .052f);
            // Start with headroom on both edges. The distant sky tracks the
            // same movement, covering a shorter distance than the near veil.
            zoom = 1.11f + .026f * openness;
            panX = veilDrift = 0f;
            float dy = y - (top + .247f * available);
            // Smoothly bound the offset to 4.9% of the screen, with a maximum
            // tracking speed of 0.539 times the foreground at the centre.
            panY = .049f * height * (float) Math.tanh(11f * dy / height);
        }
    }
}
