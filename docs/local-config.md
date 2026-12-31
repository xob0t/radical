# Local configuration

Radical and its ports share one optional JSON file across all worktrees. A PC build or a [game pack](game-pack.md) check can start without it. Add only the settings for the tools you use.

| Task | Settings on the computer running the tools |
|---|---|
| [Build a Vita VPK](vita-game.md) with the command-line pipeline | `vita_host.ssh` and `vita_host.root` |
| Run a VPK in headless Vita3K or use it for shader compilation | The build host settings, `vita_host.vita3k_image` and `vita3k_locks` |
| [Deploy an existing VPK to a console](vita-console.md) | One `consoles` entry per device, plus the [console agent VPK](vita-console.md#commands) for free-space and file checks |

Run `python -I tools/local_config.py path` to find the file. Create the parent directory and file if needed. `RADICAL_LOCAL_CONFIG` overrides the default location, which is `%LOCALAPPDATA%\radical\local.json` on Windows and `${XDG_CONFIG_HOME:-~/.config}/radical/local.json` elsewhere. `python -I tools/local_config.py get <key>` shows a setting. An absent file behaves like an empty object.

Keep addresses, SSH aliases and paths out of git. You can leave machine-specific instructions in the optional gitignored `AGENTS.local.md` at the main checkout root (the parent of `git rev-parse --path-format=absolute --git-common-dir`).

## Set up a Vita build host

The command-line VPK builder uses the local `ssh` and `scp` programs. Choose a Linux system you control with Docker, Python 3, `flock`, `tar` and GNU core utilities. It can be the same machine if it accepts SSH connections. The build account needs noninteractive SSH access, permission to run the `vitasdk/vitasdk` Docker image and a writable directory outside any checkout. Use a dedicated absolute path without spaces. The build synchronizes source and generated package files there and coordinates concurrent builds with remote file locks.

For a build-only setup, replace the example SSH destination and directory in this minimal file. Keep keys and connection options in your SSH configuration.

```json
{
  "vita_host": {"ssh": "vita-builder", "root": "/srv/vita"}
}
```

Check both resolved values locally with `python -I tools/local_config.py get vita_host.ssh` and `python -I tools/local_config.py get vita_host.root`. They include any environment overrides. The build host needs no Vita3K installation for the ordinary `vpk` stage. The emulator runner additionally needs a configured headless image, firmware and data tree as described below.

## Set up shared devices

The console and Vita3K runners use Windows process IDs and start times to track live lock holders. Run them from Windows, using Git Bash for shell scripts. All sessions controlling a given console must share the same lock file on the same PC. If another project already manages that device, use its existing lock path. Use a different file for each console. Multiple PCs with separate lock files cannot coordinate access to a physical console.

For a single console, substitute its vitacompanion address for this example address. The [console commands](vita-console.md#commands) select the correct file with `--host`. Only Radical's own scripts and the Python standard library are required for locking.

```json
{
  "consoles": {
    "192.0.2.10": {"lock": "~/vita-locks/console-a.lock"}
  }
}
```

## Schema

The example shows the available sections together. Omit unused keys. Local lock paths may use `%VAR%`, `$VAR`, `${VAR}` and leading `~`. Use paths that expand to absolute locations so every worktree sees the same files.

```json
{
  "consoles": {
    "192.0.2.10": {"lock": "~/vita-locks/console-a.lock"},
    "192.0.2.11": {"lock": "~/vita-locks/console-b.lock", "only_while_held": "192.0.2.10"}
  },
  "vita3k_locks": "~/vita-locks",
  "obj_cache": "%LOCALAPPDATA%/radical/cache",
  "obj_cache_gb": 20,
  "psp2cgc": "<optional path to local psp2cgc>",
  "vita_shaderc": "<optional path to local vita-shaderc>",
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
- **`vita3k_locks`**: Local directory for `vita3k-<n>.lock` files (`RADICAL_VITA3K_LOCKS` overrides).
- **`obj_cache` / `obj_cache_gb`**: Shared `dn2cpp` object cache (`radical-dn2cpp-obj/` inside the folder, default 20 GiB; `RADICAL_OBJ_CACHE` / `RADICAL_OBJ_CACHE_GB` override, `off` disables; [aot-runtime.md](aot-runtime.md)).
- **`psp2cgc`**: Optional native `psp2cgc` shader compiler for `tools/recovered/precompile_shaders.py` (`RADICAL_PSP2CGC` / `--psp2cgc` override, else searches `PATH` before falling back to Vita3K).
- **`vita_shaderc`**: Optional open-source `vita-shaderc` GLSL-to-GXP compiler for `tools/recovered/precompile_shaders.py --backend vita-shaderc` (`RADICAL_VITA_SHADERC` / `--vita-shaderc` override, else searches `PATH`).
- **`build`**: Engine `ccache`, `fetch_cache`, and `build-times.tsv` settings ([build.md](build.md)).
- **`gate`**: Gate caches, worktrees, slots, and private port overrides ([gate.md](gate.md#local-config)).
- **`vita_host`**: Linux Docker host (`vitasdk/vitasdk`) reached over SSH (`tools/vita_host.sh` in shell, `tools/local_config.py` in Python):
  - `ssh`: SSH destination. `RADICAL_VITA_HOST` overrides it. The build scripts also accept tool-specific overrides such as `build.py --vita-host`, `vita.py --host`, `RADICAL_BUILD_HOST` or `RADICAL_STAGE_HOST`. In `tools/vita-console/`, `--host` identifies the physical console.
  - `root`: Absolute POSIX working folder outside any repo (`RADICAL_VITA_ROOT` overrides), holding `data/Vita3K/ux0/radical-data/`, `config/config.yml`, `fw/`, `apps/`, `inst/<n>/`, `out/`, and `radical/{engine,game/<title>-dn2cpp,dn2cpp-v2-<digest>,locks/}`.
  - `vita3k_image`: Headless Vita3K Docker image (`EMU_IMG` overrides; app folder must be writable).
