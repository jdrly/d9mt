# Building

Details behind the build steps in the [README](../README.md#build). Run everything from the
repository root.

## Toolchain and targets

The scripts need bash ≥ 4.3 (`/bin/bash` 3.2 fails), so put Homebrew's first
in `PATH`.

LLVM and `winemetal.so` target macOS 26.0, whatever the SDK; set
`MACOSX_DEPLOYMENT_TARGET` to change it (the arm64 build's default is 27.0). An LLVM built before this default
(with the SDK's version) gives linker warnings: rebuild it. The embedded
metallibs come in two builds: the SDK's newest Metal language (MSL 4.1 with
Xcode 27) and a Compat build for that minimum. The driver loads the newest
and falls back to Compat where Metal rejects it (MSL 4.1 on macOS 26).

## The build scripts

- No DXVK or DXMT checkout and no Wine engine are needed to build;
  `driver/` and `bridge/` contain everything.
- `ARCH=x86` (default), `ARCH=x64` or `ARCH=arm64ec` ([below](#arm64-wine)) picks the driver
  `build-driver.sh` builds.
  It exits 64 on any other value or any argument but `--help`, and fails if the linked
  `d3d9.dll` isn't a PE image for that machine.
- `build-driver.sh` regenerates `driver/d3d9/d3d9_ff_metallib.h` and
  `driver/backend/mtl_blit_metallib.h` when the SHA-256 recorded in them (shader
  sources, vertex shader flags, deployment target) differs, or with `METALLIB_REGEN=1`, which a
  change to the script's conversion recipe needs. Without `xcrun metal`, `glslangValidator` and
  `spirv-cross` it keeps the committed headers. On Xcode 27 run
  `xcodebuild -downloadComponent MetalToolchain` once. If `xcode-select`
  points at the Command Line Tools, the script falls back to
  `/Applications/Xcode.app`.
- The build scripts compile an object again when its source, a header it includes or the compile
  flags changed (`scripts/build-deps.sh`).
- `D9MT_JOBS=<n>` (1–999) is the most compiles `build-driver.sh`,
  `build-air-compiler.sh`, `build-d9mtair.sh` and `run-native-tests.sh` run at
  once (default 12, 10, 10 and host core count); `build-bridge.sh` passes it on
  to the `build-d9mtair.sh` it runs (its own compiles run one at a time).
  `D9MT_JOBS=1` compiles one file at a time and needs the least memory. The
  compiles and the link order are the same for any value
  (`scripts/test-build-jobs.sh`).
  `run-hash-tests.sh`, `test-residency.sh` and `run-test-scripts.sh` read it too
  (default host core count).
- `build-bridge.sh` runs `build-bridge-pe.sh` for its PE half (`winemetal.dll`
  for x86_64 and i686). That script needs only mingw-w64, so it runs on Linux
  as well.
- **Shared host cache (`scripts/cache-env.sh`).** Worktrees share one host cache
  at `D9MT_CACHE_DIR` (default `${XDG_CACHE_HOME:-$HOME/.cache}/d9mt`):
  - `ccache` (`$D9MT_CACHE_DIR/ccache`, `CCACHE_MAXSIZE=10G`): enabled
    automatically in `build-driver.sh`, `build-bridge.sh`, `build-d9mtair.sh`
    and `run-native-tests.sh` whenever `ccache` is on `PATH`, `CCACHE_DISABLE`
    is unset and `D9MT_NO_CCACHE` is not `1`. Only `-c` compiles are wrapped;
    `CCACHE_BASEDIR`, `CCACHE_NOHASHDIR=true` and `CCACHE_SLOPPINESS=time_macros`
    give cross-worktree direct hits without weakening header mtime checks.
    `CCACHE_COMPILERCHECK=content` hashes the compiler itself, so an upgraded
    compiler misses; for Apple's `clang` that needs ccache 4.13 or later.
  - Bare git mirror (`$D9MT_CACHE_DIR/mirrors/dxbc-spirv.git`): `fetch-deps.sh`
    seeds and locks a shared bare mirror for remote `DXBC_SPIRV_URL` clones
    (`--reference-if-able`), skips the mirror for local paths or
    `D9MT_NO_MIRROR=1`, exits without touching mtimes when already up to date,
    and updates only files whose contents changed on patch re-apply.
  - Shared LLVM lookup: `build-bridge.sh` and `build-d9mtair.sh` resolve
    `D9MT_LLVM`, then `toolchains/llvm-x86_64`, then
    `$D9MT_CACHE_DIR/toolchains/llvm-x86_64` (`llvm-arm64` with `ARCH=arm64`).
- **Scoped verification (`scripts/verify.sh`).** Run
  `scripts/verify.sh --scope auto|<area>...|full [--base <ref>] [--dry-run]` to
  check only the areas touched relative to `origin/main` (`docs`, `scripts`,
  `driver`, `bridge`, `air`, or `full`). Pure `docs` changes skip all C++
  compiles.
- `build-bridge.sh` ends with a smoke test that needs reference metallibs
  from `scripts/build-air-compiler.sh` (LLVM 15 from `toolchains/llvm-build` or
  Homebrew's `llvm@15`, and a SPIRV-Cross checkout in `third_party/SPIRV-Cross`). Without them
  the test is skipped; `SMOKE=0` skips it explicitly.
- The driver and the bridge share an ABI: always rebuild and install them
  together.
- Two from-scratch builds of the same commit with the same toolchain give
  byte-identical `d3d9.dll`, `winemetal.dll`, `d9mtair.dll`, `.a` and `.o`
  files, wherever the checkout is: the PE links write no time stamp and use
  fixed image bases, the archives carry no dates, and the import libraries
  don't name the build directory. Check it with `shasum -a 256` over those
  files of both builds (`build/driver-x64`, `build/driver`, `build/bridge`,
  `build/airlib`).

## arm64 Wine

An arm64 Wine runs x64 games with an ARM64EC `d3d9.dll`. That driver uses a bridge of its own name,
`d9mtmetal.dll` with `d9mtmetal.so`, so it can sit beside the x86_64 `winemetal` pair. The x86 and
x64 builds don't change, and releases don't include this one yet; builds of `main` are
[published](#published-arm64-builds) on their own.

```bash
export LLVM_MINGW=<llvm-mingw directory>
ARCH=arm64ec scripts/build-driver.sh  # build/driver-arm64ec/d3d9.dll and d9mt-prewarm.exe
ARCH=arm64ec scripts/build-bridge-pe.sh  # build/bridge-arm64/d9mtmetal.dll
scripts/build-llvm-arm64.sh           # macOS: LLVM 15.0.7 in toolchains/llvm-arm64; once, and slow
ARCH=arm64 scripts/build-bridge.sh    # macOS: d9mtmetal.so, and d9mtmetal.dll as above
```

- The PE side needs [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases) 20261117 (the
  `ucrt` archive for your host), which the mingw-w64 packages can't replace: GCC has no ARM64EC
  target. Give its directory in `LLVM_MINGW` instead of putting it on `PATH`, where its x86_64
  compiler would replace mingw-w64's.
- An arm64 bridge keeps its AIR cache and PSO archives apart from an x86_64 one's by default
  (`air-cache-arm64.sqlite3` and `pso-arm64/`, [configuration.md](configuration.md#environment-variables)):
  each would remove the other's entries. `D9MT_AIR_CACHE` and `D9MT_PSO_ARCHIVE_DIR` name one place
  for both.
- ARM64EC images carry x86_64's machine number. `scripts/check-arm64ec.py` tells them apart by
  their CHPE metadata, and checks that the driver imports `d9mtmetal.dll`.
- These builds use `-ffp-contract=off`: clang fuses `a*b+c` into one rounding on ARM, and the x86
  builds never do.
- ARM64EC code sees `__x86_64__` defined next to `__arm64ec__`. Test `DXVK_ARCH_X86` or
  `DXVK_ARCH_ARM64` (`driver/util/util_bit.h`), never `__x86_64__` alone.
- `PROFILE_INSTRUMENT=1` needs `rdtsc` and GCC, so it doesn't work here.

### Published arm64 builds

The `arm64 builds` workflow (`.depot/workflows/arm64-builds.yml`, on Depot CI) publishes
`d9mt-arm64-<commit>.tar.xz` and its `.sha256` on the pre-release
[`arm64-builds`](https://github.com/jdrly/d9mt/releases/tag/arm64-builds). It starts by hand, for a
commit of `main` that an app is about to pin:

```bash
depot ci dispatch --repo jdrly/d9mt --workflow arm64-builds.yml --ref main --input publish=true
```

It is CI output to pin by commit and SHA-256, not a release: the 30 newest archives stay, a published
one is never replaced, and a commit in `.github/protected-pins.txt` keeps its archive for as long as
it is listed. Add a commit there before an app pins it.

- `aarch64-windows/d3d9.dll` (stripped), `aarch64-windows/d9mtmetal.dll` and
  `aarch64-windows/d9mt-prewarm.exe` (stripped, [prewarm-host.md](prewarm-host.md)), all ARM64EC, and
  `aarch64-unix/d9mtmetal.so` for macOS 27 (stripped, signed ad hoc). Only the bridge carries Wine's
  builtin marker.
- `VERSION`: the commit, the Mach9 engine the bridge was checked against, the toolchain and the arm64
  AIR codegen id, which isn't the x86_64 one.
- The licenses a binary release must carry.

Without `publish=true`, or on another branch, it builds and checks the same files and keeps them as
artifacts for 7 days. The checks
are `scripts/check-arm64ec.py` for the DLLs and `scripts/check-arm64-bridge.py` for `d9mtmetal.so`,
which must find every Wine function it looks up in Mach9's `ntdll.so` and `winemac.so`.

## Release binaries

The checkout's path is mapped out of the binaries (`-ffile-prefix-map`; the
debug info still names the toolchain's own build paths), but the driver is
built with `-g` and is about 80 MB. Strip before installing or shipping:

```bash
x86_64-w64-mingw32-strip build/driver-x64/d3d9.dll
i686-w64-mingw32-strip   build/driver/d3d9.dll
strip -x build/bridge/winemetal.so
```

A binary release must carry the notices listed in
[THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).
