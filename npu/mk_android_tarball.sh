#!/bin/sh
# Builds the Vela NPU Android (Bionic) bundle, package 46: vela-npu-android-46.tar.gz.
# gzip, not zstd: the plugin unpacks it with Python's tarfile because the guest may have no zstd.
# For Linux guests that run on an Android kernel without root or systemd (DroidDeck): the plugin extracts it into
# ~/.local/share/vela/npu/ and starts bin/fsr4npud through Android's /system/bin/linker64 (py_modules/npu_android.py).
# The DSP side (adsp/ skels) and the graph packs are the same files as in vela-npu-user-46.tar.zst; bin/ and lib/ are
# Android builds: fsr4npud, vela-npu-compile and fsr4npu-check from the NDK, and the QAIRT lib/aarch64-android runtime.
# Uses the device's own vendor libcdsprpc.so and DSP shell (/vendor/lib64, /vendor/dsp): neither is bundled.
#   NPUD_ANDROID_BIN  CMake build folder of npu/src for arm64-v8a (FSR4NPUD_AS_LIBRARY=OFF; see npu/src/README.md)
#   QAIRT             the unpacked qairt/<version> folder
#   WPACKS            folder with fsr4.wpack, sr.wpack, fg.wpack, anf.wpack (the packs of the user bundle)
#   ANDROID_NDK_HOME  the NDK the binaries were built with (for libc++_shared.so when the QAIRT libraries need it)
#   OUT               output folder
# Reproducible: fixed SOURCE_DATE_EPOCH, owner=0/group=0, sorted tar, gzip -n.
set -e
umask 022
export LC_ALL=C
VER=46
EPOCH=1761955200   # 2025-11-01 00:00 UTC
export SOURCE_DATE_EPOCH=$EPOCH

NB=${NPUD_ANDROID_BIN:?}; Q=${QAIRT:?}; WPACKS=${WPACKS:?}; OUT=${OUT:?}
QAIRT_VER=$(basename "$Q")
QA="$Q/lib/aarch64-android"
[ -d "$QA" ] || { echo "no $QA: QAIRT is not an unpacked qairt/<version> folder"; exit 1; }
READELF=${READELF:-$(command -v llvm-readelf || command -v readelf)}
[ -n "$READELF" ] || { echo "missing tool: llvm-readelf or readelf"; exit 1; }
STRIP=${STRIP:-$(command -v llvm-strip || true)}

T=$(mktemp -d /tmp/velaandroid.XXXXXX); chmod 0755 "$T"
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/lib" "$T/adsp" "$T/graphs" "$T/packs" "$T/licenses"

# Binaries: Android ELF (interpreter /system/bin/linker64), 16 KiB LOAD alignment
for b in fsr4npud vela-npu-compile fsr4npu-check; do
  install -m 0755 "$NB/$b" "$T/bin/$b"
  [ -n "$STRIP" ] && "$STRIP" "$T/bin/$b"
  "$READELF" -l "$T/bin/$b" | grep -q "/system/bin/linker64" || { echo "NOT AN ANDROID EXECUTABLE: $b"; exit 1; }
  "$READELF" -lW "$T/bin/$b" | awk '$1 == "LOAD" { if ($NF != "0x4000") bad = 1 } END { exit bad }' || { echo "LOAD ALIGNMENT IS NOT 16 KiB: $b"; exit 1; }
done

# QAIRT Android host libraries, unmodified
for l in libQnnHtp.so libQnnHtpPrepare.so libQnnSystem.so libQnnHtpV73Stub.so libQnnHtpV75Stub.so libQnnHtpV79Stub.so libQnnHtpV81Stub.so; do
  install -m 0755 "$QA/$l" "$T/lib/$l"
