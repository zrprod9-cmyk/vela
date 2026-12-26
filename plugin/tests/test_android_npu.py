"""DroidDeck (Linux guest on an Android kernel): host detection, the plugin's NPU supervisor (npu_android.py), the Android
NPU package in the updater, and npu.py's service state without systemd. Temp folders only.
Run: python -m unittest tests/test_android_npu.py"""
import hashlib
import io
import json
import os
import shutil
import signal
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "py_modules"))
import device  # noqa: E402
import npu  # noqa: E402
import npu_android  # noqa: E402
import npu_updater  # noqa: E402
import ui_settings  # noqa: E402

ORIGIN = npu_updater.EXPECTED_DOWNLOAD_ORIGIN


def _touch(path, data=b"x"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def _android_root(td):
    for p in ("system/bin/linker64", "system/bin/sh", "system/build.prop"):
        _touch(os.path.join(td, p))
    _touch(os.path.join(td, "etc/os-release"), b'ID=ubuntu\nPRETTY_NAME="Ubuntu 24.04 LTS"\n')


def _android_pkg(npu_dir, pkg=45):
    _touch(os.path.join(npu_dir, "bin", "fsr4npud"))
    _touch(os.path.join(npu_dir, "release.env"), f"X_VELA_NPU_PACKAGE={pkg}\nX_VELA_NPU_MODE=android\n".encode())


class FakeProcs:
    """kill(pid, 0) succeeds for live pids; popen records the call and returns a pid."""

    def __init__(self):
        self.live = set()
        self.calls = []
        self.signals = []

    def kill(self, pid, sig):
        if pid not in self.live:
            raise ProcessLookupError(pid)
        self.signals.append((pid, sig))
        if sig in (signal.SIGTERM, getattr(signal, "SIGKILL", 9)):
            self.live.discard(pid)

    def popen(self, args, **kw):
        self.calls.append((args, kw))
        self.live.add(4242)
        cwd = kw.get("cwd")
        if cwd:
            run = os.path.join(cwd, "run")
            os.makedirs(run, exist_ok=True)
            with open(os.path.join(run, "supervisor.pid"), "w", encoding="utf-8") as f:
                f.write("4242\n")
        return type("P", (), {"pid": 4242, "poll": lambda self: None})()


class TestDetection(unittest.TestCase):
    def test_android_host_and_detect_os(self):
        with tempfile.TemporaryDirectory() as td:
            self.assertFalse(device.android_host(td))
            _android_root(td)
            self.assertTrue(device.android_host(td))
            info = device.detect_os(root=td)
            self.assertTrue(info["is_android"])
            self.assertFalse(info["is_armada"])
            self.assertIsNone(device.os_warning(info))

    def test_armada_is_never_android(self):
        with tempfile.TemporaryDirectory() as td:
            _android_root(td)
            _touch(os.path.join(td, "etc/os-release"), b"ID=armada\n")
            self.assertFalse(device.detect_os(root=td, runner=lambda *a, **k: None)["is_android"])


class TestSupervisor(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.mkdtemp()
        self.dir = os.path.join(self.td, "npu")
        self.procs = FakeProcs()
        self.sh = os.path.join(self.td, "sh")
        self.linker = os.path.join(self.td, "linker64")
        _touch(self.sh)
        _touch(self.linker)
        self.uptime = os.path.join(self.td, "uptime")
        _touch(self.uptime, b"1000.0 900.0\n")  # booted at now-1000
        self.now = 1_700_000_000.0

    def tearDown(self):
        shutil.rmtree(self.td, ignore_errors=True)

    def daemon(self, **kw):
        return npu_android.AndroidNpuDaemon(
            self.dir, log=lambda *_: None, popen=self.procs.popen, kill=self.procs.kill, sh=self.sh, linker=self.linker,
            now=lambda: self.now, uptime_path=self.uptime, **kw)

    def test_script_uses_linker_and_unit_flags(self):
        s = npu_android.supervisor_script("/system/bin/linker64")
        self.assertIn("L=/system/bin/linker64\n", s)
        self.assertIn('"$L" "$D/bin/fsr4npud"', s)
        self.assertIn('export LD_LIBRARY_PATH="$D/lib"\n', s)
        self.assertNotIn("/system/lib64", s)
        self.assertNotIn("/vendor/lib64", s)
        self.assertIn("L='/odd path/linker64'\n", npu_android.supervisor_script("/odd path/linker64"))
        for flag in ("--wpack-dir", "--compiler-bin", "--diag-dir", "--power-live", "--max-clients 4"):
            self.assertIn(flag, s)
        self.assertIn("2|4)", s)

    @unittest.skipUnless(shutil.which("sh"), "no POSIX sh")
    def test_script_parses(self):
        r = subprocess.run([shutil.which("sh"), "-n", "-c", npu_android.supervisor_script()], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_not_installed_without_android_release(self):
        d = self.daemon()
        self.assertEqual(d.start()["error"], "not_installed")
        _touch(os.path.join(self.dir, "bin", "fsr4npud"))
        _touch(os.path.join(self.dir, "release.env"), b"X_VELA_NPU_PACKAGE=45\n")  # the glibc user package
        self.assertFalse(d.installed())
        self.assertFalse(d.ensure_running())

    def test_start_spawns_android_shell_in_package_dir(self):
        _android_pkg(self.dir)
        d = self.daemon(power_mode=lambda: "eco")
        r = d.start()
        self.assertTrue(r["started"])
        args, kw = self.procs.calls[0]
        self.assertEqual(args[0], self.sh)
        self.assertEqual(args[1], "-c")
        self.assertEqual(args[2], npu_android.supervisor_script(self.linker))
        self.assertEqual(args[3], npu_android.SUPERVISOR_TAG)
        self.assertEqual(kw["cwd"], self.dir)
        self.assertTrue(kw["start_new_session"])
        self.assertEqual(kw["env"]["VELA_NPU_POWER_MODE"], "eco")
        self.assertNotIn("LD_PRELOAD", kw["env"])
        self.assertNotIn("LD_LIBRARY_PATH", kw["env"])
        self.assertTrue(os.path.isdir(d.run_dir))

    def test_state_and_running_supervisor_is_not_started_twice(self):
        _android_pkg(self.dir)
        d = self.daemon()
        self.assertEqual(d.state(), "inactive")
        _touch(os.path.join(d.run_dir, "supervisor.pid"), b"100\n")
        self.procs.live.add(100)
        self.assertEqual(d.state(), "activating")
        self.assertFalse(d.start()["started"])
        self.assertFalse(d.ensure_running())
        _touch(os.path.join(d.run_dir, "fsr4npud.pid"), b"101\n")
        self.procs.live.add(101)
        self.assertEqual(d.state(), "active")
        self.assertEqual(self.procs.calls, [])

    def test_stale_pid_file_is_not_running(self):
        _android_pkg(self.dir)
        d = self.daemon()
        _touch(os.path.join(d.run_dir, "supervisor.pid"), b"555\n")
        self.assertIsNone(d.supervisor_pid())
        self.assertTrue(d.ensure_running())

    def test_stop_sends_term_and_blocks_ensure(self):
        _android_pkg(self.dir)
        d = self.daemon()
        _touch(os.path.join(d.run_dir, "supervisor.pid"), b"100\n")
        _touch(os.path.join(d.run_dir, "fsr4npud.pid"), b"101\n")
        self.procs.live.update({100, 101})
        self.assertTrue(d.stop(timeout=0.5)["stopped"])
        self.assertIn((101, signal.SIGTERM), self.procs.signals)
        self.assertIn((100, signal.SIGTERM), self.procs.signals)
        self.assertTrue(os.path.exists(os.path.join(d.run_dir, "stop")))
        self.assertFalse(d.ensure_running())
        self.assertTrue(d.restart()["started"])
        self.assertFalse(os.path.exists(os.path.join(d.run_dir, "stop")))

    def test_gave_up_this_boot_blocks_ensure_until_reboot(self):
        _android_pkg(self.dir)
        d = self.daemon()
        _touch(os.path.join(d.run_dir, "gave_up"), str(int(self.now - 10)).encode())
        _touch(os.path.join(d.run_dir, "last_exit"), f"4 {int(self.now - 10)}".encode())
        self.assertTrue(d.gave_up())
        self.assertEqual(d.state(), "failed")
        self.assertEqual(d.last_exit(), (4, int(self.now - 10)))
        self.assertFalse(d.ensure_running())
        _touch(self.uptime, b"5.0 1.0\n")  # rebooted since
        self.assertFalse(d.gave_up())
        self.assertTrue(d.ensure_running())
        self.assertFalse(os.path.exists(os.path.join(d.run_dir, "gave_up")))

    def test_droiddeck_bridge_already_serving(self):
        _android_pkg(self.dir)
        unix = os.path.join(self.td, "unix")
        _touch(unix, b"Num RefCount Protocol Flags Type St Inode Path\n0: 2 0 10000 5 1 1 @fsr4npud_nf4_k1h\n")
        d = self.daemon(proc_net_unix=unix)
        self.assertTrue(d.foreign_daemon())
        self.assertFalse(d.ensure_running())
        self.assertEqual(self.procs.calls, [])

    def test_selfcheck_env(self):
        _android_pkg(self.dir)
        d = self.daemon()
        self.assertEqual(d.get_selfcheck(), "auto")
        self.assertEqual(d.set_selfcheck("off"), "off")
        self.assertEqual(d.get_selfcheck(), "off")
        with open(os.path.join(d.run_dir, "selfcheck.env"), encoding="utf-8") as f:
            self.assertEqual(f.read(), "export FSR4NPUD_SELFCHECK=off\n")
        self.assertEqual(len(self.procs.calls), 1)
        d.set_selfcheck("bogus")
        self.assertEqual(d.get_selfcheck(), "auto")


def _release(assets):
    return {"tag_name": "v0.34.0", "assets": assets}


class TestReleaseParsing(unittest.TestCase):
    def test_android_assets(self):
        info = npu_updater.parse_release_npu(_release([
            {"name": "vela-npu-sysext-46.raw", "size": 10, "browser_download_url": ORIGIN + "v0.34.0/vela-npu-sysext-46.raw"},
            {"name": "install-vela-npu.sh", "size": 1},
            {"name": "vela-npu-android-45.tar.gz", "size": 99, "browser_download_url": ORIGIN + "v0.34.0/vela-npu-android-45.tar.gz"},
            {"name": "vela-npu-android-45.tar.gz.sha256", "browser_download_url": ORIGIN + "v0.34.0/vela-npu-android-45.tar.gz.sha256"},
        ]))
        self.assertEqual(info["pkg"], 46)
        self.assertEqual(info["android_pkg"], 45)
        self.assertEqual(info["android_size"], 99)
        self.assertTrue(info["android_url"].endswith("vela-npu-android-45.tar.gz"))
        self.assertTrue(info["android_sha256_url"].endswith(".sha256"))

    def test_android_only_release_and_sums_fallback(self):
        info = npu_updater.parse_release_npu(_release([
            {"name": "vela-npu-android-45.tar.gz", "size": 99, "browser_download_url": ORIGIN + "v/vela-npu-android-45.tar.gz"},
            {"name": "SHA256SUMS", "browser_download_url": ORIGIN + "v/SHA256SUMS"},
        ]))
        self.assertEqual(info["pkg"], 45)
        self.assertTrue(info["android_sha256_url"].endswith("SHA256SUMS"))

    def test_foreign_origin_is_ignored(self):
        info = npu_updater.parse_release_npu(_release([
            {"name": "vela-npu-android-45.tar.gz", "browser_download_url": "https://evil.example/vela-npu-android-45.tar.gz"},
        ]))
        self.assertIsNone(info)

    def test_installed_mode_and_error_code(self):
        with tempfile.TemporaryDirectory() as td:
            rel = os.path.join(td, "release.env")
            _touch(rel, b"X_VELA_NPU_PACKAGE=45\nX_VELA_NPU_MODE=android\n")
            info = npu_updater.installed_npu_info(ext_release_path=os.path.join(td, "none"), user_release_path=rel)
            self.assertEqual(info, {"pkg": 45, "mode": "android"})
        self.assertEqual(npu_updater.classify_error("no_android_package"), "no_android_package")

    def test_local_android_package_is_preferred(self):
        with tempfile.TemporaryDirectory() as td:
            older = os.path.join(td, "vela-npu-android-45.tar.gz")
            newer = os.path.join(td, "vela-npu-android-46.tar.gz")
            _touch(older, b"old")
            _touch(older + ".sha256", b"abc")
            _touch(newer, b"new")
            _touch(newer + ".sha256", b"def")
            old_dirs = npu_updater.LOCAL_ANDROID_DIRS
            npu_updater.LOCAL_ANDROID_DIRS = (td,)
            try:
                updater = npu_updater.NpuUpdater(td, log=lambda *_: None, home=td, android_daemon=object())
                archive, sha = updater._local_android()
                self.assertEqual(os.path.basename(archive), "vela-npu-android-46.tar.gz")
                self.assertTrue(sha.endswith(".sha256"))
                self.assertEqual(updater._latest_pkg(None), 46)
            finally:
                npu_updater.LOCAL_ANDROID_DIRS = old_dirs


class FakeResp(io.BytesIO):
    def __init__(self, data):
        super().__init__(data)
        self.headers = {"Content-Length": str(len(data))}

    def __enter__(self):
        return self

    def __exit__(self, *a):
        pass


class FakeDaemon:
    """AndroidNpuDaemon stand-in: start() 'runs' fsr4npud; the test's unix table says whether it listens."""

    def __init__(self, td, start_ok=True, exit_rc=None):
        self.sh, self.linker = "/system/bin/sh", "/system/bin/linker64"
        self.run_dir = td
        self.log_path = os.path.join(td, "supervisor.log")
        self.start_ok, self.exit_rc = start_ok, exit_rc
        self.running = False
        self.events = []

    def start(self, power_mode=None):
        self.events.append("start")
        if not self.start_ok:
            return {"ok": False, "error": "missing:/system/bin/sh"}
        self.running = self.exit_rc is None
        return {"ok": True, "started": True, "pid": 1}

    def stop(self):
        self.events.append("stop")
        self.running = False
        return {"ok": True}

    def daemon_pid(self):
        return 7 if self.running else None

    def supervisor_pid(self):
        return 6 if self.running else None

    def last_exit(self):
        return (self.exit_rc, 1) if self.exit_rc is not None else (None, None)


def _tar_gz(files):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tf:
        for name, data in files.items():
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            ti.mode = 0o755 if name.startswith("bin/") else 0o644
            tf.addfile(ti, io.BytesIO(data))
    return buf.getvalue()


class TestAndroidInstall(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.mkdtemp()
        self.settings = os.path.join(self.td, "settings")
        self.npu_dir = os.path.join(self.td, "home", ".local", "share", "vela", "npu")
        self.unix = os.path.join(self.td, "unix")
        _touch(self.unix, b"Num RefCount Protocol Flags Type St Inode Path\n0: 2 0 10000 5 1 1 @fsr4npud_nf4_k1h\n")

    def tearDown(self):
        shutil.rmtree(self.td, ignore_errors=True)

    def updater(self, archive, daemon, run_cmd=None):
        sha = hashlib.sha256(archive).hexdigest()
        name = "vela-npu-android-45.tar.gz"
        rel = json.dumps(_release([
            {"name": name, "size": len(archive), "browser_download_url": ORIGIN + "v/" + name},
            {"name": name + ".sha256", "browser_download_url": ORIGIN + "v/" + name + ".sha256"},
        ])).encode()
        files = {npu_updater.RELEASES_LATEST: rel, ORIGIN + "v/" + name: archive,
                 ORIGIN + "v/" + name + ".sha256": f"{sha}  {name}\n".encode()}
        u = npu_updater.NpuUpdater(
            self.settings, log=lambda *_: None, urlopen=lambda req, **kw: FakeResp(files[req.full_url]),
            ext_release_path=os.path.join(self.td, "no-ext"), stage_dir=os.path.join(self.td, "stage"),
            user_dir=self.npu_dir, user_service_file=os.path.join(self.td, "no-unit"),
            android_daemon=daemon, run_cmd=run_cmd or (lambda *a, **k: subprocess.CompletedProcess(a, 0, "", "")),
        )
        u._proc_net_unix = self.unix
        return u

    def wait(self, u):
        for _ in range(200):
            st = u.status()
            if st["job"]["state"] != "running":
                return st
            time.sleep(0.05)
        self.fail("worker did not finish")

    def test_status_is_passwordless_android(self):
        u = self.updater(_tar_gz({"release.env": b"X_VELA_NPU_PACKAGE=45\n"}), FakeDaemon(self.td))
        u.check_latest(force=True)
        st = u.status()
        self.assertTrue(st["passwordless"])
        self.assertTrue(st["android_host"])
        self.assertFalse(st["can_migrate"])
        self.assertEqual(st["latest_pkg"], 45)
        self.assertIsNone(st["install_mode"])

    def test_install_extracts_starts_and_checks(self):
        archive = _tar_gz({
            "bin/fsr4npud": b"elf", "bin/fsr4npu-check": b"elf", "lib/libQnnHtp.so": b"so", "packs/fsr4.wpack": b"w",
            "graphs.list": b"nf4_k1h\n", "release.env": b"X_VELA_NPU_PACKAGE=45\nX_VELA_NPU_MODE=android\n",
        })
        d = FakeDaemon(self.td)
        calls = []

        def run_cmd(args, **kw):
            calls.append((args, kw))
            return subprocess.CompletedProcess(args, 0, "OK nf4_k1h 5/5\n", "")

        u = self.updater(archive, d, run_cmd)
        r = u.start()
        self.assertEqual(r["mode"], "android")
        st = self.wait(u)
        self.assertEqual(st["job"]["state"], "ok", st["job"])
        self.assertEqual(st["install_mode"], "android")
        self.assertEqual(st["installed_pkg"], 45)
        self.assertTrue(os.path.isfile(os.path.join(self.npu_dir, "packs", "fsr4.wpack")))
        self.assertEqual(d.events, ["stop", "start"])
        args, kw = calls[0]
        self.assertEqual(args[:2], ["/system/bin/sh", "-c"])
        self.assertIn('$(pwd -P)', args[2])
        self.assertIn("/bin/fsr4npu-check", args[2])
        self.assertIn('LD_LIBRARY_PATH="$D/lib"', args[2])
        self.assertEqual(args[3], "/system/bin/linker64")
        self.assertEqual(kw["cwd"], self.npu_dir)
        self.assertNotIn("LD_LIBRARY_PATH", kw["env"])

    def test_npu_off_exit_4(self):
        archive = _tar_gz({"bin/fsr4npud": b"elf", "release.env": b"X_VELA_NPU_PACKAGE=45\nX_VELA_NPU_MODE=android\n"})
        u = self.updater(archive, FakeDaemon(self.td, exit_rc=4))
        u.start()
        self.assertEqual(self.wait(u)["job"]["state"], "ok_npu_off")

    def test_failed_start_rolls_back(self):
        _android_pkg(self.npu_dir, pkg=44)
        archive = _tar_gz({"bin/fsr4npud": b"new", "release.env": b"X_VELA_NPU_PACKAGE=45\nX_VELA_NPU_MODE=android\n"})
        d = FakeDaemon(self.td, start_ok=False)
        u = self.updater(archive, d)
        u.start()
        st = self.wait(u)
        self.assertEqual(st["job"]["state"], "error")
        self.assertEqual(st["job"]["error_code"], "service_failed")
        self.assertTrue(st["job"]["rolled_back"])
        self.assertEqual(st["installed_pkg"], 44)
        with open(os.path.join(self.npu_dir, "bin", "fsr4npud"), "rb") as f:
            self.assertEqual(f.read(), b"x")

    def test_unsafe_archive_is_refused(self):
        archive = _tar_gz({"../evil": b"x", "release.env": b"X_VELA_NPU_PACKAGE=45\n"})
        u = self.updater(archive, FakeDaemon(self.td))
        u.start()
        st = self.wait(u)
        self.assertEqual(st["job"]["state"], "error")
        self.assertIn("unsafe_tar_path", st["job"]["error"])
        self.assertFalse(os.path.exists(os.path.join(self.td, "home", ".local", "share", "vela", "evil")))

    def test_uninstall_stops_daemon(self):
        _android_pkg(self.npu_dir)
        d = FakeDaemon(self.td)
        u = self.updater(b"", d)
        self.assertTrue(u.uninstall_user()["ok"])
        self.assertEqual(d.events, ["stop"])
        self.assertFalse(os.path.exists(self.npu_dir))


class TestServiceState(unittest.TestCase):
    def test_npu_service_android(self):
        with tempfile.TemporaryDirectory() as td:
            home = os.path.join(td, "home")
            npu_dir = npu_updater.user_npu_dir(home)
            _android_pkg(npu_dir)
            _touch(os.path.join(npu_dir, "packs", "fsr4.wpack"))
            _touch(os.path.join(npu_dir, "lib", npu.QNN_LIB))
            unix = os.path.join(td, "unix")
            _touch(unix, b"Num RefCount Protocol Flags Type St Inode Path\n")
            procs = FakeProcs()
            d = npu_android.AndroidNpuDaemon(npu_dir, log=lambda *_: None, popen=procs.popen, kill=procs.kill)
            _touch(os.path.join(d.diag_dir(), "status.json"), json.dumps({"last_error": "self-check exit 4"}).encode())
            _touch(os.path.join(d.run_dir, "gave_up"), str(int(time.time())).encode())
            called = []
            n = npu.Npu(td, home, td, log=lambda *_: None, proc_net_unix=unix,
                        systemctl=lambda u: called.append(u) or "inactive", graph_dir=os.path.join(td, "sys"),
                        user_graph_dir=npu.user_graph_dir(home), user_lib_dir=npu.user_lib_dir(home),
                        user_systemctl=lambda u: called.append(u) or "inactive", cdsp_nodes=(unix,), android=d)
            sv = n.service(fresh=True)
            self.assertEqual(sv["install_mode"], "android")
            self.assertTrue(sv["installed"])
            self.assertTrue(sv["qnn"])
            self.assertEqual(sv["unit_state"], "failed")
            self.assertTrue(sv["selfcheck_failed"])
            self.assertEqual(called, [])
            self.assertIn("/dev/adsprpc-smd", npu.CDSP_NODES)

    def test_power_mode_reaches_android_diag(self):
        with tempfile.TemporaryDirectory() as td:
            s = ui_settings.Settings(td, log=lambda *_: None, power_mode_paths=[])
            target = os.path.join(td, "npu", "run", "diag", "power_mode")
            s.add_power_mode_path(target)
            s.add_power_mode_path(target)
            s.set_npu_power_mode("perf")
            with open(target, encoding="utf-8") as f:
                self.assertEqual(f.read().strip(), "perf")


if __name__ == "__main__":
    unittest.main()
