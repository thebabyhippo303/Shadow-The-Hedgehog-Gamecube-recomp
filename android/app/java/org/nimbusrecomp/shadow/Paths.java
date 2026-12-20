// SPDX-License-Identifier: GPL-3.0-only
package org.nimbusrecomp.shadow;

import android.content.Context;

import java.io.File;

/** The app's work folder, laid out as ../work is on the desktop: <id>/core, saves/<id>, eop, logs. */
final class Paths {
    private Paths() { }

    static File work(Context c) { return dir(new File(c.getFilesDir(), "work")); }
    static File core(Context c, String game) { return new File(dir(new File(work(c), game + "/core")), game + ".so"); }
    static File saves(Context c, String game) { return dir(new File(work(c), "saves/" + game)); }
    /** The game's log, in the app's folder on shared storage, where it can be copied off the device for a report. */
    static File log(Context c) {
        File ext = c.getExternalFilesDir("logs");
        return new File(ext != null ? dir(ext) : dir(new File(work(c), "logs")), "last-run.log");
    }

    static File dir(File f) { f.mkdirs(); return f; }
}
