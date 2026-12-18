package com.xj.winemu.storage;

import android.util.Log;

/**
 * BhSdWriteFix — makes large Steam downloads to an exFAT/FAT microSD card fast
 * and stops them from being cancelled as "stalled".
 *
 * GameHub's native Steam client (libsteamkit_core.so) sizes every depot file to
 * its final length and then writes its chunks in random order. exFAT/FAT cannot
 * hold sparse files, so the kernel zero-fills each gap first: every byte
 * reaches the card about twice, and single writes block for minutes while the
 * byte counter stands still. See native/bh_sd_write_fix.c for the trace and
 * the mechanism.
 *
 * {@link #install()} loads libbhsdwritefix.so, which redirects only
 * libsteamkit_core.so's own file imports. Each new large depot file is written
 * to a staging file on internal storage, then copied to the card in one
 * sequential pass when the downloader fsyncs it; partial files survive a pause
 * or restart and are re-attached on resume. When internal space is short it
 * falls back to deferring the file's growth until close. Internal-storage
 * installs are untouched. Injected right after GameHub loads
 * libsteamkit_core.so, before the Steam bridge exists, by
 * scripts/apply_sd_write_patches.py.
 *
 * Fail-soft: any error leaves stock behaviour (slow, but correct) in place.
 */
public final class BhSdWriteFix {
    private static final String TAG = "BhSdWriteFix";
    private static volatile boolean attempted;
    private static volatile boolean active;

    /** SD writes finished this recently still count as progress. */
    private static final long RECENT_WRITE_MS = 2 * 60 * 1000L;
    /** One write blocked longer than this (with nothing else completing) is a hang. */
    private static final long MAX_BLOCKED_WRITE_MS = 45 * 60 * 1000L;
    private static long lastHoldLogMs;

    private BhSdWriteFix() {}

    /** Called from the Steam bridge factory; idempotent and never throws. */
    public static void install() {
        if (attempted) return;
        synchronized (BhSdWriteFix.class) {
            if (attempted) return;
            attempted = true;
        }
        try {
            System.loadLibrary("bhsdwritefix");
            int n = nativeInstall();
            if (n > 0) {
                active = true;
                Log.i(TAG, "SD write fix active (" + n + " slots hooked in libsteamkit_core)");
            } else {
                Log.w(TAG, "SD write fix NOT active (code " + n
                        + "); SD downloads keep the stock zero-fill");
            }
        } catch (Throwable t) {
            Log.w(TAG, "SD write fix unavailable; stock behaviour kept", t);
        }
    }

    /**
     * Asked by GameHub's Steam stall watchdog (injected at the head of the
     * method that decides a download "made no progress for too long").
     * Returns true to skip that verdict while the SD card is still writing
     * this download's data: copying a finished multi-GB file from staging, or
     * (without staging) a write that makes exFAT zero-fill a gap, can take
     * longer than the watchdog's 5 minutes while the byte counter stands still.
     * A download with no SD write activity is judged exactly as stock.
     */
    public static boolean holdStallWatchdog() {
        if (!active) return false;
        try {
            boolean busy = nativeWriterBusy(RECENT_WRITE_MS, MAX_BLOCKED_WRITE_MS);
            if (busy) {
                long now = android.os.SystemClock.elapsedRealtime();
                if (now - lastHoldLogMs > 60_000L) {
                    lastHoldLogMs = now;
                    Log.i(TAG, "stall watchdog held: SD card still writing");
                }
            }
            return busy;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * {deferred preallocations, sizes applied at close, bytes of zero-fill
     * avoided, files staged, files copied to the card, bytes copied, staging
     * files re-attached on resume}.
     */
    public static long[] stats() {
        try {
            return nativeStats();
        } catch (Throwable t) {
            return new long[7];
        }
    }

    private static native int nativeInstall();

    private static native long[] nativeStats();

    private static native boolean nativeWriterBusy(long recentMs, long maxBlockedMs);
}
