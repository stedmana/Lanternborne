# Performance findings, 2026-11-29: a busy outdoor view on the AYN Thor

A handoff for the next session. It records what was measured on 2026-11-29 in one view that runs slowly, what the
numbers mean, what was changed in the app because of it, and what to try next (draw recording and the main thread
in particular). Read [PERFORMANCE_PROCESS.md](PERFORMANCE_PROCESS.md) first for the method, the earlier results and
the open leads list (section 9); this note adds to it and does not repeat it.

## 1. Summary

- **The view.** Outdoors in map block `m23_00` (block `0x17000000`): a street by a canal, with gothic buildings,
  railings, a dead tree and tall grass (the screenshot is in the bug report zips, section 8). About **1,000 to
  1,300 draws per frame**. Indoors in the same block (a small wood-panelled room) the game draws 380 to 600 and runs
  31 to 37 FPS at the same settings.
- **The limit there is the amount of geometry, not the resolution.** At the "Quality" preset (scene 1280x720) the
  GPU was 95 to 97 % busy at its top clock (680 MHz) and the game made about 23 real frames a second. Balanced
  (1130x636) gave 27.4 with frame generation on and 30.3 with it off. Performance (960x540) gave the same
  ~30 FPS average in a view with ~20 % more draws, with far fewer long frames.
  The part of the GPU work that scales with pixels is mostly gone by Balanced; what is left scales with the number of
  objects (vertex work and per-draw cost on the GPU, draw translation on the CPU).
- **Frame generation (MAKO-FG x2) cost about 10 % of the real frame rate** (27.4 -> 30.3 at Balanced) because it
  runs on the same, already saturated GPU. Below ~40 real FPS the game's own log advises against it.
- **CPU.** No thread was saturated at Quality or Balanced (busiest: the process main thread 44 to 54 % of one core,
  draw recording 29 to 35 %). At Performance the CPU side climbed steeply (main thread 73 %, draw recording 59 %,
  Vulkan recorder 42 %, GPU command thread 42 %) while the GPU dropped to 86 to 92 % busy: **the CPU chain is the
  next limit once the GPU load comes down**, which is why draw recording and the main thread are the next targets
  (section 6).
- **Shader compiling is not a factor** here: about 1 new pipeline every 5 s, no waits (the cache in
  `lanternborne-cache` from 3.0.2 is doing its job).
- **Spikes** (frames of 100 to 270 ms at Quality) line up with bursts of write-tracking faults (`tracker_faults`
  up to ~300 per frame against a usual 40 to 75), the known spike source (PERFORMANCE_PROCESS section 3.3).

## 2. Setup

- **Device:** AYN Thor (Snapdragon 8 Gen 2 / QCS8550, Adreno 740, 16 GB), Android 13, build
  `Thor_V1.0.0.377_20260206`. Display 1920x1080 at 120 Hz. Charger connected, battery 100 %, 31 C at the start,
  thermal status "none". CPU cores: 0 to 2 efficiency (capacity 280), 3 to 6 performance (855), 7 prime (1024).
  GPU frequencies 124.8 to 680 MHz.
- **App:** the release app `com.stedmana.lanternborne` with an uncommitted dev build on top of 3.0.2 (it still says
  3.0.2; it adds the `compile_threads` setting, section 7). GPU driver: bundled Turnip Gen8 V39. Native code:
  bb-recomp 1.3.0, catalog `6302e7d6`. No mods. Online off. `compile_threads=1`.
- **Settings common to all runs** (from `bbport.ini` in the reports): `upscaler=gsr2`, `output_res=native`
  (1920x1080), `fps_limit=60`, `vsync=0`, `sharpen=1` (0.60), `object_motion=1`, `jitter=1`; every effect off
  (`effect_chromatic_aberration`, `effect_dof`, `effect_motion_blur`, `effect_ssao`, `effect_game_aa`,
  `effect_dynamic_shadows`, `effect_ssr` all 0); `model_lod=0`, `model_lod_range=25`, `anisotropy=2`,
  `texture_quality=quarter`, `shadow_distance=0.50`, `sun_shadow_resolution=-1`, `local_shadow_resolution=-1`,
  `post_bloom=0.5`, `ao_strength=0.5`, `fog_density=0.5`, `fast_loading=1`, `cheat_health=1`.
  What changed between runs: `preset` (1, 2, 3) and frame generation (`lsfg_multiplier` 2 or 0, MAKO-FG model,
  flow scale 0.45, performance mode, FP16).
