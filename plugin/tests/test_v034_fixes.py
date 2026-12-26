"""Unit tests for Vela v0.34 community fixes and npusr/npufg controls."""
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
PY_MODS = os.path.join(HERE, "..", "py_modules")
sys.path.insert(0, PY_MODS)

import live
import npu_extra
import profiles
import sgsr3


class TestV034Fixes(unittest.TestCase):
    def test_fast_grid_includes_1080_and_900(self):
        self.assertEqual(live.FAST_GRID, (0, 1080, 900, 810, 720, 648, 540))
        self.assertEqual(live.clean({"fastgrid": 1080}), {"fastgrid": 1080})
        self.assertEqual(live.clean({"fastgrid": 900}), {"fastgrid": 900})

    def test_profiles_re9_and_pragmata_fresh_views(self):
        self.assertTrue(profiles.fresh_views("4459100"))
        self.assertTrue(profiles.fresh_views("3357650"))
        self.assertFalse(profiles.fresh_views("9999999"))

    def test_ratio_override_ini_values(self):
        base = sgsr3.ini_values({"appid": "999999", "exe": "game.exe", "inputs": ["DLSS"]})
        self.assertEqual(base.get(("UpscaleRatio", "UpscaleRatioOverrideEnabled")), "false")
        self.assertEqual(base.get(("UpscaleRatio", "UpscaleRatioOverrideValue")), "auto")
        game_ov = sgsr3.ini_values({"appid": "999999", "exe": "game.exe", "inputs": ["DLSS"], "ratio_override": "game"})
        self.assertEqual(game_ov.get(("UpscaleRatio", "UpscaleRatioOverrideEnabled")), "false")
        self.assertEqual(game_ov.get(("UpscaleRatio", "UpscaleRatioOverrideValue")), "auto")
        ov = sgsr3.ini_values({"appid": "999999", "exe": "game.exe", "inputs": ["DLSS"], "ratio_override": "2.0"})
        self.assertEqual(ov.get(("UpscaleRatio", "UpscaleRatioOverrideEnabled")), "true")
        self.assertEqual(ov.get(("UpscaleRatio", "UpscaleRatioOverrideValue")), "2.0")

    def test_fresh_views_and_ratio_override_persistence(self):
        with tempfile.TemporaryDirectory() as td:
            home = os.path.join(td, "home")
            settings = os.path.join(td, "settings")
            assets = os.path.join(td, "assets", "sgsr3")
            sa = os.path.join(home, ".local", "share", "Steam", "steamapps")
            gdir = os.path.join(sa, "common", "FVTest")
            os.makedirs(os.path.join(assets, "dittosr"), exist_ok=True)
            os.makedirs(gdir, exist_ok=True)
            os.makedirs(settings, exist_ok=True)
            with open(os.path.join(sa, "appmanifest_4459100.acf"), "w", encoding="utf-8") as f:
                f.write('"AppState"\n{\n\t"appid"\t"4459100"\n\t"name"\t"RE9"\n\t"installdir"\t"FVTest"\n}\n')
            with open(os.path.join(gdir, "re9demo.exe"), "wb") as f:
                f.write(b"MZ" + b"d3d12.dll\x00nvsdk_ngx_d3d12_init\x00" + b"\x00" * (1536 * 1024))
            with open(os.path.join(assets, "OptiScaler.dll"), "wb") as f:
                f.write(b"OPTI")
            with open(os.path.join(assets, "OptiScaler.ini"), "w", encoding="utf-8") as f:
                f.write("[Spoofing]\nDxgi=auto\n")
            for fn in (sgsr3.FSR4VK, sgsr3.FFX_DLL, "OptiPatcher.asi"):
                with open(os.path.join(assets, fn), "wb") as f:
                    f.write(b"BIN")
            with open(os.path.join(assets, "VERSION.json"), "w", encoding="utf-8") as f:
                json.dump({"dll": "test", "fsr3_live": True}, f)

            s3 = sgsr3.Sgsr3(assets, home, settings, log=lambda *_: None)
            self.assertEqual(s3.get_fresh_views("4459100"), "auto")
            self.assertTrue(s3.effective_fresh_views("4459100"))
            s3.set_fresh_views("4459100", "off")
            self.assertFalse(s3.effective_fresh_views("4459100"))
            s3.set_ratio_override("4459100", "1.7")
            self.assertEqual(s3.get_ratio_override("4459100"), "1.7")
            s3.set_nvidia_spoof("4459100", "off")
            self.assertEqual(s3.get_fresh_views("4459100"), "off")
            self.assertEqual(s3.get_ratio_override("4459100"), "1.7")
            with self.assertRaises(ValueError):
                s3.set_fresh_views("4459100", "invalid")
            with self.assertRaises(ValueError):
                s3.set_ratio_override("4459100", "9.9")

    def test_deblock_auto_and_depth_guide_controls(self):
        self.assertEqual(npu_extra.SR_DEBLOCK_LEVELS, (0, 1, 2, 3, 4))
        self.assertEqual(npu_extra.normalize_sr_deblock(4), 4)
        self.assertEqual(npu_extra.normalize_fg_depth_guide("auto"), "auto")
        self.assertEqual(npu_extra.normalize_fg_depth_guide(1), "on")
        self.assertEqual(npu_extra.normalize_fg_depth_guide(0), "off")
        self.assertEqual(npu_extra.depth_guide_ini("off"), "0")
        self.assertEqual(npu_extra.depth_guide_ini("on"), "1")
        self.assertEqual(npu_extra.depth_guide_ini("auto"), "2")

        with tempfile.TemporaryDirectory() as td:
            assets = os.path.join(td, "assets")
            home = os.path.join(td, "home")
            settings = os.path.join(td, "settings")
            live_dir = os.path.join(td, "live")
            os.makedirs(assets, exist_ok=True)
            for fn in (npu_extra.SR_LIB, npu_extra.SR_MANIFEST, npu_extra.FG_LIB, npu_extra.FG_MANIFEST):
                with open(os.path.join(assets, fn), "wb") as f:
                    f.write(b"{}")
            nx = npu_extra.NpuExtra(assets, home, settings, live_dir=live_dir, log=lambda *_: None)
            lo = nx.apply("1234", "%command%", sr="cunny", sr_deblock=4, fg=True, fg_depth_guide="auto")
            self.assertIn("VELA_NPUSR_DEBLOCK=4", lo)
            self.assertIn("VELA_NPUFG_DEPTH_GUIDE=2", lo)
            with open(nx.live_sr_path("1234"), encoding="utf-8") as f:
                self.assertIn("deblock=4\n", f.read())
            with open(nx.live_fg_path("1234"), encoding="utf-8") as f:
                self.assertIn("depth_guide=2\n", f.read())
            st = nx.status("1234", launch_options=lo)
            self.assertEqual(st["sr_deblock"], 4)
            self.assertEqual(st["fg_depth_guide"], "auto")

            lo2 = nx.apply("1234", lo, fg_depth_guide="off")
            self.assertNotIn("VELA_NPUFG_DEPTH_GUIDE=", lo2)
            with open(nx.live_fg_path("1234"), encoding="utf-8") as f:
                self.assertIn("depth_guide=0\n", f.read())

    def test_main_nvidia_spoof_off_and_timeout_guards(self):
        with open(os.path.join(HERE, "..", "main.py"), encoding="utf-8") as f:
            main_src = f.read()
        self.assertIn('self.s3.get_nvidia_spoof(appid) != "off"', main_src)
        with open(os.path.join(HERE, "..", "..", "npu", "units", "vela-npu.service"), encoding="utf-8") as f:
            svc_src = f.read()
        self.assertIn("TimeoutStartSec=180", svc_src)
        with open(os.path.join(HERE, "..", "py_modules", "npu_updater.py"), encoding="utf-8") as f:
            upd_src = f.read()
        self.assertIn("TimeoutStartSec=180", upd_src)
        self.assertIn("timeout=180", upd_src)
        self.assertIn("timeout=120", upd_src)
        self.assertIn('["systemctl", "--user", "stop", "vela-npu.service"]', upd_src)
        self.assertIn("SIGKILL", upd_src)
        inst_path = os.path.join(HERE, "..", "..", "npu", "install-vela-npu.sh")
        with open(inst_path, "rb") as f:
            inst_bytes = f.read()
        self.assertNotIn(b"\r", inst_bytes)
        inst_src = inst_bytes.decode("utf-8")
        self.assertNotIn("/usr/lib/firmware/qcom/sm8550/ayn/cdsp.mbn", inst_src)
        self.assertIn("systemctl --user stop vela-npu.service", inst_src)
        self.assertIn("_live_npud_pids", inst_src)
        self.assertIn("kill -KILL $pids", inst_src)

    def test_npu_reliability_and_anti_thrash_guards(self):
        with open(os.path.join(HERE, "..", "..", "npu-layer", "npufg", "vela_mlfifg_layer.cpp"), encoding="utf-8") as f:
            fg_src = f.read()
        self.assertIn("waitNpuInterruptible", fg_src)
        self.assertIn("timeoutMs < 30000", fg_src)
        self.assertIn("npuFaultLatched", fg_src)
        self.assertIn("npuSessionFaults >= 4", fg_src)
        self.assertIn("isNpuExactSockListening", fg_src)
        self.assertIn("lastStackedSwapMs", fg_src)
        with open(os.path.join(HERE, "..", "..", "npu", "src", "fsr4npud.cpp"), encoding="utf-8") as f:
            npud_src = f.read()
        self.assertIn("sched_setaffinity(0, sizeof all, &all)", npud_src)
        self.assertIn("setpriority(PRIO_PROCESS, 0, 10)", npud_src)
        self.assertIn("wantHiprio", fg_src)
        with open(os.path.join(HERE, "..", "..", "npu", "src", "fsr4npu.c"), encoding="utf-8") as f:
            cli_src = f.read()
        self.assertIn("m.type == M_DONE && m.status == S_OK", cli_src)


if __name__ == "__main__":
    unittest.main()
