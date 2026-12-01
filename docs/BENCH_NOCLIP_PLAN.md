# Plan: the "stops" benchmark (fly, teleport, stand, orbit)

Written 2026-11-30. Goal from the user: a benchmark that puts the hunter at the same places in the map every run, so
busy areas (for example the canal street of [PERF_FINDINGS_2026-11-29.md](PERF_FINDINGS_2026-11-29.md)) give
comparable numbers. No public Bloodborne noclip/fly cheat exists (searched 2026-11-30), so we build it from what the
repo has.

## 1. How it works for the user

**Recording** (once per route):

1. Start the game with the stops recorder on (`benchrun.sh --record stops NAME`, which also turns on the game's free
   camera setting and infinite health).
2. Fly with the free camera (Cross + L3 toggles it) to a spot you want to measure.
3. Press the **teleport combo** (hold **L3 + Triangle** for 0.5 s). The hunter is moved to where the free camera
   is, the free camera turns off and the view is back on the hunter, standing at the new spot. The spot is written down
   as the next stop.
4. Straight away (no waiting during recording) press Cross + L3 to fly to the next spot, and teleport again.
5. Repeat as many times as you like. Hold **L3 + R3** (the existing bench combo) to finish: the stops are saved.

**Playing the benchmark** (every run, no hands):

1. For each stop in order: the hunter is teleported there, then a **settle** time (default 5 s, not measured) lets the
   area load.
2. Then a **30 s measuring window** (`stopN`): the hunter stands still and the right stick is held to the side, so the
   game camera turns slowly around the hunter the whole time (a full turn about every 15-30 s, tuned on the device).
3. One `bench: summary window=stopN ...` line per stop (FPS, 1 % low, frame-time spread, GPU busy), plus `FRAME_LOG=1`.
4. `BB_BENCH_LAPS` repeats the whole list; the first lap is the warm-up (shader compiles, streaming), as in `std.sh`.
5. Infinite health (`cheat_health=1`) is always on, during recording and playback, so the hunter cannot die.

## 2. What already exists (reused)

| Piece | Where |
|---|---|
| Bench framework: env parsing, `record:`/`play:` specs, L3 + R3 combo, `bench_go`, windows and summaries, HUD/toasts, director hook (game thread), pad hook | [gpu/shim/bbport_bench.cpp](../gpu/shim/bbport_bench.cpp), [src/runtime_pad.c](../src/runtime_pad.c) (`bbgpu_bench_pad`) |
| Camera director: render camera at `+0x10` (world matrix at camera `+0x10`), debug camera `+0xD0`, `+0xC4` = use debug camera | bbport_bench.cpp header |
| Local hunter `[[image+0x0553E878]+0x60]`; position block `[[[[chr+0x58]+0x08]+0x3B0]+0x68]`, position `+0x1E0`, rotation `+0x1D0` | `GetLocalPlayerCharacter`, `ReadCharacterTransform` in [bloodborne_re.cpp](../gpu/bbnet20/bbsc/core/bloodborne_re.cpp) |
| Teleport: PlayerIns vtable `+0x5F8`, `void(chr, float pos[4], float rot[4], u32 1)` through `BbGuestCall`, then `chr+0x1E1 \|= 2` | BBSC join teleport, bloodborne_re.cpp (~line 4440) |
| Free camera setting `debug_camera` (Cross + L3), infinite health `cheat_health` | game menu, `benchrun.sh` (`FREECAM=1`, `GOD=1`) |
| Device script: install test APK, stage save, write `ab.env`, launch, navigate, collect logs, restore the user's state | [tools/dev/bench/benchrun.sh](../tools/dev/bench/benchrun.sh) |

## 3. Implementation

