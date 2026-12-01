#!/bin/bash
# Runs on green, started only by `tools/vita-il2cpp/emu.sh --hostgdb`, which holds the vita3k-<N> lock and the
# remote instance + title locks. Don't run it directly.
# Runs Vita3K itself under host gdb on instance N with the installed app, and prints the host backtraces of all
# threads when it crashes or, after SECS seconds, when gdb interrupts it (for hangs). Follows the vita3k-debug
# skill's "Emulator crashes" recipe, with instance N's mounts instead of instance 0's.
#   bash emu_hostgdb_remote.sh N SECS IMAGE TITLE [RUN_LABEL]
set -uo pipefail
N=${1:?instance}; SECS=${2:-90}; IMG=${3:-vita3k-headless}; TITLE=${4:-RDCL00001}
RUN_LABEL=${5:-"radical.emu-run=hostgdb-$$-$RANDOM"}
DPID=""
cleanup_hostgdb() {
  local rc=$?
  trap - EXIT INT TERM HUP
  docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
  if [ -n "$DPID" ]; then
    kill "$DPID" 2>/dev/null || true
    wait "$DPID" 2>/dev/null || true
    docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
  fi
  exit "$rc"
}
trap cleanup_hostgdb EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
trap 'exit 129' HUP
ROOT=/opt/vita3k; I=$ROOT/inst/$N; VFS=/root/.local/share/Vita3K/Vita3K
mkdir -p "$I/ux0-data" "$I/ux0-user" "$I/config"
[[ -f "$I/config/config.yml" ]] || cp "$ROOT/config/config.yml" "$I/config/"
sed -i "s/^gdbstub: .*/gdbstub: false/" "$I/config/config.yml"
X='Xvfb :99 -screen 0 960x544x24 -nolisten tcp >/dev/null 2>&1 & for i in $(seq 50); do xdpyinfo >/dev/null 2>&1 && break; sleep .1; done;'
timeout $((SECS + 120)) docker run --rm --name "vita3k-$N" --label "$RUN_LABEL" \
  -v "$ROOT/data:/root/.local/share/Vita3K" -v "$I/config:/root/.config/Vita3K" \
  -v "$I/ux0-data:$VFS/ux0/data" -v "$I/ux0-user:$VFS/ux0/user" \
  -v "$ROOT/apps:/apps" -v "$ROOT/out:/out" -v "$ROOT/fw:/fw:ro" \
  --cap-add SYS_PTRACE --security-opt seccomp=unconfined "$IMG" bash -c "$X
  timeout -s INT $SECS gdb -q -batch -ex 'handle SIGSEGV nostop noprint pass' \
    -ex 'handle SIGUSR1 SIGUSR2 SIGPIPE nostop noprint pass' -ex run -ex 'info threads' -ex 'thread apply all bt 14' \
    --args ./Vita3K --frontend sdl -r $TITLE 2>&1 | grep -v '^\[New Thread\|^\[Thread .* exited\|^\[Inferior' | grep -a -v export_sceClibPrintf" </dev/null 8>&- 9>&- &
DPID=$!
RC=0
wait "$DPID" || RC=$?
DPID=""
docker ps -aq --filter "label=$RUN_LABEL" | xargs -r docker rm -f >/dev/null 2>&1 || true
exit "$RC"
