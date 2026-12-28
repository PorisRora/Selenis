// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

/** Pure geometry. Includes very short phones, large font scales and asymmetric cutouts. */
public final class StageLayoutTest {
    private static int checks;
    private static int samples;

    private StageLayoutTest() {}

    private static void check(boolean ok, String what) {
        checks++;
        if (!ok) throw new AssertionError(what + ", sample " + samples);
    }

    private static void checkView(int w, int h, int l, int t, int r, int b, float d, float font) {
        boolean wide = w > h;
        StageLayout ui = new StageLayout(w, h, l, t, r, b, d, font, wide);
        check(ui.outerStart >= l && ui.outerEnd >= r && ui.outerStart + ui.columnWidth + ui.outerEnd <= w,
                "horizontal content bounds");
        check(ui.outerTop >= t && ui.outerBottom >= b && ui.outerTop + ui.columnHeight + ui.outerBottom <= h,
                "vertical content bounds");
        check(ui.columnHeight == ui.logoHeight + ui.logoGap + ui.bodyHeight + ui.dockGap + ui.dockHeight,
                "card must not push the dock");
        check(ui.dockHeight - 2 * Math.round(3 * d) >= Math.round(48 * d) - 1
                && ui.columnWidth - 2 * Math.round(3 * d) >= 3 * Math.round(48 * d), "tap target");
        int left = wide ? ui.outerStart + ui.columnWidth : 0;
        int top = wide ? t : ui.outerTop + ui.logoHeight;
        int columnTop = ui.outerTop + (h - ui.outerTop - ui.outerBottom - ui.columnHeight) / 2;
        int cardBottom = columnTop + ui.columnHeight - ui.dockHeight - ui.dockGap;
        StageLayout.Framing f = new StageLayout.Framing();
        float x = 0, y = 0, u = 0, v = 0, radius = 0;
        for (int step = 0; step < 61; ++step) {
            int cardTop = cardBottom - ui.bodyHeight * (step + 35) / 95;
            int bottom = wide ? h - b : cardTop;
            if (bottom <= top + 1) continue;
            ++samples;
            f.fit(w, h, left, top, bottom, r, cardTop, d, wide);
            f.frameSky(w, h, 1774, 887);
            check(f.skyLeft <= 0 && f.skyTop <= 0 && f.skyRight >= w && f.skyBottom >= h,
                    "exposed sky edge");
            check(f.radius > 0 && f.x - 1.07f * f.radius > left && f.x + f.radius <= w - r,
                    "horizontal crescent");
            check(f.y - 1.01f * f.radius > top && f.y + 1.04f * f.radius < bottom,
                    "vertical crescent");
            if (step > 0) {
                check(f.y <= y + .001f && f.panY <= v + .001f, "vertical parallax reversal");
                check(f.x >= x - .001f && f.panX >= u - .001f, "horizontal parallax reversal");
                check(f.radius <= radius + .001f, "radius reversal");
                check(Math.abs(v - f.panY) <= .54f * Math.abs(f.y - y) + .002f, "sky outruns moon vertically");
                check(Math.abs(u - f.panX) <= .54f * Math.abs(f.x - x) + .002f, "sky outruns moon horizontally");
                if (Math.abs(y - f.y) >= .2f) check(v > f.panY, "stationary sky");
                if (wide && f.x - x >= .2f) check(f.panX > u, "stationary wide sky");
            }
            x = f.x;
            y = f.y;
            u = f.panX;
            v = f.panY;
            radius = f.radius;
        }
    }

    public static void main(String[] args) {
        int[][] screens = {{320, 568}, {360, 780}, {412, 915}, {480, 853}, {392, 820},
                {675, 708}, {800, 1280}, {300, 360}, {246, 460}, {540, 970}};
        for (int[] size : screens) {
            for (float d : new float[]{1, 1.5f, 2, 2.625f, 3.5f}) {
                for (float font : new float[]{1, 1.35f, 2}) {
                    int w = Math.round(size[0] * d), h = Math.round(size[1] * d);
                    checkView(w, h, 0, 0, 0, 0, d, font);
                    checkView(h, w, 0, 0, 0, 0, d, font);
                    checkView(w, h, 0, Math.round(38 * d), 0, Math.round(27 * d), d, font);
                    checkView(h, w, Math.round(32 * d), 0, Math.round(9 * d), Math.round(18 * d), d, font);
                }
            }
        }
        System.out.println("StageLayoutTest PASS layouts=600 samples=" + samples + " checks=" + checks);
    }
}
