// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

/** Render-thread gate for the existing Choreographer callback. Never schedules work itself. */
final class FramePacer {
    private static final long TICK = 1_000_000_000L;
    final int target;
    private boolean anchored;
    private long previous;
    private long phase;

    FramePacer(int target) {
        this.target = target;
    }

    // The Android hint controls delivery of vsync callbacks. A request that is
    // not a divisor of any display mode can get rounded down (90 -> 60 on
    // a 120-only display). Keep the user's cap separate from that hint.
    static float chooseHint(int target, float... sameResolutionHz) {
        if (target == 0) return 0;
        float next = Float.POSITIVE_INFINITY;
        float highest = 0;
        for (float hz : sameResolutionHz) {
            if (!Float.isFinite(hz) || hz <= 0f) continue;
            int divisor = Math.round(hz / target);
            if (divisor >= 1 && Math.abs(hz / divisor - target) < .5f) return target;
            if (hz > target && hz < next) next = hz;
            highest = Math.max(highest, hz);
        }
        if (Float.isFinite(next)) return next;
        return highest > 0f ? highest : target;
    }

    void reset() {
        anchored = false;
        phase = 0;
    }

    boolean shouldUpdate(long frameTimeNanos) {
        if (!anchored) {
            previous = frameTimeNanos;
            anchored = true;
            return true;
        }
        long elapsed = frameTimeNanos - previous;
        if (elapsed <= 0) return false;
        previous = frameTimeNanos;
        if (target == 0) return true;

        // One target period is exactly TICK units. Use deltas, never uptime * fps.
        // Bound long stalls before multiplication.
        if (elapsed >= TICK) {
            phase = 0;
            return true;
        }
        long step = elapsed * target;
        phase += step;
        // Nearest vsync, with a small tie allowance for rounded timestamps. Keep the
        // residual even for early frames so 90 on 120 Hz distributes as 3 of every 4.
        long rounding = 50_000L * target;
        long tolerance = Math.min(TICK / 2, step / 2 + rounding);
        if (phase + tolerance < TICK) return false;
        phase -= TICK;
        // Never repay a backlog. Keep small residuals across jitter on either
        // side of the target period, otherwise a slightly faster display wins.
        // Truncated vsync timestamps can put a missed deadline just short of
        // one whole period. Discard that debt with the same rounding rule.
        if (phase >= TICK - rounding || step >= 2 * TICK - rounding) phase = 0;
        return true;
    }
}
