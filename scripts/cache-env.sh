#!/usr/bin/env bash
# Shared host cache, locking, ccache, and LLVM lookup helpers for d9mt scripts.

D9MT_CACHE_DIR="${D9MT_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/d9mt}"
export D9MT_CACHE_DIR

d9mt_cache_lock() {
  local lockdir="$1"
  local timeout="${2:-${D9MT_LOCK_TIMEOUT:-120}}"
  local deadline=$((SECONDS + timeout))
  local missing_since=0
  local pid pid2 reclaim="${lockdir}.reclaim"
  mkdir -p "$(dirname "$lockdir")"
  while true; do
    if mkdir "$lockdir" 2>/dev/null; then
      printf '%s\n' "$$" > "$lockdir/pid.$$"
      mv "$lockdir/pid.$$" "$lockdir/pid"
      return 0
    fi
    pid=""
    if [ -f "$lockdir/pid" ]; then
      missing_since=0
      pid="$(cat "$lockdir/pid" 2>/dev/null || true)"
      if [[ "$pid" =~ ^[0-9]+$ ]] && ! kill -0 "$pid" 2>/dev/null; then
        if mkdir "$reclaim" 2>/dev/null; then
          pid2="$(cat "$lockdir/pid" 2>/dev/null || true)"
          if [ "$pid2" = "$pid" ] && ! kill -0 "$pid2" 2>/dev/null; then
            rm -rf "$lockdir"
          fi
          rmdir "$reclaim" 2>/dev/null || true
          continue
        fi
      fi
    else
      if [ "$missing_since" -eq 0 ]; then
        missing_since=$SECONDS
      elif [ $((SECONDS - missing_since)) -ge 5 ]; then
        if mkdir "$reclaim" 2>/dev/null; then
          if [ -d "$lockdir" ] && [ ! -f "$lockdir/pid" ]; then
            rm -rf "$lockdir"
          fi
          rmdir "$reclaim" 2>/dev/null || true
          missing_since=0
          continue
        fi
      fi
    fi
    if [ "$SECONDS" -ge "$deadline" ]; then
      echo "FATAL: timed out after ${timeout}s waiting for cache lock $lockdir (pid ${pid:-unknown})" >&2
      return 1
    fi
    sleep 0.2
  done
}

d9mt_cache_unlock() {
  local lockdir="$1"
  [ -d "$lockdir" ] || return 0
  local pid
  pid="$(cat "$lockdir/pid" 2>/dev/null || true)"
  if [ "$pid" = "$$" ]; then
    rm -rf "$lockdir"
  fi
}

d9mt_setup_ccache() {
  local basedir="$1"
  D9MT_CCACHE=()
  if [ -z "${CCACHE_DISABLE+x}" ] && [ "${D9MT_NO_CCACHE:-0}" != 1 ] && command -v ccache >/dev/null 2>&1; then
    export CCACHE_DIR="${CCACHE_DIR:-$D9MT_CACHE_DIR/ccache}"
    export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-10G}"
    export CCACHE_BASEDIR="$basedir"
    export CCACHE_NOHASHDIR=true
    export CCACHE_SLOPPINESS=time_macros
    # The default compares only size and mtime. On macOS, ccache 4.13 and later hash Xcode's
    # compiler here, not the /usr/bin/clang shim.
    export CCACHE_COMPILERCHECK=content
    D9MT_CCACHE=(ccache)
  fi
}

d9mt_relpath() {
  local root="$1" path="$2"
  if [ "$path" = "$root" ]; then
    printf '.\n'
  elif [[ "$path" == "$root/"* ]]; then
    printf './%s\n' "${path#"$root/"}"
  else
    printf '%s\n' "$path"
  fi
}

d9mt_find_llvm() {  # <checkout> [x86_64|arm64]
  local root="$1" arch="${2:-x86_64}"
  if [ -n "${D9MT_LLVM:-}" ]; then
    printf '%s\n' "$D9MT_LLVM"
  elif [ -f "$root/toolchains/llvm-$arch/lib/libLLVMBitWriter.a" ]; then
    printf '%s\n' "$root/toolchains/llvm-$arch"
  elif [ -f "$D9MT_CACHE_DIR/toolchains/llvm-$arch/lib/libLLVMBitWriter.a" ]; then
    printf '%s\n' "$D9MT_CACHE_DIR/toolchains/llvm-$arch"
  else
    printf '%s\n' "$root/toolchains/llvm-$arch"
  fi
}

d9mt_find_llvm_dis() {  # <checkout>: sets LLVM_DIS, an LLVM 15 llvm-dis, unless the caller has
  local c
  if [ -z "${LLVM_DIS:-}" ]; then
    for c in "$1/toolchains/llvm-build/bin/llvm-dis" /opt/homebrew/opt/llvm@15/bin/llvm-dis; do
      [ -x "$c" ] && { LLVM_DIS=$c; break; }
    done
  fi
  [ -n "${LLVM_DIS:-}" ] && [ -x "$LLVM_DIS" ] \
    || { echo "FATAL: no llvm-dis (set LLVM_DIS, or: ninja -C toolchains/llvm-build llvm-dis)" >&2; return 1; }
}

d9mt_ccache_stats() {
  if [ "${#D9MT_CCACHE[@]}" -eq 0 ]; then
    echo "0 0 0"
    return 0
  fi
  ccache --print-stats 2>/dev/null | awk '
    $1 == "direct_cache_hit"       { d = $2 + 0 }
    $1 == "preprocessed_cache_hit" { p = $2 + 0 }
    $1 == "cache_miss"             { m = $2 + 0 }
    END { printf "%d %d %d\n", d + 0, p + 0, m + 0 }
  '
}

d9mt_ccache_summary() {
  [ "${#D9MT_CCACHE[@]}" -gt 0 ] || return 0
  local before="$1"
  local after b_d b_p b_m a_d a_p a_m dh ph m total hits pct
  after="$(d9mt_ccache_stats)"
  read -r b_d b_p b_m <<< "$before"
  read -r a_d a_p a_m <<< "$after"
  dh=$((a_d - b_d))
  ph=$((a_p - b_p))
  m=$((a_m - b_m))
  if [ "$dh" -lt 0 ] || [ "$ph" -lt 0 ] || [ "$m" -lt 0 ]; then
    return 0
  fi
  total=$((dh + ph + m))
  if [ "$total" -gt 0 ]; then
    hits=$((dh + ph))
    pct=$((dh * 100 / total))
    echo "ccache: ${hits}/${total} hits (${dh} direct, ${ph} preprocessed, ${m} misses, ${pct}% direct)"
  else
    echo "ccache: 0 compiles"
  fi
}
