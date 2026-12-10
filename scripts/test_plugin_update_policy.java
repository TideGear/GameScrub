// Plain-JVM test of BhPluginUpdateGuard.Policy.decide: the whole "block or allow"
// rule set, with no Android on the classpath.
//
//   javac -nowarn -d out -cp <android.jar> extension/BhPluginUpdateGuard.java \
//         extension/BhPluginShadow.java scripts/test_plugin_update_policy.java
//   java  -cp out com.xj.winemu.vibration.PolicyTest
//
// Lives in the guard's package only to reach the package-private Policy class.
package com.xj.winemu.vibration;

final class PolicyTest {
    static int failures = 0;

    static void check(String name, String expected, String actual) {
        boolean ok = expected.equals(actual);
        if (!ok) failures++;
        System.out.printf("%-4s %-62s -> %s%n", ok ? "ok" : "FAIL", name, actual);
        if (!ok) System.out.println("       expected: " + expected);
    }

    // decide(routine, userAllows, installed{ver,schema}, filesPresent, remote{ver,schema}, expected, active)
    static String d(boolean routine, boolean allows, int[] inst, boolean files,
                    int[] rem, long expected, boolean active) {
        String r = BhPluginUpdateGuard.Policy.decide(
                routine, allows, inst, files, rem, expected, active);
        return BhPluginUpdateGuard.Policy.BLOCK.equals(r) ? "BLOCK" : "allow: " + r;
    }

    public static void main(String[] a) {
        final int[] i110 = {110, 8};
        final int[] r111 = {111, 8};
        final int[] r110 = {110, 8};
        final int[] r111s9 = {111, 9};

        // The case the feature exists for: working shadow on 110, server offers 111.
        check("block: shadow active on 110, server offers 111 (cut for 110)", "BLOCK",
                d(true, false, i110, true, r111, 110, true));

        // The two flaws found in testing.
        check("allow: blank-argument repair request", "allow: repair/install request (blank argument)",
                d(false, false, i110, true, r111, 110, true));
        check("allow: GameScrub upgraded ahead of the plugin (cut for 111)",
                "allow: the version this build was cut for",
                d(true, false, i110, true, r111, 111, false));

        // Never block what the new GameHub requires.
        check("allow: schema 8 -> 9 is a contract change", "allow: schema change; the update is required",
                d(true, false, i110, true, r111s9, 110, true));

        // Nothing to protect.
        check("allow: shadow not active on installed plugin",
                "allow: shadow is not active on the installed plugin",
                d(true, false, i110, true, r111, 110, false));

        // User escape hatch.
        check("allow: user turned updates on", "allow: allowed by the user's setting",
                d(true, true, i110, true, r111, 110, true));

        // First install / damaged install.
        check("allow: no identity record", "allow: no installed plugin",
                d(true, false, null, true, r111, 110, true));
        check("allow: record present but base.apk missing", "allow: no installed plugin",
                d(true, false, i110, false, r111, 110, true));

        // Idempotence.
        check("allow: server offers what is installed", "allow: already the installed version",
                d(true, false, i110, true, r110, 110, true));

        // Order: a repair request wins even over everything else being blockable.
        check("allow: repair beats an otherwise-blockable update",
                "allow: repair/install request (blank argument)",
                d(false, false, i110, true, r111, 110, true));

        // Request classification (noteRequest). The request method is a suspend
        // function: on resumption it is re-entered with three nulls, which must
        // NOT overwrite the verdict of the call that started the request.
        BhPluginUpdateGuard.noteRequest("pcengine", "8", "110");
        check("request: fresh routine check is routine", "true",
                String.valueOf(BhPluginUpdateGuard.lastRequestWasRoutine()));
        BhPluginUpdateGuard.noteRequest(null, null, null);
        check("request: resumption (3 nulls) keeps routine", "true",
                String.valueOf(BhPluginUpdateGuard.lastRequestWasRoutine()));
        BhPluginUpdateGuard.noteRequest("pcengine", "8", "");
        check("request: fresh repair (blank version) is not routine", "false",
                String.valueOf(BhPluginUpdateGuard.lastRequestWasRoutine()));
        BhPluginUpdateGuard.noteRequest(null, null, null);
        check("request: resumption (3 nulls) keeps repair", "false",
                String.valueOf(BhPluginUpdateGuard.lastRequestWasRoutine()));
        BhPluginUpdateGuard.noteRequest("pcengine", "8", null);
        check("request: fresh call with a null version is not routine", "false",
                String.valueOf(BhPluginUpdateGuard.lastRequestWasRoutine()));
        BhPluginUpdateGuard.noteRequest("pcengine", "8", "110");
        BhPluginUpdateGuard.noteRequest(null, null, null);
        BhPluginUpdateGuard.noteRequest(null, null, null);
        check("request: repeated resumptions still keep routine", "true",
                String.valueOf(BhPluginUpdateGuard.lastRequestWasRoutine()));

        // Exhaustive sweep: BLOCK must be reachable ONLY via the one all-true path.
        int blocks = 0, combos = 0;
        for (int m = 0; m < 128; m++) {
            boolean routine = (m & 1) != 0, allows = (m & 2) != 0, files = (m & 4) != 0;
            boolean active = (m & 8) != 0, haveInst = (m & 16) != 0;
            boolean sameSchema = (m & 32) != 0, cutForRemote = (m & 64) != 0;
            int[] inst = haveInst ? i110 : null;
            int[] rem = sameSchema ? r111 : r111s9;
            long exp = cutForRemote ? 111 : 110;
            combos++;
            if ("BLOCK".equals(d(routine, allows, inst, files, rem, exp, active))) {
                blocks++;
                boolean expectBlock = routine && !allows && files && active && haveInst
                        && sameSchema && !cutForRemote;
                if (!expectBlock) { failures++; System.out.println("FAIL unexpected BLOCK at mask " + m); }
            }
        }
        check("sweep: " + combos + " combinations, exactly 1 blocks", "1", String.valueOf(blocks));

        System.out.println(failures == 0 ? "\nALL PASS" : "\n" + failures + " FAILURE(S)");
        System.exit(failures == 0 ? 0 : 1);
    }
}
