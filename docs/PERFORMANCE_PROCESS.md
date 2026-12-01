# Performance process: how we diagnosed and improved speed on the AYN Thor

This is a working guide for contributors and for AI agents doing performance work on this fork. It describes the loop we used, the benchmark rig, what we found, what did not work, and where to look next. Every number comes from our own notes and was measured on **one device: the AYN Thor** (Snapdragon 8 Gen 2, Adreno 740, bundled Turnip driver, Android 13). Nothing here is known to hold on other hardware.

For the list of changes themselves see [LANTERNBORNE_CHANGES.md](LANTERNBORNE_CHANGES.md). For build, test and contribution rules see [../CONTRIBUTING.md](../CONTRIBUTING.md). This file does not repeat either; it explains the method.

Scripts named below live in `tools/dev/` (bench scripts). Names (`std.sh`, `benchrun.sh`, ...) are the ones we used; check that directory for what is there now.

## 1. Goals and constraints

- **Target:** a steady 50 to 60 FPS on the Thor, and at the very least a steady 40. The 1 % low frame rate matters as much as the average: a 41 FPS average with 22 FPS lows does not feel like 40.
- **Same render resolution and fidelity.** The benchmark settings are render preset 3 (the scene renders at 960x540), the GSR 2 upscaler, 1080p output. Speed must not come from rendering fewer pixels or switching effects off. Where a change trades detail for time (model detail distance, section 7) it is judged by whether it is visible, not only by FPS.
- **Performance over visual extras.** Optional visual features (for example screen-space GI, which cost 9.8 FPS) are pointless while the game cannot hold 40, so they are not worked on until the speed goal is met.
- **"Max performance while it looks good, not at any cost."** A change that is faster but corrupts a frame once in a while stays off.
- **Reality check on the starting point.** Official 2.3.0 measured 36.6 FPS (input replay) and 35.9 (camera lap) on our standard benchmark. The fork's early state was 35 to 37. Later builds reach roughly 41 to 43 on the camera lap and 40 to 42 on the replay. The goal is not met yet.

## 2. The loop

```
measure -> decide CPU-bound or GPU-bound -> pick the single most effective change
   -> implement behind a BB_* switch (default off) -> A/B benchmark
   -> default-on only if it wins (and is safe) -> record the result, win or not
```

Rules that made this work:

1. **One change per switch, default off.** A switch can be flipped in a single launch, so A/B needs no rebuild. Register it (section 8).
2. **Decide the limit before choosing a fix.** A GPU fix on a CPU-bound route measures as nothing (section 7 shows this happening to us).
3. **Single runs first, repeats only for big movers.** The noise (section 4) is larger than most ideas. Look for effects of several FPS or clear changes in the lows, not 0.3.
4. **Record negative results.** Most of what we tried did nothing measurable (section 6.2). The notes of what did nothing are what stops the next person repeating it. Keep the switch (off) if it is correct and cheap, drop it if not.
5. **Default-on needs more than FPS.** For anything touching correctness (write tracking, shaders) we also required a verification mode with zero misses, a soak of several back-to-back runs, and a screenshot check (section 4.4).

## 3. Deciding what limits the frame

### 3.1 Tools, cheapest first

| Tool | How | What it tells you |
|---|---|---|
| Bench summary | `BB_BENCH_*` switches (section 4) | `fps`, `low1_fps`, `p99_ms`, `sd_ms`, `max_ms`, `gpu_busy_pct` per window, in the game log |
| `BB_FRAME_STATS=1` | 5 s report in the game log | Frame pacing line, per-stage busy shares, and the bottleneck meter's `Limit:` verdict |
| `BB_FRAME_LOG=<file>` | per-flip CSV, works without `BB_FRAME_STATS` | Per-frame times plus many counters (protect time, faults, lock waits, compiles, draws, ...) |
| GPU busy | kgsl `gpu_busy_percentage` from sysfs, sampled every 2 s | The fraction of time the GPU worked |
| Per-thread CPU | `tprof.py` (a copy of `thread_profile.py` for the test package): `/proc/<pid>/task/*/stat` once a second | CPU share per thread and per core class |
| Thread sampling | `BB_SAMPLE_THREAD=<comm prefix>` or `@main` (needs `BB_FRAME_STATS=1`) | Hot guest/host addresses of one thread; perturbs it, so no absolute timings |
| simpleperf | `run-as <pkg> simpleperf record -t <tid>` (`cpu-cycles` works, `cpu-clock` is refused) | Per-function busy time, syscall callers with call stacks |
| `BB_TIMELINE=<file>` (+ `BB_TIMELINE_WINDOWS=lap1\|input\|all`, `BB_TIMELINE_SECS`) | event recorder written once at the end | Frame phases A/B/C, GPU span of each submission, idle gaps, slow sections and lock waits (over 0.3 ms) with thread and caller |
| `BB_GPU_PROFILE=1` | per-pass GPU time | Which render passes cost what; compare profile runs only against profile runs |
| `BB_PIPELINE_STATS=1` | Turnip's per-shader statistics (instructions, registers, waves) | Whether shader ALU or register pressure could matter |
| `BB_PASS_LOG=1`, `BB_IMAGE_AUDIT=1` | pass and image census | Load/store behaviour of targets, which images lack UBWC |
| `BB_PROTECT_TRACE=1` (with timeline) | every write-tracking `mprotect` and write fault | Counts per site and thread |

