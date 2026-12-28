#!/usr/bin/env bash
# Scoped verification runner for d9mt.
#
#   scripts/verify.sh [--scope auto|<area>...|full] [--base <ref>] [--dry-run]
#
# Areas: docs, scripts, driver, bridge, air, full (comma- or space-separated).
# Default: --scope auto --base origin/main
set -euo pipefail
shopt -s nullglob

V2="$(cd "$(dirname "$0")/.." && pwd)"
cd "$V2"

BASE="origin/main"
DRY_RUN=0
RAW_SCOPES=()

usage() {
  cat <<'EOF'
Usage: scripts/verify.sh [--scope auto|<area>...|full] [--base <ref>] [--dry-run]

Areas:
  auto     Classify changes relative to --base (default: origin/main)
  docs     Fast doc and hygiene check (<1 s, no C++ compiles)
  scripts  shellcheck (changed scripts), bash -n, py_compile, script tests, check-switches.py
  driver   check-switches.py + build-driver.sh (x64, when mingw is installed) + run-native-tests.sh
  bridge   check-switches.py + build-bridge.sh (macOS) + run-native-tests.sh
  air      fetch-deps.sh + build-bridge.sh (macOS) + AIR tests + run-native-tests.sh
  full     All verification steps supported on this host

Multiple areas may be comma- or space-separated (e.g. --scope docs,scripts).
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --scope)
      shift
      [ "$#" -gt 0 ] || { echo "FATAL: --scope requires an argument" >&2; exit 2; }
      RAW_SCOPES+=("$1")
      shift
      while [ "$#" -gt 0 ] && [[ "$1" != --* ]] && [[ "$1" != -* ]]; do
        RAW_SCOPES+=("$1")
        shift
      done
      ;;
    --scope=*)
      RAW_SCOPES+=("${1#--scope=}")
      shift
      ;;
    --base)
      shift
      [ "$#" -gt 0 ] || { echo "FATAL: --base requires a git ref" >&2; exit 2; }
      BASE="$1"
      shift
      ;;
    --base=*)
      BASE="${1#--base=}"
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "FATAL: unknown argument '$1'" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [ "${#RAW_SCOPES[@]}" -eq 0 ]; then
  RAW_SCOPES=(auto)
fi

TOKENS=()
for s in "${RAW_SCOPES[@]}"; do
  s="${s//,/ }"
  # Split comma/space-separated scope list intentionally.
  # shellcheck disable=SC2206
  parts=($s)
  for p in "${parts[@]}"; do
    [ -n "$p" ] && TOKENS+=("$p")
  done
done
[ "${#TOKENS[@]}" -gt 0 ] || TOKENS=(auto)

AREA_DOCS=0
AREA_SCRIPTS=0
AREA_DRIVER=0
AREA_BRIDGE=0
AREA_AIR=0
AREA_FULL=0
USE_AUTO=0

for tok in "${TOKENS[@]}"; do
  case "$tok" in
    auto) USE_AUTO=1 ;;
    docs) AREA_DOCS=1 ;;
    scripts) AREA_SCRIPTS=1 ;;
    driver) AREA_DRIVER=1 ;;
    bridge) AREA_BRIDGE=1 ;;
    air) AREA_AIR=1 ;;
    full) AREA_FULL=1 ;;
    *)
      echo "FATAL: unknown scope area '$tok' (expected auto, docs, scripts, driver, bridge, air, full)" >&2
      exit 2
      ;;
  esac
done

CHANGED_FILES=()
collect_changed_files() {
  if ! git merge-base "$BASE" HEAD >/dev/null 2>&1; then
    echo "FATAL: no merge base of '$BASE' and HEAD (a shallow clone?); pass --base <ref>" >&2
    exit 2
  fi
  mapfile -t CHANGED_FILES < <(
    {
      git diff --name-only "$BASE...HEAD"
      git diff --name-only --cached
      git diff --name-only
      git ls-files --others --exclude-standard
    } | LC_ALL=C sort -u | awk 'NF'
  )
}

