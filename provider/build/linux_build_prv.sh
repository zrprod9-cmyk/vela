#!/bin/sh
# Vela's FSR 4 provider for aarch64 Linux, for the MetalFX layer (mtlfx-layer/, plugin assets/mtlfx/): the same sources as
# the Windows DLL (fsr4vk with overlay/ov, overlay/ov2, overlay/gen, laid out as build/dll_build_prv.sh does), compiled as
# a Linux shared library, and the FSR 4.1.1 bundle it reads at run time (FSR4_VK_ASSET_ROOT) packed as fsr411.tar.xz.
# The Linux build embeds no assets (the DLL's embedding is a Windows resource); the plugin unpacks the pack once.
#
# Toolchain: the image of ../../npu/src/Dockerfile (Ubuntu 24.04, aarch64 GNU cross compiler g++ 13.3) plus git, python3
# and xz-utils; Vulkan-Headers v1.4.367 as for the DLL. From the repository root:
#   docker build -t vela-npu-build npu/src
#   docker run --rm -v "$PWD":/r -e OUT=/r/plugin/assets/mtlfx vela-npu-build sh /r/provider/build/linux_build_prv.sh
#   OUT    output folder (default: provider/out-linux)
#   CROSS  toolchain prefix (default aarch64-linux-gnu-; empty on an aarch64 machine)
#   VKH    a Vulkan-Headers v1.4.367 checkout (default: cloned into a temporary folder)
# Outputs: amd_fidelityfx_upscaler_vk.so, fsr411.tar.xz (reproducible: sorted names, fixed owner and times)
set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)    # provider/
O=${OUT:-$HERE/out-linux}
P=${CROSS-aarch64-linux-gnu-}
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$O"
if [ -z "$VKH" ]; then
  git clone -q --depth 1 -b v1.4.367 https://github.com/KhronosGroup/Vulkan-Headers.git "$W/vkh"
  VKH=$W/vkh
fi
[ "$(git -C "$VKH" rev-parse HEAD 2>/dev/null)" = 9fbc2a782ee3f8a4db64e7d991e23da75e893f44 ] || \
  echo "warning: Vulkan-Headers is not v1.4.367 (9fbc2a78), the DLL's" >&2

cp -r "$HERE/fsr4vk" "$W/src"
N=$W/src/native
cp "$HERE"/overlay/ov/quality-context.hpp "$HERE"/overlay/ov/vela-baked-pre.hpp "$HERE"/overlay/ov/fsr411-recorder.hpp \
   "$HERE"/overlay/ov/fv_npu.hpp "$HERE"/overlay/ov/fv_spv.hpp "$HERE"/overlay/ov/vela-fast-spv.hpp \
   "$HERE"/overlay/ov/vela-v12-spv.hpp "$N/"
cp "$HERE"/overlay/ov2/fsr412lite-blobs.hpp "$HERE"/overlay/ov2/fsr412lite-context.hpp "$HERE"/overlay/ov2/vela_npu_abi.h \
   "$HERE"/overlay/ov2/vela_npu_ext.h "$HERE"/overlay/ov2/vela_fg_abi.h "$HERE"/overlay/ov2/vela_vk_pipe_cache.h \
   "$HERE"/overlay/gen/fsr412lite-npu-spv.hpp "$HERE"/overlay/gen/fsr4fu-spv.hpp "$HERE"/overlay/gen/fsr4sr4-spv.hpp "$N/"
cp "$HERE/overlay/ov2/provider/ffx_vk_provider.cpp" "$W/src/provider/ffx_vk_provider.cpp"

# libvulkan.so.1 to link against only (the game's loader is used at run time)
grep -ohE '^VKAPI_ATTR [^;]*VKAPI_CALL (vk[A-Za-z0-9]+)\(' "$VKH/include/vulkan/vulkan_core.h" \
  | sed -E 's/.*VKAPI_CALL (vk[A-Za-z0-9]+)\(/\1/' | sort -u | awk '{print "void "$1"(void){}"}' > "$W/vkstub.c"
${P}gcc -shared -fPIC -Wl,-soname,libvulkan.so.1 "$W/vkstub.c" -o "$W/libvulkan.so"

# the system libstdc++ (a static copy inside a library the game dlopens crashed on its first log line)
cd "$W/src"
${P}g++ -std=c++20 -O2 -g1 -shared -fPIC -Wall -Wextra -Wno-missing-field-initializers \
  -I"$VKH/include" -Iamd-fidelityfx-sdk/Kits/FidelityFX/api/include \
  provider/ffx_vk_provider.cpp -L"$W" -lvulkan -ldl -lpthread -Wl,-z,defs \
  -o "$O/amd_fidelityfx_upscaler_vk.so"

# the FSR 4.1.1 bundle (AMD, MIT: plugin/assets/licenses/fsr4vk/AMD-FidelityFX-SDK-MIT.md), 173 MB -> about 8 MB
cd "$HERE/vela_assets"
tar --sort=name --mtime=@1793577600 --owner=0 --group=0 --numeric-owner -cf - fsr411 | xz -6 -T1 > "$O/fsr411.tar.xz"

${P}readelf -d "$O/amd_fidelityfx_upscaler_vk.so" | grep NEEDED
${P}nm -D --defined-only "$O/amd_fidelityfx_upscaler_vk.so" | grep -E " T ffx"
ls -la "$O/amd_fidelityfx_upscaler_vk.so" "$O/fsr411.tar.xz"
md5sum "$O/fsr411.tar.xz"
