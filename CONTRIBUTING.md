# Contributing

Thanks for helping. This file covers how to build, how to test (including the in-game benchmark), how to add tests, and what a
pull request needs. Background on how we measure and decide: [docs/PERFORMANCE_PROCESS.md](docs/PERFORMANCE_PROCESS.md). What this
fork changes compared with upstream: [docs/LANTERNBORNE_CHANGES.md](docs/LANTERNBORNE_CHANGES.md).

Testing so far was done on one device, an AYN Thor (Snapdragon 8 Gen 2, Adreno 740, Turnip driver). Numbers from other devices are
welcome, but say which device they came from.

**No game data in the repository, ever.** No eboot, no `libbbaot.so`, no screenshots of the game, no files made from your game
(`out/` is git-ignored for this reason). You need your own copy of Bloodborne 1.09 to run the game and the in-game tests. The only
game-shaped files that are committed are the reference saves and recorded routes under `tools/dev/` (see below), which we made
ourselves for testing.

## Tools overview

Everything lives in [tools/dev/](tools/dev/README.md). The scripts run from Git Bash on Windows (the Linux side then runs in WSL)
or from a Linux shell. Machine settings are environment variables with defaults, listed at the top of
[tools/dev/lib.sh](tools/dev/lib.sh): `ANDROID_SDK`, `ADB`, `ANDROID_SERIAL` (if several devices are connected), `BB_PKG` (test
package id, default `com.stedmana.lanternborne.test`), `BB_WSL_DISTRO`, `BB_WSL_USER`, `BB_OUT` (outputs, default `out/dev`),
`BB_GAMEDATA`, `JAVA_HOME`, and the optional `BB_DEVICE_LOCK` hook (a command that serialises use of a shared device; unset by
default, so no locking).

## Building

### Native code (libbbcpu, libbbgpu, libbbnet20, bb-probe, bb-prepare)

Needs WSL2 with Ubuntu on Windows, or any x86-64 Linux, about 15 GB of RAM for parallel builds and 10 GB of disk.

1. One time: `bash tools/dev/build-check.sh --setup`. It installs, under `~/bbtools`, `~/bbdeps` and `~/bbbuild`: build-essential,
   ccache, Android NDK r29, CMake 3.31, Ninja, glslang, a JDK 21 (for the Java test suites), the header-only dependencies
   (magic_enum, robin-map, VMA, Boost) and, through the repo's own `tools/android/build_bionic_deps.sh`, the NDK libraries (fmt,
   Zydis, SDL3, FFmpeg, OpenSSL, protobuf, ...). Expect 10 to 15 minutes. This flow was written for fresh machines but has not yet
   been run from scratch on one: tell us where it breaks.
2. `bash tools/dev/build-check.sh` compiles everything the way `tools/android/build_bionic.sh` does (arm64-v8a, API 30,
   `c++_shared`, RelWithDebInfo, LTO and PGO off) and reports errors and the warnings of our own code. Exit code 0 means everything
   compiled and linked. About 1.5 minutes with a warm ccache, seconds when nothing changed. It never writes into your checkout: it
   syncs the files into `~/bbbuild/<checkout name>` first. Options: `--clean`, `--no-net`, `--no-prepare`, `-j N`, `-v`.

A release build uses `tools/android/build_bionic.sh` and `build_release_runtime.py`; `build-check.sh` is what we use while developing.

### The Java app and a test APK

`bash tools/dev/build-apk.sh [--runtime] [--patch-eboot FILE]` needs Windows with Git Bash, the Android SDK (build-tools 36,
platform 36), a JDK 17+ and the WSL setup above. On Linux/macOS use the release path `tools/android/build_frontend.sh`. The script
compiles the app with javac and d8, builds `libbbpresent.so` with the NDK, rewrites the manifest and signs with a throw-away test
key. The package id is the app's id plus a suffix, by default `.test` (`--suffix`), so **the test APK installs beside the release
app and never replaces it**. Keep `BB_PKG` equal to the id the script prints; the device scripts refuse the release id.

- `--runtime` packs what `build-check.sh` just built into the APK as the runtime archive, so run build-check on the exact commit
  right before. It also compiles the game patches from **your own** `eboot.elf`: make it once with
  `python3 tools/dev/prep_image.py <your 1.09 game folder>` (written to `out/dev/gamedata/`, where the script looks), or pass
  `--patch-eboot FILE`. Without patches the game stops at launch. Keep an APK built this way private: it holds data derived from your
  game.