done
if "$READELF" -d "$T"/lib/*.so | grep -q "libc++_shared.so"; then
  if [ -f "$QA/libc++_shared.so" ]; then
    install -m 0755 "$QA/libc++_shared.so" "$T/lib/libc++_shared.so"
  else
    CXXS=$(find "${ANDROID_NDK_HOME:?libc++_shared.so is needed: set ANDROID_NDK_HOME}" -path "*/aarch64-linux-android/libc++_shared.so" | head -n 1)
    [ -n "$CXXS" ] || { echo "libc++_shared.so not found in $ANDROID_NDK_HOME"; exit 1; }
    install -m 0755 "$CXXS" "$T/lib/libc++_shared.so"
  fi
fi

# HTP skels: the same Hexagon files as the Linux bundle
for v in 73 75 79 81; do
  for s in libQnnHtpV${v}Skel.so libQairtHtpV${v}Skel.so libQnnHtpV${v}.so; do
    install -m 0644 "$Q/lib/hexagon-v$v/unsigned/$s" "$T/adsp/$s"
  done
done

# Universal VWP2 packs (compiled on the device by bin/vela-npu-compile into packs-cache/)
GRAPH_LIST="nf4_k1h nf4_k1h_360 nf4_k1h_450 nf4up_k1h nf4up_k1h_450 nf4up_k1h_360 nf4_exact nf4_k1h_452 nf4up_k1h_452 nf4_k1h_405 nf4up_k1h_405 nf4_k1h_400 nf4up_k1h_400 nf4_k1h_324 nf4up_k1h_324 nf4_k1h_270 nf4up_k1h_270 nf4_k1h_720_1440p"
SR_LIST="cunny_m2x_540_d2s2 cunny_m2x_360_d2s2 cunny_m15x_720_d2s3 cunny_m2x_720_d2s2 cunny_m2x_800_d2s2 cunny_m2x_900_d2s2 cunny_4x32_540_d2s2 cunny_8x32_540_d2s2 cunny8x32_m2x_900_d2s2 cunny4x32_m2x_600_d2s2 cunny8x32_m2x_600_d2s2 cunny4x32_m15x_800_d2s3 cunny8x32_m15x_800_d2s3 cunny4x32_m2x_720_d2s2 cunny8x32_m2x_720_d2s2 cunny4x32_m15x_720_d2s3 cunny8x32_m15x_720_d2s3 cunny_m15x_960_1712_d2s3 cunny8x32_m15x_960_1712_d2s3 cunny_m133x_1080_d2s2 cunny8x32_m133x_1080_d2s2 qsr_m2x_540_d2s2 qsr_m2x_360_d2s2 qsr_m2x_540_qat qsr_m2x_360_qat qsr_m15x_720 qsr_m15x_720_v2 sesr_m11_540_d2s2_fast"
FG_LIST="mlfi_s3_320 mlfi_fused_320_w8a8 mlfi_fg2_192_s160_3lvl_u8 rife425_lite_288x160_pyr_gs16_b34 rife415_lite_288x160_pyr_gs16_b23 rife415_lite_256x160_pyr_gs16_b23 rife415_lite_224x128_pyr_gs16_b23 rife415_lite_448x256_pyr_gs16_b23 rife415_lite_576x320_pyr_gs16_b23"
FG_ALIASES="rife425_lite_288x160_pyr_gs16 rife425_lite_256x160_pyr_gs16 rife415_lite_288x160_pyr_gs16 rife415_lite_256x160_pyr_gs16"
ANF_LIST="anf360s32 anf480s32 anf540s32 anf648s32 anf720s32"
for wp in fsr4.wpack sr.wpack fg.wpack anf.wpack; do
  install -m 0644 "$WPACKS/$wp" "$T/packs/$wp"
done
printf '%s\n' $GRAPH_LIST $ANF_LIST $SR_LIST $FG_LIST $FG_ALIASES > "$T/graphs.list"
chmod 0644 "$T/graphs.list"

# Licences
for f in LICENSE.pdf QNN_NOTICE.txt; do
  [ -f "$Q/$f" ] || { echo "missing $Q/$f"; exit 1; }
