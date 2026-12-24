// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 davdxpx

package dev.peanuts.build;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.List;
import java.util.Objects;

/**
 * Pure-Java facade for signed `.pnk` feed verification and atomic local cache persistence
 * via {@link PnkNative}. Performs zero network I/O and depends only on standard JDK types.
 */
public final class PnkFeed {
    public static final long MAX_CACHED_FEED_BYTES = 16L << 20;

    private PnkFeed() {}

    /** Transport interface delegating feed verification to native Rust or a test double. */
    public interface Backend {
        String verifyAndFilterFeed(String feedJson, String sigHex, String pubkeyHex, String installedJson);
    }

    public static final Backend NATIVE_BACKEND = PnkNative::verifyAndFilterFeed;

    /** Local installed kit summary passed into feed diffing. */
    public static final class InstalledKitEntry {
        public final String titleId;
        public final String kitVersion;
        public final String sha256;
        public final int engineBaseline;

        public InstalledKitEntry(String titleId, String kitVersion, String sha256, int engineBaseline) {
            this.titleId = Objects.requireNonNull(titleId, "titleId");
            this.kitVersion = Objects.requireNonNull(kitVersion, "kitVersion");
            this.sha256 = Objects.requireNonNull(sha256, "sha256");
            this.engineBaseline = engineBaseline;
        }
    }

    /** Verifies and diffs a signed feed manifest JSON using {@link #NATIVE_BACKEND}. */
    public static String verifyAndFilterFeed(
            String feedJson,
            String sigHex,
            String pubkeyHex,
            List<InstalledKitEntry> installed) {
        return verifyAndFilterFeed(NATIVE_BACKEND, feedJson, sigHex, pubkeyHex, installed);
    }

    /** Verifies and diffs a signed feed manifest JSON using an explicit {@link Backend}. */
    public static String verifyAndFilterFeed(
            Backend backend,
            String feedJson,
            String sigHex,
            String pubkeyHex,
            List<InstalledKitEntry> installed) {
        Objects.requireNonNull(backend, "backend");
        String installedJson = encodeInstalledListJson(installed);
        return backend.verifyAndFilterFeed(feedJson, sigHex, pubkeyHex, installedJson);
    }

    /** Atomically caches verified feed JSON text to `cacheFile`. */
    public static void writeCachedFeed(File cacheFile, String feedJson) throws IOException {
        Objects.requireNonNull(cacheFile, "cacheFile");
        Objects.requireNonNull(feedJson, "feedJson");
        byte[] bytes = feedJson.getBytes(StandardCharsets.UTF_8);
        if (bytes.length > MAX_CACHED_FEED_BYTES) {
            throw new IOException("Feed JSON exceeds " + (MAX_CACHED_FEED_BYTES >> 20) + " MiB limit.");
        }
        writeAtomic(cacheFile, bytes, "pnk-feed-");
    }

    /** Reads cached feed JSON text from `cacheFile`, or returns `null` if missing or oversized. */
    public static String readCachedFeed(File cacheFile) throws IOException {
        if (cacheFile == null || !cacheFile.isFile()) {
            return null;
        }
        long len = cacheFile.length();
        if (len <= 0 || len > MAX_CACHED_FEED_BYTES) {
            return null;
        }
        byte[] bytes = Files.readAllBytes(cacheFile.toPath());
        return new String(bytes, StandardCharsets.UTF_8);
    }

    static void writeAtomic(File dest, byte[] bytes, String tmpPrefix) throws IOException {
        File parent = dest.getAbsoluteFile().getParentFile();
        if (parent != null) {
            Files.createDirectories(parent.toPath());
        }
        File tmp = File.createTempFile(tmpPrefix, ".tmp", parent);
        boolean moved = false;
        try {
            Files.write(tmp.toPath(), bytes);
            try {
                Files.move(
                        tmp.toPath(),
                        dest.toPath(),
                        StandardCopyOption.REPLACE_EXISTING,
                        StandardCopyOption.ATOMIC_MOVE);
            } catch (AtomicMoveNotSupportedException ignored) {
                Files.move(tmp.toPath(), dest.toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
            moved = true;
        } finally {
            if (!moved) {
                Files.deleteIfExists(tmp.toPath());
            }
        }
    }

    /** Serializes a list of {@link InstalledKitEntry} records to canonical JSON array text. */
    public static String encodeInstalledListJson(List<InstalledKitEntry> installed) {
        if (installed == null || installed.isEmpty()) {
            return "[]";
        }
        StringBuilder sb = new StringBuilder();
        sb.append('[');
        for (int i = 0; i < installed.size(); i++) {
            InstalledKitEntry e = installed.get(i);
            if (i > 0) sb.append(',');
            sb.append('{');
            sb.append("\"title_id\":");
            appendJsonString(sb, e.titleId);
            sb.append(",\"kit_version\":");
            appendJsonString(sb, e.kitVersion);
            sb.append(",\"sha256\":");
            appendJsonString(sb, e.sha256);
            sb.append(",\"engine_baseline\":").append(e.engineBaseline);
            sb.append('}');
        }
        sb.append(']');
        return sb.toString();
    }

    private static void appendJsonString(StringBuilder sb, String value) {
        sb.append('"');
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            switch (c) {
                case '"' -> sb.append("\\\"");
                case '\\' -> sb.append("\\\\");
                case '\b' -> sb.append("\\b");
                case '\f' -> sb.append("\\f");
                case '\n' -> sb.append("\\n");
                case '\r' -> sb.append("\\r");
                case '\t' -> sb.append("\\t");
                default -> {
                    if (c < 0x20) {
                        sb.append(String.format(java.util.Locale.ROOT, "\\u%04x", (int) c));
                    } else {
                        sb.append(c);
                    }
                }
            }
        }
        sb.append('"');
    }
}
