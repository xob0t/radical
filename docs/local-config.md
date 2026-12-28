# Local configuration

Machine-specific hardware and cache settings stay out of git in one shared JSON file:
- `RADICAL_LOCAL_CONFIG` if set, else `%LOCALAPPDATA%\radical\local.json` (Windows) or `${XDG_CONFIG_HOME:-~/.config}/radical/local.json`.
- Inspect via `python -I tools/local_config.py path` and `python -I tools/local_config.py get <key>`. Missing files act as empty (tools refuse and name the missing key).
- Machine-local agent notes go in gitignored `AGENTS.local.md` at the main checkout root (`parent` of `git rev-parse --path-format=absolute --git-common-dir`).

## Schema

Paths may use `%VAR%`, `$VAR`, `${VAR}`, and leading `~`.

```json
{
  "consoles": {
    "192.0.2.10": {"lock": "%LOCALAPPDATA%/vita-port-kit/vita-device.lock"},
    "192.0.2.11": {"lock": "~/vita-locks/console-b.lock", "only_while_held": "192.0.2.10"}
  },
  "vita3k_locks": "~/vita-locks",
  "obj_cache": "%LOCALAPPDATA%/radical/cache",
  "obj_cache_gb": 20,
  "psp2cgc": "<optional path to local psp2cgc>",
  "build": {
    "ccache": "<folder or off>",
    "ccache_gb": 10,
    "ccache_base_dir": "<folder>",
    "fetch_cache": "<folder or off>",
    "times": "<build-times.tsv path or off>"
  },
  "gate": { "...": "see docs/gate.md" },
  "vita_host": {
    "ssh": "vita-builder",
    "root": "/srv/vita",
    "vita3k_image": "vita3k-headless"
  }
}
```

## Keys

- **`consoles`**: Allowed PS Vita addresses (Wi-Fi IP/hostname or `usb:auto` / `usb:<serial-port>` for vitacompanion USB CDC serial) for `tools/vita-console/{device,run}.py`. Each requires a unique `lock` file; `device.wrapper_env(host)` sets `VITA_DEVICE_LOCK` for `lock.py`, and unlisted addresses or mismatched lock receipts are refused before connecting. Optional `only_while_held` marks a fallback console usable only while the named console's lock is held.
- **`vita3k_locks`**: Directory for `vita3k-<n>.lock` files (`RADICAL_VITA3K_LOCKS` overrides).
- **`obj_cache` / `obj_cache_gb`**: Shared `dn2cpp` object cache (`radical-dn2cpp-obj/` inside the folder, default 20 GiB; `RADICAL_OBJ_CACHE` / `RADICAL_OBJ_CACHE_GB` override, `off` disables; [aot-runtime.md](aot-runtime.md)).
- **`psp2cgc`**: Optional native `psp2cgc` shader compiler for `tools/recovered/precompile_shaders.py` (`RADICAL_PSP2CGC` / `--psp2cgc` override, else searches `PATH` before falling back to Vita3K).
- **`build`**: Engine `ccache`, `fetch_cache`, and `build-times.tsv` settings ([build.md](build.md)).
- **`gate`**: Gate caches, worktrees, slots, and private port overrides ([gate.md](gate.md#local-config)).
- **`vita_host`**: Linux Docker host (`vitasdk/vitasdk`) reached over SSH (`tools/vita_host.sh` in shell, `tools/local_config.py` in Python):
  - `ssh`: SSH destination (`RADICAL_VITA_HOST`, `--host`, `--vita-host`, `RADICAL_BUILD_HOST`, `RADICAL_STAGE_HOST` override).
  - `root`: Absolute POSIX working folder outside any repo (`RADICAL_VITA_ROOT` overrides), holding `data/Vita3K/ux0/radical-data/`, `config/config.yml`, `fw/`, `apps/`, `inst/<n>/`, `out/`, and `radical/{engine,game/<title>-dn2cpp,dn2cpp-v2-<digest>,locks/}`.
  - `vita3k_image`: Headless Vita3K Docker image (`EMU_IMG` overrides; app folder must be writable).
