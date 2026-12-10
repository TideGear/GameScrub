package com.xj.winemu.vibration;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.ArrayList;
import java.util.List;

/**
 * BhPluginUpdateGuard — holds back same-schema PC-engine plugin updates.
 *
 * Why this exists
 * ---------------
 * GameHub's launch path asks the server for a newer plugin
 * ({@code game/mobile/v1/plugin/latest?plugin_name=pcengine&schema_version=N&
 * plugin_version=<installed>}) and downloads whatever comes back, even when the
 * installed plugin is perfectly {@code Ready}. So the plugin changes underneath
 * the user between GameHub releases: 6.3.1 went 107 -> 108, and 6.3.2 went
 * 109 -> 110, each on the same base and the same schema.
 *
 * GameScrub's shadow dex is cut against one exact plugin. When the host swaps
 * it, BhPluginShadow's compatibility probe correctly refuses the stale shadow,
 * and that costs TWO things at once: dual-motor rumble, and the plugin-side
 * privacy stubs (the playtime heartbeat carrying the Steam ID64, the
 * device-perf upload). Neither is recoverable without a rebuild.
 *
 * What this does
 * --------------
 * scripts/apply_plugin_update_guard_patches.py injects two calls into the host's
 * update check: one at the top of the request (noteRequest, to tell a routine
 * check from a repair), and one right after it unwraps the server's update
 * record:
 *
 *     record = BhPluginUpdateGuard.filter(record)
 *
 * Returning null is exactly what the server's own "no update" answer produces,
 * so the host takes its stock "nothing to do" exit; no new code path.
 *
 * When it blocks (all must hold)
 * ------------------------------
 *   - the request was a routine check (all three arguments present);
 *   - the user has not turned on "Allow PC engine plugin updates";
 *   - an installed plugin exists (identity record + base.apk both present);
 *   - the server's schemaVersion EQUALS the installed one;
 *   - the server's versionCode differs from the installed one;
 *   - it is NOT the version this build's shadow was cut for;
 *   - the shadow is currently ACTIVE on the installed plugin.
 * The last two are what make the guard safe across GameScrub upgrades: a build cut
 * for plugin 111 must be allowed to pull 111, and a shadow that is not working
 * has nothing worth protecting.
 *
 * What it never blocks
 * --------------------
 *   - a repair or first-install request (a blank argument): the engine would
 *     not run at all, and a broken install's "please reinstall or update it"
 *     must be able to succeed;
 *   - a schemaVersion change: the new GameHub rejects the old contract
 *     outright, so blocking would break PC games;
 *   - anything it cannot read confidently. EVERY failure path returns the
 *     record unchanged, i.e. stock behaviour. This class can fail open, never
 *     closed: a bug here costs the user a re-cut, never a broken launch.
 *
 * Cross-process state
 * -------------------
 * The host's update check runs in whichever process launches the game, while the
 * switch lives in the settings Activity. SharedPreferences is not coherent
 * across processes (the shadow-status banner bug taught that), so both pieces
 * of state are plain files in the app's filesDir.
 */
public final class BhPluginUpdateGuard {

    private static final String TAG = "BhPluginUpdate";

    private static final String IDENTITY_FILE = "pc_engine_active_plugin_identity";
    private static final String PLUGIN_APK =
            "plugins/com.xiaoji.egggame.plugin.pcengine/base.apk";
    private static final String PLUGIN_NAME = "pcengine";

    /** Presence = the user allows plugin updates. Absent = blocked (default). */
    private static final String ALLOW_FILE = "bh_allow_plugin_updates";
    /** Content = the remote versionCode the user was last told about. */
    private static final String NOTIFIED_FILE = "bh_plugin_update_notified";

    private BhPluginUpdateGuard() {}

    // ─────────────────────────────────────────────────────────────────────
    // Smali entry
    // ─────────────────────────────────────────────────────────────────────

