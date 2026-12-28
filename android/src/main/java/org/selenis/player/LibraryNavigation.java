// SPDX-License-Identifier: GPL-3.0-or-later
package org.selenis.player;

import java.util.List;
import java.util.Objects;

/** UI-thread coordination. A selection is immutable and can also travel with a file operation. */
final class LibraryNavigation {
    enum Target { SELECT, PLAY, SAVES }
    enum Panel { NONE, LIBRARY, SAVES }

    static LauncherActivity.RecentEntry neighbor(List<LauncherActivity.RecentEntry> entries,
            String current, int direction) {
        int count = entries.size();
        if (current == null || count < 2 || (direction != 1 && direction != -1)) return null;
        for (int i = 0; i < count; i++) {
            if (!current.equals(entries.get(i).uri)) continue;
            for (int step = 1; step < count; step++) {
                LauncherActivity.RecentEntry other = entries.get(Math.floorMod(i + step * direction, count));
                if (!current.equals(other.uri)) return other;
            }
            break;
        }
        return null;
    }

    static final class Selection {
        final String tree;
        final int mode;
        final long revision;

        Selection(String tree, int mode, long revision) {
            this.tree = tree;
            this.mode = mode;
            this.revision = revision;
        }

        boolean matches(Selection other) {
            return other != null && revision == other.revision && mode == other.mode
                    && Objects.equals(tree, other.tree);
        }
    }

    // A screen can be restored, never an action or a confirmation.
    private Panel panel = Panel.NONE;
    private Selection panelOwner;

    void rememberPanel(Panel value, Selection selection) {
        panel = selection == null || (value == Panel.SAVES && selection.tree == null)
                ? Panel.NONE : value;
        panelOwner = panel == Panel.NONE ? null : selection;
    }

    Panel savedPanel() { return panel; }
    Selection savedOwner() { return panelOwner; }

    Panel takePanel(Selection current) {
        if (pickerOwner != null) return Panel.NONE;
        Panel next = current.matches(panelOwner) ? panel : Panel.NONE;
        rememberPanel(Panel.NONE, null);
        return next;
    }

    private Target destination = Target.SELECT;
    private Selection owner;
    private int generation;
    private int picker;
    private Selection pickerOwner;

    // A probe completing after another game is selected must not consume the newer command.
    void awaitProbe(Target target, Selection selection, int generation) {
        clearAction();
        if (target == Target.SELECT || selection.tree == null) return;
        this.owner = selection;
        this.generation = generation;
        destination = target;
    }

    Target takeAction(Selection current, int generation, boolean foreground) {
        if (owner == null || generation != this.generation) return Target.SELECT;
        Target result = foreground && pickerOwner == null && owner.matches(current)
                ? destination : Target.SELECT;
        clearAction();
        return result;
    }

    void clearAction() {
        owner = null;
        destination = Target.SELECT;
    }

    // A folder chooser can survive a configuration change. A launch request cannot.
    boolean startPicker(int code, Selection selection) {
        if (pickerOwner != null) return false;
        clearAction();
        picker = code;
        pickerOwner = selection;
        return true;
    }

    int pickerCode() { return picker; }
    Selection pickerSelection() { return pickerOwner; }

    Selection finishPicker(int code, Selection current) {
        if (pickerOwner == null || code != picker) return null;
        Selection previous = pickerOwner;
        pickerOwner = null;
        picker = 0;
        return previous.matches(current) ? previous : null;
    }
}
