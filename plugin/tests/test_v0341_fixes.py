"""Unit tests and static source guards for Vela v0.34.1 fixes."""
import importlib.util
import json
import os
import re
import sys
import types
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
PLUGIN_DIR = os.path.join(HERE, "..")
REPO_R0101 = os.path.join(PLUGIN_DIR, "..")
PY_MODS = os.path.join(PLUGIN_DIR, "py_modules")
I18N_DIR = os.path.join(PLUGIN_DIR, "src", "i18n")
if PY_MODS not in sys.path:
    sys.path.insert(0, PY_MODS)

import vela_launch  # noqa: E402

EXPECTED_LOCALES = ["de", "en", "es", "fr", "ja", "ko", "pt-BR", "ru", "uk", "zh-CN", "zh-TW"]


def _load_main_module():
    fake_logger = types.SimpleNamespace(
        info=lambda *a, **kw: None,
        warning=lambda *a, **kw: None,
        error=lambda *a, **kw: None,
        exception=lambda *a, **kw: None,
    )
    fake_decky = types.SimpleNamespace(
        logger=fake_logger,
        DECKY_PLUGIN_SETTINGS_DIR="",
        DECKY_USER_HOME="",
    )
    prev = sys.modules.get("decky")
    sys.modules["decky"] = fake_decky
    try:
        spec = importlib.util.spec_from_file_location("_vela_main_v0341", os.path.join(PLUGIN_DIR, "main.py"))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod, fake_decky
    finally:
        if prev is None:
            sys.modules.pop("decky", None)
        else:
            sys.modules["decky"] = prev


class TestWindowsLaunchDetection(unittest.TestCase):
    def test_windows_launch_matrix(self):
        cases = [
            (["/opt/armada-proton/proton", "waitforexitandrun", "/games/Lies of P/LOP.exe"], True),
            (["/home/u/.steam/compatibilitytools.d/proton-cachyos/proton", "run", "/games/foo"], True),
            (["/home/u/.local/share/Steam/steamapps/common/Proton - Experimental/proton", "run", "/games/foo"], True),
            (["/opt/proton-experimental/runner", "foo"], True),
            (["wine", "C:\\Games\\Game.exe"], True),
            (["/usr/bin/wine64", "/games/foo"], True),
            (["/usr/lib/wine/wine-preloader", "/games/foo"], True),
            (["/usr/lib/wine/wine64-preloader", "/games/foo"], True),
            (["/games/LiesOfP/LOP.EXE"], True),
            (["/opt/custom-runner", "waitforexitandrun", "/games/foo"], True),
            (["/home/u/.local/share/Steam/compatibilitytools.d/machlator/machlator", "waitforexitandrun", "/games/LOP.exe"], False),
            (["/usr/bin/machlator", "run", "game.exe"], False),
            (["C:\\tools\\machlator-nightly\\run.exe"], False),
            (["/games/celeste/Celeste.bin.x86_64"], False),
            (["/usr/bin/env", "FOO=1", "/games/native_binary"], False),
            ([], False),
        ]
        for args, expected in cases:
            with self.subTest(args=args):
                self.assertEqual(vela_launch._is_windows_launch(args), expected)