    /**
     * @param record the host's update record (R8-renamed class), or null.
     * @return {@code record} to let the host proceed, or null to suppress it.
     */
    /**
     * Smali entry #1, at the top of the host's plugin/latest request. Records
     * whether this is a routine "is there a newer one" check.
     *
     * A routine check carries all three arguments (plugin name, installed
     * version, schema). The host sends the SAME request with the installed
     * version blank when it has no usable plugin: first install, a schema change,
     * or a broken install whose launch reported "please reinstall or update it".
     * That request is the host repairing itself, and blocking it would trap the
     * user on a plugin that cannot run. The argument order is not assumed: any
     * blank argument makes it a repair request.
     */
    public static void noteRequest(String a, String b, String c) {
        // The request method is a Kotlin suspend function. When its network call
        // suspends and later resumes, the runtime re-enters it with ALL THREE
        // arguments null (the real ones live in the saved continuation). Treating
        // those nulls as "blank" overwrote every routine check as a repair and
        // left the guard unable to block anything. A genuine call always carries
        // the plugin name, so an all-null call is a resumption: keep the verdict
        // from the call that started this request.
        boolean resumption = a == null && b == null && c == null;
        if (!resumption) sRoutineCheck = notBlank(a) && notBlank(b) && notBlank(c);
        try {
            // One line per request keeps the classification auditable from
            // logcat. try/catch: this class is also run on a plain JVM in tests.
            Log.i(TAG, "plugin check args=[" + a + "][" + b + "][" + c + "]"
                    + (resumption ? " (resumption; verdict kept)" : "")
                    + " routine=" + sRoutineCheck);
        } catch (Throwable ignored) {
        }
    }

    /** Test seam: the classification of the most recent genuine request. */
    static boolean lastRequestWasRoutine() {
        return sRoutineCheck;
    }

    private static boolean notBlank(String s) {
        return s != null && !s.trim().isEmpty();
    }

    /** Written by noteRequest, read by filter; fails open (false = allow). */
    private static volatile boolean sRoutineCheck = false;

    public static Object filter(Object record) {
        if (record == null) return null;
        try {
            Context ctx = currentApplication();
            if (ctx == null) return record;

            int[] remote = readRemote(record);
            if (remote == null) {
                Log.w(TAG, "could not read the server's update record; allowing");
                return record;
            }
            int[] installed = readInstalled(ctx);
            String verdict = Policy.decide(
                    sRoutineCheck,
                    isAllowed(ctx),
                    installed,
                    new File(ctx.getFilesDir(), PLUGIN_APK).isFile(),
                    remote,
                    BhPluginShadow.getExpectedPluginVersionCode(),
                    installed != null
                            && BhPluginShadow.isActiveFor(ctx, installed[0]));
            if (!Policy.BLOCK.equals(verdict)) {
                Log.i(TAG, "allowing plugin v" + remote[0] + ": " + verdict);
                return record;
            }
            Log.w(TAG, "BLOCKED plugin update v" + installed[0] + " -> v"
                    + remote[0] + " (schema " + remote[1]
                    + "): keeping the version the shadow is working on");
            notifyOnce(ctx, remote[0]);
            return null;
        } catch (Throwable t) {
            Log.w(TAG, "guard failed; allowing the update", t);
            return record;
        }
    }

    /**
     * The whole decision, as a pure function with no Android types so it can be
     * exercised on a plain JVM. Returns {@link #BLOCK}, or the reason to allow.
     * Every branch except the last allows: the guard fails open.
     */
    static final class Policy {
        static final String BLOCK = "block";

        static String decide(boolean routineCheck, boolean userAllows,
                             int[] installed, boolean pluginFilesPresent,
                             int[] remote, long expectedVersion,
                             boolean shadowActiveOnInstalled) {
            if (!routineCheck) return "repair/install request (blank argument)";
            if (userAllows) return "allowed by the user's setting";
            if (installed == null || !pluginFilesPresent) return "no installed plugin";
            if (remote[1] != installed[1]) return "schema change; the update is required";
            if (remote[0] == installed[0]) return "already the installed version";
            if (remote[0] == expectedVersion) return "the version this build was cut for";
            if (!shadowActiveOnInstalled) return "shadow is not active on the installed plugin";
            return BLOCK;
        }
    }

    // ─────────────────────────────────────────────────────────────────────
    // Setting (read by the settings Activity too)
    // ─────────────────────────────────────────────────────────────────────

    public static boolean isAllowed(Context ctx) {
        try {
            return new File(ctx.getFilesDir(), ALLOW_FILE).isFile();
        } catch (Throwable t) {
            return false;
        }
    }

    public static void setAllowed(Context ctx, boolean allow) {
        try {
            File f = new File(ctx.getFilesDir(), ALLOW_FILE);
            if (allow) {
                if (!f.isFile()) {
                    try (FileOutputStream out = new FileOutputStream(f)) {
                        out.write('1');
                    }
                }
                // Re-arm the toast so the next blocked update is announced
                // again after the user turns blocking back on.
                new File(ctx.getFilesDir(), NOTIFIED_FILE).delete();
            } else {
                f.delete();
            }
        } catch (Throwable t) {
            Log.w(TAG, "could not persist the allow-updates setting", t);
        }
    }

