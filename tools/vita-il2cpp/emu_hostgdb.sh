#!/bin/bash
# Run green's Vita3K itself under host gdb on instance N (default 40) with the installed test app, and print the
# host backtraces of all threads when it crashes or, after SECS seconds, when gdb interrupts it (for hangs).
# Run on green, inside the vita3k-<N> lock: bash emu_hostgdb.sh [N] [SECS] [image]
# Follows the vita3k-debug skill's "Emulator crashes" recipe, with instance N's mounts instead of instance 0's.
set -uo pipefail
N=${1:-40}; SECS=${2:-90}; IMG=${3:-vita3k-headless}
ROOT=/opt/vita3k; I=$ROOT/inst/$N; VFS=/root/.local/share/Vita3K/Vita3K
mkdir -p $I/ux0-data $I/ux0-user $I/config
[[ -f $I/config/config.yml ]] || cp $ROOT/config/config.yml $I/config/
sed -i "s/^gdbstub: .*/gdbstub: false/" $I/config/config.yml
X='Xvfb :99 -screen 0 960x544x24 -nolisten tcp >/dev/null 2>&1 & for i in $(seq 50); do xdpyinfo >/dev/null 2>&1 && break; sleep .1; done;'
timeout $((SECS + 120)) docker run --rm --name vita3k-$N \
  -v $ROOT/data:/root/.local/share/Vita3K -v $I/config:/root/.config/Vita3K \
  -v $I/ux0-data:$VFS/ux0/data -v $I/ux0-user:$VFS/ux0/user \
  -v $ROOT/apps:/apps -v $ROOT/out:/out -v $ROOT/fw:/fw:ro \
  --cap-add SYS_PTRACE --security-opt seccomp=unconfined $IMG bash -c "$X
  timeout -s INT $SECS gdb -q -batch -ex 'handle SIGSEGV nostop noprint pass' \
    -ex 'handle SIGUSR1 SIGUSR2 SIGPIPE nostop noprint pass' -ex run -ex 'info threads' -ex 'thread apply all bt 14' \
    --args ./Vita3K --frontend sdl -r RDCL00001 2>&1 | grep -v '^\[New Thread\|^\[Thread .* exited\|^\[Inferior' | grep -a -v export_sceClibPrintf"
docker rm -f vita3k-$N >/dev/null 2>&1 || true
