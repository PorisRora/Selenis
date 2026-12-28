// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

/** Pure Java naming checks for the library's no-artwork fallback. */
public final class LibraryMarkTest {
    private LibraryMarkTest() {}

    private static void check(String name, String expected) {
        if (!expected.equals(LibraryDialog.TitleMark.letter(name))) throw new AssertionError(name);
        int n = LibraryDialog.TitleMark.swatch(name);
        if (n < 0 || n >= 6 || n != LibraryDialog.TitleMark.swatch(name == null ? null : new String(name))) {
            throw new AssertionError("unstable title colour");
        }
    }

    public static void main(String[] args) {
        check(null, "✦");
        check("---", "✦");
        check("  《空の庭》", "空");
        check("  12 moons", "1");
        check("✦ aurora", "A");
        check("🌙𠀀", "𠀀");
        check("🌙いろは", "い");
        check("ß", "ß");
        System.out.println("LibraryMarkTest PASS");
    }
}