- Optional extras: `--drivers` (the pinned Turnip/PanVK bundle), `--mako` (the MAKO-FG model), `--recomp`, `--icon PNG` (your own
  icon; art is never committed).
- Output: `out/dev/<checkout name>/Bloodborne-<suffix>-<commit>.apk` and `latest.apk`. Install with `adb install -r -t <apk>`
  (`-r` only replaces an earlier build of the same test package). Never uninstall or clear anything of the release app.

### libbbaot.so (the game's native code), from your own game

The game runs as ahead-of-time translated native code made from your own `eboot`; it cannot be shared. Let the app build it on the
phone (Menu, Native CPU), or use the Rebuild Tool (`tools/recomp`, a submodule, or its release; see the README). The tool's hook
catalog must match the runtime: the benchmark needs the camera hook slot (the game log says `bench: off (no hook slot ...)`
otherwise). To test a library you built on a PC without importing it into the app, push it to the test package's
`files/bbport/aot-test/libbbaot.so` (through `/data/local/tmp` and `run-as <test package> cp`) and run the scripts with `AOT=test`;
the default `AOT=official` uses the library the app imported.

## Standard test suite

| what | command | needs | takes | expected |
|---|---|---|---|---|
| Device-free tests | `bash tools/dev/run-tests.sh` (runs `tests/run_all.sh` in WSL/Linux; `--only REGEX`, `--list`, `--full`) | WSL/Linux, no device, no game | about 2 to 8 min (the first run compiles everything) | **47 pass, 1 xfail (`thd_resend`), 1 skip (`prepare_sync`: needs the `tools/recomp` submodule)**, exit 0. More skips (SDL3, Zydis, fmt/boost headers, JDK) mean the setup above is incomplete, not that the code is broken |
| Device tests | `bash tools/dev/run-device-tests.sh` (`--build-only`, `--run-only`, `--skip-check`, `--only REGEX`) | an Adreno device on adb; no game needed; uses the bundled Turnip of the test package when it is installed | build 1 to 2 min, run about 15 s | 7 of 7 pass: camera-motion, motion-shader, scene-resolution, taa-shader, translation-memory (renderer on a real GPU), online-test, sema-test |
| Screenshot check | `bash tools/dev/shots/shotcheck.sh run\|check\|compare ...` | device with the test package, the reference save, `ffmpeg` on PATH | about 4 min per run | see below |
| Switch registry | `python3 tools/check_switches.py` (`tests/run_all.sh` runs it as `switches`) | Python | seconds | no drift reported, exit 0 |

The counts are those at the time of writing (44/1/1 was verified from `tools/dev/run-tests.sh`); update the table if the suite
grows.

**Known failures.** `thd_resend` (XFAIL): the Hunter's Dream client resends a request on a new connection and lacks the poller guard
that Lantern has; it cannot be tested offline. Also known: the Restore Debug Camera patch overlaps the 60/90 FPS++ patch bytes at
`0x03abc208` (an expected failure inside the Python suite). An expected failure that starts to pass is reported as XPASS: remove it
from the `XFAIL` table in `tests/run_all.sh` then.

**Screenshot check.** `shotcheck.sh` plays the standard camera route once, holds the camera at seven fixed points, takes a screenshot
at each, and compares with reference runs. Pixel diffs are useless here (enemies move, TAA, grain), so the decision is made on an
edge-detail ratio against 3 reference runs of the same settings. A run differs when the mean detail ratio is below 0.93 or a shot is
broken (more than 120 of 2304 tiles differ by more than 12 from every reference, SSIM below 0.60, or detail ratio below 0.75).
Typical use: `shotcheck.sh run ref1 "model_lod=0"` three times (ref1, ref2, ref3), then
`shotcheck.sh check ref1,ref2,ref3 mine "model_lod=2"`; exit 1 means different. Remake the references after a driver or upscaler
change. The sets live under `out/dev/shots/sets/` and are game screenshots: never commit them.

## In-game automated testing (benchmark)

Run it for any change that can affect frame time, and after anything touching rendering. It drives the real game on a device through
the **test package only**; it never touches the release app. Prerequisites: a test APK installed (see above), your game and
`libbbaot.so` set up in that test package (start it once by hand and reach the title screen), a debuggable build (`run-as` works),
and the device charged and plugged in.

### The reference save and the routes

Saves and routes are committed so everybody starts from the same state:

