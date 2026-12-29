# Offline prewarm: d9mt-prewarm.exe

`d9mt-prewarm.exe` builds a game's recorded pipelines before the game runs, so the first launch
after an install, or after a macOS update emptied the archives, finds them compiled. It is a
launcher's tool, built with the ARM64EC driver and shipped beside its `d3d9.dll` and
`d9mtmetal.dll` ([building.md](building.md#arm64-wine)).

It uses the driver itself: it loads that `d3d9.dll`, creates a device without a visible window and
creates the shaders the recorded pipelines name, and the game's other vertex shaders. Their bytecode
comes from the player's own files. The compiler, the caches and the keys are therefore the ones the game gets.

## Running it

```bash
D9MT_APP_PROFILE=<the game's> \
D9MT_STATE_CACHE=<the game's .d9mtstate file> \
D9MT_STATE_CACHE_SEED=<seed.d9mtstate> \
wine d9mt-prewarm.exe --progress --input <file> [--input <file>...]
```

- Give it the environment and `dxvk.conf` settings the game gets. `D9MT_APP_PROFILE` is required,
  because the profile otherwise follows the exe's name. Name the state cache as a file: the default
  name has this program's name in it.
- `--input <file>`: a file to look for shaders in, as a Windows or a Unix path; repeat it for more. A file that can't be opened
  is reported and left out. It is opened read-only and never mapped or run. A directory or a
  reparse point is refused. Wine follows Unix symbolic links itself, before the program sees the
  file, so a launcher that must not follow one checks the path first.
- `--min-resolve-pct <0-100>` (default 95): the share of the shaders the recorded
  pipelines need that the files must have. Other vertex shaders don't count.
- `--progress`: a line `PROGRESS <done> <total>` on stdout whenever the count of finished pipelines
  changes. `<total>` is every pipeline to build and doesn't change.

At the end stdout gets one line, also without `--progress`:

```
RESULT total=<n> completed=<n> failed=<n> skipped=<n> unavailable=<n> archive=<0|1> air=<0|1>
```

`failed`: Metal refused the pipeline. `skipped`: one of its shaders doesn't compile. `unavailable`:
one of its shaders wasn't in the files. `archive` and `air`: that cache was written out and checked.
Messages go to stderr.

| Exit code | Meaning |
|---|---|
| 0 | every pipeline was handled and both caches are written out |
| 1 | it couldn't start: no device, not this d9mt, another app profile, a seed for other pipeline keys |
| 2 | wrong arguments |
| 3 | fewer shaders than `--min-resolve-pct`: no shader was created, no pipeline built |
| 4 | no recorded pipelines |
| 5 | cancelled (Ctrl-C, or its console closed); what was built by then is kept |
| 6 | built, but a cache is off or couldn't be written out |

Don't run it while the game runs, and don't start it again by itself after a crash: it leaves no
marker the state cache's [crash guard](state-cache.md) could count.

## How it finds shaders

`tools/prewarm/sm3_scan.h` knows the shader model 3 token format and no container. It reads each
file in pieces and tries every byte offset for a version token (`vs_3_0`, `ps_3_0`), then steps from
instruction to instruction by their lengths up to the END token. Comments are stepped over whole, so
an END value inside one ends nothing. A shader is at most 256 KiB. What it finds is hashed as the
driver hashes a shader, the SHA-1 of the bytecode and the device's three shader option bytes, and
kept if a recorded pipeline names that hash.

Every other `vs_3_0` that declares an output register is kept too, once each, up to 4096 of them and
32 MiB: the game compiles a vertex shader when it creates it, whether or not a recorded pipeline
names it. One the driver refuses is left out without an error, and none of them is in the
`PROGRESS` and `RESULT` counts. Other pixel shaders are dropped, because their code depends on the
vertex shader they are drawn with, which only a recorded pipeline names.

Nothing it reads is written anywhere. Compressed or encrypted files yield nothing, which ends in exit
code 3.

## The device's side

`D9MT_STATE_CACHE_OFFLINE=1`, which the program sets for itself, puts the state cache in offline
mode:

- The state cache file, journal, crash guard and seed files are read and never changed: no session
  is counted, and a seed's pipelines aren't saved as the player's.
- Nothing is built before the program says that every shader exists, and shaders created later are
  ignored. Without that, "every pipeline" would have no end.
- `IDirect3DDevice9::QueryInterface` answers for `ID9MTPrewarmControl`
  (`driver/d3d9/d3d9_prewarm_control.h`). In a game it never does. The interface is private to the
  two binaries of one build, and any change gives it a new id.

- It builds on one thread per logical core, 16 at most, at normal priority. In a game the prewarm
  has 2 threads at the lowest priority.
- Before it makes its compiler, the device asks the bridge (`D9MT_setPsoCompilers`) for one Metal
  compiler per 4 of those threads, 4 at most, because one stops scaling near 8 builds at once. Each
  records its pipelines and writes PSO archives of its own. A game has one.

Before it reads the files, the program checks the device's app profile and that the seed's key
signature is the device's: a seed is never converted. The shader option bytes are part of every hash, so a device with
others finds no shader.

The vertex shaders no pipeline needs compile on the device's compile workers from the moment they
are created, as after the game's own create calls. At the end the program helps with those still
left and waits until no compile runs; after a cancel, those still queued are dropped. Then the bridge (`D9MT_flushCaches`) waits for the PSO archive it may still be writing, writes the rest of the PSO archive, checks every archive of the
session against its `.sum`, and moves the AIR cache's write-ahead log into its database file.

## What it doesn't do

A vertex shader that isn't `vs_3_0`, or that isn't in the files given, compiles when the game creates
it. A pixel shader or a pipeline that wasn't recorded compiles when the game first needs it.
