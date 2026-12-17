package com.xj.winemu.storage;

import android.util.Log;

/**
 * BhSdWriteFix — makes large Steam downloads to an exFAT/FAT microSD card
 * write each byte once instead of twice.
 *
 * GameHub's native Steam client (libsteamkit_core.so) sizes every depot file
 * to its final length before downloading into it. exFAT/FAT cannot hold sparse
 * files, so the kernel writes the whole length in zeros first. On a 100 GB game
 * the card spends long stretches zero-filling multi-GB pack files while the
 * network sits idle, and the stalled CDN connections make the download stop.
 * See native/bh_sd_write_fix.c for the measurements and the mechanism.
 *
 * {@link #install()} loads libbhsdwritefix.so, which redirects only
 * libsteamkit_core.so's own ftruncate64/close imports: a file's growth on
 * removable storage is deferred, then applied at close if the chunks did not
 * already reach it. Internal storage is untouched. Injected right after GameHub
 * loads libsteamkit_core.so, before the Steam bridge exists, by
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
     * this download's data: on exFAT a single write that lands past a file's
     * current end zero-fills the gap first, which can take longer than the
     * watchdog's 5 minutes on multi-GB pack files while the byte counter stands
     * still. A download with no SD write activity is judged exactly as stock.
     */
    public static boolean holdStallWatchdog() {
        if (!active) return false;
        try {
            boolean busy = nativeWriterBusy(RECENT_WRITE_MS, MAX_BLOCKED_WRITE_MS);
            if (busy) {
                long now = android.os.SystemClock.elapsedRealtime();
                if (now - lastHoldLogMs > 60_000L) {
                    lastHoldLogMs = now;
                    Log.i(TAG, "stall watchdog held: SD card still writing (exFAT gap fill)");
                }
            }
            return busy;
        } catch (Throwable t) {
            return false;
        }
    }

    /** {deferred preallocations, sizes applied at close, bytes of zero-fill avoided}. */
    public static long[] stats() {
        try {
            return nativeStats();
        } catch (Throwable t) {
            return new long[] {0, 0, 0};
        }
    }

    private static native int nativeInstall();

    private static native long[] nativeStats();

    private static native boolean nativeWriterBusy(long recentMs, long maxBlockedMs);
}