if [ "$USE_AUTO" = 1 ] || [ "$AREA_DOCS" = 1 ] || [ "$AREA_SCRIPTS" = 1 ]; then
  if git rev-parse --verify "$BASE" >/dev/null 2>&1; then
    collect_changed_files
  elif [ "$USE_AUTO" = 1 ]; then
    echo "FATAL: base ref '$BASE' not found (pass --base <ref>)" >&2
    exit 2
  fi
fi

if [ "$USE_AUTO" = 1 ]; then
  if [ "${#CHANGED_FILES[@]}" -eq 0 ]; then
    echo "[verify] no changed files relative to $BASE; nothing to run"
    exit 0
  fi
  for f in "${CHANGED_FILES[@]}"; do
    case "$f" in
      *.md|docs/*|LICENSE|LICENSE.*|LICENSES/*|THIRD_PARTY_NOTICES*|.gitignore)
        AREA_DOCS=1 ;;
      scripts/*|.github/*|ci/*)
        AREA_SCRIPTS=1 ;;
      driver/*|test/*|tools/*)
        AREA_DRIVER=1 ;;
      bridge/*)
        AREA_BRIDGE=1 ;;
      air/*|airlib/*|patches/dxbc-spirv/*)
        AREA_AIR=1 ;;
      *)
        AREA_FULL=1 ;;
    esac
  done
fi

if [ "$AREA_FULL" = 1 ]; then
  AREA_DOCS=1
  AREA_SCRIPTS=1
  AREA_DRIVER=1
  AREA_BRIDGE=1
  AREA_AIR=1
fi

SELECTED=()
[ "$AREA_DOCS" = 1 ] && SELECTED+=(docs)
[ "$AREA_SCRIPTS" = 1 ] && SELECTED+=(scripts)
[ "$AREA_AIR" = 1 ] && SELECTED+=(air)
[ "$AREA_BRIDGE" = 1 ] && SELECTED+=(bridge)
[ "$AREA_DRIVER" = 1 ] && SELECTED+=(driver)

echo "[verify] scope: ${SELECTED[*]}$([ "$AREA_FULL" = 1 ] && echo " (full)")"
if [ "$USE_AUTO" = 1 ]; then
  echo "[verify] changed files vs $BASE (${#CHANGED_FILES[@]}):"
  for f in "${CHANGED_FILES[@]}"; do
    echo "  $f"
  done
fi

HOST_OS="$(uname -s)"
RAN_FETCH=0
RAN_BRIDGE=0
RAN_NATIVE=0
RAN_SWITCHES=0

run_cmd() {
  local label="$1"; shift
  if [ "$DRY_RUN" = 1 ]; then
    echo "[dry-run] $label: $*"
    return 0
  fi
  echo "[verify] $label"
  "$@"
}

skip_step() {
  echo "[verify] skip: $1"
}

ensure_deps() {
  local force="${1:-0}"
  [ "$RAN_FETCH" = 1 ] && return 0
  if [ "$force" = 1 ] || [ ! -d "$V2/third_party/dxbc-spirv/.git" ]; then
    run_cmd "fetch-deps" bash "$V2/scripts/fetch-deps.sh"
    RAN_FETCH=1
  fi
}

run_bridge_once() {
  [ "$RAN_BRIDGE" = 1 ] && return 0
  if [ "$HOST_OS" != Darwin ]; then
    skip_step "scripts/build-bridge.sh (macOS only)"
    RAN_BRIDGE=1
    return 0
  fi
  run_cmd "build-bridge" env SMOKE=0 bash "$V2/scripts/build-bridge.sh"
  RAN_BRIDGE=1
}

run_native_once() {
  [ "$RAN_NATIVE" = 1 ] && return 0
  ensure_deps 0
  run_cmd "run-native-tests" bash "$V2/scripts/run-native-tests.sh"
  RAN_NATIVE=1
}

run_switches_once() {
  [ "$RAN_SWITCHES" = 1 ] && return 0
  run_cmd "check-switches" python3 -I "$V2/scripts/check-switches.py"
  RAN_SWITCHES=1
}

run_docs_check() {
  local doc_files=() f
  for f in "${CHANGED_FILES[@]}"; do
    case "$f" in
      *.md|docs/*) [ -f "$f" ] && doc_files+=("$f") ;;
    esac
  done
  if [ "${#doc_files[@]}" -eq 0 ]; then
    doc_files=(README.md CONTRIBUTING.md AGENTS.md CONTEXT.md docs/building.md docs/testing.md)
  fi
  if [ "$DRY_RUN" = 1 ]; then
    echo "[dry-run] docs hygiene: conflict markers & UTF-8 check on ${#doc_files[@]} doc file(s)"
    return 0
  fi
  echo "[verify] docs hygiene (${#doc_files[@]} file(s))"
  python3 -I - "${doc_files[@]}" <<'PY'
import sys

markers = ("<" * 7 + " ", ">" * 7 + " ")
failed = 0
for path in sys.argv[1:]:
    try:
        with open(path, "r", encoding="utf-8") as fh:
            text = fh.read()
    except Exception as exc:
        print(f"FAIL {path}: {exc}", file=sys.stderr)
        failed += 1
        continue
    if not text.strip():
        print(f"FAIL {path}: empty document", file=sys.stderr)
        failed += 1
        continue
    for lineno, line in enumerate(text.splitlines(), 1):
        if line.startswith(markers):
            print(f"FAIL {path}:{lineno}: merge conflict marker", file=sys.stderr)
            failed += 1
if failed:
    sys.exit(1)
print(f"docs hygiene: ok ({len(sys.argv) - 1} file(s))")
PY
}

run_scripts_check() {
  local sc_cmd=()
  if shellcheck --version >/dev/null 2>&1; then
    sc_cmd=(shellcheck -S warning)
  elif command -v mise >/dev/null 2>&1 && mise x shellcheck@0.11.0 -- shellcheck --version >/dev/null 2>&1; then
    sc_cmd=(mise x shellcheck@0.11.0 -- shellcheck -S warning)
  fi

  local sc_files=() f
  for f in "${CHANGED_FILES[@]}"; do
    case "$f" in
      scripts/*.sh|ci/*.sh|.github/*.sh) [ -f "$f" ] && sc_files+=("$f") ;;
    esac
  done
  if [ "${#sc_files[@]}" -eq 0 ]; then
    for f in scripts/cache-env.sh scripts/verify.sh scripts/fetch-deps.sh \
             scripts/build-driver.sh scripts/build-bridge.sh scripts/build-d9mtair.sh \
             scripts/run-native-tests.sh scripts/test-fetch-deps.sh \
             scripts/test-build-jobs.sh; do
      [ -f "$f" ] && sc_files+=("$f")
    done
  fi

  if [ "${#sc_cmd[@]}" -gt 0 ] && [ "${#sc_files[@]}" -gt 0 ]; then
    run_cmd "shellcheck" "${sc_cmd[@]}" "${sc_files[@]}"
  else
    skip_step "shellcheck (not installed)"
  fi

  local all_sh=(scripts/*.sh ci/gpu/*.sh .github/*.sh)
  # shellcheck disable=SC2016 # expands in the inner shell; bash -n checks only its first argument
  run_cmd "bash -n" bash -c 'rc=0; for f; do bash -n "$f" || rc=1; done; exit "$rc"' _ "${all_sh[@]}"

  local all_py=(scripts/*.py .github/*.py)
  if [ "${#all_py[@]}" -gt 0 ]; then
    run_cmd "py_compile" python3 -I -c 'import os, py_compile, sys, tempfile
with tempfile.TemporaryDirectory() as d:
    for i, p in enumerate(sys.argv[1:]):
        py_compile.compile(p, cfile=os.path.join(d, f"{i}.pyc"), doraise=True)' "${all_py[@]}"
  fi

  ensure_deps 0
  run_cmd "test-fetch-deps" bash "$V2/scripts/test-fetch-deps.sh"
  run_cmd "test-build-args" bash "$V2/scripts/test-build-args.sh"
  run_cmd "test-build-deps" bash "$V2/scripts/test-build-deps.sh"
  run_cmd "test-build-jobs" bash "$V2/scripts/test-build-jobs.sh"
  run_cmd "test-perf-compare" python3 -I "$V2/scripts/test-perf-compare.py"
  run_cmd "test-cmp-hash-runs" python3 -I "$V2/scripts/test-cmp-hash-runs.py"
  run_cmd "test-bench-counters" python3 -I "$V2/scripts/test-bench-counters.py"
  run_cmd "sm3_corpus-check" python3 -I "$V2/scripts/sm3_corpus.py" check
  run_cmd "test-check-switches" python3 -I "$V2/scripts/test-check-switches.py"
  run_cmd "test-check-arm64ec" python3 -I "$V2/scripts/test-check-arm64ec.py"
  run_cmd "test-check-arm64-bridge" python3 -I "$V2/scripts/test-check-arm64-bridge.py"
  run_cmd "test-cache-paths" python3 -I "$V2/scripts/test-cache-paths.py"
  run_cmd "test-merge-statecache" python3 -I "$V2/scripts/test-merge-statecache.py"
  if command -v clang >/dev/null 2>&1; then
    run_cmd "test-layout-cmp" python3 -I "$V2/scripts/test-layout-cmp.py"
  else
    skip_step "test-layout-cmp.py (clang not installed)"
  fi
  if command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1 && command -v i686-w64-mingw32-g++ >/dev/null 2>&1; then
    run_cmd "test-cmp-hot-code" bash "$V2/scripts/test-cmp-hot-code.sh"
  else
    skip_step "test-cmp-hot-code.sh (needs both mingw compilers)"
  fi
  run_switches_once
}

run_air_check() {
  ensure_deps 1
  run_bridge_once
  if [ "$HOST_OS" = Darwin ]; then
    local t
    for t in test-air-versions.sh test-air-forms.sh test-air-invariance.sh test-air-cache-lineage.sh; do
      run_cmd "$t" bash "$V2/scripts/$t"
    done
  else
    skip_step "AIR metallib/lineage tests (macOS + Metal toolchain only)"
  fi
  run_native_once
}

run_bridge_check() {
  run_switches_once
  ensure_deps 0
  run_bridge_once
  run_native_once
}

run_driver_check() {
  run_switches_once
  ensure_deps 0
  if command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1; then
    run_cmd "build-driver (x64)" env ARCH=x64 bash "$V2/scripts/build-driver.sh"
  else
    skip_step "ARCH=x64 scripts/build-driver.sh (x86_64-w64-mingw32-g++ not installed)"
  fi
  if [ "$AREA_FULL" = 1 ]; then
    if command -v i686-w64-mingw32-g++ >/dev/null 2>&1; then
      run_cmd "build-driver (x86)" env ARCH=x86 bash "$V2/scripts/build-driver.sh"
    else
      skip_step "ARCH=x86 scripts/build-driver.sh (i686-w64-mingw32-g++ not installed)"
    fi
  fi
  run_native_once
}

[ "$AREA_DOCS" = 1 ] && run_docs_check
[ "$AREA_SCRIPTS" = 1 ] && run_scripts_check
[ "$AREA_AIR" = 1 ] && run_air_check
[ "$AREA_BRIDGE" = 1 ] && run_bridge_check
[ "$AREA_DRIVER" = 1 ] && run_driver_check

echo "[verify] PASS"