**Switches** (add to `tools/switches.tsv`): `BB_BENCH_STOPS=record[:file]|play[:file]` (default file `stops.bbstops` in
the bench directory), `BB_BENCH_STOP_S` (30), `BB_BENCH_SETTLE_S` (5), `BB_BENCH_ORBIT_RX` (right-stick X during a
stop, 0-255, 128 = centre; default 230 since 2026-11-30; 170 was inside the game's dead zone, see section 5).

**File** `.bbstops` (text, like `.bbinput`): `bbstops 1`, then one `stop x y z yaw` line per stop (the hunter's own
position read back about 1 s after the teleport, once landed, so playback reproduces where the hunter really stood).

**Recording** (in bbport_bench.cpp):

- Pad hook: detect L3 + Triangle held 0.5 s, set a "teleport requested" flag (the game thread acts on it). Do not
  pass the combo to the game while held long enough to fire.
- Director hook (game thread): on the flag, take the position from the render camera's world matrix (translation row,
  check which row on the device), call the warp with it, then turn the free camera off. Turning it off: simplest and
  safest is to inject a Cross + L3 press through the pad hook for a few frames (exactly what the user would press);
  fall back to clearing director `+0xC4` if that does not work.
- About 1 s later read `ReadCharacterTransform` and append the stop; toast `stop N saved`.
- L3 + R3: write the file and finish (existing combo).

**Playback**:

- New phase `Stops` in the director hook: per stop, warp, wait `SETTLE_S`, `WindowBegin("stopN")`, hold for `STOP_S`,
  `WindowEnd()`, next stop; then laps; then `FinishRun`.
- Pad hook while a stop is measured: replace the controller with neutral input except `rx = BB_BENCH_ORBIT_RX` (the
  hunter must not move, the camera orbits). During settle: neutral input.
- Warp only from the game thread (director hook), with a check that the hunter pointer and vtable entry look valid
  (as BBSC does with `IsEbootCodeAddress`); log and skip the stop if not.

**Script** (`benchrun.sh`): `STOPS=<file>` plays a stops route (instead of `CAM=`/`INPUT=`); `--record stops NAME`
records one (forces `debug_camera=1` and `cheat_health=1`, pulls the file to `routes/NAME.bbstops`). `GOD=1` already
sets infinite health; make sure the record path sets it too.

## 4. Device checks (after the build)

1. The test package (`com.stedmana.lanternborne.test`, debuggable) must be on the Thor beside the release app.
2. Record 3 stops; confirm the hunter lands where the camera was, the view goes back to the hunter, and the file lists
   the stops.
3. Play it twice; per-stop FPS should agree within about 1-2 %. Tune `ORBIT_RX` so the turn is slow and smooth.
4. Watch for: falling through the floor at a stop in the air (the hunter is put at the camera point and falls; if a
   spot is over a void, pick another), enemies attacking (they still can; health is infinite but fights add load),
   the warp fading or loading when the area is far (fine: that is inside the settle time).
5. Then record the canal-street route and an indoor route, and make a new reference save for them
   (`tools/dev/saves/<name>/`; never edit `bench-ref`).

## 5. Status

Implemented 2026-11-30 in the working tree (not committed). Compiles (`BB_WSL_USER=root bash tools/dev/build-check.sh --no-net --no-prepare`: OK) and the test APK builds (`build-apk.sh --runtime --drivers --patch-eboot ... --tag bench`).

**First device session (2026-11-30, results in `analysis/bench-2026-11-30/`)**: a 6-stop route (`tools/dev/bench/routes/route1.bbstops`) was recorded and played back twice. Teleport works, infinite health (`cheat_health=1`) works, the per-stop FPS of the two laps agreed within about 1-5 %. Four problems came out of it, all fixed in the working tree and **not yet checked on the device**:

