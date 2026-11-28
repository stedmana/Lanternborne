// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

/** ProjectLinks: a valid owner/name gives the four addresses; anything else, or no repository, gives "". */
public final class ProjectLinksTest {
    private static int failed;
    private static void eq(String what, String want, String got) {
        if (!want.equals(got)) { failed++; System.out.println("FAIL " + what + ": want [" + want + "] got [" + got + "]"); }
    }
    public static void main(String[] args) {
        eq("releasesApi", "https://api.github.com/repos/someone/Lanternborne/releases?per_page=50", ProjectLinks.releasesApi("someone/Lanternborne"));
        eq("downloads", "https://github.com/someone/Lanternborne/releases/download/", ProjectLinks.downloads(" someone/Lanternborne "));
        eq("issuesNew", "https://github.com/some-one/a.b_c/issues/new", ProjectLinks.issuesNew("some-one/a.b_c"));
        eq("page", "https://github.com/someone/Lanternborne", ProjectLinks.page("someone/Lanternborne"));
        for (String bad : new String[] {null, "", "  ", "someone", "someone/", "/name", "a/b/c", "https://github.com/a/b", "a/b.git",
                "-a/b", "a b/c", "a/b c", "a/b?x=1", "a/b#x", "a/../b", "a/.."}) {
            String shown = String.valueOf(bad);
            eq("clean " + shown, "", ProjectLinks.clean(bad));
            eq("releasesApi " + shown, "", ProjectLinks.releasesApi(bad));
            eq("downloads " + shown, "", ProjectLinks.downloads(bad));
            eq("issuesNew " + shown, "", ProjectLinks.issuesNew(bad));
            eq("page " + shown, "", ProjectLinks.page(bad));
        }
        // The checked-in default (this test is compiled with it): the project repository.
        eq("default repo", "stedmana/Lanternborne", ProjectLinks.repo());
        eq("default configured", "true", String.valueOf(ProjectLinks.configured()));
        eq("default downloads", "https://github.com/stedmana/Lanternborne/releases/download/", ProjectLinks.downloads());
        if (failed != 0) { System.out.println(failed + " failed"); System.exit(1); }
        System.out.println("ProjectLinksTest: all passed");
    }
}
