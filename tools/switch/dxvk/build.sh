#!/usr/bin/env bash
# Run in the companion Docker image with a writable work directory.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "${1:?usage: bash build.sh <work directory>}"
cd "$1"
export PATH="$DEVKITPRO/devkitA64/bin:$PATH"
revision=2b1a284f8453baa2bd193709b67e5183074c74ba
if [[ ! -d dxvk/.git ]]; then
    git clone --depth 1 --branch v2.6.1 https://github.com/doitsujin/dxvk.git dxvk
fi
if [[ $(git -C dxvk rev-parse HEAD) != "$revision" ]]; then
    echo "Expected DXVK v2.6.1 at $revision in $PWD/dxvk" >&2
    exit 1
fi
git -C dxvk submodule update --init --depth 1 -- include/native/directx include/spirv include/vulkan
if git -C dxvk apply --unidiff-zero --check --reverse "$here/switch.patch" 2>/dev/null; then
    echo "Switch patch already applied"
else
    git -C dxvk apply --unidiff-zero "$here/switch.patch"
fi
cmp -s "$here/wsi_nx.cpp" dxvk/src/wsi/wsi_nx.cpp || cp "$here/wsi_nx.cpp" dxvk/src/wsi/
# Meson 1.0 ignores setup options in a configured tree without --reconfigure.
setup_args=()
if [[ -f build/meson-private/coredata.dat ]]; then setup_args+=(--reconfigure); fi
meson setup "${setup_args[@]}" --cross-file "$here/horizon.ini" --buildtype release -Db_staticpic=true \
    -Denable_d3d8=false -Denable_d3d9=false -Denable_d3d10=false build dxvk
ninja -C build -j "${JOBS:-4}"
mkdir -p prefix/lib prefix/include
cp -r dxvk/include/native/windows prefix/include/
mkdir -p prefix/include/directx
cp dxvk/include/native/directx/*.h prefix/include/directx/
# Meson makes thin archives. Materialize their objects so the prefix works
# without the build tree and the final link can resolve circular references.
{
    echo 'CREATE prefix/lib/libradical_dxvk.a'
    for file in build/src/*/*.a; do echo "ADDLIB $file"; done
    echo SAVE
    echo END
} | aarch64-none-elf-ar -DM
if [[ ! -f prefix/lib/libvulkan.a ]] || ! echo '24861aa45e0da2055bed041b4d779b2759e3c131952e52501950d059af9f5ba0  prefix/lib/libvulkan.a' | sha256sum --check --status; then
    python3 "$here/fetch_nvk.py" prefix
fi
aarch64-none-elf-g++ -O2 -fPIC -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft \
    -ftls-model=local-exec -ffunction-sections -fdata-sections -D__SWITCH__ \
    -I prefix/include/windows -I prefix/include/directx "$here/smoke.cpp" \
    -specs="$DEVKITPRO/libnx/switch.specs" -L"$DEVKITPRO/libnx/lib" \
    -L"$DEVKITPRO/portlibs/switch/lib" -Lprefix/lib \
    -lradical_dxvk -lvulkan -lexpat -lz -lzstd -lnx -o smoke.elf
nacptool --create "Radical DXVK Test" "Radical" "1.0" smoke.nacp
elf2nro smoke.elf smoke.nro --icon="$DEVKITPRO/libnx/default_icon.jpg" --nacp=smoke.nacp