- **How it was measured:**
  - **Bug reports** (hold Select + L3 on the Thor, or Menu -> Save a bug report): a zip in /sdcard/Download with
    `frames.csv` (the last ~60 s: per frame `t_s,frame,frame_ms,tracker_faults,draws,submissions`), a screenshot,
    the game log, logcat, `bbport.ini` and `report.txt`. These are the game's real frames, not generated ones.
    Analysis: `analysis/perf-2026-11-29/scripts/fa.py` (outside this repo; per-5-s windows of FPS, worst frame,
    draws, faults; frames over 1 s, i.e. loading screens, are dropped).
  - **Live samples over wireless adb**, read-only, while the player stood in the view: `/proc/<pid>/task/*/stat` of
    `bb-probe` twice ~20 to 60 s apart (per-thread CPU), and kgsl `gpu_busy_percentage` / `gpuclk` every 2 to 10 s.
    The adb shell can read the release app's `/proc` entries on the Thor, so no debuggable build is needed. This is
    now built into [tools/android/dev/thread_profile.py](../tools/android/dev/thread_profile.py) (section 7).
  - Not usable: `dumpsys SurfaceFlinger --latency` returns zeros for this BLAST layer; `--timestats` reports the
    presenter layer `bbpresent` (59.5 FPS with frame generation), which repeats or generates frames and is not the
    game's frame rate.

## 3. Measurements

### 3.1 Bug reports (game's real frames)

| Report (2026-11-29) | Preset (scene size) | Frame gen | Real FPS | Median / p90 / p99 frame | Worst | Frames > 50 ms | Draws/frame |
|---|---|---|---|---|---|---|---|
| 18:06:52 | 1 Quality (1280x720) | MAKO x2 | 24.7 overall; 21.6 to 27.3 per 5 s | 40.0 / 46.4 / 68.1 ms | 272 ms | 52 | 900 to 1,150 |
| 18:07:40 | 1 Quality (1280x720) | MAKO x2 | outdoors 21.2 to 25.0; indoors 31.1 to 37.4 | 37.7 / 46.8 / 67.0 ms (whole) | 108 ms | 63 | outdoors 900 to 1,380; indoors 377 to 609 |
| 18:22:34 | 2 Balanced (1130x636) | MAKO x2 | 27.4 (26.7 to 28.9) | 36.0 / 45.6 / 54.5 ms | 72.6 ms | 58 | 976 to 1,047 |
| 18:25:43 | 2 Balanced (1130x636) | off for the last ~40 s | 30.3 (29.8 to 30.5) after FG off | 33.0 / 43.2 / - ms (FG-off part); p10 24.4 | 71.3 ms | 104 (whole 60 s, FG-on part included) | 1,040 to 1,087 |
| 18:29:49 | 3 Performance (960x540) | off | 29.5 at 1,270 to 1,330 draws; 32.2 at ~1,170 | 33.3 / 39.4 / 47.0 ms; p10 26.8 | 61.5 ms | 7 | 1,170 to 1,330 |

Notes:
- The 18:06 and 18:07 reports overlap (each holds the last minute); together they are one 1 min 50 s session that
  walks from the outdoor view into the indoor room. The 18:06 one starts right after a 31 s loading frame.
- Same view, comparable draws (~1,000 to 1,100): Quality ~23 -> Balanced 27.4 (+18 %) -> Balanced without frame
  generation 30.3 (+10 %). Performance did not raise the average further, but its view drew ~20 % more objects,
  and its frame-time spread is much tighter (p99 47 vs 58 ms; 7 frames over 50 ms vs 58 to 104).
- At Balanced without frame generation about half the frames still take longer than 33.3 ms (the distribution
  spreads 16 to 48 ms, peak at 28 to 36 ms), so a 30 FPS cap would not hold steady. The same is true at Performance
  (49.5 % over 33.4 ms).
- `tracker_faults` per frame: ~37 to 43 on average in all runs; 5-s windows with 125 to 303 per frame contain
  the 100+ ms frames (18:06 at -10 s: 303 faults/frame, worst 108 ms; 18:07 at -60 s: 302, worst 108 ms).
- `submissions` is 0 in every row of `frames.csv` (the column is not filled on this build).

### 3.2 Live per-thread CPU and GPU (adb, same view)

