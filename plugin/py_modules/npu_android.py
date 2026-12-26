"""The Vela NPU daemon on a Linux guest that runs on an Android kernel (DroidDeck), without root, systemd or app changes.

The Linux (glibc) package cannot reach the NPU there: Qualcomm's libcdsprpc.so and the Android QNN runtime are Bionic
libraries. The Android package (vela-npu-android-<N>.tar.gz, npu/mk_android_tarball.sh) carries Bionic builds of
fsr4npud / vela-npu-compile / fsr4npu-check and is extracted into the same ~/.local/share/vela/npu/ as the user package.

Starting it:
- DroidDeck's native guest runs any program outside its rootfs (/system/bin/sh) as an Android program, with LD_PRELOAD and
  LD_LIBRARY_PATH removed and without translating its arguments. So the plugin starts Android's /system/bin/sh with the
  package folder as its working directory (the hook maps that one), and the shell finds the real folder with `pwd -P`.
- An app targeting API 29+ may not execve() files in its data directory, so every binary is started through
  /system/bin/linker64, which may still load them.
- The guest and the Android programs share the kernel's network namespace and the app's uid, so the daemon's abstract
  sockets (@fsr4npud_<graph>) reach the game's Vulkan layer under any Proton, and its peer uid check passes.

No systemd: the shell is the supervisor (restart on failure, no restart on exit 2/4 like RestartPreventExitStatus, a crash
loop guard like StartLimitBurst). Its state lives in <npu>/run/: supervisor.pid, fsr4npud.pid, last_exit, stop, diag/.
"""
import os
import shlex
import signal
import subprocess
import time

from device import ANDROID_LINKER, ANDROID_SH

RUN_DIR = "run"
SUPERVISOR_PID = "supervisor.pid"
DAEMON_PID = "fsr4npud.pid"
LAST_EXIT = "last_exit"
STOP_FILE = "stop"
GAVE_UP = "gave_up"
SELFCHECK_ENV = "selfcheck.env"
LOG_FILE = "supervisor.log"
SUPERVISOR_TAG = "vela-npu-supervisor"
RELEASE = "release.env"
MODE_KEY = "X_VELA_NPU_MODE"

SUPERVISOR_SH = r"""
L=@LINKER@
D=$(pwd -P) || exit 1
R="$D/run"
mkdir -p "$R/diag" "$D/cache" || exit 1
echo $$ > "$R/supervisor.pid"
rm -f "$R/stop"
export LD_LIBRARY_PATH="$D/lib"
export ADSP_LIBRARY_PATH="$D/adsp;/vendor/lib/rfsa/adsp;/vendor/dsp/cdsp;/vendor/dsp;/system/lib/rfsa/adsp;/dsp"
export VELA_NPU_POWER_MODE="${VELA_NPU_POWER_MODE:-auto}"
export HOME="$D" TMPDIR="$R"
[ -f "$R/selfcheck.env" ] && . "$R/selfcheck.env"
GRAPHS=$(tr '\n' ',' < "$D/graphs.list" | sed 's/,*$//')
P=""
trap 'touch "$R/stop"; [ -n "$P" ] && kill -TERM "$P" 2>/dev/null' TERM INT HUP
fast=0
while [ ! -f "$R/stop" ]; do
  t0=$(date +%s)
  "$L" "$D/bin/fsr4npud" --graphs "$GRAPHS" --graph-dir "$D/graphs" --wpack-dir "$D/packs" --cache-dir "$D/cache" \
    --compiler-bin "$D/bin/vela-npu-compile" --compile-timeout-ms 90000 --auto-chip-dir \
    --max-loaded 6 --max-loaded-graphs 48 --graph-idle-ms 120000 --backend qnn --max-clients 4 --alloc auto \
    --exec-timeout-ms 2000 --exec-hard-timeout-ms 10000 --power-grace-ms 2000 --power-preset "$VELA_NPU_POWER_MODE" \
    --power-live "$R/npu-power.ini" --diag-dir "$R/diag" &
  P=$!
  echo "$P" > "$R/fsr4npud.pid"
  wait "$P"; rc=$?
  [ -f "$R/stop" ] && wait "$P" 2>/dev/null
  P=""
  rm -f "$R/fsr4npud.pid"
  echo "$rc $(date +%s)" > "$R/last_exit"
  echo "fsr4npud exited $rc"
  case "$rc" in 2|4) date +%s > "$R/gave_up"; rm -f "$R/supervisor.pid"; exit "$rc";; esac
  [ -f "$R/stop" ] && break
  if [ $(( $(date +%s) - t0 )) -lt 20 ]; then fast=$((fast + 1)); else fast=0; fi
  if [ "$fast" -ge 6 ]; then echo "fsr4npud keeps failing: giving up"; date +%s > "$R/gave_up"; rm -f "$R/supervisor.pid"; exit 5; fi
  sleep 3
done
rm -f "$R/supervisor.pid"
"""