    // ─────────────────────────────────────────────────────────────────────
    // Reading the two versions
    // ─────────────────────────────────────────────────────────────────────

    /**
     * {versionCode, schemaVersion} from the server's record, or null.
     *
     * The record's class is R8-renamed, so its fields cannot be named. The
     * server's JSON is (update_type, plugin_name, plugin_version,
     * schema_version, apk_url, ...) and the generated class keeps that order, so
     * find the "pcengine" string and read the two after it. Anchoring on the
     * plugin-name VALUE rather than on a position means a re-ordered or
     * extended record fails to match instead of mis-reading.
     */
    private static int[] readRemote(Object record) throws Exception {
        List<String> vals = new ArrayList<>();
        for (Field f : record.getClass().getDeclaredFields()) {
            if (Modifier.isStatic(f.getModifiers()) || f.getType() != String.class) {
                continue;
            }
            f.setAccessible(true);
            vals.add((String) f.get(record));
        }
        int i = vals.indexOf(PLUGIN_NAME);
        if (i < 0 || i + 2 >= vals.size()) return null;
        int version = leadingInt(vals.get(i + 1));
        int schema = leadingInt(vals.get(i + 2));
        if (version <= 0 || version > 99999 || schema <= 0 || schema > 999) {
            return null;
        }
        return new int[] {version, schema};
    }

    private static int[] readInstalled(Context ctx) {
        String v = identityField(ctx, "versionCode=");
        String s = identityField(ctx, "schemaVersion=");
        int version = leadingInt(v);
        int schema = leadingInt(s);
        return (version > 0 && schema > 0) ? new int[] {version, schema} : null;
    }

    private static String identityField(Context ctx, String prefix) {
        try {
            File f = new File(ctx.getFilesDir(), IDENTITY_FILE);
            if (!f.isFile()) return null;
            byte[] buf = new byte[(int) Math.min(f.length(), 8192L)];
            try (InputStream in = new FileInputStream(f)) {
                int n = in.read(buf);
                if (n <= 0) return null;
                for (String line : new String(buf, 0, n, "UTF-8").split("\n")) {
                    line = line.trim();
                    if (line.startsWith(prefix)) {
                        return line.substring(prefix.length()).trim();
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "could not read " + prefix + " from the identity record", t);
        }
        return null;
    }

    /** "110" -> 110, "110-8" -> 110, junk -> -1. */
    private static int leadingInt(String s) {
        if (s == null) return -1;
        int end = 0;
        while (end < s.length() && Character.isDigit(s.charAt(end))) end++;
        if (end == 0 || end > 6) return -1;
        try {
            return Integer.parseInt(s.substring(0, end));
        } catch (NumberFormatException e) {
            return -1;
        }
    }

    // ─────────────────────────────────────────────────────────────────────
    // Telling the user, once per blocked version
    // ─────────────────────────────────────────────────────────────────────

    private static void notifyOnce(final Context ctx, int remoteVersion) {
        try {
            File mark = new File(ctx.getFilesDir(), NOTIFIED_FILE);
            String already = readSmallFile(mark);
            String now = String.valueOf(remoteVersion);
            if (now.equals(already)) return;
            try (FileOutputStream out = new FileOutputStream(mark)) {
                out.write(now.getBytes("UTF-8"));
            }
            final String msg = "GameScrub held back a PC engine plugin update (v"
                    + remoteVersion + ") to keep dual-motor rumble and privacy "
                    + "protections working. To install it anyway, turn on \"Allow "
                    + "PC engine plugin updates\" in PC Vibration Settings.";
            new Handler(Looper.getMainLooper()).post(new Runnable() {
                @Override public void run() {
                    try {
                        Toast.makeText(ctx, msg, Toast.LENGTH_LONG).show();
                    } catch (Throwable ignored) {
                        // A missed toast must never matter.
                    }
                }
            });
        } catch (Throwable t) {
            Log.w(TAG, "could not announce the blocked update", t);
        }
    }

    private static String readSmallFile(File f) {
        try {
            if (!f.isFile()) return null;
            byte[] buf = new byte[(int) Math.min(f.length(), 64L)];
            try (InputStream in = new FileInputStream(f)) {
                int n = in.read(buf);
                return n > 0 ? new String(buf, 0, n, "UTF-8").trim() : null;
            }
        } catch (Throwable t) {
            return null;
        }
    }

    /** ActivityThread.currentApplication(), reflectively (no host deps). */
    private static Context currentApplication() {
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Method m = at.getMethod("currentApplication");
            return (Context) m.invoke(null);
        } catch (Throwable t) {
            return null;
        }
    }
}
