"""Vela MetalFX: AMD FSR 4 for macOS games that run through Machlator (armadaOS's "Machlator (macOS arm64)" Steam
compatibility tool).

Machlator answers a macOS game's MetalFX temporal scaler with AMD FSR 3.1 (eight compute passes of its own). The Vulkan
layer VK_LAYER_VELA_mtlfx (mtlfx-layer/ in the repository; assets/mtlfx/libVkLayer_VELA_mtlfx.so here) finds those passes
and records Vela's FSR 4 provider in their place: on the Hexagon NPU with VK_LAYER_VELA_npu, on the GPU otherwise. Nothing
in Machlator or in the game folder changes.

What this module does:
  - is_mac(appid): the game runs with the compatibility tool "machlator" (Steam's CompatToolMapping)
  - the layer's manifest in ~/.local/share/vulkan/implicit_layer.d (VkLayer_VELA_mtlfx.json, absolute path to the plugin's
    .so; it loads only with VELA_MTLFX=1), removed at uninstall
  - the FSR 4 assets the provider reads (FSR4_VK_ASSET_ROOT): assets/mtlfx/fsr411.tar.xz (7 MB, 173 MB unpacked), unpacked
    once into <settings>/mtlfx/fsr4-assets when a game is first set to FSR 4
  - per game <kits>/<appid>/metalfx.json {"on", "mode", "env"}: vela-launch (vela_launch.metalfx_env) adds "env" to the game's
    environment at start, so the game's Steam launch options are not touched (the Armada wrapper runs vela-launch)
  - Off while the game runs: the layer's off file (VELA_MTLFX_OFF_FILE) is written, FSR 3.1 is back on the next frame; the
    mode is FSR 4 again when the file goes. FSR 4 / FSR 4 Fast take effect at the game's next start.
  - status: the layer's log of the game (<settings>/mtlfx/layer-<appid>.log)

Pure standard library.
"""
import json
import os
import re
import tarfile
import time

import sgsr3

TOOL = "machlator"
MODES = ("off", "fsr4", "fsr4fast")
LAYER_NAME = "VK_LAYER_VELA_mtlfx"
MANIFEST = "VkLayer_VELA_mtlfx.json"
LIB = "libVkLayer_VELA_mtlfx.so"
PROVIDER = "amd_fidelityfx_upscaler_vk.so"
PACK = "fsr411.tar.xz"
PACK_DIR = "fsr411"
LOG_TAIL = 64 * 1024

_RX_TIME = re.compile(r"^\[(\d\d):(\d\d):(\d\d)\.\d+ vela-mtlfx\] (.*)$")