Only turn on what you need: `BB_FRAME_STATS` itself used to cost a hitch every 10 s (its memory report walked `/proc/self/maps` under the mmap lock); `BB_MEMSPLIT_S=0` removes it ([228804c](../../../commit/228804c6715ba660fdbd2de2697c57287d0a9366)). Prefer `BB_FRAME_LOG` for frame-time work. Instrumentation that prints inside a lock can deadlock a run: use `write(2)` and print after releasing.

### 3.2 The decision procedure

1. **Is the GPU saturated?** Sample kgsl busy during the measured window. We saw 94 to 99 % early on (GPU-bound), and 84 to 90 % after the GPU-side fixes. A figure above about 93 % means the GPU is the limit. Lower means the GPU waits for the CPU. The meter's `Limit:` line (for example `Limit: present`) gives the same verdict from the frame's own stage times, but it has no CPU clock input, so a slow CPU can look like a GPU limit.
2. **If the GPU is idle part of the time, find who it waits for.** The timeline showed the frame as one serial chain: the guest's first submit comes about 8 ms after the previous frame's decode end (phase A), the guest submits (B, about 5 ms), then decoder and draw recorder finish the tail (C, about 10 ms), and only then does the GPU get its single content submission. Chain A+B+C was 22.9 ms, the GPU 20.6 ms. The chain, not the GPU, set the period, and the GPU idled 2.2 ms per frame in the slack. Consequence: a GPU saving of X ms bought only about X/2 of period until the CPU chain also shrank.
3. **Check each stage's busy share.** At that point: game main thread 73 % busy (16.7 ms CPU), draw-recording thread ("stage B") 71 %, GPU 89 %. Three stages, each 16 to 21 ms. Stage B is serial (about 1300 packets per frame, about 10 us each).
4. **Look at threads and cores.** Total process CPU was about 390 % of one core. Worker and render threads were mostly in futex waits, not spinning, so there was no spin loop to fix there.
5. **Isolate with switches and controls.**
   - Scale test: if FPS follows pixel count the GPU is limiting. Change the render preset once to see it.
   - GPU-only knobs (model detail, shadow size, effects) move GPU-bound views and do nothing on a CPU-bound route. Use that to classify a route: `model_lod` made no difference on the standard route, so that route is CPU-limited (section 7).
   - Negative controls prove a mechanism is real: `TU_DEBUG=noubwc` with the format-list fix on cost about 5 FPS, so UBWC was worth about 5.
   - `BB_OBJECT_MOTION=0`, `BB_EARLY_Z=1`, `BB_ROBUST2`, `BB_LIFTER=1` each showed no change in the G-buffer pass time, which ruled the shader-side hypotheses out.
6. **Heat changes the answer.** Right after a cool start the Thor is GPU-bound. In one long session about 2.5 minutes in, the board sensor (`xo-therm`) reached about 72 C and the kernel lowered the CPU caps (gold cores 2803 to 1286 MHz, prime 3187 to about 1600 to 1700 MHz) while the GPU stayed at 680 MHz and kgsl busy fell from about 98 % to 91 to 93 %. That makes sustained play CPU-limited. Later bench sessions sampled the frequency policies through adb for a long time and did not see the caps again, so treat the throttle as a condition to check (log cluster clocks and temperatures every 5 s with `cpusamp.sh`), not as a constant.

### 3.3 Where the time actually went

Per-frame numbers from the camera-lap window on lantern-port after the first GPU fixes (period 22.9 ms, 43.7 FPS):