| # | Problem | Fix | How sure |
|---|---|---|---|
| 1 | The camera did not orbit (log said right stick x=170 was applied). | The game's right-stick dead zone is larger than the 33 % deflection of 170 (my reading; nothing in `runtime_pad.c` `sample()` drops the value: the pad file's `rx=128` is applied before the bench hook, which overrides it last). Now the camera is turned **directly**: every frame the director hook calls `bbgpu_camera_turn(BB_BENCH_ORBIT_DPS * dt, 0)` (18 degrees a second, one turn in 20 s), the app's touch-camera path (`bbport_lantern_hooks_input.cpp`), which has no dead zone. The log of the device shows `Lantern input: direct camera on`. If the hook has not applied a single turn after 2.5 s of a stop, that stop falls back to the stick, now at x=230 (`BB_BENCH_ORBIT_RX` default 230). `BB_BENCH_ORBIT=auto|direct|stick`. | Direct turn: fairly sure (it is the shipped touch-camera code; only the "camera locked on" case would stop it, and the log says so). Stick fallback: 230 is 80 % deflection. |
| 2 | `gpu_busy_pct` was 0.0 in every summary. | Not the missing switch: the meter itself reads 0 % in every heavy window on the Thor (the periodic `Limit:` line says `GPU busy 0%` there too, and 11-16 % when the game is capped at 60 FPS), so the timestamp spans are lost under load (cause not found; `vk_gpu_busy.cpp`). A summary now reports `gpu_busy_pct=na` when the busy total is exactly 0. New: `gpu_kgsl_pct` and `gpuclk_mhz`, the averages of `/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage` and `gpuclk` sampled twice a second inside each window by a thread of the shim; `bench: kgsl max_gpuclk=... max_pwrlevel=...` is logged once (the clock cap). The app also reads `max_gpuclk` itself. | Both numbers are `na` if SELinux does not let the app process read the kgsl sysfs files (the adb shell could); then the cap and the GPU share stay unknown. Only the device can tell. |
| 3 | Stops 3-6 were all saved with yaw 0.54654. | The rotation in the hunter's position block is not updated by the warp; the old code warped with it and read it back. Now the warp uses the **heading of the free camera** (atan2 of the render camera's forward row, the same convention as BBSC's camera basis) and the stop is saved with that value. The log shows the block's value next to it (`bench: stop N: the hunter's block says yaw ...`). | Fairly sure the yaws now differ and follow the view; **not sure** the hunter's rotation[1] has the same convention as the camera yaw (it could face the other way): check on the device that the hunter looks where the free camera looked. |
| 4 | Automatic start. | `BB_BENCH_AUTOSTART=1`: once the camera director has run 300 times and the hunter has been readable (a world is loaded) for `BB_BENCH_AUTOSTART_S` (8 s) in a row, the playback starts (`bench: world ready`, `bench: start (autostart)`). `bench_go` still works. The **title navigation is done by the app** through the pad file (`PadBridge.script`: Cross, 0.3 s, release, 4.5 s, Cross, once the first frame was shown and 55 s after the launch, repeated up to 3 times every 20 s while the world is not ready); a `bench_go` is sent as a fallback after 100 s. | Autostart: fairly sure. The 55 s boot time and the Cross timing are the numbers the PC script used. |

What is there (details):

- `gpu/shim/bbport_bench.cpp`: `Config::stops`, `Phase::Stops`, switches `BB_BENCH_STOPS` (`record[:file]`/`play[:file]`, default `stops.bbstops` in the bench directory), `BB_BENCH_STOP_S` (30), `BB_BENCH_SETTLE_S` (5), `BB_BENCH_ORBIT` (auto), `BB_BENCH_ORBIT_DPS` (18), `BB_BENCH_ORBIT_RX` (230), `BB_BENCH_AUTOSTART`, `BB_BENCH_AUTOSTART_S` and `BB_BENCH_STOP_CAMOFF=flag` (leave the free camera by clearing director +0xC4 instead of Cross + L3). `BB_BENCH_STOPS` replaces `BB_BENCH_CAM`/`BB_BENCH_INPUT` (they are switched off with a log line). `src/runtime_pad.c` `bench_on` counts it too. `bbgpu_camera_direct_ready` / `bbgpu_camera_turns` (`bbport_lantern_hooks_input.cpp`, `gpu/bbgpu.h`) tell whether the direct turn is installed and whether it applied a turn.
- The warp is reimplemented locally (bloodborne_re.cpp is in libbbnet20, not linked into libbbgpu): `LocalPlayer`, `TransformBlock`, `ReadHunter`, `WarpHunter` (vtable +0x5F8 through `GuestCall` of `bbport_guest_call.h`; the pointer is checked against image_base/image_size like `IsEbootCodeAddress`; then `chr+0x1E1 |= 2`). Verified on the device: it works from the director hook.
- Recording: the pad hook sees L3 + Triangle (R3 not held) for 0.5 s and sets a flag; the director hook (game thread) takes the translation of the render camera matrix (m[12..14]), warps the hunter there facing where the camera looked, and asks the pad hook for the free-camera exit (Cross + L3 pressed after a 120 ms release). About 1 s after the warp `ReadHunter` gives the position of the stop. L3 + R3 (1.2 s hold) writes the file (`bbstops 1`, `stop x y z yaw`).
- Playback: per stop warp (retried for 15 s if the hunter is not there yet, then skipped), neutral controller during `SETTLE_S`, then window `stopN` (`stopN_lapL` on laps after the first; frame-log bench_win 10 + N) for `STOP_S` with the camera turning around the standing hunter; log lines `bench: stop N/M lap L warp ...`, `bench: stop N start`, `bench: summary window=stopN ... gpu_busy_pct=.. gpu_kgsl_pct=.. gpuclk_mhz=..`, `bench: lap L end`, `bench: done`.
- `tools/dev/bench/benchrun.sh`: `STOPS=<file>` (also `STOP_S`, `STOP_SETTLE_S`, `ORBIT_RX`), `--record stops NAME`. The csv has the two new columns. `tools/switches.tsv`, `gpu/shim/bbport_switches.inc`, CONTRIBUTING.md updated.

