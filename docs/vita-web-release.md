# Vita web releases

## Trusted build host

Keep the compiler, game installation, local config, generated code and shader jobs
on a trusted machine. Use a dedicated Windows runner registered **only to a private
release mirror**. Restrict its `vita-release` environment to protected version tags,
allow only maintainers to create those tags and run trusted workflows, and exclude
forks and pull requests. A runner label alone is not an access boundary.

Provision the port's usual command-line build environment, including Git Bash,
Python, the game and port-specific conversion tools, the Vita build host, a built
Radical PC checkout and its generated schemas. Set `RADICAL_ROOT` to that checkout.
For precompiled releases, set `RADICAL_PSP2CGC` to an absolute path outside the Actions workspace. Use the
matching pinned dn2cpp checkout. Keep private inputs outside the checkout that
Actions cleans. Never commit or download the compiler in a workflow.

## Tag workflow

Install this as `.github/workflows/vita-release.yml` in the private mirror.
The tag runs the port's `scripts/vita/build_web_base.py` with its default shader mode.
For a port that defaults to first-launch compilation and offers `--precompile-shaders`,
append that flag to the build step below to ship a precompiled cache. Confirm that the
wrapper passes `--arch armv7 --precompile-shaders --precompile-backend psp2cgc` for that mode.
Keep the public Pages workflow on hosted runners with only the published base.

```yaml
name: Build Vita web base
on:
  push:
    tags: ['v[0-9]+.[0-9]+.[0-9]+']
permissions:
  contents: read
jobs:
  base:
    if: github.event.repository.private && github.ref_protected
    environment: vita-release
    runs-on: [self-hosted, Windows, vita-release]
    timeout-minutes: 120
    steps:
      - uses: actions/checkout@v4
        with:
          persist-credentials: false
      - name: Build and verify the release base
        env:
          RADICAL_WINDOW: hidden
          RADICAL_AUDIO: 'null'
        run: python -I scripts/vita/build_web_base.py
      - uses: actions/upload-artifact@v4
        with:
          name: vita-web-base
          if-no-files-found: error
          retention-days: 3
          path: |
            work/web-base/*-web-base.tar.gz
            work/web-base/*-web-base.tar.gz.sha256
```

For a precompiled cache, the compiler checks each GXP and the packager compares
the final index with every exported key. A cached Vita3K entry is rebuilt for an explicit psp2cgc run.
Zero missing keys covers the exported variants. Check runtime misses separately
on representative routes before publishing. Only promote the port's reviewed
web bundle and checksum following its release instructions. Keep the VPK,
compiler, unencrypted game data and job files off public runners and Releases.

## Compiler setup

On Windows, SDK 3.5.0 build 13284 compiled vertex and fragment probes and
a complete port export with just `psp2cgc.exe` in an isolated folder and
only System32 on PATH. The PE imports are Windows components
(`KERNEL32.dll`, `SHLWAPI.dll`, `dbghelp.dll`). Check other compiler versions
locally before provisioning them.

On a private Linux host install Wine with support for the compiler's PE
architecture. Initialize a dedicated writable `WINEPREFIX` with `wineboot -u`
before the build. Set `RADICAL_PSP2CGC` to the Unix path of `psp2cgc.exe`.
The shader tool uses `wine` for both the version probe and compilation,
starts `wineserver -p60` once per batch and lets it expire after 60 idle seconds.
A native wrapper named `psp2cgc` still runs directly. Test the tool independently
with a built Linux host and the port's Cg manifest.

```sh
python -I tools/recovered/precompile_shaders.py --backend psp2cgc --jobs 4 \
  --game "$GAME" --schemas work/typetrees --cg-programs "$CG_MANIFEST" \
  --radical-exe build/radical --out work/release-shaders
```