done
install -m 0644 "$Q/LICENSE.pdf" "$T/licenses/Qualcomm-AI-Stack-LICENSE.pdf"
install -m 0644 "$Q/QNN_NOTICE.txt" "$T/licenses/QNN_NOTICE.txt"
[ -f "$T/lib/libc++_shared.so" ] && printf '%s\n' "libc++_shared.so: LLVM libc++ from the Android NDK, Apache-2.0 WITH LLVM-exception." > "$T/licenses/libc++.txt"

cat > "$T/licenses/README.txt" <<R
Vela NPU Android bundle, package $VER (Vela v0.33.0).
Installed into ~/.local/share/vela/npu/ of a Linux guest on an Android kernel (DroidDeck). The Vela plugin runs bin/fsr4npud
through /system/bin/linker64 as the app's own Android user, with no root, no systemd and no Android app changes.
Uses the device's vendor libcdsprpc.so and DSP shell (/vendor/lib64, /vendor/dsp/cdsp).
Qualcomm AI Engine Direct SDK runtime $QAIRT_VER (Android libraries + HTP skels for V73/V75/V79/V81), redistributed unmodified.
Licence: Qualcomm AI Stack License (Qualcomm-AI-Stack-LICENSE.pdf) and QNN_NOTICE.txt, unchanged. Distributed only as part of Vela.
fsr4npud, vela-npu-compile and fsr4npu-check: GPL-3.0-or-later with an additional permission (GPL-3.0 section 7) to link with and
load the Qualcomm AI Engine Direct runtime.
R

cat > "$T/release.env" <<R
X_VELA_NPU_PACKAGE=$VER
X_VELA_NPU_MODE=android
X_VELA_NPU_WPACK=1
X_VELA_NPU_QAIRT=$QAIRT_VER
X_VELA_NPU_GRAPHS=$GRAPH_LIST $ANF_LIST $SR_LIST $FG_LIST $FG_ALIASES
R
chmod 0644 "$T/release.env" "$T/licenses/"*

# Security gate
cd "$T"
fail=0
for q in libcdsprpc.so libcdsprpc.so.1 fastrpc_shell_unsigned_3 libc++.so.1 libc++abi.so.1; do
  [ -z "$(find . -name "$q")" ] || { echo "FORBIDDEN DEVICE FILE IN BUNDLE: $q"; fail=1; }
done
for f in $(find . -type f | sed 's|^\./||' | sort); do
  h=$(grep -a -o -E "(/var/home|/home/|/run/user)[[:graph:]]{0,40}" "$f" | sort -u || true)
  [ -z "$h" ] || { echo "USER PATH STRING IN $f: $(echo "$h" | head -3 | tr '\n' ' ')"; fail=1; }
done
if [ -n "$(find . ! -type l -perm /7022)" ]; then
  echo "BAD MODE:"; find . ! -type l -perm /7022 -exec ls -ld {} +; fail=1
fi
[ $fail = 0 ] || { echo "SECURITY GATE FAIL"; exit 1; }
echo "security gate ok: Android executables, unmodified QAIRT, no device files, no user paths, clean permissions"

find . -type f ! -name MANIFEST.md5 | sed 's|^\./||' | sort | xargs md5sum > "$T.manifest" && mv "$T.manifest" "$T/MANIFEST.md5"
chmod 0644 "$T/MANIFEST.md5"
find "$T" -exec touch -h -d "@$EPOCH" {} +

mkdir -p "$OUT"
TAR="$OUT/vela-npu-android-$VER.tar.gz"
tar --sort=name --mtime="@$EPOCH" --owner=0 --group=0 --numeric-owner --format=gnu -cf - -C "$T" . \
  | gzip -9 -n > "$TAR"
cd "$OUT"
sha256sum "vela-npu-android-$VER.tar.gz" > "vela-npu-android-$VER.tar.gz.sha256"
tar -tvzf "vela-npu-android-$VER.tar.gz" > "vela-npu-android-$VER.contents.txt"
cat "vela-npu-android-$VER.tar.gz.sha256"
ls -la "$TAR"
