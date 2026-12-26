"""Vela 0.33.0 regression tests: launchopts %command% ordering & stranded launcher repair,
NPU self-check bypass ('off' / 'fg_only' / 'auto'), Q-7790 SoC compat, Package 45 metadata,
and plain-language CHANGELOG checks.
Run: python3 -I tests/test_v033_fixes.py"""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile
import types
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
REPO = os.path.join(ROOT, "..")
sys.path.insert(0, os.path.join(ROOT, "py_modules"))

import launchopts  # noqa: E402
import npu  # noqa: E402
import sgsr3  # noqa: E402
import velakit  # noqa: E402


def _load_main():
    if "decky" not in sys.modules:
        d = types.ModuleType("decky")
        d.DECKY_PLUGIN_SETTINGS_DIR = tempfile.gettempdir()
        d.DECKY_PLUGIN_DIR = ROOT
        d.DECKY_HOME = tempfile.gettempdir()
        d.DECKY_USER_HOME = tempfile.gettempdir()
        d.logger = types.SimpleNamespace(info=lambda *a, **k: None, warning=lambda *a, **k: None, error=lambda *a, **k: None)
        sys.modules["decky"] = d
    spec = importlib.util.spec_from_file_location("vela_main_test033", os.path.join(ROOT, "main.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# 1. VELA-PXNSGJ: armada-game-launch without %command% -> %command% goes AFTER wrapper, never before
px_in = "/usr/libexec/armada/armada-game-launch   "
px_out, px_rec = launchopts.add(px_in, [velakit.LAUNCHER_TOKEN])
assert px_out == f"{velakit.LAUNCHER_TOKEN} /usr/libexec/armada/armada-game-launch %command%", (px_out, px_rec)
assert px_rec["cmd"] is True and px_rec["env"] == [velakit.LAUNCHER_TOKEN]
assert velakit.LAUNCHER_TOKEN in launchopts.before_words(px_out)
px_rm = launchopts.remove(px_out, px_rec)
assert "%command%" in launchopts.words(px_rm) and px_rm.startswith("/usr/libexec/armada/armada-game-launch"), px_rm

env_wrap = "MANGOHUD=1 /usr/libexec/armada/armada-game-launch -dx12"
ew_out, ew_rec = launchopts.add(env_wrap, [velakit.LAUNCHER_TOKEN])
assert ew_out == f"{velakit.LAUNCHER_TOKEN} MANGOHUD=1 /usr/libexec/armada/armada-game-launch %command% -dx12", ew_out
assert launchopts.before_words(ew_out) == [velakit.LAUNCHER_TOKEN, "MANGOHUD=1", "/usr/libexec/armada/armada-game-launch"]
assert launchopts.after_words(ew_out) == ["-dx12"]

# 2. VELA-TP9DAZ: launcher stranded AFTER %command% -> detected as missing and repaired to BEFORE %command%
tp_in = f"MANGOHUD=1 /usr/libexec/armada/armada-game-launch %command% {velakit.LAUNCHER_TOKEN}"
assert velakit.LAUNCHER_TOKEN not in launchopts.before_words(tp_in)
assert velakit.LAUNCHER_TOKEN in launchopts.after_words(tp_in)
assert launchopts.strip_after_cmd(tp_in, velakit.LAUNCHER_TOKEN) == "MANGOHUD=1 /usr/libexec/armada/armada-game-launch %command%"

with tempfile.TemporaryDirectory() as tmp:
    s3 = sgsr3.Sgsr3(os.path.join(ROOT, "assets", "sgsr3"), tmp, tmp, log=lambda *a: None)
    os.makedirs(s3.kit_root("1446780"), exist_ok=True)
    repaired = s3.steam_options("1446780", tp_in, True)
    assert repaired == f"{velakit.LAUNCHER_TOKEN} MANGOHUD=1 /usr/libexec/armada/armada-game-launch %command%", repaired
    assert velakit.LAUNCHER_TOKEN in launchopts.before_words(repaired)
    assert velakit.LAUNCHER_TOKEN not in launchopts.after_words(repaired)
    turned_off = s3.steam_options("1446780", tp_in, False)
    assert velakit.LAUNCHER_TOKEN not in launchopts.words(turned_off), turned_off

main_mod = _load_main()
p = main_mod.Plugin.__new__(main_mod.Plugin)
p._launch_seen = {"1446780": tp_in}
p.s3 = types.SimpleNamespace(install_mode=lambda _a: "launcher", left_out=lambda _a, _s: False)
p.npu = types.SimpleNamespace(read=lambda _a: None)
assert p._launch_lost("1446780") is True, "stranded launcher after %command% must count as lost"
p._launch_seen["1446780"] = f"{velakit.LAUNCHER_TOKEN} MANGOHUD=1 /usr/libexec/armada/armada-game-launch %command%"
assert p._launch_lost("1446780") is False

# 3. NPU self-check bypass ('off' / 'fg_only' / 'auto') in user-space and mocked sudo/sysext
with tempfile.TemporaryDirectory() as tmp:
    home = os.path.join(tmp, "home")
    gdir = os.path.join(tmp, "graphs")
    ugdir = os.path.join(home, ".local", "share", "vela", "npu", "graphs")
    os.makedirs(ugdir, exist_ok=True)
    open(os.path.join(ugdir, npu.FULL_GRAPHS[0]), "wb").write(b"QNN")
    ns = npu.Npu(
        os.path.join(ROOT, "assets", "npu"), home, tmp,
        log=lambda *a: None,
        proc_net_unix=os.path.join(tmp, "unix"),
        systemctl=lambda u: "active",
        graph_dir=gdir,
        user_graph_dir=ugdir,
        user_lib_dir=os.path.join(home, ".local", "share", "vela", "npu", "lib"),
        user_systemctl=lambda u: "active",
        cdsp_nodes=(),
    )
    assert ns.get_selfcheck_mode("user") == "auto"

    def fake_run(cmd, **kw):
        return types.SimpleNamespace(returncode=0, stdout="", stderr="")

    with mock.patch.object(subprocess, "run", side_effect=fake_run):
        res_off = ns.set_selfcheck_mode("off")
        assert res_off["selfcheck_mode"] == "off"
        conf = ns._selfcheck_conf_path("user")
        assert "FSR4NPUD_SELFCHECK=off" in open(conf, encoding="utf-8").read()
        assert ns.get_selfcheck_mode("user") == "off"

        res_fg = ns.set_selfcheck_mode("fg_only")
        assert res_fg["selfcheck_mode"] == "fg_only"
        assert "FSR4NPUD_SELFCHECK=fg_only" in open(conf, encoding="utf-8").read()
        assert ns.get_selfcheck_mode("user") == "fg_only"

        res_auto = ns.set_selfcheck_mode("auto")
        assert res_auto["selfcheck_mode"] == "auto"
        assert not os.path.exists(conf)
        assert ns.get_selfcheck_mode("user") == "auto"

    os.makedirs(gdir, exist_ok=True)
    open(os.path.join(gdir, npu.FULL_GRAPHS[0]), "wb").write(b"QNN")
    unix_ok = os.path.join(tmp, "unix_ok")
    with open(unix_ok, "w", encoding="utf-8") as uf:
        uf.write("Num RefCount Protocol Flags Type St Inode Path\n")
        uf.write(f"0 0 0 00010000 1 01 1 @{npu.FULL_SOCKET}\n")
    ns_sys = npu.Npu(
        os.path.join(ROOT, "assets", "npu"), home, tmp,
        log=lambda *a: None,
        proc_net_unix=unix_ok,
        systemctl=lambda u: "active",
        graph_dir=gdir,
        user_graph_dir=os.path.join(tmp, "no_user"),
        user_lib_dir=os.path.join(tmp, "no_user_lib"),
        user_systemctl=lambda u: "inactive",
        cdsp_nodes=(),
    )
    sudo_cmds = []

    def fake_sudo(cmd, **kw):
        sudo_cmds.append(cmd)
        if "-n" in cmd:
            return types.SimpleNamespace(returncode=1, stdout="", stderr="sudo: a password is required")
        return types.SimpleNamespace(returncode=0, stdout="", stderr="")

    with mock.patch.object(os, "geteuid", return_value=1000, create=True), \
         mock.patch.object(subprocess, "run", side_effect=fake_sudo):
        need = ns_sys.set_selfcheck_mode("off")
        assert need["needs_password"] is True
        ok_off = ns_sys.set_selfcheck_mode("off", password="pw")
        assert ok_off["selfcheck_mode"] == "off"
        assert any("FSR4NPUD_SELFCHECK=off" in " ".join(c) for c in sudo_cmds)

    # Switching back to 'auto' on a failed service (no sockets) must NOT throw
    ns_fail = npu.Npu(
        os.path.join(ROOT, "assets", "npu"), home, tmp,
        log=lambda *a: None,
        proc_net_unix=os.path.join(tmp, "unix_empty"),
        systemctl=lambda u: "failed",
        graph_dir=gdir,
        user_graph_dir=os.path.join(tmp, "no_user"),
        user_lib_dir=os.path.join(tmp, "no_user_lib"),
        user_systemctl=lambda u: "inactive",
        cdsp_nodes=(),
    )
    with mock.patch.object(os, "geteuid", return_value=1000, create=True), \
         mock.patch.object(subprocess, "run", return_value=types.SimpleNamespace(returncode=0, stdout="", stderr="")):
        ok_auto = ns_fail.set_selfcheck_mode("auto", password="pw")
        assert ok_auto["selfcheck_mode"] == "auto"

# 4. Q-7790 SoC compat (Issue #27: spoof SM8550/519) and Package 45+ metadata checks
soc_h = open(os.path.join(REPO, "npu", "src", "qnn_soc_compat.h"), encoding="utf-8").read()
assert 'realSid == 732 || realSid == 733 || realSid == 757' in soc_h and 'mapped = "519";' in soc_h
assert '"qcom,eliza"' in soc_h and '"retroidpocket,duo"' in soc_h and 'return "519";' in soc_h
m_native = re.search(r'isNativeQnnSocId\([^)]*\)\s*\{(.*?)\n\}', soc_h, re.S)
assert m_native and 'case 733:' not in m_native.group(1) and 'case 757:' not in m_native.group(1)

inst = open(os.path.join(REPO, "npu", "install-vela-npu.sh"), encoding="utf-8").read()
m_ver = re.search(r'^VER=(\d+)$', inst, re.M)
assert m_ver and int(m_ver.group(1)) >= 45, "install-vela-npu.sh must be VER>=45"
ver_num = int(m_ver.group(1))
assert re.search(r'^TAG=v\d+\.\d+\.\d+$', inst, re.M), "install-vela-npu.sh must have a valid release TAG"
sha_path = os.path.join(REPO, "npu", f"vela-npu-sysext-{ver_num}.raw.sha256")
if os.path.isfile(sha_path):
    want_sha = open(sha_path, encoding="utf-8").read().split()[0]
    m_sha = re.search(r'^IMAGE_SHA256=([0-9a-f]{64})$', inst, re.M)
    assert m_sha and m_sha.group(1) == want_sha, (m_sha.group(1) if m_sha else None, want_sha)

# 5. Plain-language CHANGELOG check for 0.33.0
cl = open(os.path.join(REPO, "CHANGELOG.md"), encoding="utf-8").read().replace("\r\n", "\n")
m_sec = re.search(r"## 0\.33\.0 \(2026-12-25\)\n(.*?)\n## 0\.32\.1", cl, re.S)
assert m_sec, "missing 0.33.0 CHANGELOG section"
body = m_sec.group(1)
assert "\u2014" not in body, "em-dash found in 0.33.0 CHANGELOG"
for jargon in ("QAIRT", "VTCM", "Crouton", "Wave64", "DMA-buf", "SubOutJob", "OptiCallerIdUnreliable",
               "HandHeapsBack", "VELA_FSR4_FRESH_VIEWS", "FSR4NPUD_SELFCHECK", "SIGALRM", "TimeoutStopSec"):
    assert jargon not in body, f"jargon leaked in CHANGELOG: {jargon}"

print("test_v033_fixes: OK")