class TestMainClearsStaleMetalFx(unittest.TestCase):
    def _make_plugin_stub(self, *, is_mac, mfx_on, mfx_raises=None):
        set_mode_calls = []

        class FakeMfx:
            def is_mac(self, appid):
                return is_mac

            def read(self, appid):
                return {"on": True, "mode": "fsr4"} if mfx_on else None

            def set_mode(self, appid, mode, running=False):
                set_mode_calls.append((appid, mode, running))
                if mfx_raises is not None:
                    raise mfx_raises

        class FakeS3:
            def scan(self, appid, fresh=True):
                return {"appid": appid, "install_dir": "/games/foo", "inputs": ["DLSS"]}

            def status(self, appid, **kw):
                return {"installed": True, "opts": {}, "available": True}

            def get_nvidia_spoof(self, appid):
                return "auto"

        class FakeAg:
            def status(self, appid, scan, running, **kw):
                return {"installed": False, "available": False}

        class FakeLive:
            def get(self, appid):
                return {}

            def set(self, appid, val):
                pass

        class FakeNpu:
            def status(self, appid):
                return {"ready": True}

        stub = types.SimpleNamespace(
            mfx=FakeMfx(),
            s3=FakeS3(),
            ag=FakeAg(),
            live=FakeLive(),
            npu=FakeNpu(),
            npu_extra=None,
            advisor=None,
            _win_restart=set(),
            _ac_override=lambda appid: False,
            _check=lambda appid, scan, s3, ag, lo: {"kind": "fsr4", "vulkan": False},
            _default_model=lambda *a: "fsr4",
            _models=lambda *a: [("fsr4", True)],
            _launch_keep=lambda appid, launch, vk: launch,
        )
        return stub, set_mode_calls

    def test_clears_stale_metalfx_for_non_machlator_game(self):
        main_mod, fake_decky = _load_main_module()
        stub, calls = self._make_plugin_stub(is_mac=False, mfx_on=True)
        with mock.patch.object(main_mod.gameutil, "running_appids", return_value=set()):
            out = main_mod.Plugin._apply_model_opts(stub, "1627720", "fsr4", "%command%", "Default")
        self.assertEqual(out["model"], "fsr4")
        self.assertEqual(calls, [("1627720", "off", False)])

    def test_leaves_metalfx_untouched_for_machlator_game(self):
        main_mod, _ = _load_main_module()
        stub, calls = self._make_plugin_stub(is_mac=True, mfx_on=True)
        with mock.patch.object(main_mod.gameutil, "running_appids", return_value=set()):
            out = main_mod.Plugin._apply_model_opts(stub, "870780", "fsr4", "%command%", "Default")
        self.assertEqual(out["model"], "fsr4")
        self.assertEqual(calls, [])

    def test_clear_stale_metalfx_exception_only_warns(self):
        main_mod, fake_decky = _load_main_module()
        warnings = []
        fake_decky.logger.warning = lambda msg: warnings.append(msg)
        stub, calls = self._make_plugin_stub(is_mac=False, mfx_on=True, mfx_raises=OSError("boom"))
        with mock.patch.object(main_mod, "decky", fake_decky), \
             mock.patch.object(main_mod.gameutil, "running_appids", return_value=set()):
            out = main_mod.Plugin._apply_model_opts(stub, "1627720", "fsr4", "%command%", "Default")
        self.assertEqual(out["model"], "fsr4")
        self.assertEqual(calls, [("1627720", "off", False)])
        self.assertTrue(any("1627720" in w and "boom" in w for w in warnings), warnings)


class TestV0341I18n(unittest.TestCase):
    def test_latency_notes_all_locales(self):
        for loc in EXPECTED_LOCALES:
            path = os.path.join(I18N_DIR, f"{loc}.json")
            with open(path, encoding="utf-8") as f:
                data = json.load(f)
            zl = data.get("npu_extra.fg.latZerolagNote", "")
            buf = data.get("npu_extra.fg.latBufferedNote", "")
            self.assertTrue(isinstance(zl, str) and zl.strip(), f"{loc} empty latZerolagNote")
            self.assertTrue(isinstance(buf, str) and buf.strip(), f"{loc} empty latBufferedNote")
            if loc == "en":
                self.assertIn("extrapolation", zl.lower())
                self.assertIn("interpolation", buf.lower())
            elif loc == "ru":
                self.assertIn("экстраполяция", zl.lower())
                self.assertIn("интерполяция", buf.lower())


class TestV0341StaticGuards(unittest.TestCase):
    def test_npufg_layer_guards(self):
        path = os.path.join(REPO_R0101, "npu-layer", "npufg", "vela_mlfifg_layer.cpp")
        with open(path, encoding="utf-8") as f:
            src = f.read()
        for needle in (
            "allowZlFps288Live && s->zlHighFpsLatched",
            "std::atomic<bool> packInFlight",
            "attFinalLayouts",
            "hudAutoExhausted",
            "stalledSlices",
            "presentTimingActive",
            "npuOverBudget",
            "if (stopNow)",
        ):
            self.assertIn(needle, src, f"missing {needle} in vela_mlfifg_layer.cpp")

    def test_install_script_guards(self):
        path = os.path.join(REPO_R0101, "npu", "install-vela-npu.sh")
        with open(path, encoding="utf-8") as f:
            src = f.read()
        for needle in (
            "_live_npud_pids",
            "/run/user/*/bus",
            "vela-npu-listener.service",
        ):
            self.assertIn(needle, src, f"missing {needle} in install-vela-npu.sh")

    def test_qnn_soc_compat_guards(self):
        path = os.path.join(REPO_R0101, "npu", "src", "qnn_soc_compat.h")
        with open(path, encoding="utf-8") as f:
            src = f.read()
        for needle in ("732", "733", "qcom,eliza", "retroidpocket,duo", '"519"'):
            self.assertIn(needle, src, f"missing {needle} in qnn_soc_compat.h")
        # Ensure 733 is not listed as a code case inside isNativeQnnSocId()
        idx = src.find("isNativeQnnSocId")
        self.assertNotEqual(idx, -1, "isNativeQnnSocId not found")
        brace_open = src.find("{", idx)
        brace_close = src.find("}", brace_open)
        body = src[brace_open:brace_close + 1]
        body_no_comments = re.sub(r"//.*|/\*[\s\S]*?\*/", "", body)
        self.assertNotIn("733", body_no_comments, "733 must not be in isNativeQnnSocId()")


if __name__ == "__main__":
    unittest.main()
