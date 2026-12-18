#!/bin/sh
# Builds the Vela MetalFX Vulkan layer libVkLayer_VELA_mtlfx.so for aarch64 Linux (glibc).
# Toolchain: the image of ../npu/src/Dockerfile (Ubuntu 24.04, aarch64 GNU cross compiler g++ 13.3, binutils 2.42, Vulkan
# headers 1.3.275). From the repository root:
#   docker build -t vela-npu-build npu/src
#   docker run --rm -v "$PWD":/r vela-npu-build sh /r/mtlfx-layer/build.sh
# The FFX API headers come from ../provider/fsr4vk/amd-fidelityfx-sdk (AMD, MIT).
#   OUT    output folder (default: bin/ next to this script)
#   CROSS  toolchain prefix (default aarch64-linux-gnu-; set it empty when building on an aarch64 machine)
#   VKH    extra include folder with vulkan/vulkan.h and vulkan/vk_layer.h (when the system has none)
# Outputs: libVkLayer_VELA_mtlfx.so (with debug info), VkLayer_VELA_mtlfx.json.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
FFX=$HERE/../provider/fsr4vk/amd-fidelityfx-sdk/Kits/FidelityFX
O=${OUT:-$HERE/bin}
P=${CROSS-aarch64-linux-gnu-}
CXX=${P}g++
W="-O2 -g -Wall -Wno-unused-result -Wno-missing-field-initializers"
INC="-I$FFX/api/include -I$FFX/upscalers/include"
[ -n "$VKH" ] && INC="$INC -I$VKH"
mkdir -p "$O"
$CXX $W -std=c++17 -fPIC -fvisibility=hidden -shared $INC "$HERE/vela_mtlfx_layer.cpp" -o "$O/libVkLayer_VELA_mtlfx.so" \
  -static-libstdc++ -static-libgcc -Wl,--no-undefined -Wl,--version-script="$HERE/vela_mtlfx.map" -Wl,-z,now -lpthread -ldl
cp "$HERE/VkLayer_VELA_mtlfx.json" "$O/"
${P}readelf -d "$O/libVkLayer_VELA_mtlfx.so" | grep NEEDED
${P}nm -D --defined-only "$O/libVkLayer_VELA_mtlfx.so" | grep -E " T "
${P}objdump -T "$O/libVkLayer_VELA_mtlfx.so" | grep -o "GLIBC_[0-9.]*" | sort -uV | tail -1
md5sum "$O/libVkLayer_VELA_mtlfx.so"