def supervisor_script(linker=ANDROID_LINKER):
    return SUPERVISOR_SH.replace("@LINKER@", shlex.quote(linker), 1)


def read_mode(npu_dir):
    """X_VELA_NPU_MODE of the installed package ('android', 'user') or None."""
    try:
        with open(os.path.join(npu_dir, RELEASE), encoding="utf-8", errors="replace") as f:
            for ln in f:
                k, _, v = ln.strip().partition("=")
                if k == MODE_KEY:
                    return v.strip() or None
    except OSError:
        pass
    return None


def _android_env(power_mode=None):
    """Environment for an Android program: none of the guest's loader, Python or hook variables."""
    keep = ("ANDROID_ROOT", "ANDROID_DATA", "ANDROID_ART_ROOT", "ANDROID_I18N_ROOT", "ANDROID_TZDATA_ROOT",
            "BOOTCLASSPATH", "EXTERNAL_STORAGE")
    env = {k: os.environ[k] for k in keep if k in os.environ}
    env.setdefault("ANDROID_ROOT", "/system")
    env.setdefault("ANDROID_DATA", "/data")
    env["PATH"] = "/system/bin:/system/xbin:/vendor/bin"
    env["LC_ALL"] = "C"
    if power_mode:
        env["VELA_NPU_POWER_MODE"] = str(power_mode)
    return env


