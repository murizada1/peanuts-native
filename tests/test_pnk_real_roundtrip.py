# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 davdxpx
"""End-to-end roundtrip tests packing real peanuts-kits fixtures with kitctl and exercising PnkStore + ShaderLibs on JVM."""

from __future__ import annotations

import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PNK_NATIVE_JAVA = ROOT / "app/src/main/java/dev/peanuts/build/PnkNative.java"
PNK_IMPORTER_JAVA = ROOT / "app/src/main/java/dev/peanuts/build/PnkImporter.java"
PNK_STORE_JAVA = ROOT / "app/src/main/java/dev/peanuts/build/PnkStore.java"
SHADER_LIBS_JAVA = ROOT / "app/src/main/java/dev/peanuts/app/ShaderLibs.java"

PEANUTS_KITS = Path(r"D:\David\Development\OpenSource\peanuts-kits")
KITCTL = PEANUTS_KITS / "tools/kitctl/target/release/kitctl.exe"
KITS_DIR = PEANUTS_KITS / "kits"

REAL_TIDS = (
    "0100152000022000",  # MK8D: multi-version, shader_optional.tsv, profile/patches.tsv
    "0100000000010000",  # SMO: seeds/vk_prewarm.bin, profile/smoke.tsv
    "01006F8002326000",  # ACNH: nested profile/speedfix60/{main.tsv,romfs.tsv,NOTICE.md}
    "0100633007D48000",  # Hollow Knight: standard indie profile/game.tsv + shaders/base/
)

# Reuse minimal org.json and android.content.Context shims from test_pnk_importer.py.
sys.path.insert(0, str(ROOT / "tests"))
import test_pnk_importer as imp_test  # noqa: E402

