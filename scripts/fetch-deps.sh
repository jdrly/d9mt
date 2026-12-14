#!/usr/bin/env bash
# Fetch the external source dependency: dxbc-spirv (SM1-3 bytecode parser +
# shader IR, MIT), pinned to the commit the build is tested with, and apply
# d9mt's fixes from patches/dxbc-spirv/. It lands in third_party/dxbc-spirv
# (gitignored) and is compiled into d3d9.dll, winemetal.so and d9mtair.so by
# the build scripts.
#
#   scripts/fetch-deps.sh
#
# Env: DXBC_SPIRV_URL  clone source (default: upstream on GitHub; a local
#                      clone or mirror works too)
#      DXBC_SPIRV_REV  commit to check out (default: the pin below)
#      D9MT_NO_MIRROR  set to 1 to skip the shared bare git mirror
#
# The pin matches DXVK's subprojects/dxbc-spirv submodule at the time the
# driver was last synced. Bump it deliberately: the driver and the AIR
# compiler consume dxbc-spirv's IR directly, so IR changes can break them.
#
# The patches stay uncommitted changes in the checkout. The script records
# what it applied (copies of the patches in .git/d9mt-patches/), so a re-run
# undoes exactly that, whatever patches/dxbc-spirv holds by then (patches
# added, edited or removed), checks out the pin and applies the current set.
# Before it touches anything it proves that the checkout is exactly HEAD plus
# those patches (comparing git trees in a scratch index); a checkout with any
# other local change is left as it is and the script fails. A checkout
# patched without a record (an older version of this script) is recognized
# when it holds the current patches or a leading part of them.
set -euo pipefail
V2="$(cd "$(dirname "$0")/.." && pwd)"
URL="${DXBC_SPIRV_URL:-https://github.com/doitsujin/dxbc-spirv.git}"
REV="${DXBC_SPIRV_REV:-76236b827e95381aa1b37bccfb31642896c427f8}"
DST="$V2/third_party/dxbc-spirv"
PATCHES=("$V2"/patches/dxbc-spirv/*.patch)
STAMP="$DST/.git/d9mt-patches"

if [ -L "$DST" ]; then
  echo "[deps] $DST is a symlink; leaving it alone"
  bash "$V2/scripts/check-deps.sh"
  exit 0
fi

if [ -f "$V2/scripts/cache-env.sh" ]; then
  # shellcheck source=scripts/cache-env.sh
  source "$V2/scripts/cache-env.sh"
fi

USE_MIRROR=0
if [ "${D9MT_NO_MIRROR:-0}" != 1 ] && [ -n "${D9MT_CACHE_DIR:-}" ] && declare -F d9mt_cache_lock >/dev/null; then
  case "$URL" in
    http://*|https://*|ssh://*|git://*|git@*) USE_MIRROR=1 ;;
  esac
fi
MIRROR="${D9MT_CACHE_DIR:-}/mirrors/dxbc-spirv.git"
MIRROR_LOCK="${D9MT_CACHE_DIR:-}/locks/dxbc-spirv.lock"
MIRROR_LOCKED=0

SCRATCH="$(mktemp -d)"
cleanup() {
  if [ "$MIRROR_LOCKED" = 1 ]; then
    d9mt_cache_unlock "$MIRROR_LOCK" || true
  fi
  rm -rf "$SCRATCH"
}
trap cleanup EXIT

ensure_mirror() {
  d9mt_cache_lock "$MIRROR_LOCK"
  MIRROR_LOCKED=1
  if [ ! -d "$MIRROR" ] || ! git -C "$MIRROR" rev-parse --is-bare-repository >/dev/null 2>&1; then
    mkdir -p "$(dirname "$MIRROR")"
    local tmp_mirror="${MIRROR}.tmp.$$"
    rm -rf "$tmp_mirror"
    echo "[deps] seeding bare mirror -> $MIRROR"
    git clone --mirror "$URL" "$tmp_mirror"
    rm -rf "$MIRROR"
    mv "$tmp_mirror" "$MIRROR"
  elif ! git -C "$MIRROR" cat-file -e "$REV^{commit}" 2>/dev/null; then
    echo "[deps] updating bare mirror $MIRROR for $REV"
    git -C "$MIRROR" fetch --quiet origin
  fi
  d9mt_cache_unlock "$MIRROR_LOCK"
  MIRROR_LOCKED=0
}

# Tree of the checkout's tracked files as they are (untracked files ignored).
worktree_tree() {
  rm -f "$SCRATCH/wt"
  GIT_INDEX_FILE="$SCRATCH/wt" git -C "$DST" read-tree HEAD
  GIT_INDEX_FILE="$SCRATCH/wt" git -C "$DST" add -u
  GIT_INDEX_FILE="$SCRATCH/wt" git -C "$DST" write-tree
}

# Tree of <commit> with the given patches applied, in order; fails if one doesn't apply.
patched_tree() {
  local idx="$1" base="$2"; shift 2
  rm -f "$idx"
  GIT_INDEX_FILE="$idx" git -C "$DST" read-tree "$base"
  GIT_INDEX_FILE="$idx" git -C "$DST" apply --cached "$@" 2>/dev/null || return 1
  GIT_INDEX_FILE="$idx" git -C "$DST" write-tree
}

write_stamp() {
  local p
  rm -rf "$STAMP"
  mkdir -p "$STAMP"
  for p in "${PATCHES[@]}"; do
    cp "$p" "$STAMP/"
    basename "$p" >> "$STAMP/order"
  done
}

stamp_current() {
  [ -f "$STAMP/order" ] || return 1
  local expected="" p
  for p in "${PATCHES[@]}"; do
    expected+="$(basename "$p")"$'\n'
  done
  [ "$(cat "$STAMP/order")"$'\n' = "$expected" ] || return 1
  for p in "${PATCHES[@]}"; do
    cmp -s "$p" "$STAMP/$(basename "$p")" || return 1
  done
  return 0
}

FRESH=0
if [ ! -d "$DST/.git" ]; then
  echo "[deps] cloning dxbc-spirv -> $DST"
  rm -rf "$DST"
  if [ "$USE_MIRROR" = 1 ]; then
    ensure_mirror
    git clone --no-checkout --reference-if-able "$MIRROR" "$URL" "$DST"
  else
    git clone --no-checkout "$URL" "$DST"
  fi
  FRESH=1
fi
# Neither fetching nor these checks touch the checkout's files.
if ! git -C "$DST" cat-file -e "$REV^{commit}" 2>/dev/null; then
  if [ "$USE_MIRROR" = 1 ]; then
    ensure_mirror
  fi
  if ! git -C "$DST" cat-file -e "$REV^{commit}" 2>/dev/null; then
    echo "[deps] fetching $REV"
    git -C "$DST" fetch origin
  fi
fi
if ! TARGET_TREE="$(patched_tree "$SCRATCH/target" "$REV" "${PATCHES[@]}")"; then
  echo "FATAL: patches/dxbc-spirv doesn't apply to $REV; nothing done" >&2
  exit 1
fi

if [ "$FRESH" = 0 ]; then
  CUR_HEAD="$(git -C "$DST" rev-parse HEAD 2>/dev/null || true)"
  WT="$(worktree_tree)"
  if [ "$CUR_HEAD" = "$REV" ] && [ "$WT" = "$TARGET_TREE" ]; then
    if ! stamp_current; then
      write_stamp
    fi
    echo "[deps] dxbc-spirv at $(git -C "$DST" rev-parse --short HEAD) + ${#PATCHES[@]} patches (up to date)"
    exit 0
  fi

  # Find which patches the checkout holds: it must be exactly HEAD plus
  # them, nothing else, before anything is touched. First the recorded
  # set, else (older script, no record) the current set or a leading part.
  APPLIED=()
  if [ "$WT" != "$(git -C "$DST" rev-parse 'HEAD^{tree}')" ]; then
    if [ -f "$STAMP/order" ]; then
      while IFS= read -r name; do APPLIED+=("$STAMP/$name"); done < "$STAMP/order"
      [ "$(patched_tree "$SCRATCH/check" HEAD "${APPLIED[@]}" || true)" = "$WT" ] || APPLIED=()
    fi
    if [ "${#APPLIED[@]}" -eq 0 ]; then
      for ((n = ${#PATCHES[@]}; n > 0; n--)); do
        if [ "$(patched_tree "$SCRATCH/check" HEAD "${PATCHES[@]:0:n}" || true)" = "$WT" ]; then
          APPLIED=("${PATCHES[@]:0:n}")
          break
        fi
      done
    fi
    if [ "${#APPLIED[@]}" -eq 0 ]; then
      echo "FATAL: $DST has local changes that aren't the patches this script applied" >&2
      echo "       (or patches/dxbc-spirv); nothing done. Inspect: git -C $DST diff;" >&2
      echo "       start over: git -C $DST checkout -- ." >&2
      exit 1
    fi
  fi

  DEL_PATHS=()
  CHK_PATHS=()
  while IFS= read -r -d '' status && IFS= read -r -d '' path; do
    case "$status" in
      D) DEL_PATHS+=("$path") ;;
      T) DEL_PATHS+=("$path"); CHK_PATHS+=("$path") ;;
      A|M) CHK_PATHS+=("$path") ;;
    esac
  done < <(git -C "$DST" diff-tree -r --no-renames -z --name-status "$WT" "$TARGET_TREE")

  if [ "${#DEL_PATHS[@]}" -gt 0 ]; then
    for path in "${DEL_PATHS[@]}"; do
      rm -rf -- "${DST:?}/$path"
      dir="$(dirname "$path")"
      while [ "$dir" != "." ] && [ -d "$DST/$dir" ]; do
        rmdir "$DST/$dir" 2>/dev/null || break
        dir="$(dirname "$dir")"
      done
    done
  fi
  if [ "${#CHK_PATHS[@]}" -gt 0 ]; then
    printf '%s\0' "${CHK_PATHS[@]}" | GIT_INDEX_FILE="$SCRATCH/target" git -C "$DST" checkout-index -f --stdin -z
  fi

  git -C "$DST" update-ref --no-deref HEAD "$REV"
  git -C "$DST" read-tree --reset "$REV"
  git -C "$DST" update-index --refresh -q >/dev/null 2>&1 || true
  write_stamp
  for p in "${PATCHES[@]}"; do
    echo "[deps] applied $(basename "$p")"
  done
  echo "[deps] dxbc-spirv at $(git -C "$DST" rev-parse --short HEAD) + ${#PATCHES[@]} patches"
  exit 0
fi

git -C "$DST" -c advice.detachedHead=false checkout --detach "$REV"
git -C "$DST" apply "${PATCHES[@]}"
write_stamp
for p in "${PATCHES[@]}"; do
  echo "[deps] applied $(basename "$p")"
done
echo "[deps] dxbc-spirv at $(git -C "$DST" rev-parse --short HEAD) + ${#PATCHES[@]} patches"
