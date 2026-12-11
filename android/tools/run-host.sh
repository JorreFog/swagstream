#!/usr/bin/env zsh
# One swagstreamd at a time for scripted client tests.
#   run-host.sh start <config-dir> [swagstreamd args...]   refuses if UDP 9900/9901 is taken or the owner HDR check
#                                                         is in progress (BOARD.md); prints the PID
#   run-host.sh stop                                       stops only the swagstreamd this script started (by PID)
# Env: SWAG_BUILD (default ~/.cache/swagstream-build; build: cmake -S <repo> -B that -G Ninja && cmake --build that --target swagstreamd), SWAG_STATE (default ${XDG_STATE_HOME:-~/.local/state}/swagstream-tests).
set -u
repo=${0:A:h:h:h}
build=${SWAG_BUILD:-${XDG_CACHE_HOME:-$HOME/.cache}/swagstream-build}
state=${SWAG_STATE:-${XDG_STATE_HOME:-$HOME/.local/state}/swagstream-tests}
mkdir -p $state
pidf=$state/swagstreamd.pid
busy() { ss -ulpn | grep -E ':990[01] ' }
case ${1:-} in
stop)
  if [[ -f $pidf ]]; then kill $(<$pidf) 2>/dev/null; rm -f $pidf; fi
  for i in {1..10}; do busy >/dev/null || exit 0; sleep 0.3; done
  echo "9900/9901 still in use (not by this script?):"; busy; exit 1 ;;
start)
  shift; cfg=${1:?config dir}; shift
  if git -C $repo fetch -q origin 2>/dev/null &&
     git -C $repo show origin/main:docs/design/BOARD.md | tail -8 | grep -q "OWNER HDR CHECK IN PROGRESS"; then
    echo "owner HDR check in progress (BOARD.md): not starting"; exit 1
  fi
  if busy >/dev/null; then echo "9900/9901 busy, not starting:"; busy; exit 1; fi
  nohup $build/host/swagstreamd --config $cfg "$@" > $state/swagstreamd.log 2>&1 &
  echo $! > $pidf; sleep 2
  if busy | grep -q "pid=$(<$pidf),"; then echo "swagstreamd pid $(<$pidf), log $state/swagstreamd.log"
  else echo "swagstreamd failed to start:"; tail -3 $state/swagstreamd.log; rm -f $pidf; exit 1; fi ;;
*) sed -n '2,7p' $0; exit 2 ;;
esac