ROUNDTRIP_JAVA = r"""package dev.peanuts.build;

import android.content.Context;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.TreeMap;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

public final class PnkRealRoundtripDriver {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[1 << 15];
        for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        return out.toByteArray();
    }

    private static Map<String, String> readKitMeta(File pnk) throws IOException {
        Map<String, String> meta = new HashMap<>();
        try (ZipFile zip = new ZipFile(pnk)) {
            ZipEntry entry = zip.getEntry("kit.toml");
            check(entry != null, "kit.toml missing in " + pnk);
            String text;
            try (InputStream in = zip.getInputStream(entry)) {
                text = new String(readAll(in), StandardCharsets.UTF_8);
            }
            String section = "";
            for (String raw : text.split("\n", -1)) {
                String line = raw.trim();
                if (line.isEmpty() || line.startsWith("#")) continue;
                if (line.startsWith("[") && line.endsWith("]")) {
                    section = line.substring(1, line.length() - 1).trim();
                    continue;
                }
                if (!section.isEmpty()) continue;
                int eq = line.indexOf('=');
                if (eq <= 0) continue;
                String k = line.substring(0, eq).trim();
                String v = line.substring(eq + 1).trim();
                if (v.length() >= 2 && v.startsWith("\"") && v.endsWith("\"")) {
                    v = v.substring(1, v.length() - 1);
                }
                meta.put(k, v);
            }
        }
        return meta;
    }

    private static String jsonEsc(String s) {
        return s.replace("\\", "\\\\").replace("\"", "\\\"");
    }

    private static PnkImporter zipBackend(String tierWire, int tierLevel, String sigState) {
        return new PnkImporter(new PnkImporter.Backend() {
            @Override public String probeKit(String pnkPath) {
                try {
                    Map<String, String> m = readKitMeta(new File(pnkPath));
                    String id = m.getOrDefault("id", "peanuts/unknown");
                    String tid = m.getOrDefault("title_id", "0000000000000000").toUpperCase(Locale.ROOT);
                    String name = m.getOrDefault("name", tid);
                    String ver = m.getOrDefault("version", "1.0.0");
                    return "{\"ok\":true,\"id\":\"" + jsonEsc(id)
                            + "\",\"title_id\":\"" + jsonEsc(tid)
                            + "\",\"name\":\"" + jsonEsc(name)
                            + "\",\"version\":\"" + jsonEsc(ver)
                            + "\",\"summary\":null,\"authors\":[],\"license\":\"GPL-3.0-only\""
                            + ",\"engine_baseline\":4,\"engine_holds\":[],\"baseline_status\":\"in_window\""
                            + ",\"signature_state\":\"" + sigState
                            + "\",\"tier\":\"" + tierWire
                            + "\",\"tier_level\":" + tierLevel
                            + ",\"verified_key_ids\":[]"
                            + ",\"capabilities\":{\"runtime_tuning\":\"auto_allowed\",\"typed_patches\":\"not_requested\","
                            + "\"raw_code_cuts\":\"not_requested\",\"content_recipes\":\"not_requested\","
                            + "\"native_screen_fill\":\"not_requested\",\"custom_readers\":\"not_requested\","
                            + "\"anchors\":\"not_requested\",\"allow_raw_code_cuts\":false,\"raw_code_cuts_require_opt_in\":false}"
                            + ",\"modules\":{},\"compat_status\":\"playable\",\"compat_confidence\":\"device-verified\""
                            + ",\"has_runtime_profile\":false,\"has_patches\":false,\"has_anchors\":false}";
                } catch (IOException e) {
                    return "{\"ok\":false,\"error_code\":\"io\",\"error\":\"" + jsonEsc(String.valueOf(e.getMessage())) + "\"}";
                }
            }

            @Override public String installKit(String pnkPath, String destDir, boolean allowTier2) {
                try {
                    File pnk = new File(pnkPath);
                    File dest = new File(destDir);
                    Map<String, String> m = readKitMeta(pnk);
                    String id = m.getOrDefault("id", "peanuts/unknown");
                    String tid = m.getOrDefault("title_id", "0000000000000000").toUpperCase(Locale.ROOT);
                    String ver = m.getOrDefault("version", "1.0.0");
                    int count = 0;
                    String rootCanon = dest.getCanonicalPath();
                    String prefix = rootCanon.endsWith(File.separator) ? rootCanon : rootCanon + File.separator;
                    Files.createDirectories(dest.toPath());
                    try (ZipFile zip = new ZipFile(pnk)) {
                        for (Enumeration<? extends ZipEntry> en = zip.entries(); en.hasMoreElements(); ) {
                            ZipEntry e = en.nextElement();
                            if (e.isDirectory()) continue;
                            File out = new File(dest, e.getName());
                            if (!out.getCanonicalPath().startsWith(prefix)) {
                                throw new IOException("Zip entry escapes dest: " + e.getName());
                            }
                            Files.createDirectories(out.getParentFile().toPath());
                            try (InputStream in = zip.getInputStream(e)) {
                                Files.write(out.toPath(), readAll(in));
                            }
                            count++;
                        }
                    }
                    return "{\"ok\":true,\"id\":\"" + jsonEsc(id)
                            + "\",\"title_id\":\"" + jsonEsc(tid)
                            + "\",\"version\":\"" + jsonEsc(ver)
                            + "\",\"tier\":\"" + tierWire
                            + "\",\"tier_level\":" + tierLevel
                            + ",\"extracted_files\":" + count
                            + ",\"profile_bin_path\":null,\"profile_bin_bytes\":0,\"engine_baseline\":4}";
                } catch (IOException e) {
                    return "{\"ok\":false,\"error_code\":\"io\",\"error\":\"" + jsonEsc(String.valueOf(e.getMessage())) + "\"}";
                }
            }

            @Override public String compileProfile(String rt, String out) { return ""; }
            @Override public String diffKitImpact(String pnkPath, String cur) { return ""; }
        });
    }

    private static Map<String, byte[]> snapshot(File dir) throws IOException {
        Map<String, byte[]> map = new TreeMap<>();
        if (!dir.isDirectory()) return map;
        walk(dir, dir, map);
        return map;
    }

    private static void walk(File root, File cur, Map<String, byte[]> map) throws IOException {
        File[] children = cur.listFiles();
        if (children == null) return;
        Arrays.sort(children);
        for (File c : children) {
            if (c.isDirectory()) walk(root, c, map);
            else {
                String rel = root.toPath().relativize(c.toPath()).toString().replace(File.separatorChar, '/');
                map.put(rel, Files.readAllBytes(c.toPath()));
            }
        }
    }

    private static void assertSnapshotsEqual(Map<String, byte[]> expected, Map<String, byte[]> actual, String label) {
        check(expected.keySet().equals(actual.keySet()),
                label + ": keys differ: expected=" + expected.keySet() + " actual=" + actual.keySet());
        for (String k : expected.keySet()) {
            check(Arrays.equals(expected.get(k), actual.get(k)), label + ": bytes differ for " + k);
        }
    }

    private static void assertNoLeaks(File gameDir, String label) throws IOException {
        check(!new File(gameDir, "shaders").exists(), label + ": shaders/ dir must not exist in game root");
        Map<String, byte[]> files = snapshot(gameDir);
        for (String rel : files.keySet()) {
            String lower = rel.toLowerCase(Locale.ROOT);
            check(!lower.endsWith(".py"), label + ": .py leaked: " + rel);
            check(!lower.endsWith("profile.bin"), label + ": profile.bin leaked: " + rel);
            check(!lower.endsWith(".installed.json"), label + ": .installed.json leaked: " + rel);
            check(!lower.endsWith(".toml"), label + ": .toml leaked: " + rel);
        }
    }

    private static void createZip(File out, Map<String, byte[]> entries) throws IOException {
        try (ZipOutputStream zos = new ZipOutputStream(Files.newOutputStream(out.toPath()))) {
            for (Map.Entry<String, byte[]> e : entries.entrySet()) {
                zos.putNextEntry(new ZipEntry(e.getKey()));
                zos.write(e.getValue());
                zos.closeEntry();
            }
        }
    }

    private static void runNegativeCases(Path workDir, File pnkRoot, File repo) throws Exception {
        PnkImporter tier2Imp = zipBackend("local_unsigned", 2, "unsigned");
        String tid = "0100999900001000";
        File negBase = new File(repo, "games/" + tid);
        Files.createDirectories(negBase.toPath());
        String baseGameTsv = "title_id\t0x" + tid + "\nname\tNeg Test\nstatus\tplayable\n"
                + "romfs_marker\tData/neg.bin\nmem_reserve\t0x100000000\nmem_alias\t0x10000000\n"
                + "modules\tmain rtld sdk\ngame_env\tDM_SAFE=1\n";
        Files.writeString(new File(negBase, "game.tsv").toPath(), baseGameTsv, StandardCharsets.UTF_8);
        Files.writeString(new File(negBase, "patches.tsv").toPath(), "orig_patch\n", StandardCharsets.UTF_8);
        Map<String, byte[]> baseSnap = snapshot(negBase);

        // N1: Unsigned kit with tampered patches.tsv.
        File n1 = workDir.resolve("neg_patches.pnk").toFile();
        Map<String, byte[]> e1 = new LinkedHashMap<>();
        e1.put("kit.toml", ("format = \"pnk/1\"\nid = \"local/" + tid + "\"\ntitle_id = \"" + tid + "\"\nname = \"Neg\"\nversion = \"1.0.0\"\n").getBytes(StandardCharsets.UTF_8));
        e1.put("profile/game.tsv", baseGameTsv.getBytes(StandardCharsets.UTF_8));
        e1.put("profile/patches.tsv", "tampered_patch\n".getBytes(StandardCharsets.UTF_8));
        createZip(n1, e1);
        PnkImporter.ProbeResult p1 = tier2Imp.probeKit(n1);
        PnkStore.install(tier2Imp, p1, n1, pnkRoot, true);
        boolean threw1 = false;
        try { PnkStore.placeForPack(pnkRoot, repo, tid, true, null); } catch (IOException ex) { threw1 = true; }
        check(threw1, "N1: tampered unsigned patches.tsv must be rejected");
        check(!new File(repo, "games/" + tid + ".pnk.tmp").exists(), "N1: no .pnk.tmp");
        assertSnapshotsEqual(baseSnap, snapshot(negBase), "N1: base preserved");

        // N2: Unsigned kit with tampered CODE_KEYS row (game_env).
        File n2 = workDir.resolve("neg_codekey.pnk").toFile();
        Map<String, byte[]> e2 = new LinkedHashMap<>();
        e2.put("kit.toml", ("format = \"pnk/1\"\nid = \"local/" + tid + "\"\ntitle_id = \"" + tid + "\"\nname = \"Neg\"\nversion = \"1.0.1\"\n").getBytes(StandardCharsets.UTF_8));
        e2.put("profile/game.tsv", baseGameTsv.replace("DM_SAFE=1", "DM_EVIL=1").getBytes(StandardCharsets.UTF_8));
        createZip(n2, e2);
        PnkImporter.ProbeResult p2 = tier2Imp.probeKit(n2);
        PnkStore.install(tier2Imp, p2, n2, pnkRoot, true);
        boolean threw2 = false;
        try { PnkStore.placeForPack(pnkRoot, repo, tid, true, null); } catch (IOException ex) { threw2 = true; }
        check(threw2, "N2: tampered CODE_KEYS game_env must be rejected");
        check(!new File(repo, "games/" + tid + ".pnk.tmp").exists(), "N2: no .pnk.tmp");
        assertSnapshotsEqual(baseSnap, snapshot(negBase), "N2: base preserved");

        // N3: game.tsv outside profile/.
        File n3 = workDir.resolve("neg_gametsv_root.pnk").toFile();
        Map<String, byte[]> e3 = new LinkedHashMap<>();
        e3.put("kit.toml", ("format = \"pnk/1\"\nid = \"local/" + tid + "\"\ntitle_id = \"" + tid + "\"\nname = \"Neg\"\nversion = \"1.0.2\"\n").getBytes(StandardCharsets.UTF_8));
        e3.put("game.tsv", baseGameTsv.getBytes(StandardCharsets.UTF_8));
        createZip(n3, e3);
        boolean threw3a = false;
        try { PnkStore.kitGameTsvOf(n3); } catch (IOException ex) { threw3a = true; }
        check(threw3a, "N3: kitGameTsvOf must reject root game.tsv");
        PnkImporter.ProbeResult p3 = tier2Imp.probeKit(n3);
        PnkStore.install(tier2Imp, p3, n3, pnkRoot, true);
        boolean threw3b = false;
        try { PnkStore.placeForPack(pnkRoot, repo, tid, true, null); } catch (IOException ex) { threw3b = true; }
        check(threw3b, "N3: placeForPack must reject root game.tsv");
        check(!new File(repo, "games/" + tid + ".pnk.tmp").exists(), "N3: no .pnk.tmp");

        // N4: .py file inside kit.
        File n4 = workDir.resolve("neg_py.pnk").toFile();
        Map<String, byte[]> e4 = new LinkedHashMap<>();
        e4.put("kit.toml", ("format = \"pnk/1\"\nid = \"local/" + tid + "\"\ntitle_id = \"" + tid + "\"\nname = \"Neg\"\nversion = \"1.0.3\"\n").getBytes(StandardCharsets.UTF_8));
        e4.put("profile/game.tsv", baseGameTsv.getBytes(StandardCharsets.UTF_8));
        e4.put("shaders/base/evil.py", "raise SystemExit(1)\n".getBytes(StandardCharsets.UTF_8));
        createZip(n4, e4);
        PnkImporter.ProbeResult p4 = tier2Imp.probeKit(n4);
        PnkStore.install(tier2Imp, p4, n4, pnkRoot, true);
        boolean threw4 = false;
        try { PnkStore.placeForPack(pnkRoot, repo, tid, true, null); } catch (IOException ex) { threw4 = true; }
        check(threw4, "N4: .py inside kit must be rejected");
        check(!new File(repo, "games/" + tid + ".pnk.tmp").exists(), "N4: no .pnk.tmp");

        // N5: Truncated .pnk archive.
        byte[] good = Files.readAllBytes(n1.toPath());
        File n5 = workDir.resolve("neg_truncated.pnk").toFile();
        Files.write(n5.toPath(), Arrays.copyOf(good, Math.max(12, good.length / 3)));
        check(!PnkStore.isPnkArchive(n5), "N5: truncated .pnk must fail isPnkArchive");
        boolean threw5 = false;
        try { PnkStore.kitPatchesOf(n5); } catch (IOException ex) { threw5 = true; }
        check(threw5, "N5: truncated .pnk must throw in kitPatchesOf");
    }

    public static void main(String[] args) throws Exception {
        Path workDir = Path.of(args[0]);
        Path distDir = Path.of(args[1]);
        File pnkRoot = workDir.resolve("pnk").toFile();
        File repoEmpty = workDir.resolve("repo_empty").toFile();
        File repoSeeded = workDir.resolve("repo_seeded").toFile();
        PnkImporter officialImp = zipBackend("official", 0, "verified");

        for (int i = 2; i < args.length; i++) {
            String tid = args[i];
            File[] found = distDir.toFile().listFiles((d, name) -> name.startsWith(tid + "-") && name.endsWith(".pnk"));
            check(found != null && found.length == 1, "expected 1 .pnk for " + tid);
            File pnkFile = found[0];
            check(PnkStore.isPnkArchive(pnkFile), tid + ": must sniff as .pnk archive");
            check(!PnkStore.isRawProfileMagic(pnkFile), tid + ": must not sniff as raw profile.bin");

            PnkImporter.ProbeResult probe = officialImp.probeKit(pnkFile);
            check(tid.equals(probe.titleId), tid + ": probe titleId mismatch: " + probe.titleId);
            PnkStore.InstalledKit installed = PnkStore.install(officialImp, probe, pnkFile, pnkRoot, false);
            check(tid.equals(installed.titleId), tid + ": installed titleId mismatch");
            check(PnkStore.installedMeta(pnkRoot, tid) != null, tid + ": .installed.json readable");

            // Empty repo roundtrip: place -> verify -> unplace.
            PnkStore.placeForPack(pnkRoot, repoEmpty, tid, true, null, null);
            File placedEmpty = new File(repoEmpty, "games/" + tid);
            assertNoLeaks(placedEmpty, tid + " (empty)");
            check(new File(placedEmpty, "game.tsv").isFile(), tid + " (empty): game.tsv missing");
            check(new File(placedEmpty, "shader_map.tsv").isFile(), tid + " (empty): shader_map.tsv missing");
            check(new File(repoEmpty, "games/" + tid + ".pnk-base").isDirectory(), tid + " (empty): .pnk-base created");

            // Pre-seeded repo roundtrip: snapshot -> place -> verify -> unplace -> byte-identical restore.
            File seededDir = new File(repoSeeded, "games/" + tid);
            Files.createDirectories(seededDir.toPath());
            Files.writeString(new File(seededDir, "dummy_base.txt").toPath(), "base-" + tid + "\n", StandardCharsets.UTF_8);
            Files.writeString(new File(seededDir, "shader_map.tsv").toPath(), "old_dummy_map\n", StandardCharsets.UTF_8);
            Map<String, byte[]> beforeSnap = snapshot(seededDir);

            PnkStore.placeForPack(pnkRoot, repoSeeded, tid, true, null, null);
            assertNoLeaks(seededDir, tid + " (seeded)");
            check(new File(seededDir, "dummy_base.txt").isFile(), tid + " (seeded): dummy_base preserved");
            check(!"old_dummy_map\n".equals(Files.readString(new File(seededDir, "shader_map.tsv").toPath(), StandardCharsets.UTF_8)),
                    tid + " (seeded): shader_map.tsv overlaid");

            PnkStore.unplace(repoSeeded, tid, false);
            check(!new File(repoSeeded, "games/" + tid + ".pnk-base").exists(), tid + " (seeded): .pnk-base removed");
            assertSnapshotsEqual(beforeSnap, snapshot(seededDir), tid + " (seeded): unplace restore");
        }

        // Run negative cases against a dedicated repo so placed real kits remain intact for Python checks.
        runNegativeCases(workDir, pnkRoot, workDir.resolve("repo_neg").toFile());
        System.out.println("ok");
    }
}
"""

