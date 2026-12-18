<h1 align="center">Lanternborne</h1>

<p align="center">
  <b>Bloodborne on Android</b>, tuned for the AYN Thor (Snapdragon 8 Gen 2, Adreno 740).<br>
  A fork of <a href="https://github.com/ducvd89/Bloodborne-Android">Bloodborne-Android</a> by ducvd89, with renderer, pacing and engine work ported from <a href="https://github.com/Awakenchan/LanternEngine">Lantern Engine</a> by Awaken.
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Android-9%2B-3ddc84?logo=android&logoColor=white" alt="Android 9+">
  <img src="https://img.shields.io/badge/tested%20on-AYN%20Thor%20only-d6a64a" alt="Tested on AYN Thor only">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0--or--later-blue" alt="GPL-3.0-or-later"></a>
</p>

<p align="center"><img src="docs/images/ayn-thor-atlas.jpg" alt="Bloodborne on the AYN Thor with the Hunter's Atlas map on the second screen" width="60%"><br><sub>AYN Thor · Snapdragon 8 Gen 2 · Hunter's Atlas map on the second screen</sub></p>

A port of Bloodborne (PS4, **v1.09**), not an emulator. Experimental. You need your own copy of the game.

## What this fork is

Lanternborne starts from Bloodborne-Android 2.3.0 and is aimed at one goal: a steadier, faster game on the AYN Thor at the
same render resolution (GSR 2, 960×540 scene to 1080p), with performance put ahead of visual extras. Most of the work is
ported from Lantern Engine (the PC renderer and engine fixes) and adapted to Android's unified memory, Adreno and Turnip
code paths, plus our own measurements-driven changes.

- **[docs/LANTERNBORNE_CHANGES.md](docs/LANTERNBORNE_CHANGES.md)**: every change since the fork, with files and commits, and
  what came from Lantern Engine.
- **[docs/PERFORMANCE_PROCESS.md](docs/PERFORMANCE_PROCESS.md)**: how we found where the frame time goes and decided what to
  change (useful if you want to continue the work).
- **[CONTRIBUTING.md](CONTRIBUTING.md)**: building, the test suites, the reference saves and the automated in-game
  benchmark, and how to add tests, saves and recorded routes.
