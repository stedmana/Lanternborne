// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

/** The GitHub repository ("owner/name") this build checks for updates and files issues in. Empty: not set up yet.
 *  This is the checked-in default; tools/android/build_frontend.sh --repo owner/name (or BB_PROJECT_REPO) compiles a
 *  generated copy of this file in its place. Read it only through {@link ProjectLinks}. */
final class ProjectRepo {
    private ProjectRepo() {}
    static final String VALUE = "stedmana/Lanternborne";
}