class MetalFX:
    def __init__(self, assets_dir, home, settings_dir, kits_dir, log=print):
        self.assets = assets_dir                                   # <plugin>/assets/mtlfx
        self.home = home
        self.dir = os.path.join(settings_dir, "mtlfx")
        self.kits = kits_dir                                       # vela-launch's kits folder
        self.layer_dir = os.path.join(home, ".local", "share", "vulkan", "implicit_layer.d")
        self.log = log
        self._tools = (0.0, {})

    # -- what is there

    def available(self):
        return all(os.path.isfile(os.path.join(self.assets, f)) for f in (LIB, PROVIDER, PACK))

    def asset_root(self):
        return os.path.join(self.dir, "fsr4-assets")

    def pack_ready(self):
        return os.path.isfile(os.path.join(self.asset_root(), ".unpacked"))

    def compat_tool(self, appid):
        now = time.monotonic()
        if now - self._tools[0] > 10:  # (config.vdf is small, but the panel asks every 1.5 s)
            try:
                self._tools = (now, sgsr3.compat_tools(self.home))
            except Exception as e:  # never in the way of the panel
                self.log(f"metalfx: compat tools: {e}")
                self._tools = (now, {})
        return self._tools[1].get(str(appid))

    def is_mac(self, appid):
        return (self.compat_tool(appid) or "").lower() == TOOL

    # -- the layer's manifest

    def _manifest(self):
        return {
            "file_format_version": "1.2.0",
            "layer": {
                "name": LAYER_NAME,
                "type": "GLOBAL",
                "library_path": os.path.join(self.assets, LIB),
                "api_version": "1.3.275",
                "implementation_version": "1",
                "description": "Vela MetalFX: AMD FSR 4 in place of the FSR 3.1 that Machlator runs for a macOS game's "
                               "MetalFX temporal scaler",
                "functions": {"vkGetInstanceProcAddr": "vml_vkGetInstanceProcAddr",
                              "vkGetDeviceProcAddr": "vml_vkGetDeviceProcAddr"},
                "enable_environment": {"VELA_MTLFX": "1"},
                "disable_environment": {"DISABLE_VELA_MTLFX": "1"},
            },
        }

    def sync_manifest(self):
        """The manifest while the layer ships and some game is set to FSR 4; gone otherwise. True: it is in place."""
        path = os.path.join(self.layer_dir, MANIFEST)
        want = self.available() and any(k.get("on") for k in self._kits().values())
        if not want:
            if os.path.exists(path):
                os.remove(path)
                self.log(f"metalfx: manifest removed ({path})")
            return False
        text = json.dumps(self._manifest(), indent=2) + "\n"
        try:
            with open(path, encoding="utf-8") as f:
                if f.read() == text:
                    return True
        except OSError:
            pass
        os.makedirs(self.layer_dir, exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, path)
        self.log(f"metalfx: manifest written ({path})")
        return True

    def manifest_out(self):
        path = os.path.join(self.layer_dir, MANIFEST)
        if os.path.exists(path):
            os.remove(path)
            self.log(f"metalfx: manifest removed at uninstall ({path})")
            return True
        return False

    # -- the FSR 4 assets

    def unpack(self):
        """assets/mtlfx/fsr411.tar.xz -> <settings>/mtlfx/fsr4-assets/fsr411 (once; again when the pack changes)."""
        root = self.asset_root()
        pack = os.path.join(self.assets, PACK)
        st = os.stat(pack)
        stamp = f"{st.st_size} {int(st.st_mtime)}"
        mark = os.path.join(root, ".unpacked")
        try:
            with open(mark, encoding="utf-8") as f:
                if f.read().strip() == stamp:
                    return root
        except OSError:
            pass
        tmp = root + ".tmp"
        if os.path.isdir(tmp):
            _rmtree(tmp)
        os.makedirs(tmp)
        t0 = time.monotonic()
        with tarfile.open(pack, "r:xz") as tar:
            for m in tar.getmembers():  # only plain files and folders under fsr411/
                name = os.path.normpath(m.name)
                if name.startswith("..") or os.path.isabs(name) or not (name == PACK_DIR or name.startswith(PACK_DIR + os.sep)):
                    raise ValueError(f"{PACK}: unexpected member {m.name}")
                if not (m.isfile() or m.isdir()):
                    raise ValueError(f"{PACK}: {m.name} is not a file")
            tar.extractall(tmp, filter="data") if hasattr(tarfile, "data_filter") else tar.extractall(tmp)
        with open(os.path.join(tmp, ".unpacked"), "w", encoding="utf-8") as f:
            f.write(stamp + "\n")
        if os.path.isdir(root):
            _rmtree(root)
        os.replace(tmp, root)
        self.log(f"metalfx: FSR 4 assets unpacked into {root} ({time.monotonic() - t0:.1f} s)")
        return root

    # -- per game

    def _kit_path(self, appid):
        return os.path.join(self.kits, str(appid), "metalfx.json")

    def _kits(self):
        out = {}
        try:
            names = os.listdir(self.kits)
        except OSError:
            return out
        for name in names:
            k = self.read(name)
            if k:
                out[name] = k
        return out

    def read(self, appid):
        try:
            with open(self._kit_path(appid), encoding="utf-8") as f:
                k = json.load(f)
            return k if isinstance(k, dict) else None
        except (OSError, ValueError):
            return None

    def mode(self, appid):
        k = self.read(appid)
        return k.get("mode", "fsr4") if k and k.get("on") else "off"

    def _paths(self, appid):
        return {"log": os.path.join(self.dir, f"layer-{appid}.log"), "off": os.path.join(self.dir, f"off-{appid}"),
                "provider_log": os.path.join(self.dir, f"provider-{appid}.log")}

    def _env(self, appid, mode, npu):
        p = self._paths(appid)
        env = {"VELA_MTLFX": "1", "VELA_MTLFX_LOG": p["log"], "VELA_MTLFX_OFF_FILE": p["off"],
               "FSR4_VK_ASSET_ROOT": self.asset_root(), "FSR4_VK_LOG": "1", "FSR4_VK_LOG_PATH": p["provider_log"]}
        if npu:
            env["VELA_NPU"] = "1"  # VK_LAYER_VELA_npu: the FSR 4 network on the Hexagon NPU (GPU when it cannot)
        if mode == "fsr4fast":
            env["VELA_FAST"] = "1"
        return env

    def set_mode(self, appid, mode, running=False, npu=True):
        """Off / FSR 4 / FSR 4 Fast for a macOS game. Returns the status."""
        if mode not in MODES:
            raise ValueError(f"unknown mode {mode}")
        appid = str(appid)
        p = self._paths(appid)
        os.makedirs(self.dir, exist_ok=True)
        if mode == "off":
            if running and self.read(appid):
                with open(p["off"], "w", encoding="utf-8") as f:  # FSR 3.1 from the next frame, in this run
                    f.write("off\n")
            path = self._kit_path(appid)
            if os.path.exists(path):
                os.remove(path)
        else:
            if not self.is_mac(appid):
                raise ValueError("not a macOS game (its compatibility tool is not Machlator)")
            if not self.available():
                raise ValueError("this Vela build has no MetalFX layer (assets/mtlfx)")
            self.unpack()
            if os.path.exists(p["off"]):
                os.remove(p["off"])  # a run that was turned off goes back to FSR 4
            kit = {"on": True, "mode": mode, "env": self._env(appid, mode, npu), "time": int(time.time())}
            os.makedirs(os.path.dirname(self._kit_path(appid)), exist_ok=True)
            tmp = self._kit_path(appid) + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(kit, f, indent=2)
            os.replace(tmp, self._kit_path(appid))
        self.sync_manifest()
        self.log(f"metalfx: {appid} -> {mode}")
        return self.status(appid, running)

    def status(self, appid, running=False, run_since=None):
        appid = str(appid)
        mac = self.is_mac(appid)
        out = {"mac": mac, "available": self.available(), "mode": self.mode(appid) if mac else "off",
               "off_now": os.path.exists(self._paths(appid)["off"]), "state": None, "detail": None, "npu": None,
               "sizes": None}
        if not mac:
            return out
        out.update(log_summary(self._paths(appid)["log"], since=run_since if running else None))
        if not running:
            out["state"] = None
        return out