| file | what | check |
|---|---|---|
| `tools/dev/saves/bench-ref/` | the reference save (13 files of `savedata/1/CUSA00207/SPRJ0005`) | `bash tools/dev/bench/benchrun.sh --check-save`, or `cd tools/dev/saves/bench-ref && sha256sum -c manifest.sha256` |
| `tools/dev/bench/routes/walk.bbcam` | the standard camera route, 88 s, along a Central Yharnam street | `tools/dev/bench/routes/manifest.sha256` |
| `tools/dev/bench/routes/walk.bbinput` | the controller replay of the same walk | same |
| `tools/dev/bench/routes/route.bbcam` | the first flythrough route (75.7 s), kept for older numbers | same |

Where the save puts you, as far as it is written down: in Yharnam with a wide Cathedral Ward view and an enemy in sight; the walk
goes along a Central Yharnam street from there. The scripts turn on the test package's infinite-health setting (`cheat_health=1`) so
the replay cannot end in a death. The exact lamp, the character's level, equipment and progress are not documented yet; they belong in
[tools/dev/saves/README.md](tools/dev/saves/README.md), which is also the index of reference saves.
The scripts verify the manifest before each run and refuse a changed save. Never edit a reference save in place: a different save
changes every number. Add a new folder instead.

### How input and camera are driven

- **Pad file.** The scripts inject controller input by writing the test package's pad state file,
  `files/bbport/android-pad.state` (a line of tokens: button names and `lx=128 ly=128 rx=128 ry=128`; the script writes a temporary
  file and renames it so the game never reads half a line). The token `bench_go` starts the benchmark. Menu navigation from the
  title screen to the game is `NAV`, by default `press down; press cross; sleep 4; press cross`; set `NAV=` if your save's title
  menu differs.
- **Camera route (`.bbcam`).** The game's debug camera is driven from a recorded path, evaluated by time (so it is the same at any
  frame rate). The hunter stands still while the camera flies, so this measures rendering of the same views; the world streams
  around the hunter, not around the camera.
- **Controller replay (`.bbinput`).** The recorded controller states are replayed at the pad layer by wall-clock time, so the hunter
  walks the walk that was recorded. This is closest to real play (movement, streaming, game logic). It is not deterministic: enemy
  behaviour and timing vary, so compare means of several runs, not single runs.
- Both are enabled by `BB_BENCH_CAM=play:<file>`, `BB_BENCH_INPUT=play:<file>`, `BB_BENCH_LAPS`, `BB_BENCH_SHOTS`, ... in the test
  package's `ab.env`, which `benchrun.sh` writes; see `gpu/shim/bbport_bench.cpp` and `tools/switches.tsv`.
- **Stops route (`.bbstops`).** Places in the map that are the same every run, for comparing busy areas (design and status:
  [docs/BENCH_NOCLIP_PLAN.md](docs/BENCH_NOCLIP_PLAN.md)). Record with `benchrun.sh --record stops NAME`: fly the free camera
  (Cross + L3), hold L3 + Triangle for 0.5 s and the hunter is warped to the camera, the view returns to the hunter, and its landing spot
  is saved as a stop; hold L3 + R3 to write `routes/NAME.bbstops` (text: `bbstops 1`, then `stop x y z yaw` lines). Play with
  `STOPS=routes/NAME.bbstops bash benchrun.sh RUN`: per stop the hunter is warped there, `BB_BENCH_SETTLE_S` (5 s) passes unmeasured, then a
  `BB_BENCH_STOP_S` (30 s) window `stopN` is measured with the controller neutral except the right stick held sideways
  (`BB_BENCH_ORBIT_RX`, 230), so the camera orbits the standing hunter; `LAPS` repeats the list. Infinite health is forced for both.
  It replaces `CAM=` / `INPUT=` for that run. The camera is turned directly at `BB_BENCH_ORBIT_DPS` (18 degrees a second, one turn in
  20 s) through the direct camera hooks when they are installed (`BB_BENCH_ORBIT=auto`, the default; `stick` / `direct` force one),
  because 170 was inside the game's stick dead zone. `BB_BENCH_AUTOSTART=1` starts the route by itself once the hunter has been readable
  for `BB_BENCH_AUTOSTART_S` (8) seconds. Each window's line also has `gpu_kgsl_pct` and `gpuclk_mhz` (averages of the kernel driver's
  `gpu_busy_percentage` and `gpuclk`, sampled twice a second; `na` when the process may not read them); `gpu_busy_pct` (the meter's
  timestamps) is `na` when it produced no spans (it read 0 in every heavy window on the Thor).