| Part | ms/frame | Notes |
|---|---|---|
| 960x540 G-buffer passes (6 colour targets + D32S8) | 5.5 | biggest GPU item; a lower bound (the profile lists only the top 30 labels per report); a later per-pass profile measured 8.4 ms for these passes on the camera lap |
| GPU idle between submissions | 3.6 (profile) / 2.2 (timeline) | the frame is submitted only after the CPU chain finishes |
| Upscaler block (camera motion, GSR 2 convert + upscale, after-upscale) | 3.0 (4.3 before the sharpen fusion) | GSR 2 upscale itself 1.5 |
| 4096x4096 shadow passes | 1.3 | about 4 per frame |
| UI composite 1920x1080 | 1.2 | |
| Other single-target 960x540 passes, compute | about 3 to 4 | |

Guest main thread: about 16.8 ms of CPU per frame, of which the game's own update (phase A) is about 8.5 ms spread over hundreds of guest functions (no function over about 0.12 ms except one spin wait of about 1.1 ms). Kernel time on that thread is about 10 %, about 265 syscalls per frame, mostly real futex wakeups of the game's own job system.

Write tracking (how the renderer notices the guest changing memory) is the main source of **spikes**: about 100 `mprotect` calls per frame, roughly 11 write faults per frame, and in frames over 35 ms the fault, protect and lock-wait time accounted for 45 to 70 % of the excess.

## 4. The benchmark rig

### 4.1 Pieces