SHADER_LIBS_DRIVER_JAVA = r"""package dev.peanuts.app;

import java.io.File;
import java.util.Set;

public final class ShaderLibsCheck {
    public static void main(String[] args) throws Exception {
        File placed = new File(args[0]);
        Set<String> k144 = ShaderLibs.otherVersionKeys(placed, 1441792L);
        Set<String> k150 = ShaderLibs.otherVersionKeys(placed, 1507328L);
        Set<String> kUnknown = ShaderLibs.otherVersionKeys(placed, 999L);
        System.out.println("ok:" + k144.size() + ":" + k150.size() + ":" + kUnknown.size());
    }
}
"""


@unittest.skipUnless(
    KITCTL.is_file() and KITS_DIR.is_dir() and shutil.which("javac") and shutil.which("java"),
    "peanuts-kits, prebuilt kitctl.exe, and JDK required",
)
class PnkRealRoundtripTests(unittest.TestCase):
    def test_real_kits_pack_install_place_profile_and_unplace(self):
        with tempfile.TemporaryDirectory(prefix="pnk-real-rt-") as td:
            d = Path(td)
            dist = d / "dist"
            dist.mkdir()

            # 1. Pack all four real kits with prebuilt kitctl.exe (no Cargo rebuild).
            for tid in REAL_TIDS:
                res = subprocess.run(
                    [str(KITCTL), "pack", tid, "--out", str(dist)],
                    cwd=str(PEANUTS_KITS),
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(res.returncode, 0, f"kitctl pack {tid} failed: {res.stdout}\n{res.stderr}")
                matches = list(dist.glob(f"{tid}-*.pnk"))
                self.assertEqual(len(matches), 1, f"expected one .pnk for {tid}, got {matches}")

            # 2. Compile PnkStore, PnkImporter, PnkNative, ShaderLibs, shims, and drivers.
            json_pkg = d / "src/org/json"
            json_pkg.mkdir(parents=True)
            (json_pkg / "JSONException.java").write_text(imp_test.ORG_JSON_EXCEPTION, encoding="utf-8")
            (json_pkg / "JsonParser.java").write_text(imp_test.ORG_JSON_SHIM, encoding="utf-8")
            (json_pkg / "JSONObject.java").write_text(imp_test.ORG_JSON_OBJECT_JAVA, encoding="utf-8")
            (json_pkg / "JSONArray.java").write_text(imp_test.ORG_JSON_ARRAY_JAVA, encoding="utf-8")
            ctx_pkg = d / "src/android/content"
            ctx_pkg.mkdir(parents=True)
            (ctx_pkg / "Context.java").write_text(imp_test.ANDROID_CONTEXT_JAVA, encoding="utf-8")
            rt_driver = d / "PnkRealRoundtripDriver.java"
            rt_driver.write_text(ROUNDTRIP_JAVA, encoding="utf-8")
            sl_driver = d / "ShaderLibsCheck.java"
            sl_driver.write_text(SHADER_LIBS_DRIVER_JAVA, encoding="utf-8")

            cls_dir = d / "cls"
            cls_dir.mkdir()
            srcs = [
                json_pkg / "JSONException.java",
                json_pkg / "JsonParser.java",
                json_pkg / "JSONObject.java",
                json_pkg / "JSONArray.java",
                ctx_pkg / "Context.java",
                PNK_NATIVE_JAVA,
                PNK_IMPORTER_JAVA,
                PNK_STORE_JAVA,
                SHADER_LIBS_JAVA,
                rt_driver,
                sl_driver,
            ]
            comp = subprocess.run(
                ["javac", "-Xlint:all,-try", "-Werror", "-encoding", "UTF-8", "-d", str(cls_dir), *map(str, srcs)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)

            # 3. Run JVM install -> place -> unplace -> negative cases.
            work = d / "work"
            work.mkdir()
            run_rt = subprocess.run(
                ["java", "-cp", str(cls_dir), "dev.peanuts.build.PnkRealRoundtripDriver", str(work), str(dist), *REAL_TIDS],
                capture_output=True,
                text=True,
            )
            self.assertEqual(run_rt.returncode, 0, run_rt.stdout + run_rt.stderr)
            self.assertEqual(run_rt.stdout.strip(), "ok")

            # 4. Verify kit-specific payloads placed flat in repo_empty/games/<TID>/.
            placed_root = work / "repo_empty/games"

            # MK8D: shader_optional.tsv & patches.tsv placed.
            mk8 = placed_root / "0100152000022000"
            self.assertTrue((mk8 / "shader_optional.tsv").is_file())
            self.assertTrue((mk8 / "patches.tsv").is_file())

            # SMO: vk_prewarm.bin byte-identical, smoke.tsv placed.
            smo = placed_root / "0100000000010000"
            src_seed = KITS_DIR / "0100000000010000/seeds/vk_prewarm.bin"
            dst_seed = smo / "vk_prewarm.bin"
            self.assertTrue(dst_seed.is_file())
            self.assertEqual(
                hashlib.sha256(src_seed.read_bytes()).hexdigest(),
                hashlib.sha256(dst_seed.read_bytes()).hexdigest(),
            )
            self.assertTrue((smo / "smoke.tsv").is_file())

            # ACNH: nested profile/speedfix60/{main.tsv,romfs.tsv} preserved byte-identical, NOTICE.md not placed.
            acnh = placed_root / "01006F8002326000"
            for name in ("main.tsv", "romfs.tsv"):
                src = KITS_DIR / f"01006F8002326000/profile/speedfix60/{name}"
                dst = acnh / "speedfix60" / name
                self.assertTrue(dst.is_file(), f"missing {dst}")
                self.assertEqual(src.read_bytes(), dst.read_bytes())
            self.assertFalse((acnh / "speedfix60" / "NOTICE.md").exists(), "NOTICE.md must not be placed")

            # Hollow Knight: game.tsv and shader_map.tsv present.
            hk = placed_root / "0100633007D48000"
            self.assertTrue((hk / "game.tsv").is_file())
            self.assertTrue((hk / "shader_map.tsv").is_file())

            # 5. Run real ShaderLibs.otherVersionKeys() against placed MK8D and verify exact counts.
            def tagged_keys(ver_tag: str) -> set[str]:
                keys: set[str] = set()
                for line in (KITS_DIR / "0100152000022000/shaders/base/shader_map.tsv").read_text(encoding="utf-8").splitlines():
                    cols = line.split("\t", 5)
                    if len(cols) <= 4 or not cols[0].endswith(".bin"):
                        continue
                    src = cols[4]
                    at = src.find("@" + ver_tag)
                    end = at + len(ver_tag) + 1
                    if src.startswith("/" + ver_tag + "/") or (at >= 0 and (end >= len(src) or not src[end].isdigit())):
                        keys.add(cols[3])
                return keys

            want_144 = len(tagged_keys("v1507328"))
            want_150 = len(tagged_keys("v1441792"))
            self.assertGreater(want_144, 0, "expected MK8D v1507328-only shader keys")
            run_sl = subprocess.run(
                ["java", "-cp", str(cls_dir), "dev.peanuts.app.ShaderLibsCheck", str(mk8)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(run_sl.returncode, 0, run_sl.stdout + run_sl.stderr)
            self.assertEqual(run_sl.stdout.strip(), f"ok:{want_144}:{want_150}:0", run_sl.stdout)

            # 6. Verify gen_runtime_profile produces host profile.bin with magic RPNP (never PNKP).
            sys.path.insert(0, str(ROOT / "games"))
            sys.path.insert(0, str(ROOT / "engine/peanuts/profile"))
            import game as game_mod  # noqa: E402
            import gen_runtime_profile as gen  # noqa: E402

            for tid in REAL_TIDS:
                g = game_mod.Game(placed_root / tid)
                b = gen.build_profile_bytes(g, modules_override=list(g.words("modules")))
                self.assertEqual(len(b), gen.layout_size(), f"{tid}: unexpected profile.bin size")
                self.assertEqual(b[:4], b"RPNP", f"{tid}: host profile.bin magic must be RPNP")
                self.assertNotEqual(b[:4], b"PNKP", f"{tid}: kit PNKPROF must never be passed as host profile")
                self.assertEqual(
                    struct.unpack_from("<II", b, 0),
                    (0x504E5052, gen.schema_version()),
                    f"{tid}: profile magic/schema mismatch",
                )


if __name__ == "__main__":
    unittest.main()
