# tools/dev: build, test and benchmark scripts

The scripts the project's developers use every day. How to use them in a workflow: [CONTRIBUTING.md](../../CONTRIBUTING.md).
Run them with Git Bash on Windows (the Linux side runs in WSL) or from a Linux shell. Machine settings are environment
variables with defaults, listed at the top of [lib.sh](lib.sh).

| path | what it does | device |
|---|---|---|
| `build-check.sh` | compiles the native code (arm64, NDK r29) in WSL/Linux; `--setup` installs the toolchain | no |
| `run-tests.sh` | the device-free test suite (`tests/run_all.sh`) in WSL/Linux | no |
| `build-apk.sh` | builds a side-by-side test APK (Windows only, see its header) | no |
| `run-device-tests.sh` | builds the renderer/online/sema tests with the NDK and runs them on the device | yes |
| `prep_image.py` | makes `eboot.elf` etc. from your own game, for `build-apk.sh --patch-eboot` | no |
| `bench/benchrun.sh` | the in-game benchmark, route/input recording, `--check-save` | yes |
| `bench/std.sh` | the standard benchmark: camera lap, then the controller replay | yes |
| `bench/walkcheck.sh`, `bench/inshots.sh` | does the replay follow the camera route (drift check) | yes |
| `bench/cpusamp.sh`, `bench/burst.sh`, `bench/tprof.py`, `bench/profile-when.sh`, `bench/burst-when.sh` | CPU clocks, per-thread CPU samples next to a run | yes |
| `bench/routes/` | recorded camera routes (`.bbcam`) and controller replay (`.bbinput`): our own recordings | - |
| `saves/` | reference saves with manifests ([saves/README.md](saves/README.md)) | - |
| `shots/shotcheck.sh`, `shots/imgdiff.py` | screenshot regression check (needs ffmpeg) | yes |

Output goes to `out/dev/` (git-ignored): APKs, staged device tests, bench runs, screenshots, caches.
Game-derived files (eboot, `libbbaot.so`, screenshots) must never be committed.

Not generalized yet: `build-apk.sh` works only from Git Bash on Windows; `build-check.sh --setup` has been written for fresh
machines but has not been run from scratch on one; `run-device-tests.sh` and the bench scripts need a debuggable test APK
(`run-as`) and, for the battery/GPU gate, an Adreno phone (set `GATE=0` elsewhere).
