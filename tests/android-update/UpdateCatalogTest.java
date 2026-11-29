// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

/** UpdateCatalog: which GitHub release the in-app update check offers, from canned releases answers. */
public final class UpdateCatalogTest {
    private static int failed;
    private static void eq(String what, Object want, Object got) {
        if (!String.valueOf(want).equals(String.valueOf(got))) { failed++; System.out.println("FAIL " + what + ": want [" + want + "] got [" + got + "]"); }
    }
    static final String OURS = "https://github.com/stedmana/Lanternborne/releases/download/";
    static String asset(String repoDownloads, String tag, String name, long size, String digest) {
        return "{\"name\":\"" + name + "\",\"size\":" + size + ",\"state\":\"uploaded\",\"browser_download_url\":\"" + repoDownloads + tag + "/" + name + "\""
                + (digest == null ? "" : ",\"digest\":\"" + digest + "\"") + "}";
    }
    static String release(String tag, boolean draft, boolean pre, String body, String... assets) {
        return "{\"tag_name\":\"" + tag + "\",\"draft\":" + draft + ",\"prerelease\":" + pre + ",\"body\":" + (body == null ? "null" : "\"" + body + "\"")
                + ",\"assets\":[" + String.join(",", assets) + "]}";
    }
    static String list(String... releases) { return "[" + String.join(",", releases) + "]"; }

    public static void main(String[] args) throws Exception {
        // Version comparison: our test builds carry "-test.<commit>" / "-lanterntest.<commit>", which is ignored.
        eq("3.0.0 == 3.0", 0, UpdateCatalog.compare("3.0.0", "3.0"));
        eq("3.0.0-test.abc == 3.0.0", 0, UpdateCatalog.compare("3.0.0-test.abc1234", "3.0.0"));
        eq("3.0.1 > 3.0.0-test", 1, UpdateCatalog.compare("3.0.1", "3.0.0-test.abc1234"));
        eq("3.0.0 > 2.3.0 (upstream's last)", 1, UpdateCatalog.compare("3.0.0", "2.3.0"));
        eq("2.10 > 2.9", 1, UpdateCatalog.compare("2.10", "2.9"));
        eq("garbage counts as 0", -1, UpdateCatalog.compare("x", "0.1"));

        // No releases yet (the repository right after publishing): nothing to offer.
        eq("empty list", null, UpdateCatalog.parse("[]", OURS));
        // Not set up: nothing, whatever the list says.
        eq("no repo", null, UpdateCatalog.parse(list(release("android-3.0.1", false, false, "x", asset(OURS, "android-3.0.1", "Bloodborne-3.0.1.apk", 10, null))), ""));

        String good = release("android-3.0.1", false, false, "Fixes\\r\\n\\r\\n\\r\\n\\r\\nmore",
                asset(OURS, "android-3.0.1", "Bloodborne-3.0.1.apk", 123456, "sha256:" + "ab".repeat(32)),
                asset(OURS, "android-3.0.1", "Bloodborne-3.0.1.apk.sha256", 90, null));
        UpdateCatalog.Release r = UpdateCatalog.parse(list(good), OURS);
        eq("good version", "3.0.1", r.version);
        eq("good asset", "Bloodborne-3.0.1.apk", r.asset);
        eq("good url", OURS + "android-3.0.1/Bloodborne-3.0.1.apk", r.url);
        eq("good size", 123456, r.size);
        eq("good digest", "ab".repeat(32), r.sha256);
        eq("good sha url", OURS + "android-3.0.1/Bloodborne-3.0.1.apk.sha256", r.shaUrl);
        eq("notes collapse blank runs", "Fixes\n\nmore", r.notes);

        // The highest qualifying release wins; drafts, pre-releases, other tags, wrong names, empty or foreign assets don't count.
        String upstreamUrl = "https://github.com/ducvd89/Bloodborne-Android/releases/download/";
        String all = list(
                release("android-9.0.0", true, false, "draft", asset(OURS, "android-9.0.0", "Bloodborne-9.0.0.apk", 1, null)),
                release("android-8.0.0", false, true, "pre", asset(OURS, "android-8.0.0", "Bloodborne-8.0.0.apk", 1, null)),
                release("v7.0.0", false, false, "other tag", asset(OURS, "v7.0.0", "Bloodborne-7.0.0.apk", 1, null)),
                release("android-6.0.0", false, false, "foreign asset", asset(upstreamUrl, "android-6.0.0", "Bloodborne-6.0.0.apk", 1, null)),
                release("android-5.0.0", false, false, "wrong name", asset(OURS, "android-5.0.0", "Lanternborne-5.0.0.apk", 1, null)),
                release("android-4.0.0", false, false, "empty", asset(OURS, "android-4.0.0", "Bloodborne-4.0.0.apk", 0, null)),
                release("android-3.0.0", false, false, null, asset(OURS, "android-3.0.0", "Bloodborne-3.0.0.apk", 5, null)),
                good,
                release("android-3.0.0-rc1", false, false, "not a plain number", asset(OURS, "android-3.0.0-rc1", "Bloodborne-3.0.0-rc1.apk", 1, null)));
        r = UpdateCatalog.parse(all, OURS);
        eq("best of many", "3.0.1", r == null ? null : r.version);

        // A release without an APK is skipped; a null body gives empty notes.
        r = UpdateCatalog.parse(list(release("android-3.0.0", false, false, null, asset(OURS, "android-3.0.0", "Bloodborne-3.0.0.apk", 5, null))), OURS);
        eq("null body", "", r.notes);
        eq("no digest", "", r.sha256);
        eq("no apk", null, UpdateCatalog.parse(list(release("android-3.0.2", false, false, "x")), OURS));

        // The notes are shown as plain text: GitHub's Markdown is read, not shown raw.
        eq("bold", "Lanternborne 3.0.1 makes reports better.", UpdateCatalog.plainText("**Lanternborne 3.0.1** makes reports better.").trim());
        eq("heading", "What's new", UpdateCatalog.plainText("## What's new").trim());
        eq("quote", "Only tested on the AYN Thor.", UpdateCatalog.plainText("> **Only tested** on the AYN Thor.").trim());
        eq("link", "please open an issue now", UpdateCatalog.plainText("please [open an issue](https://github.com/a/b/issues/new) now").trim());
        eq("code", "install Bloodborne-3.0.1.apk over it", UpdateCatalog.plainText("install `Bloodborne-3.0.1.apk` over it").trim());
        eq("bullets", "• From 3.0.0: Menu\n    ◦ sub item", UpdateCatalog.plainText("- **From 3.0.0:** Menu\n  - sub item").trim());
        eq("italics", "an emphasis here", UpdateCatalog.plainText("an *emphasis* here").trim());
        eq("no italics in words", "file_name_here and 2*3*4", UpdateCatalog.plainText("file_name_here and 2*3*4").trim());
        eq("rule", "a\n\nb", UpdateCatalog.plainText("a\n---\nb").trim());
        eq("fence dropped, code kept", "x = 1", UpdateCatalog.plainText("```\nx = 1\n```").trim());
        r = UpdateCatalog.parse(list(release("android-3.0.1", false, false, "## Update\\n\\n- **From 3.0.0:** Menu → **Check for updates**",
                asset(OURS, "android-3.0.1", "Bloodborne-3.0.1.apk", 5, null))), OURS);
        eq("notes as text", "Update\n\n• From 3.0.0: Menu → Check for updates", r.notes);

        if (failed != 0) { System.out.println(failed + " failed"); System.exit(1); }
        System.out.println("UpdateCatalogTest: all passed");
    }
}