- **The in-app benchmark** (Menu → Benchmark, in the release app too). It runs the stops route without a PC: it backs up the player's
  save, `bbport.ini` and `bionic-local.sh`, puts the pack's save in, presses Cross twice at the title through the pad file
  (`PadBridge.script`), lets the shim start by itself (`BB_BENCH_AUTOSTART`), reads the `bench:` lines of the game log and puts everything
  back (a marker file repairs it at the next app start after a crash). Each run is a JSON record in `files/bbport/bench-runs/`
  (settings, GPU driver, battery, clock cap, per stop and lap); the menu lists, compares and saves them to Download. Code: `BenchStore`
  (data; `tests/android-bench/run.sh`), `BenchRunner`, `BenchDialog`, and for sweeps and results `BenchSweep` (one-factor-at-a-time plans, tested), `BenchCatalog` (the settings dialog's tables), `BenchStats` (analysis, tested), `BenchAnalysis` (the full-screen view) and `BenchExport` (zip with JSON, CSV and a README; tested). **The app carries no save.** The pack is a folder named `benchmark`
  inside the game folder (or `Download/Lanternborne-benchmark`) with `route.bbstops` (optional: the app's route1 is used without it) and
  `save/`, the files of `savedata/1/CUSA00207/SPRJ0005` (`userdata0000` ... `userdata0010`, `backup0000`, `backup0010`). Make one with
  `benchrun.sh --record stops NAME` and `--pull-save NAME`; a route must be played from the save it was recorded on.

### The standard protocol: `std.sh`

`bash tools/dev/bench/std.sh NAME ["BB_SOME_SWITCH=1"] [NAME2 "ENV"]`

One launch per name. The camera route runs once as a **warm-up lap** (first-time work: shader and pipeline compiles, texture
streaming; it is measured and reported, but it is not the number). Then the controller replay of the same walk runs: **the replay
window (`input`, about 89 s) is the number.** No cool-down between runs; do single runs first and repeat only what moves. A run takes
about 5 minutes. Per run the script installs the newest test APK from `out/dev` (or `APK=`), applies the benchmark settings to the
test package's `bbport.ini` (preset 3, native output, GSR2, 60 FPS cap, ...; `BASE_KV=` overrides), turns the Atlas map off, stages
the reference save, writes `ab.env`, launches, waits for the title, navigates, waits for the load, sends `bench_go`, polls the log
and collects everything.

**Always restore the user's state.** The scripts copy the test package's own `ab.env`, `bbport.ini`, Atlas setting and **save
files** before the first change and put them back byte for byte when a run ends or is interrupted (a copy is also kept in
`out/dev/bench/userstate-*`). If you write your own device script, do the same: never leave the reference save in the package, never
leave `ab.env` without the line that points `BB_AOT` at the right library, and do not delete saves.

Useful variables: `LAPS`, `SHOTS=5,12` (stills at those path seconds), `FRAME_LOG=1` (a per-frame CSV), `TL=input` (a timeline of
the replay window), `NOINPUT=1` / `NOCAM=1`, `GOD=0`, `GATE=0` (skip the battery/GPU gate: charge at least 50 %, charging, GPU not
capped; `BB_GATE_GPUCLK` also pins a clock), `AOT=official|test`. `bash tools/dev/bench/benchrun.sh --help` lists them all.

### What the output means

`out/dev/bench/runs/NAME-bench.csv` has one row per window (`lap1`, `lap2`, ..., `input`):

| column | meaning |
|---|---|
| `fps` | frames / duration of the window |
| `low1_fps` | frame rate of the slowest 1 % of the frames: stutter |
| `p99_ms`, `sd_ms`, `max_ms` | 99th percentile, spread and worst frame time |
| `gpu_busy_pct` | share of the window the GPU was busy; empty unless frame stats are on (`BB_FRAME_STATS=1` in the ENV; it costs a little and makes the 1 % lows pessimistic) |

Reading it: a GPU busy share near 100 % (or the game log's meter saying frames wait for an earlier frame on the GPU) means
GPU-bound: only cheaper rendering helps. A low share with FPS under the cap means CPU-bound (guest code, driver submission,
streaming): look at `TL=input` timelines, `bench/tprof.py` (per-thread CPU) and `bench/cpusamp.sh` (clocks, temperatures) run next
to the benchmark. Also in `runs/`: `NAME-game.log` (the whole game log: check the "N of M known BB_* switches" line and your own log
line), `NAME-bench.log`, `NAME-env.txt`, `NAME-gate.txt` (battery, GPU cap and temperature at start and end),
`NAME-shot-*.png`, and `bench-all.csv` (all runs). `bench/walkcheck.sh` checks that the replay still follows the camera route.

### Comparing A and B

Same APK base, same `libbbaot.so`, same save and routes, same settings, same device state. Alternate A B A B (a hot device runs
slower than a cool one, and later runs start hotter). Use at least three pairs for anything under about 5 %, and compare the replay
window's `fps` and `low1_fps` as medians. Identical runs differ by a few FPS, so a difference under that is noise. For a perf change
put before/after numbers, the device, the commits and the exact commands in the PR. Other areas and bosses need their own route or
save: numbers from the standard route say nothing about them.

## Adding things

**A device-free test.** Write `tests/test_<name>.{c,cpp,py}` (SPDX line first; no GPU, device or game file). In `tests/run_all.sh`
add a registry line and a function next to the similar ones:

```bash
reg my_thing  "what it protects (file it covers)"
t_my_thing() { "$CXX" "${CXXFLAGS[@]}" -Isrc tests/test_my_thing.cpp -o "$(bin my_thing)" && "$(bin my_thing)"; }
```

The function returns 0 (pass), 1 (fail) or 77 after `skip "reason"` (a missing tool). Python tests are picked up by the `python`
entry (`unittest`). Run it with `bash tools/dev/run-tests.sh . --only my_thing`. A known bug goes into the `XFAIL` table with a
reason. A test that protects a decision should also have a mutant build (`-D..._MUTANTS`, which must fail), as the `lt_*` tests do.

**A device test.** For a renderer test add `add_executable(<name>-test EXCLUDE_FROM_ALL ../tests/test_<name>.cpp
../tests/test_gpu_runtime_stubs.cpp)` in `gpu/CMakeLists.txt` like its neighbours (`-UNDEBUG -fPIC`, hidden visibility: see
`scene-resolution-test`), then add the target to the `targets` list in `tools/dev/run-device-tests.sh`. For a C test that links the
runtime, build it in the loop next to `sema`/`online` in the same script. A new `runtime_*` symbol that libbbgpu imports must also
exist in `tests/test_gpu_runtime_stubs.cpp` (the script warns). Exit code 0 is a pass; print `SKIP ...` as a line to skip.

**A switch.** New `BB_*` environment switches are registered in `tools/switches.tsv`: add the code that reads it, run
`python3 tools/check_switches.py --write` (adds the name, infers its kind, regenerates `gpu/shim/bbport_switches.inc`), fix the kind
if it guessed wrong, then `python3 tools/check_switches.py` must pass. libbbgpu logs the switches that are set at start ("N of M
known BB_* switches") and flags unknown names, which is how a typo shows up.

**A reference save.** Make it in a test package only: turn on infinite health, play to the spot, rest at a lamp so the game saves,
force-stop, then `bash tools/dev/bench/benchrun.sh --pull-save <new-name>`. It copies the package's save files into
`tools/dev/saves/<new-name>/` and writes `manifest.sha256`. Add a `README.md` there and a row in `tools/dev/saves/README.md`: the
place in the game, the character state, which routes use it. Never commit a save you play on. Select it with `SAVE=<new-name>`.

**A route or input replay.** Record on the device with the script, starting from the reference save so the start state is the
same: `bash tools/dev/bench/benchrun.sh --record cam <name>` (a camera path; `FREECAM=1` turns the game's free camera on so you can
fly it), `--record input <name>`, or `--record both <name>`. It installs the APK, stages the save, starts the game and waits. On the
device: load the save, stand where the route starts, hold **L3 + R3** (both stick clicks) for about 1.5 s and let go (a red REC
indicator shows), fly or walk the route, then hold **L3 + R3** again for 1.5 s. The script copies `<name>.bbcam` /
`<name>.bbinput` to `tools/dev/bench/routes/`. (Under the hood these are `BB_BENCH_CAM=record:<file>` and
`BB_BENCH_INPUT=record:<file>`.) End where you began, because the camera jumps back to the start at each lap. Keep it within a few
tens of metres of the hunter and in one area, since streaming follows the hunter, not the camera. 30 to 90 s is enough. Name it
`<area>-<what>` (`walk` is the standard one). Commit the files, a line for each in `routes/manifest.sha256`, and say in the PR which
save it starts from. Do not change existing routes; add new ones, so old numbers stay comparable. Check a new route with
`bench/walkcheck.sh`: replaying it should give the same pictures as the camera path.

## Keeping up with upstream projects

Lanternborne is built from three projects that are still moving. Check their new releases (and notable commits) from time
to time, and port what helps: bug fixes, performance work, game compatibility fixes and Rebuild Tool changes.

| Project | What we take from it | Last reviewed |
|---|---|---|
| [Bloodborne-Android](https://github.com/ducvd89/Bloodborne-Android) by ducvd89 ([releases](https://github.com/ducvd89/Bloodborne-Android/releases)) | The whole port: runtime, renderer, app, drivers, Bloodframe | Android 2.4.2 (`d975090`, 2026-12-16 merge; fork point 2.3.0 `1600cc0`) |
| [Bloodborne Android Rebuild Tool](https://github.com/ducvd89/Bloodborne-android-rebuild-tool) by ducvd89 ([releases](https://github.com/ducvd89/Bloodborne-android-rebuild-tool/releases)) | The native-code compiler; our fork [Lanternborne-rebuild-tool](https://github.com/stedmana/Lanternborne-rebuild-tool) only adds catalog entries | 1.3.0 (`6ebb33b`) |
| [Lantern Engine](https://github.com/Awakenchan/LanternEngine) by Awaken ([releases](https://github.com/Awakenchan/LanternEngine/releases)) | Renderer, shader, pacing, engine and online fixes (PC) | `a4b92fc` (0.9.44 beta 1, 2026-12-16; earlier `5b00f48`) |
| [bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) by deadinside28 ([releases](https://github.com/deadinside28/bloodborne_pc/releases)) | The PC port both Android and Lantern descend from | 0.8-pre1 (`ecc40e8`, 2026-12-16; earlier 0.7 `0fc2921`) |

How to review a new release:

1. Read its release notes and list the changes, then diff against the "last reviewed" version above.
2. Sort each change: **take** (fixes a bug or a slowdown we also have), **adapt** (useful, but written for the PC, or for a
   different memory model or driver: port the hunk, keep Android's UMA / Adreno / Turnip paths), or **skip** (PC-only,
   already done here, or worse on the AYN Thor). [docs/LANTERNBORNE_CHANGES.md](docs/LANTERNBORNE_CHANGES.md) section 4
   lists what we already took from Lantern and what we skipped on purpose.
3. Port changes as normal pull requests: behind a `BB_*` switch when they could change behaviour, with the test suite
   and, for anything that touches performance, a before/after benchmark ([docs/PERFORMANCE_PROCESS.md](docs/PERFORMANCE_PROCESS.md)).
   Keep the original SPDX lines and credit the source commit in the commit message.
4. Rebuild Tool updates: rebase the catalog branch of our fork onto the new upstream tag, repack the Android package
   (upstream's program with our `variants/`, see that fork's release notes), release it and update the pin in
   `tools/android/fetch_recomp_android.sh`. An ABI change also needs the runtime's `BbrAbiVersion` and the app's check.
5. Update the "Last reviewed" column in this table in the same pull request, even when nothing was taken.

Watching for releases is easiest with GitHub's **Watch → Custom → Releases** on each repository above.

## Pull requests

Before you open one:

- [ ] `bash tools/dev/build-check.sh` passes (exit 0) on the exact commit.
- [ ] `bash tools/dev/run-tests.sh` passes; new behaviour has a test; the counts in this file are still right.
- [ ] Changes to the GPU or renderer: `run-device-tests.sh` passes. Rendering changes also need `shotcheck.sh check ...` or
      screenshots you have looked at.
- [ ] Performance changes: before/after numbers from `std.sh` on the same base commit, save and route (replay window), with the
      device named, the settings and the commands, repeated if the change is small. A change that costs FPS needs a reason.
- [ ] New switches are in `tools/switches.tsv` and `check_switches.py` passes.
- [ ] No game-derived files: no eboot, `libbbaot.so`, game screenshots, shader dumps, icons, or saves other than the reference saves
      under `tools/dev/saves/`. Check `git status` and the diff.
- [ ] Licence: the project is GPL-3.0-or-later. New source files start with `SPDX-License-Identifier: GPL-3.0-or-later`. Code taken
      from [Lantern Engine](https://github.com/Awakenchan/LanternEngine) keeps its SPDX line and attribution (port the hunks you
      need, not whole files). Code from [ducvd89/Bloodborne-Android](https://github.com/ducvd89/Bloodborne-Android) keeps its own
      notices.
- [ ] Small, reviewable commits whose messages say what and why; name the device you tested on.
