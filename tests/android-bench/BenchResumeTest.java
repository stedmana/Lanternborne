// SPDX-License-Identifier: GPL-3.0-or-later
package com.ducvd89.bloodborne;

import java.io.File;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/** Host-JDK test of BenchResume: the saved state of a sweep, crash counting and the skip after two crashes. Run: tests/android-bench/run.sh */
public final class BenchResumeTest {
    static int checks, failed;
    static void check(boolean ok, String what) { ++checks; if (!ok) { ++failed; System.out.println("FAIL: " + what); } }

    static List<BenchSweep.Item> plan(int n) {
        List<BenchSweep.Item> items = new ArrayList<>();
        for (int i = 0; i < n; ++i) {
            BenchSweep.Item it = new BenchSweep.Item();
            it.baseline = i == 0;
            it.label = i == 0 ? "baseline" : "Model detail = v" + i;
            if (i > 0) { it.key = "model_lod"; it.value = String.valueOf(i); it.changes.put("model_lod", it.value); }
            items.add(it);
        }
        return items;
    }

    public static void main(String[] args) throws Exception {
        File base = Files.createTempDirectory("bbresume").toFile();
        BenchResume.State s = BenchResume.create("sweep-1", null, 0, 2, plan(5));
        BenchResume.save(base, s);
        BenchResume.State l = BenchResume.load(base);
        check(l != null && l.items.size() == 5 && l.sweepId.equals("sweep-1") && l.items.get(2).changes.get("model_lod").equals("2"), "state round trip");
        BenchResume.start(base, l, 0);
        BenchResume.done(base, l, 0, "20261130-100000");
        BenchResume.start(base, l, 1);
        BenchResume.done(base, l, 1, "20261130-100100");
        check(l.doneCount() == 2 && "20261130-100000".equals(l.baselineRunId) && BenchResume.load(base).doneCount() == 2, "done runs are saved with their ids; the baseline id is kept");

        // the app dies during run 3 (index 2): at the next start it counts as crashed once
        BenchResume.start(base, l, 2);
        BenchResume.State r = BenchResume.recover(base, "3.0.2");
        check(r != null && r.items.get(2).crashes == 1 && !r.items.get(2).skip && !r.inProgress && r.crashed() == r.items.get(2), "one crash: retry or skip is offered");
        check(r.pendingCount() == 3 && r.doneCount() == 2, "3 left, 2 done");
        List<Map<String, Object>> runs = BenchStore.loadRuns(base);
        check(runs.size() == 1 && "crashed".equals(BenchStore.str(runs.get(0), "status")) && "sweep-1".equals(BenchStore.str(runs.get(0), "sweep_id"))
            && "20261130-100000".equals(BenchStore.str(runs.get(0), "sweep_baseline_id")) && BenchStore.lng(runs.get(0), "crashes") == 1, "a crashed record with the sweep id");
        String crashId = String.valueOf(runs.get(0).get("id"));

        // a second start without a run in progress changes nothing
        r = BenchResume.recover(base, "3.0.2");
        check(r.items.get(2).crashes == 1, "no run in progress: no crash counted");

        // retried, crashes again: skipped by default, the same record is updated
        BenchResume.start(base, r, 2);
        r = BenchResume.recover(base, "3.0.2");
        check(r.items.get(2).crashes == 2 && r.items.get(2).skip && r.pendingCount() == 2, "two crashes: skipped by default");
        runs = BenchStore.loadRuns(base);
        check(runs.size() == 1 && crashId.equals(String.valueOf(runs.get(0).get("id"))) && BenchStore.lng(runs.get(0), "crashes") == 2
            && BenchStore.str(runs.get(0), "note").contains("crashing (crashed 2x)"), "the same record, now crashing (crashed 2x)");
        check(BenchResume.toPlan(r).size() == 5, "the whole plan is kept");

        // retry anyway, then the rest finish
        r.items.get(2).skip = false;
        check(r.pendingCount() == 3, "retry anyway makes it pending again");
        BenchResume.start(base, r, 2);
        BenchResume.done(base, r, 2, "20261130-100200");
        BenchResume.done(base, r, 3, "20261130-100300");
        BenchResume.start(base, r, 4);
        BenchResume.done(base, r, 4, "20261130-100400");
        check(r.pendingCount() == 0 && BenchResume.recover(base, "3.0.2") == null && !BenchResume.file(base).exists(), "finished: the state is cleared");

        // the last pending run crashes twice: nothing left to run, the state is cleared and the record stays
        File base2 = Files.createTempDirectory("bbresume").toFile();
        BenchResume.State t = BenchResume.create("sweep-2", null, 0, 2, plan(2));
        BenchResume.save(base2, t);
        BenchResume.start(base2, t, 0);
        BenchResume.done(base2, t, 0, "20261130-110000");
        for (int k = 0; k < 2; ++k) { BenchResume.start(base2, t, 1); t = BenchResume.load(base2); BenchResume.State x = BenchResume.recover(base2, "v"); t = x == null ? t : x; }
        check(BenchResume.load(base2) == null && BenchStore.loadRuns(base2).size() == 1, "the sweep ends when only a crashing run is left");

        // Stage C: adjust a pending item's changes (greedy carries bests forward) and persist
        File base3 = Files.createTempDirectory("bbresume").toFile();
        BenchResume.State g = BenchResume.create("sweep-g", null, 0, 2, plan(3));
        BenchResume.save(base3, g);
        java.util.Map<String, String> ch = new java.util.LinkedHashMap<>(); ch.put("model_lod", "1"); ch.put("gpu_driver", "turnip-gen8-v39");
        BenchResume.setChanges(base3, g, 2, ch);
        BenchResume.State gl = BenchResume.load(base3);
        check(gl != null && gl.items.get(2).changes.get("model_lod").equals("1") && gl.items.get(2).changes.get("gpu_driver").equals("turnip-gen8-v39"), "setChanges persisted");
        check(gl.items.get(2).changes.size() == 2, "setChanges replaces, not merges");
        System.out.println(checks + " checks, " + failed + " failed");
        if (failed != 0) System.exit(1);
    }
}
