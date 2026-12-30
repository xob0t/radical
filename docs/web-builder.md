# Browser VPK builders

Start a port with the [GitHub template](https://github.com/xob0t/radical-port-template). The `web_site` API (version 1) stages the UI, browser modules and Python inventory. The `web_builder` API (version 6) still serves existing base exporters. Port scripts can adopt site staging without changing their game pack format or offline packaging.

## Vita app version

When generating `param.sfo`, use `version = export_base.port_version(port_root)` or an explicit release tag. Pass `app_ver=export_base.app_version(version)` to `make_param_sfo` and use the same version string for `version.txt`. This follows the [native version rules](vita-game.md#app-version). A builder that copies a prepared `param.sfo` preserves its existing metadata.

In CI, fetch the port checkout with `fetch-depth: 0` so a build between releases can find its tag. Rebuild the site when publishing a release, even when the tagged commit was already deployed.

## Try the install checker

Run from Radical with a [game pack](game-pack.md) in the port's `recovered/` folder.

```sh
python -I tools/web-builder/stage_port.py --port <port> --out <port>/work/web-site
```

Choose a new output directory. Serve that directory over localhost or HTTPS. The checker accepts a folder whose pinned files match one complete Mono or IL2CPP build. It publishes relative identity paths, hashes and build labels. It omits the local install path, repair sources, scripts, compiler and game files. File contents stay on the player's device.

Set `title` and `instructions` in the port's optional `web/config.json`. The common layout uses `builder.css`, followed by the port's optional `web/style.css`. For existing hero layouts, set `--hero-image`, `--hero-x`, `--hero-mobile-x`, `--hero-shade`, `--heading-width`, `--logo-filter` or `--logo-ratio` on `:root`.

## Enable the direct-Mono starter

Add `--base <prepared-public-base>` to the staging command and set `packageName` in the port config. Install UnityPy and tpk-ar in the Python environment used for staging. The starter requires a port-specific translator and public base. It cannot produce a working port from a game folder alone.

1. Pin the managed DLLs in each build's `files` map. The browser sends only these DLLs from `managed_dir` to the translator.
2. Implement `web/builder.py`. Pyodide calls `setup()`, mounts the selected files read-only at `/game`, then calls `prepare('/game', '/out', build_name)`. Return a Python dictionary mapping VPK entry names to absolute source paths under `/game` or `/out`. Original files stream from the selected folder. Converted files use worker memory. The module `radical_dxt` provides `encode`.
3. Build the port's .NET browser WASM translator with the port's offline passes. The default `dn2cpp.dll` export is `PortAotExports.Run(managedDir, bclDir, compatDir, workDir, outDir, persistentCallsPath, engineClassesPath, trimReflection)`. The first seven arguments are strings, the last is a boolean. Return zero on success and emit `generated.h` and C++ translation units in `outDir`. Optional hint paths are empty in the starter.
4. Prepare the public inputs below. Review the staged output before publishing. Test installation and launch with a real local copy before advertising a working VPK.

The port produces `base-manifest.json`. Use format 3, `aot_mode` set to `browser`, `aot_toolchain.llvm_uncompressed` with the size and SHA-256 of uncompressed LLVM, and a `files` list of objects with `path`, `size` and `sha256`. Hash the exact stored bytes. The port pins trusted toolchain releases and builds its own translator. The staging command checks those file digests and copies only listed public inputs.

| Required input | Contents |
| --- | --- |
| `aot/sources.tar.gz` | Port-owned replacement sources under `compat/` |
| `aot/bcl-win-11.tar.gz` | Managed reference assemblies |
| `aot/headers.tar.gz`, `aot/sdk.tar.gz` | Open-source headers and matching Radical 2D or 3D engine SDK |
| `aot/llvm.wasm.gz`, `aot/vita-elf-create.wasm` | Browser compiler and Vita ELF tool |
| `aot/port/_framework/` | Port-published `dotnet.js` and its JS and WASM dependencies |
| `vpk/radical-game.txt`, `vpk/sce_sys/param.sfo` | Port launch settings and Vita metadata |

Additional public files in `vpk/sce_sys/` and `vpk/cg/` are packaged without the `vpk/` prefix. Keep game-derived binaries, assets, recovered code, secret material and proprietary SDK content out of the base. The browser builds `eboot.bin` locally. The streaming ZIP writer uses classic ZIP limits.

## Custom builders

Use `web_site.stage_assets` inside the port's temporary site directory. Supply an explicit list of files under `web/`, an optional `aot_module` from the port's `tools/web-aot/`, and `port_py` and `radical_py` maps from destination name to repository-relative source path. The helper creates `web/py/files.json` and `packages.zip`, copies browser compiler modules and writes the layout. The port owns output checks, final directory replacement, game-specific routes, base policy and validation. Staged JS imports resolve within `web/`.

- `dxt=True` includes the block encoder. `py_runtime=True` includes verified Python setup, worker messaging, cancellation and bounded WORKERFS read buffering.
- `mono=True` adds the shared .NET loader and direct-Mono worker. `bindMonoWorker` accepts the framework path, source prefix, loader and optional .NET boot inventory validator. Ports can replace stages for Rewind, older Unity versions or custom data processing.
- `browser_compile.js` shares archive limits by artifact type, LLVM verification, Clang pool setup and compiler flags. After releasing .NET, desktops reporting at least 8 GiB and eight logical CPUs use one worker per two CPUs up to eight. On smaller machines or when memory is unknown the cap is four, further limited by reported memory and CPUs.

### IL2CPP games

Import [BrowserIl2Cpp.targets](../tools/web-builder/aot/il2cpp/BrowserIl2Cpp.targets) into the port's .NET WebAssembly project. Set `RadicalRoot`, `Dn2CppRoot` and `RewindRoot` to pinned checkouts. Include the port's own repair rules and passes. With Rewind versions that expose linked imports and shared recovery caches, define `REWIND_LINKED_IMPORTS`.

Stage `export_base.il2cpp_steps(pack)` as JSON with the replacement sources, gate list if present, Rewind signature file and verified compiler inputs. This uses the native pack's rule selection, passes, forbidden references and replacement bindings. Keep the selected game files and every generated assembly local.

The port adapter calls `BrowserIl2Cpp.Recover` with the verified binary, metadata, Unity version and assembly selection. An empty selection recovers all non-BCL assemblies. A `replacedByPort` predicate may omit a body when a repair pass supplies its entire implementation. Use a Rewind pin with `REWIND_LINKED_IMPORTS` when the skipped method must also be excluded from callee and accessor analysis. Older pins skip only direct recovery. Check the replacement in the port tests. Rewind emits metadata shells for unselected assemblies. When splitting recovery across workers, keep each worker's recovered bodies and avoid overwriting them with another worker's shells. Stage engine modules and any port-specific inputs, then call `BrowserIl2Cpp.Build` with the deserialized steps and scene hints. Release the worker before compiling the generated C++.

For SDKs with compact first-launch shader support, `cg_jobs.encode_launch_jobs` writes the v2 source table and cache aliases. Ports using older SDKs can keep `encode_cg_jobs` for v1.

### Using a custom translator

Set `aot_module` to stage the port adapter alongside `dotnet_aot.mjs`. Call `loadDotnetAot(frameworkBaseUrl, invoke, options)` with the verified framework inventory and resource reader. The loader prepares the BCL and optional scene hints. In `invoke(context, inputs)`, write port inputs with `context.writeTree` and call the managed export. Return `{ rc }` or `{ rc, outputs: { key: path } }` for additional files needed by the data worker. The loader reads those files alongside `generated.h` and the C++ sources before removing the temporary directory.

With `py_runtime=True`, `browser_build.js` provides three operations for custom UIs.

1. Run the translator with `inWorker(script, events, run)`. The callback receives a worker client. The worker terminates on success and on failure.
2. Keep extra outputs on the page. Pass the generated sources and compressed toolchain to `compileSources(script, events, sources)`. Its fresh worker handles `buildEboot` with `compileTranslated`. This releases the managed heap before unpacking LLVM or starting Clang.
3. Call `writePackage(fileHandle, entries, progress)` with pairs of destination name and bytes, Blob or async reader. The writer checks names before opening the destination, streams local files, and aborts an incomplete write. Optional `onEntry`, `onChunk` and `onFinish` callbacks report progress.

Use `writeGamePackage` for builders that already keep their verified base in memory. Supply the manifest's `vpkEntries`, a `readBase` callback, the port's `parseCg` shader manifest parser, converted `outputs` and `gameFiles`. Each file is a destination name paired with bytes or a Blob. A slice or a patched Blob can stream alongside original files. Pass `ebootBytes` separately for an executable-first archive, or include it in `outputs` to preserve base-first ordering.

## Check a staged port locally

For ports using the shared folder picker and Save flow, install Playwright and run the headless integration check from Radical. Use a fully staged, trusted site under the port's ignored `work/` folder.

```sh
python -m pip install playwright
python -I tools/web-builder/check_web.py --site <port>/work/web-site --game "<game folder>" --channel msedge
```

The check serves only the site over loopback, selects the local game folder and replaces the native save dialog with a temporary browser file handle. It verifies the saved ZIP, Vita executable header, title ID and LiveArea files, prints the package hash and removes the temporary output. It requires the same network access as the web builder. Use `--channel chrome` for Chrome, or install Playwright Chromium and omit the channel. For large games, set `--timeout` to the build time limit in seconds. No console is needed.

## Pages and tests

Pin the engine checkout and `xob0t/radical/.github/workflows/deploy-web-builder.yml` to the same commit. The caller controls release events and runs the port-specific tests and staging steps. Upload the site with `actions/upload-pages-artifact`, then call the workflow from a dependent job with `pages: write` and `id-token: write`. Keep deployment off pull requests.

Run `python -I -B -m unittest discover -s tools/web-builder/tests -v` with Node.js installed. The starter tests use synthetic files, a simulated worker boundary and a real streaming ZIP writer. Each port also tests its staged modules and builder-specific behavior.
