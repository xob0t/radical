# Sourced by Radical's shell tools that build or run on the Vita host (docs/local-config.md).
#
#   vita_host_ssh    the host's ssh destination: RADICAL_VITA_HOST, else the local config's vita_host.ssh
#   vita_host_root   its working folder <root> (absolute, no trailing slash): RADICAL_VITA_ROOT, else vita_host.root
#   local_config K   any other value of the local config (tools/local_config.py get K)
#
# Each prints the value, or prints why not (local_config.py names the missing key) and fails, so a caller stops before
# anything reaches ssh: VHOST=$(vita_host_ssh) || exit 2.

# Git Bash must not turn the Vita host's POSIX paths into Windows ones on their way to Windows programs.
export MSYS2_ENV_CONV_EXCL="${MSYS2_ENV_CONV_EXCL:+$MSYS2_ENV_CONV_EXCL;}RADICAL_VITA_ROOT"
VITA_HOST_SH_CONFIG_PY="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/local_config.py"
VITA_HOST_SH_CONFIG_PY=$(cygpath -m "$VITA_HOST_SH_CONFIG_PY" 2>/dev/null || echo "$VITA_HOST_SH_CONFIG_PY")

local_config() {
  python -I "$VITA_HOST_SH_CONFIG_PY" get "$1" | tr -d '\r'
}

vita_host_ssh() {
  local h
  if [ -n "${RADICAL_VITA_HOST:-}" ]; then h=$RADICAL_VITA_HOST; else h=$(local_config vita_host.ssh) || return 2; fi
  [[ "$h" =~ ^[A-Za-z0-9_.@][A-Za-z0-9_.@-]*$ ]] || { echo "bad Vita host: $h" >&2; return 2; }
  printf '%s\n' "$h"
}

vita_host_root() {
  local r
  if [ -n "${RADICAL_VITA_ROOT:-}" ]; then r=$RADICAL_VITA_ROOT; else r=$(local_config vita_host.root) || return 2; fi
  while [ "${r%/}" != "$r" ]; do r=${r%/}; done
  [[ "$r" =~ ^/[A-Za-z0-9_./-]+$ ]] && [[ ! "$r" =~ (^|/)\.\.(/|$) ]] ||
    { echo "bad Vita host root: $r" >&2; return 2; }
  printf '%s\n' "$r"
}
