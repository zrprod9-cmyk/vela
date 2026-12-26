# Vela on DroidDeck

This branch adds DroidDeck support on top of Vela 0.34.0 and NPU package 46. It lives on the fork [randomblue24/vela](https://github.com/randomblue24/vela/tree/droiddeck), branch `droiddeck`.

Vela already installs and runs on ArmadaOS. On DroidDeck the plugin installs, but the existing NPU package cannot: that package is a Linux glibc build started by systemd, and DroidDeck is a Linux guest running on Android with no systemd and no usable root.

On an AYN Odin 3 in DroidDeck game mode, the NPU package now installs and the daemon stays up. After that install, Frame Generation also runs. This fork's release publishes the plugin zip and `vela-npu-android-46.tar.gz`. **Install NPU** downloads that Android package from `randomblue24/vela`. If the release cannot be reached, it uses the same files from the device Download folder when they are present.

## What we are doing

Only the NPU daemon has to be an Android (Bionic) program. Games stay on whatever Proton build DroidDeck is already using. The Vulkan layer in the game talks to the daemon over abstract Unix sockets, the same protocol ArmadaOS uses.

The plugin detects DroidDeck, installs an Android NPU package into `~/.local/share/vela/npu`, and starts and supervises the daemon itself. There is no systemd unit, no sudo, and no change to the DroidDeck app.

DroidDeck's own NPU upscaler is a separate program. It does not start Vela's daemon, and it listens on a different socket.

## Why the Armada package cannot be reused

- The Armada installer expects ArmadaOS, systemd system extensions, udev, and often sudo. DroidDeck's userland reports Ubuntu and has none of those.
- The Armada daemon and QNN libraries are glibc builds. On Android, NPU access goes through the vendor Bionic libraries `libcdsprpc.so` and the Android QNN runtime. A glibc process cannot load those.
- DroidDeck can run host programs through `/system/bin/sh`. Apps targeting API 29 and later cannot `execve()` a binary from the app data directory, so the daemon is started through `/system/bin/linker64`.

## How it works

1. At startup the plugin treats the host as Android when `/system/bin/linker64`, `/system/bin/sh`, and `/system/build.prop` exist and the host is not ArmadaOS.
2. **Install NPU** downloads `vela-npu-android-<N>.tar.gz` and its `.sha256` from this fork's GitHub release. If that download is unavailable, the plugin installs the newest matching archive and sha256 file from `/sdcard/Download`, `/storage/emulated/0/Download`, or `/storage/self/primary/Download`. The archive is gzip so the plugin can unpack it with Python `tarfile`. The guest may not have zstd.
3. The package is extracted to `~/.local/share/vela/npu`. `release.env` records `X_VELA_NPU_MODE=android`.
4. The plugin starts `/system/bin/sh` as a supervisor and waits until `supervisor.pid` exists. The supervisor runs `fsr4npud` through `/system/bin/linker64`, with `LD_LIBRARY_PATH` set only to the package `lib` directory. It restarts the daemon after a crash, and stops restarting after exit 2 or 4, or after a crash loop. State lives in `~/.local/share/vela/npu/run/`.
5. The first start compiles the NPU graphs on the device. That can take several minutes. The installer waits until `@fsr4npud_` appears in `/proc/net/unix`.
6. The guest and the Android daemon share the network namespace and the DroidDeck app user id, so the game's Vulkan layer can reach `@fsr4npud_<graph>` under any Proton.
7. After a plugin reload or reboot, the plugin starts the daemon again unless it was stopped on purpose, unless the supervisor already gave up this boot, or unless another `fsr4npud` is already listening.
8. Uninstall stops the supervisor and removes `~/.local/share/vela/npu`.

The package carries Bionic builds of `fsr4npud`, `vela-npu-compile`, and `fsr4npu-check`, the QAIRT Android runtime, Hexagon skels, and the same graph packs as the Linux user package. It uses the device's own `/vendor/lib64/libcdsprpc.so` and DSP files. Those vendor files are not bundled.

## Release

The fork release is [Vela 0.34.0 DroidDeck](https://github.com/randomblue24/vela/releases/tag/v0.34.0). It is separate from the official Vela release.

- `vela-0.34.0.zip`: the plugin to install from Decky
- `vela-0.34.0.zip.sha256`
- `vela-npu-android-46.tar.gz`: the Android NPU package, sha256 `20c14c4c65487b3d0fe1ed53f6cb72d11bc5767de8bd8cb31000b314b180c9c0`
- `vela-npu-android-46.tar.gz.sha256`
- `SHA256SUMS`

On DroidDeck, enable the NPU, install the plugin zip, then use **System** → **Install NPU**. The plugin downloads the Android package from this release.

## Changes in this branch

Base: Vela 0.34.0 (`351dab6`). First DroidDeck commit: `9e06baf`. Later commits on `droiddeck`: `358fc88` documented the work, `50969d3` recorded the remaining problems, `82aa1d0` fixed the NPU package install, and `99b54ea` pointed **Install NPU** at this fork's release.

### Daemon and package

- `npu/src/fsr4npud.cpp`: on a standalone Android build, graph compile is enabled. The compiler is launched through `/system/bin/linker64`. `<sys/wait.h>` is included on Android.
- `npu/src/CMakeLists.txt`: Android builds also produce `fsr4npu-check`, use 16 KiB page alignment, and link `fsr4npud` and `vela-npu-compile` with `--export-dynamic` so the soc_id wrappers stay visible to QNN after `dlopen`.
- `npu/src/qnn_soc_compat.h`: the soc_id shim now applies to the Android daemon as well as the Linux daemon. QNN does not know the Odin 3 SoC id 706 (CQ8725S, Hexagon v79); the shim presents a known id.
- `npu/src/qnn_android_ns.h`: a process started from the DroidDeck guest with `/system/bin/linker64` is in the default linker namespace, which cannot `dlopen` the public vendor library `libcdsprpc.so`. Before QNN opens, the daemon and the graph compiler link the default namespace to `sphal` for that soname. Putting `/vendor/lib64` or `/system/lib64` on `LD_LIBRARY_PATH` is not used: those paths make the Android linker fail on `libbinder_ndk.so`.
- `npu/src/fsr4npu.c`: the Android checker uses `/data/waydroid_tmp/vela-npu` only when that directory exists. On DroidDeck it connects to the daemon's abstract socket, the same way the Linux client does.
- `npu/mk_android_tarball.sh`: builds `vela-npu-android-46.tar.gz` from the NDK binaries, QAIRT `lib/aarch64-android`, Hexagon v73/v75/v79/v81 skels, and the graph packs. It checks the linker64 interpreter and 16 KiB LOAD alignment, and it refuses vendor device files in the archive.
- `npu/droiddeck-probe.sh`: optional on-device check of linker64, app-data exec, abstract sockets, CDSP nodes, and vendor libraries.

The Android runtime used for the test package was QAIRT 2.48.40.260702, built with NDK r30. The archive installed on the Odin 3 was `vela-npu-android-46.tar.gz`, 101976293 bytes, sha256 `20c14c4c65487b3d0fe1ed53f6cb72d11bc5767de8bd8cb31000b314b180c9c0`.

### Plugin

- `plugin/py_modules/device.py`: `android_host()` and `is_android`.
- `plugin/py_modules/npu_android.py`: supervisor, start, stop, restart, and `ensure_running`. `start()` waits up to 5 seconds for `supervisor.pid`, and clears the previous exit file so a new start is not treated as an immediate daemon exit.
- `plugin/py_modules/npu_updater.py`: recognizes the Android release asset, verifies its sha256, extracts the gzip tarball, starts the daemon, runs the checker, and uninstalls without systemd. On an Android host it looks only for the Android package. The start wait does not treat a missing `supervisor.pid` as an exit during the first 5 seconds. The checker runs with the package `lib` directory on `LD_LIBRARY_PATH`. A failed start also tails `run/diag/daemon.log`. It downloads the Android package from this fork's release, and falls back to the Download folders listed above.
- `plugin/py_modules/npu.py`: service state, self-check, and diagnostics come from the supervisor when the Android package is installed. CDSP detection also accepts `/dev/adsprpc-smd` and `/dev/adsprpc-smd-secure`.
- `plugin/py_modules/ui_settings.py`: NPU power mode is also written where the Android supervisor reads it.
- `plugin/py_modules/report.py`: diagnostics include the Android supervisor log.
- `plugin/main.py`: on an Android host, creates the supervisor, starts the daemon at plugin start, and checks it again in the reconcile loop when no NPU install is running.
- `plugin/src/index.tsx`, `plugin/src/status.ts`, and the locale files: Android install mode, uninstall, and the error `npu_upd.errNoAndroid` when the release has no Android package.
- `plugin/tests/test_android_npu.py`: detection, supervisor, release parsing, install, and service state.

ArmadaOS behavior is unchanged: an Armada host still uses the sysext or user systemd package.

## Device test

Tested on an AYN Odin 3 (`product:sun`, `model:Odin3`, CQ8725S, soc id 706, Hexagon v79) in DroidDeck game mode, with the NPU turned on. Stock firmware leaves the CDSP off, so the NPU has to be enabled separately. If that enable step lasts only until reboot, it has to be done again after a reboot.

The handheld was running the released Vela 0.34.0 plugin, so the device test used a patched copy of that release zip, not a downgrade to the older local checkout. The Android package was copied to the device's Download folder.

The first panel install failed with "Could not start the NPU service," including when no game was running. Three separate faults caused that:

1. The installer returned before the Android shell had written `supervisor.pid`. The wait loop treated that missing file as a daemon exit within a few milliseconds, then rollback deleted the extracted package.
2. The supervisor put `/vendor/lib64` and `/system/lib64` on `LD_LIBRARY_PATH`. The guest-started daemon then failed to link `libbinder_ndk.so`. With only the package library path, `dlopen("libcdsprpc.so")` failed because the process was in the default linker namespace.
3. After the daemon reached READY, the Android checker connected to `/data/waydroid_tmp/vela-npu/fsr4npud_nf4_k1h.sock`. DroidDeck has no Waydroid socket directory, so the check failed and the install rolled back.

After those fixes, the install finished with the checker reporting `RESULT OK` on QNN, graph `k1h_a`, and 64 `@fsr4npud_` sockets. The reloaded plugin then reported package 46 installed in Android mode. NPU upscaling had already been observed on this device. Stock Odin 3 firmware leaves the CDSP off. The NPU was enabled separately before this test. That enable step is required for the daemon to run. It does not install Vela's package.

After the NPU package was installed, Frame Generation ran in Code Vein. The daemon loaded the RIFE graphs, served thousands of NPU jobs with no errors, and the game launch had Frame Generation enabled. The earlier failure to enable Frame Generation was the missing NPU package: without the daemon, those graphs were not available.

## Still open

- The official Vela repository still does not publish the Android package. This fork's plugin downloads it from `randomblue24/vela` releases.
- Rebuild `plugin/dist/index.js` before shipping a plugin zip. The source strings are updated; the checked-in frontend bundle is whatever 0.34.0 already had.
- Decide whether this goes upstream to [zrprod9-cmyk/vela](https://github.com/zrprod9-cmyk/vela). The account used for this fork cannot push there.

## Build the Android package

From a Linux environment with the Android NDK, an unpacked QAIRT tree, and the graph packs:

```sh
NPUD_ANDROID_BIN=<ndk-build-dir> \
QAIRT=<qairt/2.48.40.260702> \
WPACKS=<folder-with-fsr4-sr-fg-anf.wpack> \
ANDROID_NDK_HOME=<ndk> \
OUT=<output-dir> \
sh npu/mk_android_tarball.sh
```

The binaries must be Android `arm64-v8a` builds of `npu/src` with `FSR4NPUD_AS_LIBRARY=OFF`.