- **[Keeping up with upstream](CONTRIBUTING.md#keeping-up-with-upstream-projects)**: Bloodborne-Android, its Rebuild
  Tool, Lantern Engine and bloodborne_pc are still being developed. Watch their releases and port what helps; the table
  there says which version of each was last reviewed.

> **Only tested on the AYN Thor.** Every change in this fork was built and measured on one device (AYN Thor, Snapdragon 8
> Gen 2, Adreno 740, the bundled Turnip driver). Other Adreno phones may run, run worse, or break. If something goes wrong
> on your device, please [report it with your logs](#reporting-problems); reports from other devices are very welcome.

> **A separate app.** Lanternborne installs as `com.stedmana.lanternborne`, beside the original Bloodborne-Android, with
> its own data. To bring your saves over: in the original app, Menu → **Back up saves**; then in Lanternborne, Menu →
> **Restore saves** and pick that folder.

## How to get the game running

1. **Install the APK** from [Releases](../../releases/latest).
2. **Put the game on the phone.** Either **Install from PKG** (the base game PKG and the 1.09 update PKG; it is offered when you choose the game folder), or choose a folder that already holds an extracted 1.09 game (`eboot.bin`, `sce_module/`, `sce_sys/` and the rest) with Menu → **Game folder**. Use the original 1.09 `eboot.bin`: pre-patched 60 FPS ones crash in the gestures menu. Tested with **CUSA03173**; other 1.09 releases should work but are untested.
3. **Start the game.** The first time, the app says **Native code needed** and offers three choices: **Build on this phone**, **Build on a PC** and **Quit**. Choose the first one and follow the steps below. When it is done, **Start game**.

## Native code (required)

> **Lanternborne and the Rebuild Tool.** Several Lantern fixes need extra hook points in the native code. They come from
> this fork's variant catalog, [Lanternborne-rebuild-tool](https://github.com/stedmana/Lanternborne-rebuild-tool) (the `tools/recomp` submodule).
> The build on the phone uses it already, and that repository's [releases](https://github.com/stedmana/Lanternborne-rebuild-tool/releases/latest) have Windows and Linux PC packages with it.
> A library built with upstream's catalog still works: each fix that is missing its hook point logs one line and keeps the
> game's own behaviour, and the app offers a rebuild. Do not turn on *Messenger skins*, *All languages* or *Old Hunters edition*
> with such a library.

The game's x86-64 code is translated to ARM64 ahead of time, once, into a file `libbbaot.so` (with `libbbaot.json`, which says which game build and which tool it came from). The app has no x86 emulator, so **the game does not start without it**. The translation is made from the game's own program, so it belongs to the game's copyright holders: **it cannot be downloaded from here or anywhere else, and you have to build it from your own game.** Nothing is uploaded; everything runs on your device or your PC. **Never share the files it writes.**

### On the phone (default)

Menu → **Native CPU** → **Rebuild on this phone**, or the **Build on this phone** choice of the **Native code needed** dialog. The app runs the same compiler as the PC tool (Rebuild Tool 1.3.0 with Lanternborne's catalog, `1.3.0-lantern.1`, built into the app; it writes the same code as the PC tool of the same version) on the game image it already made, and writes the same `libbbaot.so` a PC would.

| | |
|---|---|
| **Time** | About **6 minutes** on a Snapdragon 8 Gen 2 (AYN Thor) with the charger connected. Other phones differ; the dialog shows its estimate for your phone. |
| **Heat** | The fast cores run at full speed for the whole build. The CPU reaches about **95 °C**: take the phone out of its case and do not hold it on your lap. |
| **Charger** | Connect it. The app asks you to confirm if you build on the battery, which is slower and uses a lot of it. |
| **Memory** | About **4 GB of free RAM** (the app picks 1 to 4 parallel jobs to fit your free memory; the game is closed first). With less than about 1.5 GB free it cannot build here. |
| **Storage** | About **1 GB free** in the app's storage while it works, about 130 MB for the result. |
| **Phone** | arm64 only. |

What you see: two confirmations (the phone will get hot; the charger), then a progress bar with the stage, the time left, the time elapsed, the CPU temperature (when the phone lets the app read it), the charger and the memory used. **Run in background** closes the dialog and the build goes on with a notification; you can use other apps, but do not close Bloodborne from the recent apps. **Cancel** stops it and keeps the finished parts. If a build stops for any reason (cancel, a crash, the phone restarted), the next start offers **Continue the build** and goes on where it left off. If it fails, the dialog shows the reason with **Retry** and **Report a problem**.

When it is done the app checks the result (game build, ABI version, checksum), installs it, and also keeps a copy in the game folder's `aot/` so the folder always holds the current library.

### On a PC

The Rebuild Tool for Windows and Linux makes the same files from the PKG files or from an extracted game. It is the way to go if the phone is too slow, too hot, or short of memory. The full guide, with every message, is [Using it with Lanternborne](https://github.com/stedmana/Lanternborne-rebuild-tool#using-it-with-lanternborne) in the tool's repository.

1. Download it from the [Lanternborne-rebuild-tool releases](https://github.com/stedmana/Lanternborne-rebuild-tool/releases/latest): **Windows** (10 1903 or newer, or 11): `bb-recomp-windows-x86_64-lantern.zip`, unzip it and run `bb-recomp.exe` (if SmartScreen warns, **More info**, then **Run anyway**: the tool is not signed). **Linux** (glibc 2.35 or newer): `Bloodborne-Android-Rebuild-Tool-x86_64-lantern.AppImage`, `chmod +x` it and run it. **Mac** (Apple Silicon, untested): upstream's macOS build plus `--variants` with `bb-recomp-variants-1.3.0-lantern.1.zip` unzipped (see the guide). Windows and Linux need a processor with AVX2; everywhere 8 GB of free RAM and about 3 GB of disk (plus the PKG size when you start from PKGs). The tool is free.
2. Choose your source: **From PKG files** (the folder with the base game PKG and the 1.09 update PKG; the tool writes the whole game folder with `aot/` inside), or **From an extracted game** (the folder with `eboot.bin`; the tool writes only `aot/`). Choose an empty output folder and press **Build**. It takes a few minutes (a PKG source adds a damage check and unpacking).
3. Copy the result to the phone with a cable, a card reader or `adb push`: the whole game folder, or only the `aot` folder next to `eboot.bin`.
4. In the app: Menu → **Game folder** → choose the folder with `eboot.bin` and `aot`. Or, with the **Native code needed** dialog open, copy the `aot` folder in and press **Check again**. The app checks it (game build, ABI version, checksum) and imports it by itself. **Native CPU** in the menu can also import `libbbaot.so` and `libbbaot.json` by hand.

The same program runs without a window: `bb-recomp --pkgs <PKG folder> --out <folder>` or `bb-recomp --game <game folder or its eboot.bin> --out <folder>`. To check the result has Lanternborne's catalog: `aot/libbbaot.json` says `"catalog_hash": "6302e7d65402dd96"`.

### When you have to build it again

- **After an app update that changes the ABI version.** 2.1.0 does (ABI 2): every library built by Rebuild Tool 1.1.0 or older is refused, and the app asks for a rebuild once. This also brings the Rebuild Tool 1.2.0 fix for the game stopping with `guest trap (0x800d0b, 0x287188a)`.
- **After a fix in the tool** that the app tells you about the same way (a new ABI version).
- **When the game changes:** another game build in the folder (the library has to be built from the **same game build**, the original 1.09 `eboot.bin`).
- **When the library is damaged** (the checksum does not match) or its two files do not belong together.
- If the game stops with *"native code is missing an entry"*, send `logs/aot-misses.log` (Menu → **Report a problem**): the tool can close the gap from that log (`--extra-entries`), and you rebuild once on a PC.

A new phone does not need a new build when the ABI version is the same: copy the `aot` folder to it.

### If something goes wrong

- **The phone build stops with a message:** the dialog shows it. Out of memory (the phone's memory manager killed it): close other apps and **Retry**; the finished parts are kept. Too hot: let it cool, **Retry** later. Anything else: **Report a problem**; the report includes the build's log.
- **A PKG is reported damaged or incomplete** (PC tool): that file was not copied or downloaded completely. Get that one file again and rebuild; nothing was unpacked.
- **"This does not look like a Bloodborne game folder"** (PC tool, source B): choose the folder that directly holds `eboot.bin`, `sce_module` and `sce_sys`.
- **"This game is not supported":** the game is not 1.09, the update is not merged in, or the `eboot.bin` is a patched one. Use the original 1.09 files.
- **The app says the library is "not for this game" or has "another ABI version":** build again (on the phone, or on a PC with the Rebuild Tool from Lanternborne-rebuild-tool) from the game files you play.
- **The game stops with "the game stopped itself after an internal error (panic)":** no native code is missing: the game's own error check fired (the message after it is the game's text). Report it with the log.
- **Out of memory, or the PC freezes while building on a PC:** close other programs, or use the command line with `--jobs 4 --mem-fraction 0.4`.

## Features

- **Native ARM64 game code** (2.0.0), **built on the phone** (new in 2.1.0): no x86 emulator, no translation while you play (see the guide above).
- **Snapdragon GSR 2 upscaling** (default since 0.11.0): Qualcomm's upscaler made for Adreno, about 1.1 ms per frame on the Thor. FSR 3.1 is also available.
- **Bloodframe frame generation**: 2x to 4x with FP16 and low input lag, with Lossless Scaling (needs your own `Lossless.dll`) or the experimental MAKO-FG model (a free download in the app). It pauses by itself while a movie plays.
- **Any screen shape and resolution**: aspect ratio Auto, 4:3 to 32:9, and output from 360p up to your screen's own size.
- **Real game speed** down to 20 FPS, instead of slow motion below 30.
- **GPU driver included**: Turnip for Adreno 6xx/7xx and 8xx, picked for you.
- **Controls**: on-screen controller, physical controllers, **button remapping** and **controller vibration** (new in 2.0.0).
- **Game language** (new in 2.0.0): pick the game's own language in Game settings.
- **Mods** (.zip, .7z, .pkg) and **cheats** (infinite health and items).
- **Online play** (1.2.0): co-op, PvP, notes and bloodstains through the community servers **Seamless Hunt** (account from seamlesshunt.com) or **The Hunter's Dream** (Discord sign-in). Online status badge on the game screen; cheats and pause are off while you play online. Seamless co-op is available as an experimental option.
- **Hunter's Atlas live map** (1.1.0): your position, floors, lamps, pickups and NPCs on a second screen (the AYN Thor's other screen, or an external display), or as a floating mini map over the game. Based on [Hunter's Atlas](https://github.com/MikeTat1988/HuntersAtlas) by MikeTat1988; the map data (about 34 MB) is downloaded when you turn it on and updates itself.
- **Route finding on the map** (1.2.0): tap a lamp, item, NPC or any spot to get a route drawn as footprints, with ladders, lifts, drops, levers and doors (open, closed, which side opens). Hold the mini map for 2 seconds to open the full map over the game.
- **Pause game** from the side menu; the game also pauses on its own when you leave the app or the screen turns off.
- **Unified memory** (1.0.0): vertex and index data is shared by the game and the GPU instead of kept twice, about 8% less RAM.
- **Updates and bug reports from the app's menu.**

## Devices

| Tested | SoC | GPU | Driver |
|---|---|---|---|
| AYN Thor | Snapdragon 8 Gen 2 | Adreno 740 | bundled Turnip Gen8 V39 |

That is the only device this fork has been tested on. Upstream Bloodborne-Android also ran on the Oppo Find N5
(Snapdragon 8 Elite, Adreno 830); this fork has not been tried there. Other Adreno 6xx/7xx/8xx devices are untested and
may be broken. **Mali is not supported** (PanVK is included for testing only). Needs Android 9+; tested with 16 GB RAM.

## Install and update

1. Install the APK from [Releases](../../releases/latest).
2. Put the game on the phone and build its native code ([how to get the game running](#how-to-get-the-game-running)).

Updating keeps your saves, settings, mods and game folder. Menu → **Check for updates** looks at this project's releases and only offers final releases; in builds made without a project repo set, it says update checks are not set up.

On ColorOS / OxygenOS a "Security warning" may appear at launch: tap **Got it**.

## Menu

Swipe in from the left edge or press Back.

- **Game**: Back to game, **Pause game** / Play game, Game settings (game language, skip intros and the online screen, free camera, debug menu), Cheats, Mods, **Hunter's Atlas** (map on/off, second screen or floating mini map, opacity, size, footprint size), **Online** (server, account, connection test), **Native CPU** (status of the native code, **Rebuild on this phone**, import it, link to the Rebuild Tool for PC).
- **Graphics**: aspect ratio, resolution, upscaler, FPS limit, effects; **Bloodframe**; GPU driver.
- **Controls**: on-screen controller and its layout (also moves and resizes the mini map), **Remap buttons** for gamepads, controller vibration on/off. Drag outside the buttons to turn the camera.
- **Storage**: game folder, back up and restore saves.
- **App**: Report a problem, Save a bug report, Check for updates, Debug options (turn off unified memory if you see new glitches or crashes).

### Bug report hotkey

In game, hold **Touchpad (Select) + L3** for one second (or Menu → **Save a bug report**). The app saves
`Bloodborne-bug-<date>-<time>.zip`: a screenshot of that moment, the frame times of the last minute, a `BUG MARK` line in
the game log, and what **Report a problem** collects (logs, settings, device; never saves or game files). Both buttons
are kept from the game while held. Turn it off in Graphics settings → **Advanced** → *Bug report hotkey*.

Where the zip goes: **Download** (`/sdcard/Download/`) when the app has storage access (it asks when the game starts).
Without it the zip stays in the app's own folder, `/data/data/com.stedmana.lanternborne/files/reports/` (the latest report
only). Allow storage access to get it in Download; a debuggable test build (`com.stedmana.lanternborne.test`) can also be read
with adb:

    adb exec-out run-as com.stedmana.lanternborne.test cat files/reports/Bloodborne-bug-<date>-<time>.zip > bug.zip

## About the native code

- **Without a matching `libbbaot.so` the game does not start.** The app checks at every start: the installed library is used when it fits the game (game build, ABI version 2, checksum); else the `aot/` folder in the game folder is imported when it fits; else the **Native code needed** dialog opens (once per game folder; close it and a full-screen message with a **Rebuild native code** button stays). Menu → **Native CPU** shows what is installed and whether it fits.
- **Installing PKGs on the phone** (**Install from PKG**) extracts the game; the native code comes next, from the dialog.
- Details of the tool's phone build and its file formats: the [Rebuild Tool's documentation](https://github.com/stedmana/Lanternborne-rebuild-tool/blob/main/docs/NATIVE_CPU.md).

## Settings and performance

The defaults are tuned on the AYN Thor: **GSR 2 Performance** at 1080p output (a 960×540 scene), costly effects off, model detail distance 50 %, 60 FPS limit. Updating from 0.10.x or older switches the upscaler to GSR 2 once; you can change it back in Graphics settings.

- **Upscaler presets** set the scene size relative to the output: Quality 67%, Balanced 59%, Performance 50%, Ultra Performance 33%.
- **Model detail** matters more than resolution on the Thor: the GPU spends most of its time on geometry.
- **Model detail distance** (50 % on the Thor) makes every model switch to its simpler version at half its usual distance: on the Thor about +7 % (Old Yharnam) to +40 % (a wide Cathedral Ward view) over the game's own detail, 45-80 % of what **Lowest** gains, with nothing near you changed. **Lower/Lowest** model detail force the simpler meshes on all map parts at every distance: parts without one vanish (stair steps) and the ground can look higher than where the hunter stands.
- **Above 1080p** uses much more memory: stay at 1080p or below with less than 12 GB of RAM.
- **Keep game speed when FPS drops** (on): the game keeps its speed down to 20 FPS. Turn it off if physics misbehave.

## Bloodframe

Bloodframe is this port's frame generation engine ([ducvd89/bloodframe](https://github.com/ducvd89/bloodframe), based on lsfg-vk 1.0, MIT). The Bloodframe page picks the model:

- **Lossless Scaling (LSFG 3.1)**, with the shaders from your own `Lossless.dll`; the page can download it through Steam sign-in.
- **MAKO-FG (experimental, Bloodframe 2.0)**: no `Lossless.dll`. The app includes the MAKO-FG V1.24 model files, unchanged (about 100 KB, checked against fixed SHA-256 checksums): **MAKO FG by Eugenio Segala**, [CC BY-NC 4.0](https://creativecommons.org/licenses/by-nc/4.0/), non-commercial use only. Bloodframe runs the released MAKO-FG blend with its own motion estimation, not the official MAKO-FG runtime. On the AYN Thor: 2× at about 34 real + 34 generated frames/s, about 4 ms of GPU time.

Recommended: **2×, performance mode on, FP16 on** (the defaults). Works best at 30 FPS or more. It works with any upscaler, and changes apply while you play. Details: [docs/ANDROID_LSFG.md](docs/ANDROID_LSFG.md).

## GPU drivers

On **Automatic** the app uses its bundled driver for your GPU:

| GPU | Driver |
|---|---|
| Adreno 6xx / 7xx / 8xx | Turnip Gen8 V39 Patched by StevenMXZ |
| Mali G610+ (Android 15+) | PanVK V3.2, **testing only** |

The phone's own Adreno driver does not run the game yet (black screen). You can also download other drivers (our Turnip 26.3.0, StevenMXZ's 26.3.0-R6 and R6 One UI) or install any adrenotools driver zip from the menu.

## Reporting problems

Crashes, glitches and slowdowns on any device are useful to us, especially on devices other than the AYN Thor.

1. **Get the logs.** Right after the problem, in the app: Menu → **Report a problem**. It saves a zip with the device
   model, settings and logs (never your saves or game files). If the problem is something you can see in game, use the
   [bug report hotkey](#bug-report-hotkey) (Touchpad + L3 for one second) at that moment instead: it adds a screenshot and
   the last minute of frame times. If the game crashed or closed by itself, make the report as soon as you reopen the app,
   before starting the game again: the zip then holds the log of the run that went wrong, how it ended (a crash, or Android
   closing it for memory or heat) and the phone's battery and heat state.
2. **Open an issue** in this repository with the **Bug report** template ([new issue](../../issues/new/choose)). Attach the
   zip, and fill in the device, Android version, app version (shown in the menu), GPU driver and what you were doing.
   Builds made with the project repo set can open the issue for you from **Report a problem**.
3. **If the app itself won't start**, attach `adb logcat -d > logcat.txt` taken right after the crash if you can.

Please check the zip before you post it if you are worried about what is in it: it is plain text logs and a settings file.

## How it works

The game's own `eboot.bin` runs on the phone as native ARM64 code: the Rebuild Tool compiled its x86-64 code ahead of time (`libbbaot.so`), once, on the phone inside the app or on a PC, and nothing is translated while you play. Its calls to PS4 system libraries go to native replacements, and its GPU commands and shaders are translated to Vulkan by shadPS4's renderer as [bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) tailored it. Everything is a plain Android (NDK) program: no Linux system, Wine or Box64.

```mermaid
flowchart LR
  app["Android app<br>menu, screen, sound, input"] --> game
  subgraph game["Game process (ARM64)"]
    eboot["eboot.bin (x86-64)<br>as native ARM64 (libbbaot.so)"] --> rt["PS4 libraries<br>(native)"] --> gpu["Renderer → Vulkan<br>GSR 2 / FSR 3.1, Bloodframe"] --> drv["Turnip driver"]
  end
  gpu -- "frames" --> app
  files["Your game files (1.09)"] --> tool["Rebuild Tool, once<br>(in the app, or on a PC)"] --> eboot
```

## Build

```bash
git clone --recursive <this repository's URL> Lanternborne
cd Lanternborne
bash tools/android/build_bionic_deps.sh      # once: NDK and native libraries
bash tools/android/build_bionic.sh           # the game process and tools
bash tools/android/build_release_apk.sh      # the APK (needs your own signing key, see the script)
```

Set the project repo for update checks and issue links with `tools/android/build_frontend.sh --repo owner/name` (or
`BB_PROJECT_REPO`). Day-to-day development (compile checks, test APKs beside the release app, the test suites and the
in-game benchmark) uses the scripts in [tools/dev/](tools/dev/): see **[CONTRIBUTING.md](CONTRIBUTING.md)**. The APK carries
the Rebuild Tool's Android package, pinned by sha256 in `tools/android/fetch_recomp_android.sh`.

On a Mac (Apple Silicon or Intel): `bash tools/android/macos/setup.sh` once (Homebrew packages, the Android SDK and NDK, header-only libraries), then `bash tools/android/macos/build.sh` (or `deps`, `bionic`, `apk`, `release`).

More in [docs/ANDROID_THOR.md](docs/ANDROID_THOR.md). The Linux PC build: [bbport's README](https://github.com/deadinside28/bloodborne_pc).

## Credits

Lanternborne is a fork of [Bloodborne-Android](https://github.com/ducvd89/Bloodborne-Android) by **ducvd89**, who wrote
the port, the native code pipeline, the app, Bloodframe and almost everything this fork builds on. The renderer, shader,
pacing and engine fixes come from [Lantern Engine](https://github.com/Awakenchan/LanternEngine) by **Awaken**. Please
report fork-specific problems here, not upstream.

Upstream's credits:

[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc), [shadPS4](https://github.com/shadps4-emu/shadPS4), [ARM_bloodborne_pc](https://github.com/MaSieS4Fun/ARM_bloodborne_pc), [FEX-Emu](https://github.com/FEX-Emu/FEX) (its front end builds the native code in the Rebuild Tool; the CPUID model is ported from it, MIT), [fexdroid](https://github.com/cobrabm12/fexdroid), [Mesa](https://gitlab.freedesktop.org/mesa/mesa), [mesa-unified](https://github.com/whitebelyash/mesa-unified), [StevenMXZ's Turnip builds](https://github.com/StevenMXZ/Adreno-Tools-Drivers), [panvk-kbase-android](https://github.com/JICA98/panvk-kbase-android), [Snapdragon GSR](https://github.com/SnapdragonStudios/snapdragon-gsr) (Qualcomm, BSD-3-Clause), [FSR-Vulkan](https://github.com/FireBurn/FSR-Vulkan), [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk) by PancakeTAS and [GameNative's fork](https://github.com/Ragnarok93/lsfg-vk-android), [GoldHEN cheats](https://github.com/GoldHEN/GoldHEN_Cheat_Repository) (Shiningami), [Hunter's Atlas](https://github.com/MikeTat1988/HuntersAtlas) by MikeTat1988 (live map, map generator and art, GPL-2.0), [BBSC](https://github.com/CLSAMG22/BBSC) (seamless co-op), [droogie/bbhost](https://github.com/droogie/bbhost) (The Hunter's Dream backend, GPL-3.0-or-later), [Lantern Engine](https://github.com/Awakenchan/LanternEngine) by Awaken (renderer, shader compiler, pacing and engine work ported from it, GPL-3.0-or-later). Online servers run by [Seamless Hunt](https://seamlesshunt.com) and [The Hunter's Dream](https://thehuntersdream.com), who are not affiliated with this app.

Licensed under [GPL-3.0-or-later](LICENSE). Upstream Bloodborne-Android is GPL-2.0-or-later ([its licence text](LICENSE.GPL-2.0)); the Lantern Engine code and the online module (droogie/bbhost) are GPL-3.0-or-later, so the combined work is distributed under GPL-3.0-or-later; third-party notices in [THIRD_PARTY_LICENSES.txt](tools/android/frontend/THIRD_PARTY_LICENSES.txt). Not affiliated with Sony Interactive Entertainment, FromSoftware, Qualcomm, Valve or the developers of Lossless Scaling.
