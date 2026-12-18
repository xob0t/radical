# Local configuration

Which consoles a PC drives, the lock file each one is bound to, and the ssh host that builds Vita VPKs and runs
Vita3K are facts about one PC and its network, not about Radical. They stay out of this repository and its game
ports. Radical's tools and the ports' tools read them from one JSON file, outside every checkout, so all worktrees
share it:

- `RADICAL_LOCAL_CONFIG`, if set;
- else `%LOCALAPPDATA%\radical\local.json` on Windows, `${XDG_CONFIG_HOME:-~/.config}/radical/local.json` elsewhere.

`python -I tools/local_config.py path` prints where it is looked for; `python -I tools/local_config.py get <key>`
prints a value. A missing file is an empty configuration: a tool that needs a value refuses and names the key.

Notes for agents that belong to one PC (which console to use when, who else uses the hardware) go in
`AGENTS.local.md` at the root of the main checkout, the parent of `git rev-parse --path-format=absolute
--git-common-dir` (worktrees share it). It is gitignored; `CLAUDE.md` includes it when it is in the checkout itself.

## Schema

```json
{
  "consoles": {
    "<console address>": {
      "lock": "<the console's lock file>",
      "only_while_held": "<another console address in this table>"
    }
  },
  "vita3k_locks": "<folder of the vita3k-<n>.lock files>",
  "obj_cache": "<folder of the shared dn2cpp object cache, or off>",
  "obj_cache_gb": 20,
  "psp2cgc": "<path to optional local psp2cgc shader compiler>",
  "build": {
    "ccache": "<ccache's folder, or off>",
    "ccache_gb": 10,
    "ccache_base_dir": "<ccache's base_dir; default: each checkout>",
    "fetch_cache": "<folder of the fetched libraries, or off>",
    "times": "<the build-time log (TSV), or off>"
  },
  "vita_host": {
    "ssh": "<ssh destination>",
    "root": "<absolute folder on that host>",
    "vita3k_image": "<docker image of headless Vita3K>"
  }
}
```

- **`consoles`**: the PS Vita consoles the console tools (`tools/vita-console/device.py`, `run.py`) may drive. Each
  one is bound to its own `lock` file; `device.wrapper_env(host)` starts `lock.py run vita-device` with
  `VITA_DEVICE_LOCK` set to it, and `device.Console(host)` refuses a lock receipt for any other file. An address
  that isn't listed is refused before any connection, and so is every address when the file is missing. Two
  consoles must not share a lock file. `only_while_held` (optional) makes a console a fallback: it may be used only
  while the named console's lock is held by another run. The vita-port-kit ports' shared console lock is
  `%LOCALAPPDATA%\vita-port-kit\vita-device.lock` (`VITA_PORT_KIT_HOME` moves the kit folder).
- **`obj_cache`**, **`obj_cache_gb`** (optional): where `tools/recovered/build.py` keeps the dn2cpp object cache that every checkout on the PC shares, and its size cap in GiB ([aot-runtime.md](aot-runtime.md)). Environment variables (`%LOCALAPPDATA%`, `$HOME`) and `~` in the folder are expanded. The cache writes only inside its own `radical-dn2cpp-obj` folder there, marked as its own, so the folder may be a shared one. `RADICAL_OBJ_CACHE` and `RADICAL_OBJ_CACHE_GB` override them; `off` turns the cache off.
- **`psp2cgc`** (optional): path to a local `psp2cgc` Cg-to-GXP shader compiler executable for fast native PC shader pre-compilation in `tools/recovered/precompile_shaders.py` (and `build.py --precompile-shaders`). Environment variables and `~` are expanded. `RADICAL_PSP2CGC` and `--psp2cgc` override it; if unset, `precompile_shaders.py` also checks `PATH` before falling back to Vita3K.
- **`build`** (optional): the engine build's caches and build-time log, which CMake reads at each configure
  ([build.md](build.md)). `ccache` and `fetch_cache` are folders shared by every checkout (defaults
  `%LOCALAPPDATA%\radical\ccache` and `...\fetch`), `ccache_gb` ccache's cap in GiB, `ccache_base_dir` the folder
  ccache makes paths relative to (default: the checkout being built, which is what lets worktrees at any path share
  objects), `times` the TSV each build appends a line to (default `%LOCALAPPDATA%\radical\build-times.tsv`). `off`
  turns one off. `RADICAL_CCACHE`, `RADICAL_CCACHE_GB`, `RADICAL_CCACHE_BASE_DIR`, `RADICAL_FETCH_CACHE` and
  `RADICAL_BUILD_TIMES` (environment or `-D`) override them.
- **`gate`** (optional): the gate's settings, including `gate.build_cache.max_gb`, the cap of its built radical.exe
  and GameAssembly entries ([gate.md](gate.md), "Local config").
- **`vita3k_locks`**: the folder of the `vita3k-<n>.lock` files `lock.py` takes for Vita3K instance `<n>`. Every
  session that runs instances on the same host must use the same folder. `RADICAL_VITA3K_LOCKS` overrides it.
- **`vita_host`**: the Linux host, reached over ssh, with Docker and the `vitasdk/vitasdk` image, that builds Vita
  VPKs (`tools/recovered/vita.py`, `tools/vita-engine/build.sh`, `tools/vita-console/build.sh`,
  `tools/dn2cpp-radical/*.sh`) and runs them headless in Vita3K (`tools/recovered/vita_emu.sh`).
  - `ssh` (`RADICAL_VITA_HOST` overrides it; `--host`, `--vita-host`, `RADICAL_BUILD_HOST` and
    `RADICAL_STAGE_HOST` too, for the tools that take them): the destination given to `ssh` and `scp`.
  - `root` (`RADICAL_VITA_ROOT` overrides it): the host's working folder, an absolute POSIX path outside any
    repository. Under it:
    - `data/`: Vita3K's data folder, mounted into each container (`data/Vita3K/ux0` is the emulated `ux0:`, and
      `data/Vita3K/ux0/radical-data` the staging root of the game ports and `tools/texture-pack/stage.sh`);
    - `config/config.yml`: the Vita3K configuration each instance's own copy starts from;
    - `fw/`: the firmware, mounted read-only;
    - `apps/`: VPKs on their way in; `inst/<n>/`: instance `<n>`'s configuration and `ux0:data`;
    - `out/`: the runs' outputs, one folder per run;
    - `radical/`: the builds (`engine`, `console-agent-<user>`, `game/<title>-dn2cpp`, `dn2cpp-v2-<digest>`, ...) and
      `radical/locks/`, the flocks the tools take there.
  - `vita3k_image` (`EMU_IMG` overrides it): the Docker image of headless Vita3K that `vita_emu.sh` runs. Its app
    folder must be writable (the class libraries' `File.Delete` needs writable files).
- Shell tools read these through `tools/vita_host.sh` (`vita_host_ssh`, `vita_host_root`), Python ones through
  `tools/local_config.py` (`vita_ssh()`, `vita_root()`).

Paths in the file may use `%VAR%`, `$VAR`, `${VAR}` and a leading `~`.

## Example

```json
{
  "consoles": {
    "192.0.2.10": {"lock": "%LOCALAPPDATA%/vita-port-kit/vita-device.lock"},
    "192.0.2.11": {"lock": "~/vita-locks/console-b.lock", "only_while_held": "192.0.2.10"}
  },
  "vita3k_locks": "~/vita-locks",
  "vita_host": {"ssh": "vita-builder", "root": "/srv/vita", "vita3k_image": "vita3k-headless"}
}
```
