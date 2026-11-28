// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

import java.util.regex.Pattern;

/** Every link of this app to its own GitHub repository, derived from one "owner/name" ({@link ProjectRepo}). The
 *  update check and the issue form use these; with no repository set, the address methods return "" and
 *  {@link #configured()} is false, so nothing talks to GitHub on this project's behalf.
 *  Not here: the GPU driver list, the Atlas map pack and the Rebuild Tool, which are upstream's published
 *  sources on purpose (DriverCatalog, AtlasPack, NativeCpu). No Android classes: tested on a desktop JDK. */
final class ProjectLinks {
    private ProjectLinks() {}

    private static final Pattern REPO = Pattern.compile("[A-Za-z0-9](?:[A-Za-z0-9-]{0,38})/[A-Za-z0-9._-]{1,100}");

    /** This build's repository, or "" when none is set (or the value is not a plain owner/name). */
    static String repo() { return clean(ProjectRepo.VALUE); }
    static boolean configured() { return !repo().isEmpty(); }

    /** The value trimmed, or "" unless it is a plain GitHub "owner/name" (no URL, no extra slashes). */
    static String clean(String repo) {
        if (repo == null) return "";
        String s = repo.trim();
        return REPO.matcher(s).matches() && !s.endsWith(".git") && !s.endsWith("/.") && !s.endsWith("/..") ? s : "";
    }

    static String releasesApi() { return releasesApi(repo()); }
    /** GitHub's list of the repository's releases. */
    static String releasesApi(String repo) {
        String r = clean(repo);
        return r.isEmpty() ? "" : "https://api.github.com/repos/" + r + "/releases?per_page=50";
    }
    static String downloads() { return downloads(repo()); }
    /** The prefix of every release asset address; only addresses starting with it are downloaded. */
    static String downloads(String repo) {
        String r = clean(repo);
        return r.isEmpty() ? "" : "https://github.com/" + r + "/releases/download/";
    }
    static String issuesNew() { return issuesNew(repo()); }
    static String issuesNew(String repo) {
        String r = clean(repo);
        return r.isEmpty() ? "" : "https://github.com/" + r + "/issues/new";
    }
    static String page() { return page(repo()); }
    static String page(String repo) {
        String r = clean(repo);
        return r.isEmpty() ? "" : "https://github.com/" + r;
    }
}
