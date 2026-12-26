"""MetalFX (py_modules/metalfx.py, vela_launch.metalfx_env): FSR 4 for macOS games through Machlator.
Run: python -I tests/test_metalfx.py"""
import io
import json
import os
import sys
import tarfile
import tempfile
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "py_modules"))
import metalfx  # noqa: E402
import vela_launch  # noqa: E402

fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("FAIL", what)


with tempfile.TemporaryDirectory() as t:
    home = os.path.join(t, "home")
    settings = os.path.join(t, "settings")
    kits = os.path.join(settings, "kits")
    assets = os.path.join(t, "assets", "mtlfx")
    os.makedirs(os.path.join(home, ".local", "share", "Steam", "config"))
    os.makedirs(assets)
    # Steam's CompatToolMapping: 870780 runs with Machlator, 504230 with Proton
    with open(os.path.join(home, ".local", "share", "Steam", "config", "config.vdf"), "w") as f:
        f.write('"InstallConfigStore"\n{\n "Software"\n {\n  "Valve"\n  {\n   "Steam"\n   {\n    "CompatToolMapping"\n    {\n'
                '     "870780"\n     {\n      "name"  "machlator"\n      "config"  ""\n      "priority"  "250"\n     }\n'
                '     "504230"\n     {\n      "name"  "proton-stable"\n     }\n    }\n   }\n  }\n }\n}\n')
    m = metalfx.MetalFX(assets, home, settings, kits, log=lambda *_: None)
    check(m.is_mac("870780") and not m.is_mac("504230") and not m.is_mac("1"), "is_mac from CompatToolMapping")
    check(not m.available(), "no layer in the assets: not available")
    st = m.status("870780")
    check(st["mac"] and st["mode"] == "off" and st["state"] is None, f"status of an idle macOS game: {st}")
    check(not m.status("504230")["mac"], "a Proton game is not a macOS game")
    try:
        m.set_mode("870780", "fsr4")
        check(False, "FSR 4 without the layer must be refused")
    except ValueError:
        pass

    # the assets: layer, provider, and the pack (fsr411/ only)
    for name in (metalfx.LIB, metalfx.PROVIDER):
        open(os.path.join(assets, name), "wb").write(b"\x7fELF")
    with tarfile.open(os.path.join(assets, metalfx.PACK), "w:xz") as tar:
        data = b"weights"
        info = tarfile.TarInfo("fsr411/general/weights.bin")
        info.size = len(data)
        tar.addfile(info, io.BytesIO(data))
    check(m.available(), "available with the three files")
    try:
        m.set_mode("504230", "fsr4")
        check(False, "FSR 4 for a game that is not a macOS game must be refused")
    except ValueError:
        pass

    st = m.set_mode("870780", "fsr4fast")
    root = m.asset_root()
    check(os.path.isfile(os.path.join(root, "fsr411", "general", "weights.bin")), "the pack unpacked")
    check(st["mode"] == "fsr4fast", f"mode after set: {st['mode']}")
    kit = json.load(open(os.path.join(kits, "870780", "metalfx.json")))
    env = kit["env"]
    check(kit["on"] and env["VELA_MTLFX"] == "1" and env["VELA_FAST"] == "1" and env["VELA_NPU"] == "1"
          and env["FSR4_VK_ASSET_ROOT"] == root, f"the kit: {kit}")
    manifest = os.path.join(home, ".local", "share", "vulkan", "implicit_layer.d", metalfx.MANIFEST)
    man = json.load(open(manifest))
    check(man["layer"]["name"] == "VK_LAYER_VELA_mtlfx" and man["layer"]["library_path"] == os.path.join(assets, metalfx.LIB)
          and man["layer"]["enable_environment"] == {"VELA_MTLFX": "1"}, "the layer's manifest")

    # vela-launch takes the kit's variables, and nothing but VELA_* / FSR4_VK_*
    got = vela_launch.metalfx_env("870780", kits)
    check(got == env, f"vela_launch.metalfx_env: {got}")
    kit["env"]["LD_PRELOAD"] = "/tmp/x.so"
    json.dump(kit, open(os.path.join(kits, "870780", "metalfx.json"), "w"))
    check("LD_PRELOAD" not in vela_launch.metalfx_env("870780", kits), "only VELA_* / FSR4_VK_* names")
    check(vela_launch.metalfx_env("504230", kits) == {} and vela_launch.metalfx_env(None, kits) == {}, "no kit: nothing")

    # the layer's log -> the panel's state
    log = os.path.join(settings, "mtlfx", "layer-870780.log")
    lines = ["[01:00:00.000 vela-mtlfx] layer build 7: device created with the FSR 4 provider's requirements"]
    open(log, "w").write("\n".join(lines) + "\n")
    check(metalfx.log_summary(log)["state"] == "waiting", "device made, no MetalFX frame yet: waiting")
    lines += ["[01:00:01.000 vela-mtlfx] FSR 4 ( 4.1.1 VK INT8) made for 1920x1080 outputs, Vela NPU requested",
              "[01:00:01.100 vela-mtlfx] FSR 4: 960x540 -> 1920x1080, jitter +0.1 -0.2, mv scale 960.0 540.0 (history reset)"]
    open(log, "w").write("\n".join(lines) + "\n")
    s = metalfx.log_summary(log)
    check(s["state"] == "fsr4" and s["npu"] and s["sizes"] == "960x540 → 1920x1080", f"FSR 4 running: {s}")
    lines += ["[01:00:02.000 vela-mtlfx] frame 1: FSR 3.1 kept: off (VELA_MTLFX_OFF_FILE)"]
    open(log, "w").write("\n".join(lines) + "\n")
    check(metalfx.log_summary(log)["state"] == "off", "the off file: off")
    lines += ["[01:00:03.000 vela-mtlfx] FSR 4: back after FSR 3.1 (off (VELA_MTLFX_OFF_FILE))"]
    open(log, "w").write("\n".join(lines) + "\n")
    check(metalfx.log_summary(log)["state"] == "fsr4", "FSR 4 back after the off file")
    lines += ["[01:05:00.000 vela-mtlfx] layer build 7: device created (no FSR 4: Machlator's FSR 3.1)"]
    open(log, "w").write("\n".join(lines) + "\n")
    check(metalfx.log_summary(log)["state"] == "no_device", "a new run without FSR 4: only that run counts")

    # Off while the game runs: the off file (FSR 3.1 from the next frame), the kit gone, the manifest gone
    st = m.set_mode("870780", "off", running=True)
    check(os.path.exists(os.path.join(settings, "mtlfx", "off-870780")), "Off while running writes the off file")
    check(not os.path.exists(os.path.join(kits, "870780", "metalfx.json")) and st["mode"] == "off", "Off removes the kit")
    check(not os.path.exists(manifest), "no game on FSR 4: the manifest is gone")
    m.set_mode("870780", "fsr4")
    check(not os.path.exists(os.path.join(settings, "mtlfx", "off-870780")), "FSR 4 again removes the off file")
    check(m.manifest_out() and not os.path.exists(manifest), "uninstall removes the manifest")

    # a pack with anything but fsr411/ is refused
    with tarfile.open(os.path.join(assets, metalfx.PACK), "w:xz") as tar:
        info = tarfile.TarInfo("../evil")
        info.size = 0
        tar.addfile(info, io.BytesIO(b""))
    os.utime(os.path.join(assets, metalfx.PACK), (1, 1))
    try:
        m.unpack()
        check(False, "a pack member outside fsr411/ must be refused")
    except ValueError:
        pass

    # VELA-PMX4NQ: stale metalfx.json on a Windows/Proton launch must be ignored so plan() runs normally
    stale_dir = os.path.join(kits, "1627720")
    os.makedirs(stale_dir, exist_ok=True)
    stale_env = {"VELA_MTLFX": "1", "VELA_NPU": "1", "FSR4_VK_ASSET_ROOT": "/fake/mtlfx"}
    json.dump({"on": True, "mode": "fsr4", "env": stale_env}, open(os.path.join(stale_dir, "metalfx.json"), "w"))
    plan_calls = []
    exec_vpe_calls = []
    exec_vp_calls = []
    logs = []
    win_args = ["/path/armada-proton/proton", "waitforexitandrun", "/games/Lies of P/LOP.exe"]

    def fake_plan(args, env):
        plan_calls.append((args, dict(env)))
        return (["/usr/bin/bwrap", *args], {**env, "VELA_WIN_PLANNED": "1"})

    with mock.patch.object(vela_launch, "KITS", kits), \
         mock.patch.object(vela_launch, "plan", side_effect=fake_plan), \
         mock.patch.object(vela_launch, "keep_stderr"), \
         mock.patch.object(vela_launch, "inject_npufg_standby", side_effect=lambda env, **_: env), \
         mock.patch.object(vela_launch, "apply_anti_lag_env", side_effect=lambda env, **_: env), \
         mock.patch.object(vela_launch, "inject_no_descriptor_heap", side_effect=lambda env, **_: env), \
         mock.patch.object(vela_launch, "log", side_effect=lambda msg, aid=None: logs.append((msg, aid))), \
         mock.patch.dict(os.environ, {"STEAM_COMPAT_APP_ID": "1627720"}, clear=True), \
         mock.patch.object(os, "execvpe", side_effect=lambda f, a, e: exec_vpe_calls.append((f, a, dict(e)))), \
         mock.patch.object(os, "execvp", side_effect=lambda f, a: exec_vp_calls.append((f, a))):
        vela_launch.main(win_args)
    check(len(plan_calls) == 1, f"Windows Proton launch must call plan(), got {plan_calls}")
    check(len(exec_vpe_calls) == 1, "Windows Proton launch must exec planned command")
    check("VELA_MTLFX" not in exec_vpe_calls[0][2], "stale VELA_MTLFX must not leak into Windows Proton launch")
    check(any("ignored for Windows/Proton launch" in msg for msg, _ in logs), f"expected ignore log, got {logs}")

    # Machlator and plain non-Windows launches still apply metalfx.json and skip plan()
    for mfx_args in (
        ["/home/u/.local/share/Steam/compatibilitytools.d/machlator/machlator", "run", "/games/Lies of P/LOP.exe"],
        ["/games/Control/Control.bin"],
    ):
        plan_calls.clear()
        exec_vpe_calls.clear()
        exec_vp_calls.clear()
        logs.clear()
        with mock.patch.object(vela_launch, "KITS", kits), \
             mock.patch.object(vela_launch, "plan", side_effect=fake_plan), \
             mock.patch.object(vela_launch, "keep_stderr"), \
             mock.patch.object(vela_launch, "inject_npufg_standby", side_effect=lambda env, **_: env), \
             mock.patch.object(vela_launch, "apply_anti_lag_env", side_effect=lambda env, **_: env), \
             mock.patch.object(vela_launch, "inject_no_descriptor_heap", side_effect=lambda env, **_: env), \
             mock.patch.object(vela_launch, "log", side_effect=lambda msg, aid=None: logs.append((msg, aid))), \
             mock.patch.dict(os.environ, {"STEAM_COMPAT_APP_ID": "1627720"}, clear=True), \
             mock.patch.object(os, "execvpe", side_effect=lambda f, a, e: exec_vpe_calls.append((f, a, dict(e)))), \
             mock.patch.object(os, "execvp", side_effect=lambda f, a: exec_vp_calls.append((f, a))):
            vela_launch.main(mfx_args)
            check(os.environ.get("VELA_MTLFX") == "1", f"MetalFX env must apply for {mfx_args}")
        check(not plan_calls, f"plan() must be skipped for MetalFX launch {mfx_args}")
        check(not exec_vpe_calls and len(exec_vp_calls) == 1, f"expected direct execvp for {mfx_args}")
        check(any("MetalFX kit on:" in msg for msg, _ in logs), f"expected MetalFX on log for {mfx_args}, got {logs}")

print("OK" if not fails else f"{fails} failed")
sys.exit(1 if fails else 0)