| Sample | Preset, frame gen | Length | GPU busy (at 680 MHz) | Process CPU | Top threads (% of one core) |
|---|---|---|---|---|---|
| A | Quality, MAKO x2 | 63 s | 88 to 97 %, mostly 97 | 252 % | bb-probe (main) 43.7, bb:DrawRec 29.2, shadPS4:GpuComm 19.9, bb:VkRecorder 19.1, FMOD mixer 14.9, GXRenderThread 10.7, bb:CopyFilter 9.0, bb:DrawPrep0/1 8.5 each, GXWorker:1-5 ~7 each, HavokWorkerThread x5 ~3 each, MOMainThread 3.0 |
| B | Balanced, MAKO x2 | 64 s | 85 to 98 %, mostly 96 to 97 | 316 % | bb-probe 53.8, bb:DrawRec 34.8, shadPS4:GpuComm 24.6, bb:VkRecorder 23.8, FMOD mixer 21.3, GXRenderThread 12.9, bb:CopyFilter 11.0 |
| C | Performance, off | 20 s | 86 to 92 % | 495 % | bb-probe 72.6, bb:DrawRec 59.0, bb:VkRecorder 42.4, shadPS4:GpuComm 41.9, FMOD mixer 39.1, bb:DrawPrep0 22.0 |

- 87 threads in the process (49 created by the game, the rest the runtime's and the renderer's). In sample A, 14
  threads used 5 % or more and 45 were idle (< 0.5 %). The game's thread list by name is in section 9.
- CPU clocks in sample A: 2016 / 2803 / 3187 MHz (efficiency / performance / prime), i.e. not throttled.
  **Clocks were not recorded in B and C.** The steep rise in C (FMOD mixer 15 -> 39 %, which should not depend on
  the frame rate) may partly be lower CPU clocks after ~25 minutes of play (PERFORMANCE_PROCESS section 3.2 step 6:
  the Thor throttles the CPU, not the GPU, when warm), or a different view (sample C was taken after the report,
  without confirming the player had not moved). Re-measure with `thread_profile.py`, which now logs the clocks.
- The bug reports' game log: `Frame generation: the game runs at 6 to 9 FPS (limit 60)` is printed at start
  (during loading) and is not the in-game rate.

### 3.3 Other things seen in the logs

- Two G-buffer passes per frame with mirrored cameras (`Camera motion: 2 G-buffer passes this frame, cameras at
  (40.87 -47.33 95.89) (40.87 -11.86 95.89)`; the heights mirror around y = -29.6 every time): the game draws a
  planar reflection. `CameraMotion::MirroredPasses()` (`vk_camera_motion.cpp`) already treats this as a reflection
  for motion vectors. These lines appear only in the indoor part of the session, so the reflection is **not** the
  outdoor slowdown; it may still be worth measuring what it costs where it appears (section 6.4).
- `GPU [Render.Vulkan] <Error> image_view.cpp:182 ImageView: BB_IMAGE_FORMAT_LIST: view Bc1RgbaSrgbBlock of image
  Bc1RgbaUnormBlock 1024x1024 is not in its format list (1 formats)`, once per run. Not investigated; check it is
  harmless (a texture viewed as sRGB without the format in its list).
- `VRAM copies over cap (526 of 512 MiB), nothing idle for 20 s` and a steady stream of `VRAM copies returned
  (FIFO)` lines (2 to 1,445 at a time) while walking: guest memory churn. Could feed the write-tracking spikes.
- Recent app exits recorded by Android include three `CRASH (Java)` entries the same day (14:06, 14:11, 17:53, all
  in the background). Not investigated here.

## 4. What the numbers mean