Still to check on the device (section 4 minus what the first session showed): that the camera now turns about once in 20 s and the stops' FPS still agree between laps; that the recorded yaws differ and the hunter faces the way the camera looked; that kgsl is readable from the game process (summary columns not `na`).

## 6. The "Benchmark" entry in the app's menu (implemented 2026-11-30, not committed, not run on a device)

Menu → Benchmark (the release app too) runs the stops benchmark by itself, keeps every run and compares runs.

- **Front page**: what it does, the estimated time (about 10 minutes for 6 stops), a warning to plug the phone in, the state of the benchmark pack, **Run benchmark**, **Results (N)**.
- **The pack (the app carries no save)**: a folder named `benchmark` inside the game folder (`<game folder>/benchmark`), or `Download/Lanternborne-benchmark`, with
  - `route.bbstops` (optional: without it the app's own copy of `route1.bbstops`, coordinates only, is used; a route belongs to the save it was recorded on, so a pack with its own save should carry its own route),
  - `save/`: the files of `savedata/1/CUSA00207/SPRJ0005` (`userdata0000` ... `userdata0010`, `backup0000`, `backup0010`). The example is `analysis/bench-2026-11-30/save-route1` (outside the repo).
  The pack is read-only for the app: its save is copied in for the run only.
- **A run** (`BenchRunner`, all in the app's own storage, as `benchrun.sh` does): 1. `BenchStore.backup`: the player's save folder, `bbport.ini` and `bionic-local.sh` are copied to `files/bbport/bench-backup/` and the copies are compared byte for byte (SHA-256); only then the marker `files/bbport/bench-run.json` is written. A damaged backup stops the run before anything is touched. 2. The pack's save replaces the save folder (copied beside it and swapped), the route goes to `files/bbport/bench/route.bbstops`, `cheat_health=1` is set, and `bionic-local.sh` becomes the player's own lines (kept first) plus the bench switches (`BB_BENCH_STOPS=play:route.bbstops`, `BB_BENCH_LAPS=2`, `BB_BENCH_STOP_S=30`, `BB_BENCH_SETTLE_S=5`, `BB_BENCH_AUTOSTART=1`, `BB_BENCH_ORBIT=auto`; no `BB_FRAME_STATS`: its 10 s report hitches). 3. The game is started as the app normally does; Cross, 4.5 s, Cross at the title, the shim starts by itself once the world is loaded; the app reads the log for `bench: summary` lines and `bench: done`, with a timeout (boot + load + the route + margins). 4. The game is stopped and the save, `bbport.ini` and `bionic-local.sh` are put back from the backup and compared again; only then the marker and the backup are removed. If the app dies during the run, `BenchRunner.recoverAtStart` (first thing in `MainActivity.onCreate`) kills a game process left over and does the same restore. If the restore fails, the marker and the backup stay and the next start tries again; the dialog says so in capitals. Cancel (Menu → Benchmark → Cancel the run) restores too; changing a setting that restarts the game is refused while a run is under way.
- **A record** (`files/bbport/bench-runs/<id>.json`): time, app version, native code (libbbaot sha-256 prefix, build time, tool, catalog), `gpu_driver` (the game log's last `GPU driver:` line) and `gpu_device` (its `GPU:` line), frame generation state, every `bbport.ini` setting (except keys that look like credentials), the player's own `bionic-local.sh` lines, battery percent / charging / temperature at the start and the end, the GPU clock cap (`max_gpuclk`, `unknown` when unreadable) and the shim's `bench: kgsl` line, the route, laps and window lengths, and per stop and lap: frames, fps, 1 % low, p99, max frame time, standard deviation, `gpu_busy_pct`, `gpu_kgsl_pct`, `gpuclk_mhz`. The average FPS of a run is the mean of the stops of the last lap (the first lap is the warm-up).
- **Results**: the list (date, driver, average FPS; tick two runs), a run's detail (the table per stop and lap, the settings), **Compare** (per-stop FPS of A and B and the change, 1 % lows, then everything that differs: the driver line, GPU, clock cap, native code, app, frame generation, settings, own env lines; the lines are marked `!` and shown in colour), **Save report** (JSON + text of a run, or the text of a comparison, to Download as `Lanternborne-bench-*`), **Delete**.
- Tests: `tests/android-bench/run.sh` (host JDK; the backup and restore, the pack, the log parser, records, report, compare; synthetic files only).

### User test checklist (on the Thor, with the test APK `out/dev/Lanternborne/Bloodborne-test-bench-*.apk`)

1. **Pack**: copy the folder `analysis/bench-2026-11-30/save-route1` to the phone as `<game folder>/benchmark/save` (the game folder is the one chosen in the app, for example `ROMs/ps4/CUSA03173`, so the files end up in `.../CUSA03173/benchmark/save/userdata0000` ...). Copy `route1.bbstops` next to it as `benchmark/route.bbstops` (or leave it out to use the app's copy). Menu → Benchmark must say "Benchmark pack" with the folder and "11 save files" (or so).
2. **Safety first**: make a backup of the real save (Menu → Back up saves) before the first run. After a run the menu must show the same save as before (Continue loads where you left it).
3. **Run**: plug the phone in, Menu → Benchmark → Run benchmark → Start. Watch: the title screen, the game loads by itself (Cross is pressed), the HUD shows `BENCH stop n/6 settling / measuring`, the camera turns slowly (one turn about every 20 s), the hunter does not move. About 10 minutes in all. A dialog says "Benchmark done"; Show results.
4. **Look for**: the 12 rows (6 stops, 2 laps); lap 2 close to lap 1 (a few %); `GPU%` and `clk` filled (kgsl readable) or `-` (then the sysfs files are not readable by the app: say so); the GPU clock cap line; the driver line is the one in use. If the camera does not turn: grep the game log for `direct turn did not move the camera` (the stick fallback ran) and `bench: stop 1 start`.
5. **Compare**: change one thing (another GPU driver, `compile_threads`, frame generation), run again, tick both runs, Compare: the driver or the setting is the highlighted line. Save report: files appear in Download.
6. **Crash safety**: start a run and force-stop the app during the first minutes; start the app again: a toast says the save and settings were put back; Back up saves and check the save is yours, and `bionic-local.sh` is as it was (no `# --- the in-app benchmark` lines).
7. **Record a new route**: unchanged (`benchrun.sh --record stops NAME`); look at the logs `bench: teleport to the camera ... yaw ...` and `bench: stop N: the hunter's block says yaw ...`: the yaws should differ per stop and the hunter should look where the free camera looked.

## 7. First in-app run (2026-11-30): the title bug, fixed

- **Seen**: the app's title navigation never pressed Cross: the game sat on "Play Online / Play Offline" and the pad file stayed neutral. Two Cross presses written by hand over adb got it in.
- **Cause (read from the code; no device log of the run was available, so this is the most likely one, not a proven one)**: `BenchRunner` pressed Cross only (a) 55 s after the launch, as one pair 4.5 s apart, (b) only while `host.framesStarted()` was true and the shim's `bench: stops play` line had been read, and (c) with the next try 60 s later. After a fresh install the first start builds shaders for a minute or more, so the title screen came after the single pair had already been pressed at the logos, and the next try was a minute away; the pad file is neutral except for the 0.3 s of a press, so "stayed neutral" fits. The "Benchmark: loading your benchmark save" status could not be seen either way: the app hid its own status text once the first frame was shown. Nothing was wrong with `pad.script()` (it writes `cross lx=128 ...` through the same atomic file as the pad), as far as the code shows.
- **Fix**: from 30 s after the launch, **one Cross every 10 s** (held 0.3 s), for up to 24 presses, until the shim logs `bench: world ready` (the hunter is readable) or `bench: start`; no dependence on the first frame. A press is logged with the pad file's content read back 120 ms after it (`Cross #3 ..., pad file now: cross lx=128 ...`) in the game-independent `app_events` of the run record and in logcat (`Bloodborne: benchmark: Cross #n`). If the world is still not reported ready after 120 s a `bench_go` is sent (every 60 s after that).
- **Status**: a small chip at the top left of the game shows the state all along: *waiting for the title screen (n s)*, *loading the save (Cross pressed n times)*, *the world is loaded, starting*, *running stop 3/6, lap 1 of 2*, *stopping the game*, *cooling down: ...*, with `Run 2 of 5 (label):` in front in a sweep. The same text is the menu row's second line and the Menu > Benchmark page. The shim's own HUD line is unchanged.

## 8. Settings sweep, analysis, export (2026-11-30, not committed, not run on a device)

**Sweep** (Menu > Benchmark > "Sweep: several runs with other settings"; `BenchSweep`, `BenchCatalog`, `BenchDialog`):

- The page lists the settings of the graphics settings dialog, taken from its own tables (`SettingsDialog.PRESET_NAMES`, `UPSCALER_*`, `FPS_*`, `LOD_*`, `RANGE_*`, `SHADOW_*`, `TEXTURE_*`, `ANISO_*`, `EFFECTS`, `LANTERN_CHOICES`, `ADV_CHOICES`, `ADV_TOGGLES`, now package-private) plus output size, the GPU driver (`gpu_driver`: automatic, the phone's own, every installed driver), `compile_threads` and `lsfg_multiplier` (frame generation). Per setting: the baseline value (a button; default the player's current value, edits are marked `*`) and the values to try (tick any number).
- **Baseline** = the player's current settings by default; "the settings of a stored run" copies a stored run's swept settings as edits. **One factor at a time**: each variation is the baseline with exactly ONE setting changed; a value equal to the baseline's own is left out. The example "2 model detail values + 2 upscaling levels" is 4 variations + the baseline = **5 runs** (tested).
- **Skip baseline**: a checkbox, enabled only when a stored run (status ok) has the same baseline: the same swept settings (a missing key counts as its default), app version and native code id; then it is pre-ticked as a suggestion and the variations' records name that run as their baseline (`sweep_baseline_id`).
- The page shows the planned runs and the estimated minutes (about 10 per run: boot, title, load, 2 laps x 6 stops x 35 s, restart); the start dialog lists the runs.
- Optional **cool-down** (off by default): wait between runs, at most 20 minutes, until the battery is below 35 C. The temperature, charge and charging state are recorded at the start and end of every run anyway.
- **Execution** (`BenchRunner`): one backup of the player's save, `bbport.ini` and `bionic-local.sh` at the start (verified, marker file), then per run: `bbport.ini` is the player's file again + the sweep's edits + the one change + `cheat_health=1`, the pack's save is copied in again, the game is started, played and stopped, the record stored (`sweep_id`, `sweep_role`, `sweep_label`, `sweep_key`, `sweep_value`, `sweep_baseline_id`, `sweep_index`, `sweep_total`). The player's settings and save are restored **once, at the very end** (and by the start-up recovery after a crash). A variation that does not finish ends the sweep (the runs stored so far stay). **Stop after this run** ends it after the run that is under way; **Cancel now** ends the run under way (not stored) and restores.
- Frame generation: `lsfg_multiplier` is changed in `bbport.ini`; the running game also follows `lsfg.state`, which the sweep does not write, so check on the device that a frame-generation variation really runs with frame generation (the record's `frame_generation` line shows what the app thought).

- **Resume** (`BenchResume`, `files/bbport/bench-sweep.json`, written atomically after every run): a sweep cut short by a crash is offered at the next app start (after the save and settings are put back) and in Menu > Benchmark > "Resume sweep" until finished or discarded. It continues from the first run without a result under the same sweep id; a run still marked in progress at the start (or a game that stops by itself) counts as crashed and is stored as a `crashed` record (red badge in Results, `crashes` column in the export): after one crash retry or skip is offered, after two it is skipped by default ("Retry anyway" offered). Discard keeps the finished runs. Tests: `BenchResumeTest`.

**Results and analysis** (Menu > Benchmark > "Results and analysis"; full screen; `BenchAnalysis`, `BenchStats`):

- **By run**: one row per run: what changed ("baseline" for a base run, the setting and value for a variation, "single run"), average FPS and 1 % low (means over the stops of the measured laps: every lap but the warm-up lap 1 when there are two or more), and the change against the run's baseline in % for both, green when better and red when worse. Tap a row: the full breakdown (per stop and lap, all metrics, the settings, the driver, battery, the sweep line); "Save report" writes JSON + text to Download. Tick runs: **Compare 2**, **Delete**.
- **By setting**: choose one setting (any of the catalog, or the GPU driver actually in use); every stored result is grouped by that setting's value, across sweeps. The reference is the newest baseline run; a result is **comparable** when every other swept setting, the app version and the native code equal the reference's; each group shows its result count and how many are comparable, draws two bars (FPS, 1 % low) from the comparable results, or, when none is, from all of them and flags the group **MIXED** (the numbers include other changes).
- **Filters**: by sweep, by GPU driver, by app version.

**Export**: "Export all" writes `Download/Lanternborne-benchmark-export-<time>.zip`; "Export sweep" (filter on a sweep, or tick one of its runs) writes the sweep's runs only. The zip holds `README.txt` (the columns, how a sweep reads), `results.csv` (one row per run, stop and lap: sweep id/role/label/key/value, baseline run id, app version, native id, driver, clock cap, frame generation, battery and temperature at the start and end, all metrics, and one `setting.<key>` column per bbport.ini key), `runs.csv` (one row per run: averages and the change against the baseline), `results.json` (all records as an array) and `runs/<id>.json`. Code: `BenchExport`.

Tests: `tests/android-bench/run.sh` (host JDK; `BenchStoreTest` 29 checks, `BenchSweepTest` 9 groups: the 5-run plan, skip baseline and the identical-baseline rule, the analysis by run and by setting with mixed groups, the CSV and zip).

### User test checklist for the sweep (test APK `out/dev/Lanternborne/Bloodborne-test-bench-*.apk`)

1. **Title bug**: Run benchmark (one run). Watch the chip at the top left: waiting for the title screen, then "loading the save (Cross pressed n times)", then "the world is loaded, starting", then "running stop 1/6, lap 1 of 2". The game must get in without your help. If it does not: Report a problem right away; the record (or the game log) has `Cross #n ... pad file now: ...` lines.
2. **Sweep**: Menu > Benchmark > Sweep. For Model detail tick "Lower" and "Lowest", for Upscaling level tick one other level. Two values + one value = 3 variations + the baseline = 4 runs (two values for each setting = 5 runs); the page must show that count and the minutes. Start; the chip says "Run 2 of 5 (Model detail = Lower): ...". The game restarts for every run.
3. **Skip baseline**: after a finished sweep open the sweep page again with the same settings: "Skip the baseline run" must be ticked and say which stored run it uses; change the app/driver and it must be unticked.
4. **Stop after this run** and **Cancel now** during a sweep: the save and settings must be back afterwards (open Graphics settings: your values; Back up saves: your save).
5. **Results and analysis**: By run shows the changed setting per row and green/red percentages against the baseline; tap a row for the breakdown. By setting: pick Model detail; the groups show counts, bars and a MIXED flag only when other settings differ. Try the three filters.
6. **Export all**: a zip appears in Download; unzip it: `README.txt`, `results.csv`, `runs.csv`, `results.json`, `runs/`. Open `results.csv` in a sheet: one row per stop and lap, a `setting.*` column per key. Hand the zip to Claude to analyse.
7. **Crash safety** still holds for a sweep: force-stop the app in the middle of run 2; at the next start a toast says the save and settings were put back.