- **In-game recorder/player** (`BB_BENCH_CAM`, `BB_BENCH_INPUT`, `BB_BENCH_LAPS`, `BB_BENCH_SHOTS`, [bench merge](../../../commit/fcb3324f040a896aa48cc9e01501d442af1b45c1)). A camera path is recorded and replayed by time (so it is the same at any frame rate); a controller recording is replayed by wall clock after the camera laps. Per window it logs one line: `bench: summary window=lap1 frames=... fps=... low1_fps=... p99_ms=... sd_ms=... max_ms=... gpu_busy_pct=...` (gpu_busy needs `BB_FRAME_STATS=1`, otherwise `na`). Other markers: `bench: start`, `bench: lap N start/end`, `bench: input start/end`, `bench: done`, and `bench: off (...)` or `bench: cannot play ...` for a problem. All switches are off by default and cost nothing when unset.
- **Reference save and route.** Recorded once by playing: a route of 30 to 60 s that ends where it began, in one area (world streaming follows the player, not the camera, so a route that leaves the hunter's area is not comparable with play), and a short controller recording of walking in. The save itself is game-derived and not committed.
- **Runner** (`benchrun.sh`, wrapped by `std.sh`): takes the device lock, installs the newest test APK with `install -r -t` (never uninstall), applies base settings (including infinite health so replays cannot end in death), puts the save in place, launches, presses through the title, waits for the load, starts the bench, polls the log for `bench: done`, pulls logs and screenshots, appends rows to a CSV (`run,window,frames,dur_s,fps,low1_fps,p99_ms,sd_ms,max_ms,gpu_busy_pct`), restores settings and force-stops the test package.
- **Test package.** All device work uses a side-by-side package built with a different application id (`build-apk.sh --suffix`), never the release app. Switches reach it through its `ab.env`.

### 4.2 The standard protocol (`std.sh`)

One launch = one camera lap (warm-up; also measured, called `lap1`) then the controller replay of the same recorded walk (window `input`; the main number). No cool-down between runs: we chose speed over perfect science. Compare like with like: same APK, same save, same route, same settings, alternating A/B/A/B order, and note the battery and start temperature.

Interpretation:

- **`lap1` is deterministic** (camera path by time) and the right window for verdicts. It includes first-time shader and texture work, which is a small constant.
- **`input` is harder on the device and noisier**: the replay is by wall clock, enemies behave differently each run, and it diverges (median guest phase A varied 3 to 9 ms between identical runs). Use it as the second opinion, and weigh `lap1` in verdicts.
- Use `BB_FRAME_LOG` and `BB_TIMELINE_WINDOWS=input` for spike work; they add no measurable spikes (p99 and max matched plain runs).

### 4.3 Noise and thermals

- Same build, same settings: `lap1` varied by about 1 FPS (for example 34.8 vs 35.4, or 40.1 to 40.9 over many runs). `input` varied 3 FPS or more (identical runs gave 38 to 46; a 5-run base ranged 38.1 to 45.5). Anything under about 1 FPS on `lap1` or 2 FPS on a 1 % low cannot be separated from noise with a handful of runs.
- **Start temperature moved results more than almost any switch.** Runs made back to back each started hotter and FPS fell with run order (38.0, 37.7, 36.9, 36.6, 36.3 across five runs). A cool start (board sensor under about 52 C) gave 38.8 vs a hot start 36.9 to 38.0.
- Gate before a run: battery at least 50 % and charging (at 100 % the status reads "full" rather than "charging"; check manually and skip the gate), GPU `max_pwrlevel` 0 and max GPU clock 680 MHz (a low battery caps the GPU to 401 MHz).
- A fixed-window protocol was also used for sustained measurements: play to 5:00 and measure 4:00 to 5:00. It showed the CPU-throttled regime (section 3.2).
- The only reliable way to see a small effect is three or more alternating pairs, paired deltas, and a mechanism in the counters (for example fewer `mprotect` calls, fewer frames over 35 ms). One run each cannot support a verdict.

### 4.4 Checking that the picture did not change

Pixel diffs fail on this game: with identical settings two runs of the same route have SSIM 0.87 to 0.98 per shot, because enemies move differently, TAA and grain vary and lamps flicker. Changing `model_lod` from 0 to 2 gave the same spread, so a pixel threshold cannot tell them apart.

What does differ systematically is detail. The screenshot regression check (`shotcheck.sh run|check|compare`) plays the camera route (no input replay), takes seven stills at fixed path times, and compares against **three reference runs** of the same settings:

- **Detail ratio** = mean Sobel edge energy of the shot over the references' mean. The run is "different" if the mean ratio over the shots is below 0.93. In calibration, same-setting repeats scored 0.97 to 1.04 and `model_lod=2` scored 0.87 to 0.89.
- **Broken shot** = more than 120 of 2304 tiles differ by more than 12, or SSIM below 0.60, or a detail ratio below 0.75 (a black patch, a missing character, a corrupted effect).
- Limits: margin about 0.04 on each side; dark scenes hide small losses; remake the references after any driver or upscaler change; a single reference is noisier.
- For a quick look, stills at fixed times (`BB_BENCH_SHOTS`) from the same camera pose can be compared by eye or with a mean-abs-diff script. The noise floor for identical settings was mean abs diff about 1.5 to 6 and 0.1 to 1 % of pixels over 40 (grass, cloth, particles).

For correctness-sensitive changes we added a purpose-built verifier instead of relying on pictures (for example `BB_WT_VERIFY` hashes guest pages to detect a missed write, with a self-test mode that plants misses to prove the check works).

### 4.5 Pitfalls we hit

| Pitfall | Symptom | How to avoid |
|---|---|---|
| **Stale runtime packed in the APK.** The test APK packs whatever the last compile-check built, which may not be your commit. | Your change has no effect; the log has no line of your own; the switch is flagged in the log as not in the registry. We saw `BB_MODEL_LOD_RANGE` listed under `Switches: not in the registry` in a run from an older runtime. | Compile-check the exact commit right before packing. In the game log check `Switches: N of M known BB_* switches set` (M should match `tools/switches.tsv`) and your change's own log line. Also: the packer copies the launch script from the last synced tree, so a fix committed after the sync is not in the APK. |
| **Missing game patches.** An APK built without the game's patch parts runs an unpatched game. | Different behaviour and speed from the reference build. | Build with the patch step enabled (see CONTRIBUTING). Compare only builds made the same way. |
| **A bench script wiped user settings.** The original runner ended each run by rewriting `ab.env` to an empty file, which dropped the line that points `BB_AOT` at the test library. | Later runs silently used a different translated-code library, changing results. | Back up and restore `bbport.ini`, `ab.env` and the save around every run; verify `BB_AOT` in the log. Use the fixed copy of the runner. |
| **A second-screen map left enabled.** | Cost about 3.4 FPS (about 9 %). A "regression" of 3 to 5 FPS was this, not the merged code. | Turn it off in the benchmark settings, and make the runner set it. |
| **CPU-limited route hides GPU wins.** | Model detail changes showed nothing on the standard route. | Also measure a static GPU-bound view (section 7) when testing GPU work. |
| **Non-reproducible translated-code builds.** The tool sizes its shards from free RAM, so two builds of the same input differed. | A/B of two builds measured the shard split. | Pin the plan (`BBR_FAKE_MEM_GB=12` in our builds). Rebuild in the same environment. |
| **Base always first in a pair.** | An "input +3.8" gain in 5 of 5 pairs, but with base always first an order effect could not be excluded. | Alternate the order; a result needs a reversed-order confirmation. |
| **`taskset -c` does not exist** in the device's toybox. | The game exited at start with thread-placement settings. | Use a hex mask (fixed in the launch script). |
| **Editing a shared script while another run uses it.** | bash reads scripts incrementally. | Copy before modifying. |
| **Instrumentation changing the result.** | The 10 s hitch from the memory report; a `printf` under a lock deadlocked a run. | Check with an instrumented vs plain A/B; keep hot-path output out of locks. |

## 5. Switches: how to add one and read what is set

- Every `BB_*` environment name is listed in `tools/switches.tsv` (name, kind, layers: native code, launch script, app). `python3 tools/check_switches.py` fails on drift (a name in code but not the registry, or an app setting nobody reads); `--write` regenerates the registry and `gpu/shim/bbport_switches.inc` from the code.
- At start the game logs `Switches: N of M known BB_* switches set: ...` listing what is set, and `Switches: not in the registry (a typo? ...)` for unknown names. Read this line first in every perf log.
- To flip a switch for a test, put `export BB_X=1;` in the test package's `ab.env` (the bench runner does this from the `ENV` argument; end the file so it always exits successfully). Settings that are in `bbport.ini` can also be set from the menu.
- For A/B inside one session, `BB_AB_SWITCH` / `BB_AB_FLIP` alternate a switch while the meter prints `Limit A/B`; heat drift is balanced by alternating the order. We mostly used separate launches because it is simpler to reason about.

## 6. What worked, what did not

All numbers are `lap1` / `input` FPS unless marked, from alternating runs on the standard rig. Commit links are to the merge or the default-on change.

### 6.1 Kept (default on)

| Change | Measured effect | Mechanism |
|---|---|---|
| `BB_IMAGE_FORMAT_LIST` mode 5 ([4cedff0](../../../commit/4cedff0ffc1e8514fa03227fd046548114376a89); mode 1 earlier, [35cf637](../../../commit/35cf63797691a20c368fd2be4060c3b915f6848e)) | Baseline mean 35.4 -> 37.1 with mode 1; mode 5 lap1 +2.8, input +4.6 over mode 1 (about 40.2 / 42.2). Negative control `TU_DEBUG=noubwc`: -4 to -5 FPS | Colour images made with the mutable-format flag and no format list lose UBWC (the tiler's framebuffer compression) on Turnip. A format list keeps it, but only if every format in the list is UBWC-compatible: broad lists were rejected for the scene targets, pairs of UNORM/SRGB were accepted. Found by reading Mesa source, then proven by Mesa's own perf log and an image audit |
| `BB_SHARPEN_FUSE` ([26af508](../../../commit/26af50813b70d4bd35d26e8a11abb51726aa5b80)) | lap1 38.6 / 37.7 / 39.2 vs 36.4 to 37.1 base (9 runs); about +2 | Sharpen straight into the UI image instead of a scratch copy plus two blits; removes about 8 all-commands barriers. The upscaler block fell from 4.3 to about 3.0 ms |
| `BB_PIPE_WAKE_TARGET` ([3010bef](../../../commit/3010beff7c32b2c8f14a6175a665a68bbafcb8dd)) | lap1 +0.4 (3 of 3 pairs ahead) | Stage B woke stage A with a futex wake after every packet; now only when the position A waits for is reached |
| `BB_WT_MERGE` and `BB_WT_DEFER` ([3cbf676](../../../commit/3cbf6763dc33172173e715fcc266f374cb6f0707)) | input 1 % low +0.84, p99 -1.45 ms, frames over 35 ms -25 % (101 -> 76); FPS flat | One `mprotect` per write fault instead of 1.66; deferred re-protects. Gated by a missed-write verifier (0 misses over up to 165 M page checks per run), a 3-run soak, a screenshot pair and a playtest |
| Persistent driver pipeline cache, async compile, parallel warm-up ([5008c1e](../../../commit/5008c1e566eb8b2edc3b6070a5db8fce1aae1f93)) | Warm runs compile 0 pipelines | Targets start-up and area-entry stutter, not average FPS |
| Precise pacing, cap to refresh, frame-start pacing, fast loading | Smoothness and loading time; not measured as FPS | Ported from Lantern Engine; pacing statistics in the `Frame pacing+` line |
| `BB_MEMSPLIT_S` ([228804c](../../../commit/228804c6715ba660fdbd2de2697c57287d0a9366)) | Replay 1 % low 16.2 -> 23.1, frames over 70 ms 25 -> 6 | Removes a 10 s hitch caused by the stats report itself |
| Model detail distance, Thor default 50 % ([88be056](../../../commit/88be05644b8580e3e29effe627a6a0f74ca19218), [f6989f5](../../../commit/f6989f5926704d5a4c445636d21afe95c0012b78)) | GPU-bound views about +7 % to +40 % at range 50, see section 7 | One rodata write |

### 6.2 Tried and not kept (all measured; most left in the code, off)

| Idea | Result | Why it did not help |
|---|---|---|
| Recompiler `-O2` | Guest code -2.6 % (about 0.27 ms/frame); phase A 9.59 vs 9.65 ms; lap1 +0.2 | Small; the input-window "+3.8" was order-confounded and noise-sized |
| CPU-tuned recompiler build (Cortex-A715 tuning) | Slightly worse (alignment nops) | |
| `--call-cache` dispatcher | Dispatcher -0.15 ms (about 1 % of the main thread) | Below benchmark noise |
| Register calling convention | Not built; call-boundary traffic is at most about 17 % of guest-unit time, so a ceiling of about 0.7 to 1.5 ms/frame | Large effort for a small ceiling |
| Spin hint `isb` for host spin loops (`BB_SPIN_ISB`) | 34.4 vs 36.6 (no gain) | The hot threads were waiting in futexes, not spinning |
| Semaphore/condvar syscall cuts (`BB_SEMA_*`, `BB_COND_SKIP_IDLE`, `BB_CPU_ID_CACHE_US`) | Syscalls -13 % only; phase A -0.3 ms; **input 1 % low worse in 3 of 3**. `BB_SEMA_WAKE_AFTER_UNLOCK` alone: input FPS -5, 1 % low -4 | Most wakeups are real work handoffs between the game's threads. All off |
| Thread placement (`BB_THOR_CPUS`, `BB_GPUCOMM_CPUS`), `BB_ADPF=0`, `BB_PREP_WORKERS` 2 or 3 | No gain (or slightly worse) | Tested in a GPU-bound window; worth redoing in a CPU-bound one |
| Main-thread job features (barrier steal, job lock, node cache) | Each alone: noise. All three together **hung** | Off |
| Hot-page promotion (`BB_HOT_PAGES`), larger fault windows, UMA granule/demote tuning, spin before sleep on fault locks | Noise on 1 % low | Only 8 to 9 % of re-protects hit pages re-protected the frame before |
| Userfaultfd write-protect | Impossible on this kernel (5.15, no write-protect feature) | |
| Early flip report (`BB_FLIP_EARLY`) | Period -0.6 ms, FPS flat | What gates phase A is not the flip event |
| Shader work: `BB_LIFTER=1`, `BB_MOTION_VS_LITE`, `BB_ROBUST2`, `BB_EARLY_Z`, `BB_OBJECT_MOTION=0`, native shaders/UBO path | No change in the 8.4 ms G-buffer pass; native shaders were slower (35.3 to 35.5 vs 36.3 to 37.0) | ir3 instruction counts were the same whether SPIR-V came from the recompiler or the lifter (within 0.1 %); the hot shaders use 12 registers and 16 waves, so they are not ALU- or register-bound. One `BB_ROBUST2=all` run showed -0.9 ms, repeats showed none |
| GSR 2 cheaper variants (fewer taps, bilinear history) | -0.2 ms in pass time, lap1 unchanged | Not worth the quality loss |
| `BB_DEPTH_STORE_NONE`, `BB_SKIP_NOOP_PASS` (mechanism works, about 11 passes/frame skipped), UI format list, `BB_SHARPEN_H16` | No FPS effect | |
| Model detail `model_lod=2` | Faster, but missing stair treads and terrain off the collision floor | Led to `model_lod_range` (section 7) |
| Mesa/Turnip env sweeps | `TU_DEBUG=perf` printed nothing to the app log (use `MESA_LOG_FILE`) | The autotune sweep was chain-tested but its numbers were not recorded; treat it as open |

### 6.3 A diagnosis that was not a performance bug

Title-screen crashes (heap corruption in 7 of 8 stock-driver runs) were proven with the platform's malloc debug to be a use-after-free inside the phone's stock Adreno Vulkan driver (freed in `vkCmdPushDescriptorSetKHR`). The bundled Turnip driver showed 0 crashes in 10 runs of 5 minutes or more. Lesson: when a crash defeats code review, make the allocator the oracle (`free_track`, `guard`, abort on error) before editing code, and test on the driver users actually get.

## 7. Worked example: model detail distance

**Problem.** `model_lod=2` (a community patch) saves GPU time but makes map pieces at level 2 everywhere: stair treads vanish, and the coarse terrain mesh sits off the collision floor so the hunter stands knee-deep.

**Understanding the engine first.** Every frame the LOD manager measures camera-to-model distance, multiplies it by a camera "LOD factor" and compares with each model's two thresholds. The factor is `tan(fov/2) / tan(0.48) / (view height / 720)`; the 720.0 is a constant in read-only data. The community patch replaced the read of a global offset in one of five reader sites with a constant, so near models were forced to level 2 too.

**The idea.** Do not change which level a model uses at a given distance; change *the distance*. Replace 720 with `720 x 100 / range`, one data write at load (`model_lod_range`, 25 to 100 %, default 100 = the game's). At 50 %, models drop to their lower mesh at half their own distance; the ground you stand on keeps level 0. No code byte changes, so no recompiler rebuild and no patch variant.

**First measurement said nothing.** On the standard route (CPU-limited) every setting landed at 37 to 38 (lap) and 39 to 41 (replay); the spread between two identical `model_lod 0` replays (36.4 vs 41.1) was larger than any difference. Without a second measurement we would have concluded "model detail does not matter".

**The second measurement was a GPU-bound static view.** 40 s standing, frame log, same save, at a wide view:

| Config (wide Cathedral Ward view) | FPS | 1 % low | draws/frame |
|---|---|---|---|
| model_lod 0 | 25.4 | 21.5 | 1171 |
| model_lod 1 | 32.5 | 26.5 | 784 |
| model_lod 2 | 38.1 | 26.8 | 638 |
| range 50 | 35.5 | 29.2 | 645 |
| range 25 | 35.9 | 26.4 | 651 |

At the old-town spawn point (expensive geometry is near and is kept on purpose): model_lod 0 28.2, model_lod 2 32.5 (1 % low 21.1, the worst), range 50 30.1 (1 % low 27.4). So range 50 keeps about 45 % (near, detailed view) to 80 % (wide view) of model_lod 2's gain, with the best 1 % lows, and 25 was not measurably faster than 50.

**Visual check.** Stills at three points of the camera lap looked the same for model_lod 0, range 50 and model_lod 2 (that route is mostly mid-distance), while the detail-ratio check (section 4.4) does separate `model_lod=2` from 0. At the spawn point model_lod 2 showed low-poly rubble and a changed step under the hunter; range 50 and 25 matched model_lod 0 near the hunter.

**What the example shows.**

1. Classify the route (CPU- or GPU-bound) before judging a GPU change.
2. Read the engine to find the lever that trades detail by *distance* (or time), not by forcing a level.
3. Prefer changes that need no recompile (a data write) so the next contributor can A/B it without rebuilding the translated library.
4. Ship it as a setting with presets (the Thor default is 50; look presets: Battery 50, Balanced 75, Quality and Original 100), log the value at start, and document the caveats: it probably depends on the render height, which was not verified on a different render size, and it cannot change live (the data is protected after load).

## 8. Parallel work with sub-agents

We ran many lanes at once (dozens of branches) with AI agents. What kept it manageable:

- **One lane = one worktree = one branch**, created from the integration branch (`git worktree add ../worktrees/<lane> -b port/<lane> <integration-branch>`). An agent commits only on its own branch, never merges to the integration branch, never pushes. A coordinator merges, usually by fast-forward after merging the integration branch into the lane, so history stays readable.
- **A progress note per lane** (`analysis/progress/<lane>.md` in our setup): what was built, the switches and defaults, a results table with run names, what is verified and what is not, and the exact next step. These notes are the source of this document. Write them as you go, including negative results.
- **Briefs say what is already known.** Each agent started from the related notes (bench, device test, recompiler performance) so it did not repeat measurements.
- **Serialized heavy builds.** Native compile checks and the translated-code rebuild are heavy; one build lock serializes them, and agents wait rather than start several. Never kill the shared build VM; a wedged one cost over 90 minutes once.
- **One device, one lock.** Anything that installs, launches or loads the GPU takes the device lock first (maximum hold about 45 minutes), releases when done, and leaves the test package force-stopped. If a person is using the device, wait. The lock is shared with other projects.
- **Own your copies of scripts.** Copy a shared bench script before changing it; scripts that wipe settings or hard-code a package name caused bad runs.
- **Test package only.** Never touch the release app's data, never uninstall, back up and restore the settings and saves a test could change, and verify by checksum afterwards.
- **Compile-check the exact commit before packing an APK** (section 4.5), and record the APK's commit with the run.
- **Review rule for defaults.** The lane proposes; default-on needs an A/B, a correctness verifier or soak where relevant, and a person's playtest for anything that could glitch.
- **Be honest about what was not run.** Several notes say "compiled, never run on a device". Keep that visible so the coordinator does not merge unmeasured code as if it were verified.
- **Fixes not made are findings.** A lane that proves a fix is not worth doing (the stock-driver bug) saves the next lane days.

## 9. Open leads

Roughly in order of how much the notes suggest they matter. None is measured as a win.

Update 2026-11-29: a busy outdoor view (`m23_00`, ~1,000 to 1,300 draws) measured with the release app, with next steps for draw recording and the main thread: [PERF_FINDINGS_2026-11-29.md](PERF_FINDINGS_2026-11-29.md).

1. **The CPU chain is now the limit; all three of its parts need about 3 ms each** (guest main thread, stage B throughput, GPU) before the period reaches 20 ms. No single decode-side change does it. An overlap (guest preparing frame N+1 while the decode tail of N finishes) would make the period GPU-bound; the notes estimate about +7 FPS if it can be done, but what gates phase A (about 8 ms after the previous decode end) is still unidentified.
2. **Guest code speed (phase A).** Recompiler tweaks gave little (section 6.2). Remaining: the game's task-system spin wait (about 1.1 ms/frame; no hook covers it, so it needs a recompiler change) and a register calling convention (ceiling about 0.7 to 1.5 ms).
3. **Stage B throughput.** One serial thread, about 1300 packets/frame. Texture/buffer binding, buffer sync and vertex resolve are the largest parts; no function is above 4 % self time. Lantern ideas that were skipped for risk or measured gain (tile memo, lookahead, dynamic-state skip) are listed with reasons in the progress notes.
4. **Write tracking.** About 80 % of slow `mprotect` waits are behind readers and hand-offs of the process mmap lock rather than long holds, so fewer contended takes is the lever. Ideas not built: coalescing across the frame, avoiding revocation on pages the game rewrites every frame, splitting very large ranges.
5. **GPU: G-buffer passes (about 5.5 to 8.4 ms).** Shader cost is ruled out. Open: tile/binning behaviour with 6 colour targets plus D32S8 (the 7th motion target is not the cost: `BB_OBJECT_MOTION=0` changed nothing), `TU_AUTOTUNE_*` / `TU_DEBUG=sysmem|gmem` sweeps (record the numbers this time), depth load/store traffic (97 % of depth passes load it, 30 % write it, none sample it, but `BB_DEPTH_STORE_NONE` did not help on its own).
6. **Upscaler block, about 3 ms.** A fragment-shader GSR 2 variant could save about 0.5 ms (estimated from published numbers; about 2 %). Only worth it if per-pass profiling keeps pointing at it.
7. **Thermal behaviour.** Re-test thread placement, `BB_ADPF`, worker counts in the throttled regime, with cluster clocks logged. The earlier negative results came from GPU-bound windows.
8. **Presenting at the display cadence.** A 120 Hz mode for 40 or 30 FPS caps and a frame-rate hint to the compositor would not raise the average but may even out the 1 % low. Not implemented.
9. **Second-screen map redraw cost** (about 3.4 FPS when enabled): profile and throttle it while the game runs.
10. **Model detail follow-ups:** per-mesh clamp to the last available level, and exempting terrain from a forced level. Not needed with `model_lod_range`, but would allow more aggressive settings.
11. **Native shader path (Lantern's GX/lifter).** Lantern itself reports no measured FPS gain for the native path yet; our own A/Bs agree for the pieces we ported. Treat as long-term.
12. **Other devices.** Everything above is one device. A second SoC (and the stock Adreno driver, which has the push-descriptor bug above) would change several conclusions, especially UBWC and thermal behaviour.

## 10. Quick start for the next person

1. Build a test APK of your branch (compile-check, then pack with the patch step; section 4.5). Install side by side.
2. Check the log: `Switches: N of M known ...` and your own line.
3. Run `std.sh` once as a baseline, then your switch, alternating. Record APK commit, start temperature, battery.
4. Read `bench: summary` for `lap1` and `input`; read the `Limit:` line and kgsl busy to see which side is limiting.
5. If you changed what is drawn, run the screenshot check with three references.
6. Write the result, including a null result, in a progress note. Default-on only after section 2's rules.