class AndroidNpuDaemon:
    def __init__(self, npu_dir, log=print, popen=subprocess.Popen, kill=os.kill, sh=ANDROID_SH, linker=ANDROID_LINKER,
                 now=time.time, power_mode=None, uptime_path="/proc/uptime", proc_net_unix="/proc/net/unix"):
        self.dir = npu_dir
        self.run_dir = os.path.join(npu_dir, RUN_DIR) if npu_dir else ""
        self.log = log
        self._popen = popen
        self._kill = kill
        self.sh = sh
        self.linker = linker
        self._now = now
        self._power_mode = power_mode  # callable -> 'auto'|'eco'|'perf', the preset a fresh start begins with
        self._uptime = uptime_path
        self._proc_net_unix = proc_net_unix

    def _p(self, name):
        return os.path.join(self.run_dir, name)

    @property
    def log_path(self):
        return self._p(LOG_FILE)

    def diag_dir(self):
        return self._p("diag")

    def installed(self):
        return bool(self.dir) and read_mode(self.dir) == "android" and os.path.isfile(os.path.join(self.dir, "bin", "fsr4npud"))

    def _read_pid(self, name, marker):
        try:
            with open(self._p(name), encoding="utf-8") as f:
                pid = int(f.read().strip() or "0")
        except (OSError, ValueError):
            return None
        if pid <= 1:
            return None
        try:
            self._kill(pid, 0)
        except OSError:
            return None
        try:
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                cmd = f.read(65536)
        except OSError:
            return pid  # /proc of an Android process may be hidden from the guest: the live pid is all there is
        return pid if marker.encode() in cmd else None

    def supervisor_pid(self):
        return self._read_pid(SUPERVISOR_PID, SUPERVISOR_TAG)

    def daemon_pid(self):
        return self._read_pid(DAEMON_PID, "fsr4npud")

    def last_exit(self):
        """(exit code, unix time) of the daemon's last exit, or (None, None)."""
        try:
            with open(self._p(LAST_EXIT), encoding="utf-8") as f:
                parts = f.read().split()
            return int(parts[0]), int(parts[1]) if len(parts) > 1 else None
        except (OSError, ValueError, IndexError):
            return None, None

    def state(self):
        """systemctl-like word for npu.py: active (daemon up), activating (supervisor between restarts), failed, inactive."""
        if self.daemon_pid():
            return "active"
        if self.supervisor_pid():
            return "activating"
        if self.gave_up():
            return "failed"
        return "inactive"

    def start(self, power_mode=None):
        """Start the supervisor unless it runs. Returns {'ok', 'started', 'pid'|'error'}."""
        if not self.installed():
            return {"ok": False, "error": "not_installed"}
        pid = self.supervisor_pid()
        if pid:
            return {"ok": True, "started": False, "pid": pid}
        for p in (self.sh, self.linker):
            if not os.path.exists(p):
                return {"ok": False, "error": f"missing:{p}"}
        if power_mode is None and self._power_mode is not None:
            try:
                power_mode = self._power_mode()
            except Exception:
                power_mode = None
        try:
            os.makedirs(self.run_dir, exist_ok=True)
            for stale in (STOP_FILE, DAEMON_PID, GAVE_UP, LAST_EXIT):
                try:
                    os.unlink(self._p(stale))
                except FileNotFoundError:
                    pass
            logf = open(self._p(LOG_FILE), "ab", buffering=0)
        except OSError as e:
            return {"ok": False, "error": f"run_dir:{e}"}
        try:
            proc = self._popen(
                [self.sh, "-c", supervisor_script(self.linker), SUPERVISOR_TAG],
                cwd=self.dir, env=_android_env(power_mode), stdin=subprocess.DEVNULL, stdout=logf, stderr=logf,
                start_new_session=True, close_fds=True,
            )
        except OSError as e:
            return {"ok": False, "error": f"spawn:{e}"}
        finally:
            logf.close()
        # The Android shell writes supervisor.pid only after it starts. Returning
        # before that file exists makes the install wait decide the daemon exited.
        deadline = time.monotonic() + 5.0
        while True:
            if self.supervisor_pid():
                self.log(f"npu_android: supervisor started (pid {getattr(proc, 'pid', '?')})")
                return {"ok": True, "started": True, "pid": getattr(proc, "pid", None)}
            poll = getattr(proc, "poll", None)
            if callable(poll) and poll() is not None:
                return {"ok": False, "error": "supervisor_exited"}
            if time.monotonic() >= deadline:
                return {"ok": False, "error": "supervisor_did_not_start"}
            time.sleep(0.05)

    def stop(self, timeout=6.0):
        """Ask the supervisor and the daemon to end (stop file + SIGTERM), SIGKILL what is left after timeout."""
        if not self.run_dir:
            return {"ok": True, "stopped": False}
        try:
            os.makedirs(self.run_dir, exist_ok=True)
            open(self._p(STOP_FILE), "w").close()
        except OSError:
            pass
        pids = [p for p in (self.daemon_pid(), self.supervisor_pid()) if p]
        for pid in pids:
            try:
                self._kill(pid, signal.SIGTERM)
            except OSError:
                pass
        deadline = self._now() + timeout
        while self._now() < deadline and (self.daemon_pid() or self.supervisor_pid()):
            time.sleep(0.2)
        for pid in (self.daemon_pid(), self.supervisor_pid()):
            if pid:
                try:
                    self._kill(pid, signal.SIGKILL)
                except OSError:
                    pass
        for name in (SUPERVISOR_PID, DAEMON_PID):
            try:
                os.unlink(self._p(name))
            except FileNotFoundError:
                pass
            except OSError:
                pass
        return {"ok": True, "stopped": bool(pids)}

    def restart(self, power_mode=None):
        self.stop()
        try:
            os.unlink(self._p(STOP_FILE))
        except OSError:
            pass
        return self.start(power_mode=power_mode)

    def gave_up(self):
        """The supervisor stopped on its own (exit 2/4 or a crash loop) during this boot."""
        try:
            with open(self._p(GAVE_UP), encoding="utf-8") as f:
                t = int(f.read().strip() or "0")
        except FileNotFoundError:
            return False
        except (OSError, ValueError):
            return True
        try:
            with open(self._uptime, encoding="utf-8") as f:
                boot = self._now() - float(f.read().split()[0])
        except (OSError, ValueError, IndexError):
            return True
        return t >= boot

    def foreign_daemon(self):
        """Another fsr4npud already serves (DroidDeck's own :npu bridge): ours could not bind its sockets."""
        if self.daemon_pid():
            return False
        try:
            with open(self._proc_net_unix, encoding="utf-8", errors="replace") as f:
                return "@fsr4npud_" in f.read()
        except OSError:
            return False

    def ensure_running(self, power_mode=None):
        """Start the supervisor after a reboot or a session restart; not after a stop, nor after it gave up this boot."""
        if not self.installed() or self.supervisor_pid():
            return False
        if os.path.exists(self._p(STOP_FILE)) or self.gave_up() or self.foreign_daemon():
            return False
        return bool(self.start(power_mode=power_mode).get("started"))

    def set_selfcheck(self, mode):
        """'auto' | 'fg_only' | 'off' (FSR4NPUD_SELFCHECK, the systemd drop-in of the other packages), then restart."""
        want = mode if mode in ("fg_only", "off") else "auto"
        os.makedirs(self.run_dir, exist_ok=True)
        path = self._p(SELFCHECK_ENV)
        if want == "auto":
            try:
                os.unlink(path)
            except FileNotFoundError:
                pass
        else:
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write(f"export FSR4NPUD_SELFCHECK={want}\n")
        try:
            os.unlink(self._p(LAST_EXIT))
        except OSError:
            pass
        self.restart()
        return want

    def get_selfcheck(self):
        try:
            with open(self._p(SELFCHECK_ENV), encoding="utf-8") as f:
                txt = f.read()
        except OSError:
            return "auto"
        if "FSR4NPUD_SELFCHECK=off" in txt:
            return "off"
        if "FSR4NPUD_SELFCHECK=fg_only" in txt:
            return "fg_only"
        return "auto"