def log_summary(path, since=None):
    """The layer's log of this run: state "waiting" (no MetalFX frame yet), "fsr4" (FSR 4 records frames), "fsr3" (the
    passes stay Machlator's FSR 3.1, detail says why), "off" (the off file), "no_device" (the device could not take FSR 4)."""
    out = {"state": None, "detail": None, "npu": None, "sizes": None}
    try:
        st = os.stat(path)
    except OSError:
        return out
    if since and st.st_mtime < since:
        return out
    with open(path, "rb") as f:
        if st.st_size > LOG_TAIL:
            f.seek(st.st_size - LOG_TAIL)
        lines = f.read().decode("utf-8", "replace").splitlines()
    # this run: from the last "device created" line on
    start = max((i for i, l in enumerate(lines) if "device created" in l), default=0)
    state, detail, npu, sizes = "waiting", None, None, None
    for l in lines[start:]:
        m = _RX_TIME.match(l)
        msg = m.group(4) if m else l
        if "device created" in msg and "no FSR 4" in msg:
            state = "no_device"
        elif msg.startswith("FSR 4 cannot run") or msg.startswith("the FSR 4 provider cannot"):
            state, detail = "no_device", msg
        elif "Vela NPU requested" in msg:
            npu = True
        elif msg.startswith("FSR 4: "):
            state = "fsr4"
            sm = re.search(r"(\d+x\d+) -> (\d+x\d+)", msg)
            sizes = f"{sm.group(1)} → {sm.group(2)}" if sm else None
        elif "FSR 3.1 kept: off" in msg:
            state, detail = "off", None
        elif "FSR 3.1 kept:" in msg or "refused" in msg or "was not made" in msg or "did not load" in msg:
            state, detail = "fsr3", msg.split(": ", 1)[-1] if "kept:" in msg else msg
    out.update({"state": state, "detail": detail, "npu": npu, "sizes": sizes})
    return out


def _rmtree(path):
    for root, dirs, files in os.walk(path, topdown=False):
        for f in files:
            os.remove(os.path.join(root, f))
        for d in dirs:
            p = os.path.join(root, d)
            os.rmdir(p) if not os.path.islink(p) else os.remove(p)
    os.rmdir(path)
