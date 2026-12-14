#!/usr/bin/env bash
# The packaged entry point (flake.nix): lift and build the game from your own dump into WORK_DIR, then run it.
set -eu
share=@share@
usage="usage: afterglow lift|build|run [args]  (set WORK_DIR; GAME_DIR with exefs/ and romfs/ for lift|run)"
case ${1:-run} in
  lift|build|run) ;;
  -h|--help) echo "$usage"; exit 0 ;;
  *) echo "$usage" >&2; exit 2 ;;
esac
: "${WORK_DIR:?$usage}"
export WORK_DIR
cmd=${1:-run}
[ $# -gt 0 ] && shift
if [ "$cmd" != build ]; then   # (build reads the lifted tree in WORK_DIR and needs no dump)
  : "${GAME_DIR:?$usage}"
  export GAME_DIR
fi
if [ "$cmd" != run ]; then mkdir -p "$WORK_DIR"; fi   # a typo'd WORK_DIR on run must not become an empty folder
case $cmd in
  lift) exec python3 "$share/scripts/lift.py" "$@" ;;
  build)
    python3 "$share/scripts/build.py" "$@"
    # copied, not linked: the game loads the renderer from beside itself, and a store link could be collected
    install -m 755 @lib@/afterglow_vk.so "$WORK_DIR/afterglow_vk.so" ;;
  run)
    [ -x "$WORK_DIR/duskbloods_game" ] || { echo "afterglow: $WORK_DIR/duskbloods_game not found (run 'afterglow lift' then 'afterglow build' first)" >&2; exit 1; }
    exec "$WORK_DIR/duskbloods_game" "$WORK_DIR/sa/image/image.bin" --romfs "$GAME_DIR/romfs" --user "$WORK_DIR/user" "$@" ;;
esac
