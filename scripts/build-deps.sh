# shellcheck shell=bash
# Dependency tracking shared by build-driver.sh, build-d9mtair.sh, build-bridge.sh and
# build-air-compiler.sh. A caller compiles each object with -MMD -MP -MF <obj>.d.

# deps_begin <obj dir> <word>...: the compiler and what it is called with are a dependency too (-D
# switches, -O, macOS's deployment target). A hash of the words lies in <obj dir>/.flags; while it
# differs, every object is stale. deps_done writes it once all objects compiled, so a failed build stays all-stale.
deps_begin() {
  DEPS_FLAGS_FILE="$1/.flags"; shift
  DEPS_FLAGS_HASH=$(printf '%s\n' "$@" | shasum -a 256 | cut -c1-16)
  FLAGS_STALE=0
  [ "$(cat "$DEPS_FLAGS_FILE" 2>/dev/null)" = "$DEPS_FLAGS_HASH" ] && return 0
  FLAGS_STALE=1
  if [ -f "$DEPS_FLAGS_FILE" ]; then
    echo "[deps] compile flags changed: rebuilding every object"
    rm -f "$DEPS_FLAGS_FILE"
  fi
}
deps_done() { printf '%s\n' "$DEPS_FLAGS_HASH" > "$DEPS_FLAGS_FILE"; }

# stale <obj> <src>: rebuild when the flags changed, the object is missing or older than its
# source or than any file its dependency file (-MMD, <obj>.d) lists, one of those files is
# gone (a header moved or deleted), or the object has no dependency file.
stale() {
  local obj="$1" src="$2" d f
  [ "$FLAGS_STALE" = 0 ] && [ -f "$obj" ] && [ -f "$obj.d" ] && [ ! "$src" -nt "$obj" ] || return 0
  # "obj: dep dep \" with continuation lines and -MP's "dep:" lines; "\ " is a space in a path
  d=$(<"$obj.d")
  d=${d//\\$'\n'/ }
  d=${d#*:}
  d=${d//\\ /$'\001'}
  local -a deps
  IFS=$' \t\n' read -r -d '' -a deps <<< "$d" || true
  for f in "${deps[@]}"; do
    case "$f" in *:) continue ;; esac
    f=${f//$'\001'/ }
    [ -e "$f" ] || return 0
    [ "$f" -nt "$obj" ] && return 0
  done
  return 1
}
