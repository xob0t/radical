# Vita web releases

## Trusted build host

Keep the game installation, local config, generated code and shader jobs
on a trusted machine. Use a dedicated Windows runner registered **only to a private
release mirror**. Restrict its `vita-release` environment to protected version tags,
allow only maintainers to create those tags and run trusted workflows, and exclude
forks and pull requests. A runner label alone is not an access boundary.

Provision the port's usual command-line build environment, including Git Bash,
Python, the game and port-specific conversion tools, the Vita build host, a built
Radical PC checkout and its generated schemas. Set `RADICAL_ROOT` to that checkout.
Use the matching pinned dn2cpp checkout. Keep private inputs outside the checkout
that Actions cleans. Release builds do not need a Cg compiler on the build host.

## Tag workflow

Install this as `.github/workflows/vita-release.yml` in the private mirror.
Use the port's release wrapper or its documented staging commands. Ports that
prepare shaders up front pass `--arch armv7 --first-launch-shaders`, encrypt
`cg-jobs.bin` in the web base and copy it into the player's VPK in the browser.
Ports that compile on demand can omit the job list. Both compile on the Vita.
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

Reject `shader-cache.bin` and loose `shader-cache/` files when packing a new release.
Keep previously published bundles readable. Check first launch, interrupted preparation,
cache reuse and unexpected gameplay misses before publishing. Tell players to install
`libshacccg.suprx` in `ur0:data/` or `ur0:data/external/`. Only publish the reviewed
web bundle and checksum. Keep the VPK, unencrypted game data and raw job files private.

## Local development

To skip preparation during iteration, pass `--precompile-shaders` to the port's
ARMv7 build. The default backend uses a local `psp2cgc` when available and otherwise
uses Vita3K. Set `RADICAL_PSP2CGC` to the local executable or select a backend with
`--precompile-backend`. Stage a test site without `--bundle`. See
[Vita shaders](vita-shaders.md) for cache selection and validation.
