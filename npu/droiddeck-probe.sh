#!/bin/sh
# Vela NPU on DroidDeck: checks what the Android NPU package relies on, from inside DroidDeck's Linux terminal.
# Run: sh droiddeck-probe.sh   (no root needed). Writes ~/vela-droiddeck-probe.txt to send back.
OUT="$HOME/vela-droiddeck-probe.txt"
NPU="$HOME/.local/share/vela/npu"
exec > "$OUT" 2>&1
say() { printf '%s\n' "$*"; }
check() { if eval "$2" >/dev/null 2>&1; then say "OK   $1"; else say "FAIL $1"; fi; }

say "== host"
uname -a
grep -E '^(ID|PRETTY_NAME)=' /etc/os-release
say "DDNATV_ROOT=${DDNATV_ROOT:-<unset>}  LD_PRELOAD=${LD_PRELOAD:-<unset>}"
for p in ro.product.manufacturer ro.product.model ro.soc.manufacturer ro.soc.model ro.board.platform ro.build.version.release ro.build.version.sdk; do
  say "$p=$(/system/bin/getprop "$p" 2>/dev/null)"
done

say "== Android binaries from the guest"
check "/system/bin/linker64 exists" "[ -f /system/bin/linker64 ]"
check "/system/bin/sh runs" "/system/bin/sh -c true"
check "linker64 runs a system binary" "/system/bin/linker64 /system/bin/toybox true"
mkdir -p "$NPU/run"
say "guest  pwd: $NPU"
say "android pwd -P: $(cd "$NPU" && /system/bin/sh -c 'pwd -P' 2>&1)"
cp /system/bin/toybox "$NPU/run/.probe-toybox" 2>/dev/null
REAL=$(cd "$NPU" && /system/bin/sh -c 'pwd -P' 2>/dev/null)
check "linker64 runs a binary from the app data dir (W^X workaround)" \
  "cd '$NPU' && /system/bin/sh -c '/system/bin/linker64 \"\$(pwd -P)/run/.probe-toybox\" true'"
check "direct exec from the app data dir is blocked (expected FAIL on API 29+)" \
  "cd '$NPU' && /system/bin/sh -c '\"\$(pwd -P)/run/.probe-toybox\" true'"
rm -f "$NPU/run/.probe-toybox"

say "== abstract sockets"
check "/proc/net/unix readable from the guest" "head -n 2 /proc/net/unix"
grep -c '@' /proc/net/unix 2>/dev/null | sed 's/^/abstract sockets visible: /'
grep fsr4npud /proc/net/unix 2>/dev/null

say "== DSP device nodes (ls from the guest, open from the Android side)"
for n in /dev/adsprpc-smd /dev/adsprpc-smd-secure /dev/fastrpc-cdsp /dev/fastrpc-cdsp-secure /dev/fastrpc-adsp; do
  [ -e "$n" ] || continue
  ls -lZ "$n" 2>/dev/null || ls -l "$n"
  check "open $n read/write (android)" "/system/bin/sh -c 'exec 3<>$n'"
done
say "id (android): $(/system/bin/sh -c 'id' 2>&1)"

say "== vendor FastRPC / QNN"
for f in /vendor/lib64/libcdsprpc.so /system/lib64/libcdsprpc.so /vendor/lib64/libadsprpc.so /vendor/lib64/libQnnHtp.so \
         /vendor/dsp/cdsp/fastrpc_shell_3 /vendor/dsp/cdsp/fastrpc_shell_unsigned_3 /vendor/lib/rfsa/adsp/fastrpc_shell_unsigned_3; do
  [ -e "$f" ] && say "have $f" || say "none $f"
done
check "/vendor/etc/public.libraries.txt lists libcdsprpc" "grep -q cdsprpc /vendor/etc/public.libraries.txt"
check "/system/etc/public.libraries.txt lists libcdsprpc" "grep -q cdsprpc /system/etc/public.libraries.txt"

say "== Vela"
if [ -f "$NPU/release.env" ]; then cat "$NPU/release.env"; else say "no NPU package installed"; fi
[ -f "$NPU/run/last_exit" ] && say "last_exit: $(cat "$NPU/run/last_exit")"
[ -f "$NPU/run/supervisor.log" ] && { say "-- supervisor.log"; tail -n 40 "$NPU/run/supervisor.log"; }
for log in "$HOME"/homebrew/settings/*/npu-install.log /root/homebrew/settings/*/npu-install.log; do
  [ -f "$log" ] && { say "-- $log"; tail -n 40 "$log"; }
done
printf 'written %s\n' "$OUT" > /dev/tty 2>/dev/null || true
