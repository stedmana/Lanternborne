# Reference saves

Saves that the in-game benchmark and the screenshot check load, so every contributor starts from the same place. Each folder holds
the files of the game's save directory (`savedata/1/CUSA00207/SPRJ0005`: `userdata0000..0010`, `backup0000`, `backup0010`),
a `manifest.sha256` (`sha256sum -c`) and nothing else that the game reads. `benchrun.sh` copies the files into the **test**
package for a run, puts the package's own save back afterwards, and refuses to run when a file differs from the manifest.

These saves were made by the maintainers in the test package for this purpose. They are not anyone's play save. Do not
replace the files of an existing folder: a changed save changes every benchmark number made with it. Add a new folder instead.

| folder | used by | in-game place and state | status |
|---|---|---|---|
| `bench-ref/` | `bench/benchrun.sh` (default `SAVE=bench-ref`), `bench/std.sh`, `shots/shotcheck.sh`, routes `walk.bbcam` / `walk.bbinput` / `route.bbcam` | Per the maintainers' notes: the hunter spawns in Yharnam with a wide Cathedral Ward view and an enemy in sight, and the standard camera route `walk.bbcam` (88 s) and its controller replay run along a Central Yharnam street from there. The benchmark scripts turn on the infinite-health setting (`cheat_health=1`), so the hunter cannot die during a run. | TODO(maintainer): confirm the exact lamp/location, the character's level, equipment and progress, and how far the spawn is from the walk's start. |

Check a folder: `bash tools/dev/bench/benchrun.sh --check-save` (default folder; `SAVE=<name>` for another one), or
`cd tools/dev/saves/bench-ref && sha256sum -c manifest.sha256`.