1. **Resolution scaling is used up by Balanced in this view.** Quality -> Balanced cut 22 % of the scene pixels and
   gave +18 % real FPS; Balanced -> Performance cut another 28 % and gave nothing measurable on average (in a view
   with ~20 % more draws). This matches the desktop result in [parallel_gpu.md](parallel_gpu.md) ("only the scene
   passes scale" with the preset).
2. **What is left on the GPU scales with objects:** at Quality the frame time followed the draw count closely
   (~1,000 draws -> 40 to 47 ms, ~500 -> 27 to 32 ms, roughly 25 to 30 us per extra draw at that preset). Candidates:
   vertex and binning work for the G-buffer and shadow passes, per-draw state changes on Turnip, the emulator's
   per-draw barriers and copies. **Not yet measured per pass on this view** (section 6.1).
3. **The CPU becomes the limit next.** As the GPU load fell (Performance, 86 to 92 % busy), the main thread and the
   draw recorder rose to 73 % and 59 %. A thread at 60 to 75 % busy in a serial chain with two others (the
   chain described in PERFORMANCE_PROCESS section 3.2) leaves little room; any GPU win in this view will hand the
   limit to them.
4. **Thread placement still would not help at Quality/Balanced** (no thread near saturation, GPU at 97 %), but may
   at Performance or when the CPU throttles. That is the regime where the earlier negative result
   (PERFORMANCE_PROCESS section 7, "tested in a GPU-bound window") has not been re-tested.
5. **Frame generation is a net loss below ~40 real FPS** on this GPU: it takes ~10 % of the real frames and adds
   latency.

## 5. Settings advice that came out of it

- Busy outdoor areas: preset Balanced or Performance, frame generation off. Balanced keeps the sharper picture at
  the same average; Performance has fewer hitches.
- A 30 FPS cap does not hold in this view at either preset (half the frames are over 33 ms).
- These settings were written as a **"Performance" look preset**, then set aside on 2026-11-30 (not in the app):
  [patches/performance-look-preset.patch](patches/performance-look-preset.patch), section 7.

## 6. Next steps

Roughly in order. Each needs an A/B in the same view (stand still or walk the same short path, 60 s per side,
alternate twice) with a bug report per run plus `thread_profile.py`, and the CPU clocks recorded.

### 6.1 Measure the GPU per pass in this view

- Run with `BB_GPU_PROFILE=1` ([parallel_gpu.md](parallel_gpu.md), "GPU profile"): GPU ms per frame by label every
  5 s. It answers how much of the ~33 ms is the G-buffer passes, shadow passes, the reflection pass, the
  upscaler and the emulator's copies/resolves, and how that changes from ~500 to ~1,000 draws.
- The release app cannot take switches (`bionic-local.sh` lives in its private files and it is not debuggable).
  Options: a debuggable test build (`com.stedmana.lanternborne.test`; it needs its own game folder setup and native
  code rebuild), or a hidden "diagnostics" field in the app that passes a few whitelisted `BB_*` switches. The
  second is worth having for all of section 6.
- Also try, once the profile says where the time is: `TU_DEBUG=sysmem` / `gmem` and `TU_AUTOTUNE_*` (the open lead
  in PERFORMANCE_PROCESS section 9 item 5), the shadow and LOD switches one at a time (they are already at their
  lowest in the user's settings, so the question is what remains).

### 6.2 Draw recording (`bb:DrawRec`, stage B)

What it is: the second stage of the two-stage draw pipeline
([vk_draw_pipe.h](../gpu/shadps4/video_core/renderer_vulkan/vk_draw_pipe.h); design and history in
[parallel_gpu.md](parallel_gpu.md), "Two-stage draw pipeline"). The GPU command thread (`shadPS4:GpuComm`, stage A,
[liverpool.cpp](../gpu/shadps4/video_core/amdgpu/liverpool.cpp)) decodes the game's PM4 command stream and selects
pipelines; for each draw it writes a packet into a ring. `bb:DrawRec` applies each packet and does the rest of the
draw: textures, buffers, render targets, barriers, descriptors, dynamic state and the Vulkan recording, which
`bb:VkRecorder` ([vk_scheduler.cpp](../gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.cpp)) turns into command
buffers. `bb:DrawScan` / `bb:DrawPrep0-1` ([vk_draw_prep.cpp](../gpu/shadps4/video_core/renderer_vulkan/vk_draw_prep.cpp))
prepare draws ahead on workers. It is serial: one packet after another, about 10 us each (PERFORMANCE_PROCESS
section 3.2 measured ~1,300 packets/frame at 71 % busy on another route).

Today: 29 % (Quality) -> 35 % (Balanced) -> 59 % (Performance) of one core, in step with the frame rate and the
draw count. At ~1,300 draws and 30 FPS it is ~40,000 packets a second.

Ideas, cheapest first:
1. **Placement.** Keep `bb:DrawRec`, `shadPS4:GpuComm` and the main thread on the performance/prime cores and the
   light threads off them (section 6.4). `BB_GPUCOMM_CPUS` and `BbThreads::PinFromEnv` / `KeepPinned`
   ([bbport_threads.h](../gpu/shim/bbport_threads.h)) already do this for one thread; a by-name table in the
   runtime would cover the rest. ADPF already gives these four threads a session
   ([bbport_adpf.cpp](../gpu/shim/bbport_adpf.cpp)).
2. **Per-packet profile in this view.** A simpleperf (or `BB_DCB_STATS` / `Frame stats` `Draw pipe` line) profile
   of stage B at ~1,300 draws: which parts (texture/buffer binding, buffer sync, vertex resolve, barriers,
   descriptor writes) dominate here. Earlier profiles found no single function above 4 % self time, so expect to
   cut several small things.
3. **Skip repeated work across frames.** Most of the ~1,000 draws repeat from frame to frame. The render state memo
   (toggle 1 << 44) and texture set memo (1 << 45) exist; Lantern's GX records
   ([gx_records.h](../gpu/shim/gx/gx_records.h), `BB_GX_RECORDS`, `BB_GX_DRAWS`, `BB_GX_NATIVE`, all off) let a
   draw seen before take its pipeline and bindings from a record. They ran correctly on the Thor but showed no FPS
   change in a GPU-bound view (LANTERNBORNE_CHANGES 3.12); re-measure them where stage B is busy (Performance,
   this view). The 3.4 % bindings mismatch noted there must be resolved before `BB_GX_NATIVE=1` is trusted.
4. **Move the buffer side of a draw to stage A** (parallel_gpu.md's own next step): `ObtainBuffer` and uploads on
   stage A, which then hands ready commands to stage B. Balances the two stages; larger change.
5. **Fewer drains.** Stage A waits for stage B to run dry on `WriteData` (~30/frame), non-trivial `DmaData` and
   indirect draws. Count them in this view (`Draw pipe` line) before working on it.

### 6.3 The main thread (`bb-probe`)

What it is: the process's main thread, which runs the game's main loop (the guest main thread; the game's own
update, "phase A" in PERFORMANCE_PROCESS section 3.2, plus the runtime's HLE calls and the game's job system
hand-offs). It was 44 % -> 54 % -> 73 % of one core across the three presets here, the busiest thread in every
sample. Earlier measurements on another route: ~16.8 ms of CPU per frame, of which ~8.5 ms is the game's update
spread over hundreds of guest functions, ~10 % kernel time, ~265 syscalls per frame (mostly futex wakeups of the
game's job system), and one spin wait of ~1.1 ms/frame in the game's task system.

Ideas:
1. **Placement:** pin it to the prime core (7) and keep other busy threads off that core. Cheap to try with the
   by-name table from 6.2 item 1. Today it moved between cores 0 and 7 across samples (the last-run CPU in the stat
   was cpu7 in A and C, cpu0 in B: once it was even on an efficiency core).
2. **The task-system spin wait (~1.1 ms/frame):** needs a recompiler-side change (no hook covers it;
   PERFORMANCE_PROCESS section 9 item 2). Make it sleep or yield properly.
3. **Overlap frames:** the game preparing frame N+1 while the GPU side finishes frame N (PERFORMANCE_PROCESS
   section 9 item 1, estimated +7 FPS where the CPU chain is the limit). What gates the start of the next frame
   (~8 ms after the previous decode end) is still unidentified; find it first.
4. **Syscall cuts did not help before** (semaphore/condvar options, all off; they made the 1 % low worse). Do not
   repeat them without a new reason.
5. **Profile it here:** simpleperf on the main thread in this view, to see whether the game's own update or the
   runtime's HLE grows with the draw count (the game builds its command buffers on its render thread and workers;
   `GXRenderThread` was only 11 to 13 % and `GXWorker` x5 ~7 % each at Quality).

### 6.4 Light threads off the fast cores

From sample A, threads that do steady but light work and could live on cores 0 to 2: `FMOD mixer` (15 to 39 %,
audio; it already runs at a raised priority so audio does not crackle, `BB_AUDIO_THREAD_PRIORITY`), `FMOD stream`
/ `AudioOut`, `bb:CopyFilter` (9 to 11 %), the five `HavokWorkerThread` (~3 % each), the `GXWorker` pool (5 x ~7 %:
partly spinning while waiting for work, AOT_DEVICE_STATUS), `bb:Present`, the file loaders, the shader compile
threads. Keep `bb:DrawRec`, `shadPS4:GpuComm`, `bb:VkRecorder`, `GXRenderThread` and the main thread on cores 3 to
7. The SESSION_2026-10-18 power plan proposed the same and was never built. Expect little at Quality/Balanced
(GPU-bound) and something at Performance or when warm; measure, do not assume.

Also worth a look:
- **Why the FMOD mixer rose from 15 % to 39 %** between samples A and C. Clocks (thermal) or the view; if neither,
  something in the audio path scales with the frame rate.
- **`GXWorker` spinning:** a sleeping wait instead of the spin (a game-code patch) would free ~30 % of a core.
- **The planar reflection pass** where it appears (indoors here): its share of the frame, and whether a cheaper
  version (lower resolution, fewer objects) is possible. `MirroredPasses()` already recognises it.

### 6.5 Spikes: write tracking

The 100 to 270 ms frames come with `tracker_faults` bursts (125 to 303 per frame). PERFORMANCE_PROCESS section 9
item 4 has the open ideas (fewer contended mmap-lock takes, coalescing across the frame, not revoking pages the
game rewrites every frame). This view reproduces it every minute or so, which makes it a good test case.

### 6.6 Shaders for new installs

Unrelated to this view's average but part of the same thread of work: precompiling the game's pipelines at first
start from the player's own shader files, so a new install does not stutter (idea from the same day; needs a spike
to check that the in-memory shader hashes match the shader bundles in `dvdroot_ps4/shader/*.shaderbnd.dcx`).

## 7. Changes made the same day (uncommitted as of writing)

In the `publish/Lanternborne` working tree, not committed, not released:

- **`compile_threads` setting** (Graphics settings -> Advanced -> Shader compile threads, 1 to 4, default 1):
  [SettingsDialog.java](../tools/android/frontend/src/com/ducvd89/bloodborne/SettingsDialog.java) (`ADV_CHOICES`)
  and [run-bionic.sh](../tools/android/run-bionic.sh) (exports `BB_ASYNC_PIPELINE_THREADS`). Tested on the Thor
  with a test APK installed over the release app: the log said `new pipelines compile on 3 threads` with 3 and
  `1 threads` with 1.
- **"Performance" look preset** (Graphics settings -> Look preset): the settings of section 2 with preset 3, i.e.
  `output_res=h1080, upscaler=gsr2, preset=3, fps_limit=60`, every effect off, `model_lod=0, model_lod_range=25,
  anisotropy=2, texture_quality=quarter, shadow_distance=0.50, sun_shadow_resolution=-1,
  local_shadow_resolution=-1, post_bloom=0.5, ao_strength=0.5, fog_density=0.5`. Frame generation is not part of
  the look (it has its own menu). To make that possible the look code now also fills in texture quality, shadow
  distance and the Lantern picture choices, and "Back to my settings" keeps and restores those keys too
  (`LOOK_KEYS`, `keepLooks` defaults). Compiles; **not yet run on the device.** **Set aside on 2026-11-30**: the user
  wants a reproducible benchmark first (see [BENCH_NOCLIP_PLAN.md](BENCH_NOCLIP_PLAN.md)), so the code was taken out of the
  working tree and kept as [patches/performance-look-preset.patch](patches/performance-look-preset.patch)
  (`git apply docs/patches/performance-look-preset.patch` from the repo root brings it back).
- **[thread_profile.py](../tools/android/dev/thread_profile.py)** reads the game's threads through the plain adb
  shell (works with the release app on the Thor), `BB_PROFILE_RUN_AS=<package>` for the old run-as way, and logs
  the GPU busy percentage and clock. Usage: `PATH=<platform-tools>:$PATH python3 -I thread_profile.py <serial> 60
  out.json` while the game runs in the foreground (the game is stopped, state `T`, when the screen sleeps).
- Queued for the next release in `publish/release-app/notes-next.md` (compile threads; the look preset was taken out again).
- On the Thor: the release app runs the dev build (compile threads only, not the look preset); the user's saves
  were moved to `/storage/emulated/0/Sync/Lanternborne/savedata` for Syncthing (backup in
  `/sdcard/Download/Bloodborne-saves-20261129-164402`).

## 8. Raw data

Outside the repo (the zips hold screenshots of the game and its logs; do not commit them):
`C:\Users\Alex\Documents\Github\bloodborne\analysis\perf-2026-11-29\`

- `Bloodborne-bug-20261129-180652.zip`, `-180740.zip`: Quality, frame generation x2 (outdoor -> indoor).
- `Bloodborne-bug-20261129-182234.zip`: Balanced, frame generation x2.
- `Bloodborne-bug-20261129-182543.zip`: Balanced, frame generation turned off ~20 s into the window.
- `Bloodborne-bug-20261129-182949.zip`: Performance, frame generation off.
- `scripts/fa.py`: `python -I fa.py <unzipped report dir>...` prints the overall stats and per-5-s windows.
- `scripts/tp.py`: per-thread CPU from two `/proc/<pid>/task/*/stat` dumps (`s1.txt`, `s2.txt`) and the seconds
  between them; superseded by `thread_profile.py`.

## 9. Reference

### 9.1 Resolution presets (`preset`, Graphics settings -> Upscaler preset)

The scene is drawn at the output size divided by the preset's scale (each side rounded to even,
`run-bionic.sh`), then the upscaler (GSR 2 or FSR 3.1) brings it to the output size. With a 1920x1080 output:

| `preset` | Name | Scale | Scene size | Pixels vs native |
|---|---|---|---|---|
| 0 | Native | 1 | 1920x1080 (no upscaling) | 100 % |
| 1 | Quality | 1.5 | 1280x720 | 44 % |
| 2 | Balanced | 1.7 | 1130x636 | 35 % |
| 3 | Performance (the default) | 2 | 960x540 | 25 % |
| 4 | Ultra performance | 3 | 640x360 | 11 % |
| 5 | Potato | 4 | 480x270 | 6 % |

Only the scene passes (G-buffer, lighting, most effects) are drawn at the scene size; shadow maps, the UI and the
upscaler itself do not shrink with the preset.

### 9.2 Look presets (Graphics settings -> Look preset)

A look fills in several settings at once; Apply & restart saves them, "Back to my settings" restores the ones from
before the first look. `output_res=hN` means the largest output size the app offers up to N lines.

| Setting | Battery | Performance (new) | Balanced | Quality | Original |
|---|---|---|---|---|---|
| Output | up to 720p | up to 1080p | up to 1080p | up to 1440p | unchanged |
| Upscaler | GSR 2 | GSR 2 | GSR 2 | GSR 2 | unchanged |
| Scene preset | Performance (2x) | Performance (2x) | Performance (2x) | Quality (1.5x) | unchanged |
| FPS limit | 30 | 60 | 60 | 30 | unchanged |
| Chromatic aberration, motion blur, game AA, SSR | off | off | off | off | on (SSR off) |
| Depth of field | off | off | off | on | on |
| Ambient occlusion (SSAO) | off | off | on | on | on |
| Shadows from dynamic lights | off | off | on | on | on |
| Model detail range | 50 % | 25 % | 75 % | 100 % | 100 % |
| Anisotropic filtering | off | 2x | 2x | 4x | off |
| Texture quality | unchanged | quarter | unchanged | unchanged | unchanged |
| Shadow distance | unchanged | short (0.5) | unchanged | unchanged | unchanged |
| Sun / lamp shadow maps | unchanged | low / low | unchanged | unchanged | unchanged |
| Bloom, AO strength, fog | unchanged | half, lighter, thin | unchanged | unchanged | unchanged |

### 9.3 The game's threads (from the game log, 49)

`EzWorkPool_TypeA0-3, B1-3, C4, D1` and `FD4JobWorker:0` (job pools); `SpClothVertexUpdate` x6 (cloth);
`HavokWorkerThread` x5 (physics); `GXRenderThread` and `GXWorker:1-5` (the game's renderer); `FMOD mixer`,
`stream`, `nonblocking`, `file`, `AudioOut` (audio); `Core.Res.TaskManager`, `FileLoader`, `CacheableFileLoader`,
`PostProcessor_0-2` (loading); `NexusRevolution Main/Event/Socket` and `SLSession` (network; idle offline);
`MOMainThread`, `FrpgSaveLoadMan`, `FaceGenMan`, `CSTrophy::AsyncUpdateThread`, `Core.Logging.BackgroundStrategy`,
`DLUserPreferenceNotifyServiceIm`, `Mv_AudioPlayThread`. (`CSChrThread5`, seen in the CPU samples at ~3 %, is not
in this list: threads created later or not through the logged path are missing from it.) The busy `bb-probe`
thread in section 3.2 is the process main thread (its thread id equals the pid; checked in sample C). Idle threads cost nothing measurable;
removing them would need game patches and risks hangs, so trimming is not worth it.
