// Frame generation's choice (FrameGenChoice) on the JVM (tests/test_frame_generation_choice.py): the lists, the host's switches, and the move from the older on / off
// switch; prints "ok <n>" or throws
package dev.peanuts.app;

import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;
import java.util.TreeMap;

public final class FrameGenChoiceJvmTest {
    private static int n;

    private static void eq(Object want, Object got) {
        n++;
        if (!String.valueOf(want).equals(String.valueOf(got))) throw new AssertionError("\nwant: " + want + "\n got: " + got);
    }

    private static Map<String, Object> prefs(Object... kv) {
        Map<String, Object> m = new HashMap<>();
        for (int i = 0; i < kv.length; i += 2) m.put((String) kv[i], kv[i + 1]);
        return m;
    }

    public static void main(String[] a) {
        // ---- the lists: ZeroFG only in a build that has it ----
        eq("[0, 1, 2]", Arrays.toString(FrameGenChoice.offered(true)));
        eq("[0, 2]", Arrays.toString(FrameGenChoice.offered(false)));
        eq("[Off, ZeroFG (built in), LSFG (needs your Lossless.dll)]", Arrays.toString(FrameGenChoice.labels(true)));
        eq("[Off, LSFG (needs your Lossless.dll)]", Arrays.toString(FrameGenChoice.labels(false)));
        eq(2, FrameGenChoice.index(FrameGenChoice.LSFG, true));
        eq(1, FrameGenChoice.index(FrameGenChoice.LSFG, false));
        eq(0, FrameGenChoice.index(FrameGenChoice.ZEROFG, false));
        // a stored value as the build runs it
        eq(FrameGenChoice.ZEROFG, FrameGenChoice.valid(FrameGenChoice.ZEROFG, true));
        eq(FrameGenChoice.LSFG, FrameGenChoice.valid(FrameGenChoice.ZEROFG, false));
        eq(FrameGenChoice.OFF, FrameGenChoice.valid(7, true));
        eq(FrameGenChoice.OFF, FrameGenChoice.valid(-1, true));

        // ---- the host's switches: Off is DM_LSFG=0; ZeroFG and LSFG each name their generator, so LSFG never falls back to ZeroFG ----
        eq("[DM_LSFG=0]", FrameGenChoice.env(FrameGenChoice.OFF));
        eq("[DM_LSFG=1, DM_FG_BACKEND=zerofg]", FrameGenChoice.env(FrameGenChoice.ZEROFG));
        eq("[DM_LSFG=1, DM_FG_BACKEND=lsfg]", FrameGenChoice.env(FrameGenChoice.LSFG));
        eq(null, FrameGenChoice.backend(FrameGenChoice.OFF));
        eq("ZeroFG", FrameGenChoice.running("zerofg"));
        eq("LSFG", FrameGenChoice.running("lsfg"));
        eq(null, FrameGenChoice.running(""));
        eq(null, FrameGenChoice.running(null));

        // ---- the stats page's pill names the generator the host runs ----
        eq("FG off", FrameGenChoice.pill(false, "zerofg", 0, 2));
        eq("ZeroFG 2×", FrameGenChoice.pill(true, "zerofg", 0, 2));
        eq("LSFG 3×", FrameGenChoice.pill(true, "lsfg", 0, 3));
        eq("LSFG 60", FrameGenChoice.pill(true, "lsfg", 60, 2));
        eq("FG 2×", FrameGenChoice.pill(true, "", 0, 2));   // an older host, or none running yet
        eq("FG 90", FrameGenChoice.pill(true, null, 90, 2));

        // ---- the move from the older on / off switch ----
        Map<String, Object> old = prefs("lsfg", true, "lsfg@0100000000010000", false, "lsfg@01007EF00011E000", true, "lsfg_mult", 3, "lsfg_flow", 50, "ndsr_choice2", 4);
        eq("{fg_choice=2, fg_choice@0100000000010000=0, fg_choice@01007EF00011E000=2}", new TreeMap<>(FrameGenChoice.migrate(old, true, true)));   // with a DLL: LSFG
        eq("{fg_choice=1, fg_choice@0100000000010000=0, fg_choice@01007EF00011E000=1}", new TreeMap<>(FrameGenChoice.migrate(old, false, true)));  // without: ZeroFG
        eq("{fg_choice=2, fg_choice@0100000000010000=0, fg_choice@01007EF00011E000=2}", new TreeMap<>(FrameGenChoice.migrate(old, false, false))); // no ZeroFG built: LSFG, as it ran
        eq("[lsfg, lsfg@0100000000010000, lsfg@01007EF00011E000]", new java.util.TreeSet<>(FrameGenChoice.oldKeys(old)).toString());   // the settings stay
        eq("{}", FrameGenChoice.migrate(prefs("lsfg", false, "fg_choice", 1), true, true));   // a choice already made wins
        eq("{}", FrameGenChoice.migrate(prefs("lsfg_target", 60), true, true));   // nothing to move
        eq("{fg_choice=0}", FrameGenChoice.migrate(prefs("lsfg", false), true, true));   // off stays Off
        System.out.println("ok " + n);
    }
}
