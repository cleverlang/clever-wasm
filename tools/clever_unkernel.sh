#!/usr/bin/env bash
# Run Linux in a clever-unkernel sandbox. Builds the runner the first time it is needed.
#
#   tools/clever_unkernel.sh shell [options]          an interactive shell (Ctrl-] ends it)
#   tools/clever_unkernel.sh run COMMAND [options]    one command, then power off
#   tools/clever_unkernel.sh snapshot [FILE]          boot to the prompt and save the machine
#   tools/clever_unkernel.sh restore [FILE] [options] continue from there (--cmd or a shell)
#   tools/clever_unkernel.sh parallel N [COMMAND]     N isolated copies at once ({} is the number)
#   tools/clever_unkernel.sh bench [options]          cold and warm starts, snapshots, scaling
#
# Options go to the runner: --mount HOST:GUEST[:ro], --mem MIB, --cpus N, --timeout SECONDS, ...
# (tools/clever_unkernel.sh help lists them all).
# Environment: UNKERNEL_WASM  the kernel bundle (default: searched, see find_kernel)
#              UNKERNEL_HOST  the runner (default: out/unkernel_host)
#              CLEVER_BIN     the CleverLang compiler, only to build the runner
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
host=${UNKERNEL_HOST:-$root/out/unkernel_host}
state=${XDG_CACHE_HOME:-$HOME/.cache}/clever-wasm/unkernel

die() { echo "clever_unkernel: $*" >&2; exit 2; }
usage() { sed -n '2,17s/^# \{0,1\}//p' "${BASH_SOURCE[0]}"; }

find_kernel() {
  local f
  if [[ -n ${UNKERNEL_WASM:-} ]]; then
    [[ -f $UNKERNEL_WASM ]] || die "UNKERNEL_WASM: no such file: $UNKERNEL_WASM"
    echo "$UNKERNEL_WASM"
    return
  fi
  for f in "$root/unkernel.wasm" "$root/out/unkernel.wasm" "$state/unkernel.wasm" \
           "$root/node_modules/unkernel/dist/unkernel.wasm" \
           /private/tmp/unkernel-inspect/npm-pkg/latest/package/dist/unkernel.wasm; do
    if [[ -f $f ]]; then echo "$f"; return; fi
  done
  die "no unkernel.wasm found. Set UNKERNEL_WASM, or copy dist/unkernel.wasm of the 'unkernel' npm package to $state/"
}

command=${1:-help}
[[ $# -eq 0 ]] || shift
case $command in shell | run | snapshot | restore | parallel | bench) ;;
  help | -h | --help) usage; [[ ! -x $host ]] || { echo; "$host" --help; }; exit 0 ;;
  *) usage >&2; die "unknown command: $command" ;;
esac
if [[ ! -x $host ]]; then
  echo "clever_unkernel: building the runner (once)" >&2
  (cd "$root" && bash tools/build_unkernel.sh) >&2
fi
kernel=$(find_kernel)
snapshot=$state/default.snap
case $command in
  shell) exec "$host" "$kernel" --shell "$@" ;;
  run)
    [[ $# -gt 0 ]] || die "run needs a command"
    cmd=$1; shift
    exec "$host" "$kernel" --cmd "$cmd" "$@" ;;
  snapshot)
    if [[ $# -gt 0 && $1 != --* ]]; then snapshot=$1; shift; fi
    mkdir -p "$(dirname "$snapshot")"
    "$host" "$kernel" --snapshot "$snapshot" "$@"
    echo "saved $snapshot" >&2 ;;
  restore)
    if [[ $# -gt 0 && $1 != --* ]]; then snapshot=$1; shift; fi
    [[ -f $snapshot ]] || die "no snapshot at $snapshot; make one with: $0 snapshot"
    exec "$host" "$kernel" --restore "$snapshot" "$@" ;;
  parallel)
    [[ ${1:-} =~ ^[0-9]+$ ]] || die "parallel needs a number of sandboxes"
    n=$1; shift
    # shellcheck disable=SC2016 # expanded by the guest's shell
    cmd='echo "sandbox {} $(cat /proc/sys/kernel/random/uuid)"'
    if [[ $# -gt 0 && $1 != --* ]]; then cmd=$1; shift; fi
    exec "$host" "$kernel" --fork "$n" --cmd "$cmd" "$@" ;;
  bench) exec "$host" "$kernel" --bench "$@" ;;
esac
