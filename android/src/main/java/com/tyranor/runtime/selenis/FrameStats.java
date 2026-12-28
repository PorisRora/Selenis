// SPDX-License-Identifier: GPL-3.0-or-later
package com.tyranor.runtime.selenis;

import java.util.Arrays;

/** Render-owner counters. A completed nativeFrame need not submit a new buffer. */
final class FrameStats {
    static final class Sample {
        final double updates, submissions, p95Ms, peakMs;

        Sample(double updates, double submissions, double p95Ms, double peakMs) {
            this.updates = updates;
            this.submissions = submissions;
            this.p95Ms = p95Ms;
            this.peakMs = peakMs;
        }
    }

    private final long[] durations = new long[512];
    private boolean anchored;
    private long start, previous, peak;
    private int updates, submissions;

    void reset() {
        anchored = false;
        updates = submissions = 0;
        peak = 0;
    }

    Sample record(long begin, long end, boolean swapped) {
        if (end < begin || (anchored && end <= previous)) return null;
        previous = end;
        if (!anchored) {
            // The anchor itself is outside the first measured interval.
            anchored = true;
            start = end;
            return null;
        }
        long elapsed = end - start;
        long duration = end - begin;
        durations[updates % durations.length] = duration;
        peak = Math.max(peak, duration);
        updates++;
        if (swapped) submissions++;
        if (elapsed < 1_000_000_000L) return null;

        int n = Math.min(updates, durations.length);
        Arrays.sort(durations, 0, n);
        long p95 = durations[(int) Math.ceil(n * .95) - 1];
        Sample result = new Sample(updates * 1e9 / elapsed, submissions * 1e9 / elapsed,
                p95 * 1e-6, peak * 1e-6);
        start = end;
        updates = submissions = 0;
        peak = 0;
        return result;
    }
}
