// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import org.selenis.player.LibraryNavigation.Panel;
import org.selenis.player.LibraryNavigation.Selection;
import org.selenis.player.LibraryNavigation.Target;

/** No device or UI toolkit required. */
public final class NavigationTest {
    private NavigationTest() {}

    private static int count;
    private static void check(boolean value) {
        ++count;
        if (!value) throw new AssertionError("navigation " + count);
    }

    private static void browseLibrary() {
        java.util.List<LauncherActivity.RecentEntry> entries = new java.util.ArrayList<>();
        check(LibraryNavigation.neighbor(entries, "u", 1) == null);
        for (int n = 1; n <= 8; n++) {
            entries.add(new LauncherActivity.RecentEntry("tree-" + n, "same title", n));
            check(LibraryNavigation.neighbor(entries, "missing", -1) == null);
            check(LibraryNavigation.neighbor(entries, null, 1) == null);
            check(LibraryNavigation.neighbor(entries, "tree-1", 0) == null);
            if (n == 1) {
                check(LibraryNavigation.neighbor(entries, "tree-1", 1) == null);
                continue;
            }
            for (int i = 0; i < n; i++) {
                LauncherActivity.RecentEntry here = entries.get(i);
                LauncherActivity.RecentEntry next = LibraryNavigation.neighbor(entries, here.uri, 1);
                check(next == entries.get((i + 1) % n));
                check(LibraryNavigation.neighbor(entries, next.uri, -1) == here);
            }
        }
        entries.clear();
        entries.add(new LauncherActivity.RecentEntry("same", "one", 0));
        entries.add(new LauncherActivity.RecentEntry("same", "two", 1));
        check(LibraryNavigation.neighbor(entries, "same", 1) == null);
        entries.add(new LauncherActivity.RecentEntry("third", "two", 0));
        check(LibraryNavigation.neighbor(entries, "same", 1) == entries.get(2));
        check(LibraryNavigation.neighbor(entries, "same", -1) == entries.get(2));
    }

    public static void main(String[] args) {
        browseLibrary();
        LibraryNavigation nav = new LibraryNavigation();
        Selection a = new Selection("game:a", 0, 7);
        Selection b = new Selection("game:b", 0, 8);
        Selection none = new Selection(null, 0, 6);
        Selection back = new Selection(a.tree, 0, 9);
        Selection same = new Selection(new String(a.tree), 0, 7);
        Selection mode = new Selection(a.tree, 1, 7);
        for (Target target : new Target[]{Target.PLAY, Target.SAVES}) {
            nav.awaitProbe(target, a, 3);
            check(nav.takeAction(same, 3, true) == target);
            check(nav.takeAction(a, 3, true) == Target.SELECT);
            nav.awaitProbe(target, a, 3);
            nav.awaitProbe(target, b, 4);
            check(nav.takeAction(a, 3, true) == Target.SELECT);
            check(nav.takeAction(b, 4, true) == target);
            for (Selection changed : new Selection[]{b, back, none, mode}) {
                nav.awaitProbe(target, a, 1);
                check(nav.takeAction(changed, 1, true) == Target.SELECT);
                check(nav.takeAction(a, 1, true) == Target.SELECT);
            }
            nav.awaitProbe(target, a, 7);
            check(nav.takeAction(a, 7, false) == Target.SELECT);
            check(nav.takeAction(a, 7, true) == Target.SELECT);
            nav.awaitProbe(target, a, 9);
            nav.clearAction();
            check(nav.takeAction(a, 9, true) == Target.SELECT);
            nav.awaitProbe(target, none, 1);
            check(nav.takeAction(none, 1, true) == Target.SELECT);
        }

        check(nav.startPicker(20, none));
        check(nav.finishPicker(20, none) == none);
        for (int code : new int[]{21,22}) {
            nav.awaitProbe(Target.PLAY, a, 8);
            check(nav.startPicker(code, a));
            check(!nav.startPicker(20, b));
            check(nav.takeAction(a, 8, true) == Target.SELECT);
            check(nav.finishPicker(20, a) == null);
            check(nav.pickerCode() == code);
            LibraryNavigation restored = new LibraryNavigation();
            check(restored.startPicker(nav.pickerCode(), nav.pickerSelection()));
            check(restored.finishPicker(code, same) == a);
            check(restored.finishPicker(code, a) == null);
            check(nav.finishPicker(code, b) == null);
            check(nav.pickerSelection() == null);
            for (Selection changed : new Selection[]{mode, back, none}) {
                check(nav.startPicker(code, a));
                check(nav.finishPicker(code, changed) == null);
            }
        }
        // A rotation may restore navigation, never a pending "play" or import action.
        for (Panel panel : new Panel[]{Panel.LIBRARY, Panel.SAVES}) {
            nav.rememberPanel(panel, a);
            LibraryNavigation restored = new LibraryNavigation();
            restored.rememberPanel(nav.savedPanel(), nav.savedOwner());
            check(restored.takePanel(same) == panel);
            check(restored.takePanel(same) == Panel.NONE);
            check(restored.takeAction(same, 0, true) == Target.SELECT);
            check(nav.startPicker(21, a));
            check(nav.takePanel(same) == Panel.NONE);
            check(nav.finishPicker(21, same) == a);
            check(nav.takePanel(same) == panel);
            for (Selection changed : new Selection[]{b, mode, back, none}) {
                nav.rememberPanel(panel, a);
                check(nav.takePanel(changed) == Panel.NONE);
                check(nav.takePanel(a) == Panel.NONE);
            }
        }
        nav.rememberPanel(Panel.LIBRARY, none);
        check(nav.takePanel(none) == Panel.LIBRARY);
        nav.rememberPanel(Panel.SAVES, none);
        check(nav.takePanel(none) == Panel.NONE);
        System.out.println("NavigationTest PASS assertions=" + count);
    }
}
