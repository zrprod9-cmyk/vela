"""Universal Any-Game NPU Upscaler (VK_LAYER_VELA_npusr) and Live 2x AMD FSR 4 ML FrameGen (VK_LAYER_VELA_npufg).

Both layers are 100% opt-in per game and work independently of OptiScaler / in-game upscalers:
- Universal NPU Upscaler (QuickSRNet QAT INT8 on Hexagon HTP):
    * "off"         : disabled
    * "quality"     : 1.5x (1280x720 -> 1920x1080, VELA_NPUSR=1 VELA_NPUSR_15X=1)
    * "performance" : 2x   (960x540 -> 1920x1080 or 640x360 -> 1280x720, VELA_NPUSR=1)
- AMD FSR 4 ML FrameGen (mlfi_s1 + mlfi_s3 W8A16 on Hexagon HTP + async Adreno warp):
    * False / True  : 2x frame generation (VELA_NPUFG=1 VELA_NPUFG_ASYNC=1 VELA_NPUFG_LIVE_FILE=...)
    * Supports live ON/OFF mid-game via /tmp/vela-live/npufg-<appid>.ini (0ms standby passthrough when fg=0).

Each layer's manifest is synced into ~/.local/share/vulkan/implicit_layer.d and removed cleanly on plugin uninstall.
Steam launch options are edited with launchopts (exact restore on Off).
"""
import json
import os
import re
import subprocess
import threading
import time

import launchopts
import npu

SR_LAYER = "VK_LAYER_VELA_npusr"
SR_LIB = "libVkLayer_VELA_npusr.so"
SR_MANIFEST = "VkLayer_VELA_npusr.json"
SR_INSTALLED_MANIFEST = "VkLayer_VELA_npu_20_sr.json"
SR_CUNNY_HQ_GRAPHS = (
    "cunny_8x32_540_d2s2.bin", "cunny8x32_m15x_720_d2s3.bin",
    "cunny8x32_m2x_600_d2s2.bin", "cunny8x32_m2x_720_d2s2.bin",
    "cunny8x32_m15x_800_d2s3.bin", "cunny8x32_m15x_960_1712_d2s3.bin",
)
SR_CUNNY_HQ_SOCKETS = (
    "fsr4npud_cunny_8x32_540_d2s2", "fsr4npud_cunny8x32_m15x_720_d2s3",
    "fsr4npud_cunny8x32_m2x_600_d2s2", "fsr4npud_cunny8x32_m2x_720_d2s2",
    "fsr4npud_cunny8x32_m15x_800_d2s3", "fsr4npud_cunny8x32_m15x_960_1712_d2s3",
)
SR_CUNNY_GRAPHS = (
    "cunny_m2x_540_d2s2.bin", "cunny_4x32_540_d2s2.bin", "cunny_8x32_540_d2s2.bin",
    "cunny_m2x_360_d2s2.bin", "cunny_m15x_720_d2s3.bin",
    "cunny4x32_m15x_720_d2s3.bin", "cunny8x32_m15x_720_d2s3.bin",
    "cunny4x32_m2x_600_d2s2.bin", "cunny8x32_m2x_600_d2s2.bin",
    "cunny4x32_m15x_800_d2s3.bin", "cunny8x32_m15x_800_d2s3.bin",
    "cunny4x32_m2x_720_d2s2.bin", "cunny8x32_m2x_720_d2s2.bin",
    "cunny_m2x_720_d2s2.bin", "cunny_m2x_800_d2s2.bin",
    "cunny_m15x_960_d2s3_area.bin", "cunny_m15x_960_1712_d2s3.bin",
    "cunny8x32_m15x_960_1712_d2s3.bin",
)
SR_CUNNY_SOCKETS = (
    "fsr4npud_cunny_m2x_540_d2s2", "fsr4npud_cunny_4x32_540_d2s2", "fsr4npud_cunny_8x32_540_d2s2",
    "fsr4npud_cunny_m2x_360_d2s2", "fsr4npud_cunny_m15x_720_d2s3",
    "fsr4npud_cunny4x32_m15x_720_d2s3", "fsr4npud_cunny8x32_m15x_720_d2s3",
    "fsr4npud_cunny4x32_m2x_600_d2s2", "fsr4npud_cunny8x32_m2x_600_d2s2",
    "fsr4npud_cunny4x32_m15x_800_d2s3", "fsr4npud_cunny8x32_m15x_800_d2s3",
    "fsr4npud_cunny4x32_m2x_720_d2s2", "fsr4npud_cunny8x32_m2x_720_d2s2",
    "fsr4npud_cunny_m2x_720_d2s2", "fsr4npud_cunny_m2x_800_d2s2",
    "fsr4npud_cunny_m15x_960_d2s3_area", "fsr4npud_cunny_m15x_960_1712_d2s3",
    "fsr4npud_cunny8x32_m15x_960_1712_d2s3",
)
SR_GRAPHS = SR_CUNNY_GRAPHS + ("qsr_m2x_540_d2s2.bin", "qsr_m2x_360_d2s2.bin", "qsr_m2x_540_qat.bin", "qsr_m2x_360_qat.bin", "qsr_m15x_720_v2.bin", "qsr_m15x_720.bin")
SR_SOCKETS = SR_CUNNY_SOCKETS + ("fsr4npud_qsr_m2x_540_d2s2", "fsr4npud_qsr_m2x_360_d2s2", "fsr4npud_qsr_m2x_540_qat", "fsr4npud_qsr_m2x_360_qat", "fsr4npud_qsr_m15x_720_v2", "fsr4npud_qsr_m15x_720")
SR_ULTRA_GRAPHS = ("sesr_m11_540_d2s2_fast.bin", "sesr_xl_540_aimet_c64.bin", "sesr_xl_540.bin", "qsr_l2x_360_qat.bin")
SR_ULTRA_SOCKETS = ("fsr4npud_sesr_m11_540_d2s2_fast", "fsr4npud_sesr_xl_540_aimet_c64", "fsr4npud_sesr_xl_540", "fsr4npud_qsr_l2x_360_qat")
SR_MODELS = ("off", "enhance", "cunny", "cunny_hq")
SR_LEGACY_MODES = ("off", "quality", "ultra", "performance", "sesr", "qsr")
SR_MODES = ("off", "enhance", "cunny", "cunny_hq", "qsr", "sesr", "quality", "ultra", "performance")
SR_SHARP_LEVELS = (0, 1, 2, 3)
SR_SHARP_DEFAULT = 0
SR_DEBLOCK_LEVELS = (0, 1, 2, 3, 4)
SR_DEBLOCK_DEFAULT = 0
FG_DEPTH_GUIDE_MODES = ("off", "on", "auto")
FG_DEPTH_GUIDE_DEFAULT = "off"
SR_EDGE_AA_LEVELS = (0, 1, 2)
SR_EDGE_AA_DEFAULT = 0
SR_IN_RESES = ("auto", "540p", "600p", "720p", "800p", "960p")
SR_IN_RES_DEFAULT = "auto"
SR_RESOLUTIONS = ("game", "480p", "540p", "600p", "648p", "720p", "800p")
SR_RES_TO_STEAM = {
    "game": "Default",
    "480p": "854x480",
    "540p": "960x540",
    "600p": "960x600",
    "648p": "1152x648",
    "720p": "1280x720",
    "800p": "1280x800",
}
V015_STEAM_RESES = frozenset(v for k, v in SR_RES_TO_STEAM.items() if k != "game")
AUTO_TRI_MODES = ("auto", "on", "off")
STREAMING_APP_HINTS = (
    "moonlight", "chiaki", "pxplay", "xbplay", "greenlight",
    "sunshine", "apollo", "parsec", "steam link", "geforce now", "xcloud",
)
INTENT_PRESETS = ("custom", "endurance", "balanced", "sharpest", "streamboost")
INTENT_PRESET_CFG = {
    "endurance": {
        "sr": "cunny",
        "sr_res": "540p",
        "sr_temporal": False,
        "sr_sharp": 1,
        "sr_edge_aa": 0,
        "sr_deblock": 0,
        "esports_bypass": False,
        "fg": True,
        "fg_mult": 2,
        "fg_quality": "fast",
        "fg_cap": 30,
        "fg_latency": "microlag",
        "fg_crt_beam": False,
    },
    "balanced": {
        "sr": "cunny",
        "sr_res": "720p",
        "sr_temporal": True,
        "sr_sharp": 1,
        "sr_edge_aa": 0,
        "sr_deblock": 0,
        "esports_bypass": False,
        "fg": True,
        "fg_mult": "auto",
        "fg_quality": "quality",
        "fg_cap": 0,
        "fg_latency": "microlag",
        "fg_crt_beam": False,
    },
    "sharpest": {
        "sr": "cunny_hq",
        "sr_res": "720p",
        "sr_temporal": True,
        "sr_sharp": 2,
        "sr_edge_aa": 0,
        "sr_deblock": 0,
        "esports_bypass": False,
        "fg": True,
        "fg_mult": "auto",
        "fg_quality": "ultra",
        "fg_cap": 0,
        "fg_latency": "microlag",
        "fg_crt_beam": False,
    },
    "streamboost": {
        "sr": "cunny",
        "sr_res": "game",
        "sr_temporal": True,
        "sr_sharp": 1,
        "sr_edge_aa": 0,
        "sr_deblock": 2,
        "esports_bypass": False,
        "fg": True,
        "fg_mult": 2,
        "fg_quality": "quality",
        "fg_cap": 0,
        "fg_latency": "zerolag",
        "fg_crt_beam": False,
    },
}

SR_PRESETS = ("custom", "light", "balanced", "sharpest", "streamboost")
SR_PRESET_CFG = {
    "light": {
        "sr": "enhance", "sr_res": "game", "sr_in_res": "auto",
        "sr_temporal": False, "sr_sharp": 1, "sr_edge_aa": 0, "sr_deblock": 0,
    },
    "balanced": {
        "sr": "cunny", "sr_res": "game", "sr_in_res": "auto",
        "sr_temporal": True, "sr_sharp": 1, "sr_edge_aa": 0, "sr_deblock": 0,
    },
    "sharpest": {
        "sr": "cunny_hq", "sr_res": "game", "sr_in_res": "auto",
        "sr_temporal": True, "sr_sharp": 2, "sr_edge_aa": 0, "sr_deblock": 0,
    },
    "streamboost": {
        "sr": "cunny", "sr_res": "game", "sr_in_res": "auto",
        "sr_temporal": True, "sr_sharp": 1, "sr_edge_aa": 0, "sr_deblock": 2,
    },
}

FG_PRESETS = ("custom", "endurance", "balanced", "sharpest", "streamboost")
FG_PRESET_CFG = {
    "endurance": {
        "fg": True, "fg_mult": 2, "fg_quality": "fast", "fg_cap": 30,
        "fg_target_fps": 0, "fg_latency": "microlag", "fg_crt_beam": False, "esports_bypass": False,
    },
    "balanced": {
        "fg": True, "fg_mult": "auto", "fg_quality": "quality", "fg_cap": 0,
        "fg_target_fps": 0, "fg_latency": "microlag", "fg_crt_beam": False, "esports_bypass": False,
    },
    "sharpest": {
        "fg": True, "fg_mult": "auto", "fg_quality": "ultra", "fg_cap": 0,
        "fg_target_fps": 0, "fg_latency": "microlag", "fg_crt_beam": False, "esports_bypass": False,
    },
    "streamboost": {
        "fg": True, "fg_mult": 2, "fg_quality": "quality", "fg_cap": 0,
        "fg_target_fps": 0, "fg_latency": "zerolag", "fg_crt_beam": False, "esports_bypass": False,
    },
}


def normalize_sr_sharp(val):
    """Normalize Universal NPU SR live sharpness (0=Off [default with Pre+Post AA], 1=Low, 2=Medium, 3=High)."""
    if val is None or isinstance(val, bool):
        return SR_SHARP_DEFAULT
    try:
        n = int(val)
    except (TypeError, ValueError):
        return SR_SHARP_DEFAULT
    return n if n in SR_SHARP_LEVELS else SR_SHARP_DEFAULT


def normalize_sr_deblock(val):
    """Normalize StreamBoost stream cleanup level (0=Off, 1=Light, 2=Standard, 3=Strong, 4=Auto)."""
    if val is None or isinstance(val, bool):
        return SR_DEBLOCK_DEFAULT
    try:
        n = int(val)
    except (TypeError, ValueError):
        return SR_DEBLOCK_DEFAULT
    return n if n in SR_DEBLOCK_LEVELS else SR_DEBLOCK_DEFAULT


def normalize_fg_depth_guide(val):
    """Normalize FrameGen depth-guided flow recovery mode ('off', 'on', 'auto')."""
    if val is None:
        return FG_DEPTH_GUIDE_DEFAULT
    if isinstance(val, bool):
        return "on" if val else "off"
    if isinstance(val, int):
        if val == 1:
            return "on"
        if val == 2:
            return "auto"
        return "off"
    s = str(val).strip().lower()
    if s in ("1", "on", "true", "yes"):
        return "on"
    if s in ("2", "auto"):
        return "auto"
    return "off"


def depth_guide_ini(val):
    m = normalize_fg_depth_guide(val)
    return "1" if m == "on" else ("2" if m == "auto" else "0")


def detect_streaming_app(name=None, install_dir=None, launch_options=None):
    """Return matching streaming client identifier when app metadata matches Moonlight/Chiaki/cloud streaming."""
    hay = f"{name or ''} {install_dir or ''} {launch_options or ''}".lower()
    if not hay.strip():
        return None
    for hint in STREAMING_APP_HINTS:
        if hint in hay:
            return hint
    return None


def normalize_sr_edge_aa(val):
    """Normalize Universal NPU SR live edge smoothing (0=Off, 1=Pre-AA, 2=Pre+Post AA [default])."""
    if val is None or isinstance(val, bool):
        return SR_EDGE_AA_DEFAULT
    try:
        n = int(val)
    except (TypeError, ValueError):
        return SR_EDGE_AA_DEFAULT
    return n if n in SR_EDGE_AA_LEVELS else SR_EDGE_AA_DEFAULT


def normalize_sr_in_res(val):
    """Normalize Universal NPU SR manual source resolution override ('auto'|'540p'|'600p'|'720p'|'800p'|'960p')."""
    raw = str(val or "").strip().lower()
    return raw if raw in SR_IN_RESES else SR_IN_RES_DEFAULT


def normalize_fg_quality(val):
    """Normalize FrameGen quality mode ('ultra'=320p RIFE on v79/v81, 'quality'=288p RIFE default, 'fast'=256p RIFE)."""
    raw = str(val or "").strip().lower()
    if raw == "fast":
        return "fast"
    if raw == "ultra":
        return "ultra"
    return FG_QUALITY_DEFAULT


def normalize_fg_mult(val):
    """Normalize FrameGen multiplier ('auto', 2, 3, or 4)."""
    if isinstance(val, str) and val.strip().lower() == "auto":
        return "auto"
    if val == 0 and not isinstance(val, bool):
        return "auto"
    try:
        n = int(val or 2)
    except (TypeError, ValueError):
        return 2
    if n == 0:
        return "auto"
    return 4 if n >= 4 else (3 if n >= 3 else 2)


def normalize_fg_cap(val):
    """Normalize FrameGen base FPS cap (0=Uncapped, 30, 36, 40, 45, 60)."""
    try:
        c = int(val or 0)
    except (TypeError, ValueError):
        return 0
    return c if c in FG_CAPS else 0


def normalize_fg_target_fps(val):
    """Normalize FrameGen fractional target FPS (0=Off, 60, 90, 120, 144)."""
    if val is None or isinstance(val, bool):
        return 0
    try:
        t = int(val)
    except (TypeError, ValueError):
        return 0
    return t if t in FG_TARGET_FPS else 0


def normalize_fg_overlay(val):
    """Normalize FrameGen mini-overlay mode (0=Off, 1=Compact, 2=Graph)."""
    if val is None or isinstance(val, bool):
        return 0
    if isinstance(val, str):
        s = val.strip().lower()
        if s in ("off", "none", "0", ""):
            return 0
        if s in ("compact", "pill", "1"):
            return 1
        if s in ("graph", "full", "2"):
            return 2
        return 0
    try:
        v = int(val)
    except (TypeError, ValueError):
        return 0
    return v if v in FG_OVERLAY_MODES else (2 if v >= 2 else 0)


def normalize_fg_latency(val):
    """Normalize FrameGen latency pacing mode ('microlag'=~8ms default, 'zerolag'=0ms extrap, 'buffered'=1F smooth)."""
    if val is None or isinstance(val, bool):
        return FG_LATENCY_DEFAULT
    if isinstance(val, int):
        if val == 1:
            return "zerolag"
        if val == 2:
            return "buffered"
        return FG_LATENCY_DEFAULT
    s = str(val).strip().lower()
    if s in ("zerolag", "zero", "0ms", "1"):
        return "zerolag"
    if s in ("buffered", "1f", "classic", "2"):
        return "buffered"
    return FG_LATENCY_DEFAULT


def normalize_auto_tri(val, default="auto"):
    """Normalize 3-way auto/on/off flag ('auto', 'on', 'off')."""
    if val is None:
        return default
    if isinstance(val, bool):
        return "on" if val else "off"
    if isinstance(val, int):
        return "on" if val != 0 else "off"
    s = str(val).strip().lower()
    if s in ("1", "on", "true", "yes"):
        return "on"
    if s in ("0", "off", "false", "no"):
        return "off"
    if s == "auto":
        return "auto"
    return default


def auto_tri_ini(val, default="auto"):
    m = normalize_auto_tri(val, default)
    return "1" if m == "on" else ("0" if m == "off" else "auto")


def normalize_hud_offset(val):
    if val is None or isinstance(val, bool):
        return 0
    try:
        v = int(val)
    except (TypeError, ValueError):
        return 0
    return max(0, min(9, v))


def normalize_compare(val):
    if val is None or isinstance(val, bool):
        return 0
    try:
        v = int(val)
    except (TypeError, ValueError):
        return 0
    return max(0, min(100, v))


def normalize_intent_preset(val):
    s = str(val or "custom").strip().lower()
    return s if s in INTENT_PRESETS else "custom"


def normalize_sr_preset(val):
    s = str(val or "custom").strip().lower()
    return s if s in SR_PRESETS else "custom"


def normalize_fg_preset(val):
    s = str(val or "custom").strip().lower()
    return s if s in FG_PRESETS else "custom"


def normalize_sr_state(sr, sr_res=None):
    """Normalize legacy modes (qsr/performance/quality/ultra/sesr) into (model, sr_res). Default sr_res='game' (do not alter Steam resolution)."""
    raw = str(sr or "off").strip().lower()
    res = str(sr_res or "").strip().lower()
    if raw in ("qsr", "quality", "performance", "ultra", "sesr"):
        model = "cunny"
    elif raw in SR_MODELS:
        model = raw
    else:
        model = "off"
    if res == "auto" or res not in SR_RESOLUTIONS:
        res = "game"
    return model, res


def steam_resolution_for(sr_model, sr_res="game"):
    """Map Universal NPU SR (model, res) to Steam's per-game resolution override string."""
    model, res = normalize_sr_state(sr_model, sr_res)
    if model == "off" or res == "game":
        return "Default"
    return SR_RES_TO_STEAM.get(res, "Default")


_GS_LIMIT_CACHE = {"ts": 0.0, "fps": 0, "refresh": 0, "refreshing": False}
_GS_LIMIT_TTL = 10.0


def _refresh_gamescope_limits_sync():
    fps, refresh = 0, 0
    cur_disp = os.environ.get("DISPLAY")
    displays = []
    # Probe game Xwayland (:1) before Decky's Steam UI display (:0). If :1 responds cleanly,
    # trust its GAMESCOPE_FPS_LIMIT (missing = 0 / uncapped) and never import :0's stale limit.
    for d in (":1", cur_disp, ":0"):
        if d and d not in displays:
            displays.append(d)
    got_fps = False
    got_refresh = False
    for disp in displays:
        try:
            env = {**os.environ, "DISPLAY": disp}
            out = subprocess.check_output(
                ["xprop", "-root", "GAMESCOPE_FPS_LIMIT", "GAMESCOPE_DYNAMIC_REFRESH"],
                env=env, stderr=subprocess.DEVNULL, timeout=0.4, text=True,
            )
            found_fps = None
            found_refresh = None
            for line in out.splitlines():
                if "GAMESCOPE_FPS_LIMIT" in line and "=" in line:
                    m = re.search(r"=\s*(\d+)", line)
                    if m:
                        found_fps = int(m.group(1))
                elif "GAMESCOPE_DYNAMIC_REFRESH" in line and "=" in line:
                    m = re.search(r"=\s*(\d+)", line)
                    if m:
                        found_refresh = int(m.group(1))
            if disp == ":1":
                fps = found_fps or 0
                got_fps = True
                if found_refresh is not None:
                    refresh = found_refresh
                    got_refresh = True
                if got_fps and got_refresh:
                    break
                continue
            if not got_fps and (found_fps is not None or found_refresh is not None):
                fps = found_fps or 0
                got_fps = True
            if not got_refresh and found_refresh is not None:
                refresh = found_refresh
                got_refresh = True
            if got_fps and got_refresh:
                break
        except (OSError, subprocess.SubprocessError):
            continue
    _GS_LIMIT_CACHE.update({"ts": time.monotonic(), "fps": fps, "refresh": refresh, "refreshing": False})
    return fps, refresh


def read_gamescope_limits():
    """Read live GAMESCOPE_FPS_LIMIT and GAMESCOPE_DYNAMIC_REFRESH from X11 root (10s cache, async refresh off _lk)."""
    now = time.monotonic()
    if _GS_LIMIT_CACHE["ts"] > 0.0 and (now - _GS_LIMIT_CACHE["ts"]) < _GS_LIMIT_TTL:
        return _GS_LIMIT_CACHE["fps"], _GS_LIMIT_CACHE["refresh"]
    # On subsequent refreshes, avoid blocking the caller (QAM _lk) by refreshing in a background thread.
    if _GS_LIMIT_CACHE["ts"] > 0.0:
        if not _GS_LIMIT_CACHE.get("refreshing"):
            _GS_LIMIT_CACHE["refreshing"] = True
            threading.Thread(target=_refresh_gamescope_limits_sync, daemon=True).start()
        return _GS_LIMIT_CACHE["fps"], _GS_LIMIT_CACHE["refresh"]
    return _refresh_gamescope_limits_sync()

FG_LAYER = "VK_LAYER_VELA_npufg"
FG_LIB = "libVkLayer_VELA_npufg.so"
FG_MANIFEST = "VkLayer_VELA_npufg.json"
FG_INSTALLED_MANIFEST = "VkLayer_VELA_npu_30_fg.json"
FG_GRAPHS = ("mlfi_s1.bin", "mlfi_s3.bin")
FG_HIRES_ULTRA_GRAPHS = (
    "rife415_lite_576x320_pyr_gs16_b23.bin",
    "rife415_lite_448x256_pyr_gs16_b23.bin",
)
FG_ULTRA_GRAPHS = FG_HIRES_ULTRA_GRAPHS + (
    "rife425_lite_320_pyr_gs16_b34.bin",
    "rife425_lite_320_pyr_gs16.bin",
)
FG_RIFE_GRAPHS = FG_HIRES_ULTRA_GRAPHS + (
    "rife425_lite_320_pyr_gs16_b34.bin",
    "rife425_lite_320_pyr_gs16.bin",
    "rife415_lite_320x192_pyr_gs16_b23.bin",
    "rife415_lite_288x160_pyr_gs16_b23.bin",
    "rife415_lite_256x160_pyr_gs16_b23.bin",
    "rife415_lite_224x128_pyr_gs16_b23.bin",
    "rife425_lite_288x160_pyr_gs16_b34_split.bin",
    "rife425_lite_288x160_pyr_gs16_b34.bin",
    "rife425_lite_288x160_pyr_gs16.bin",
    "rife415_lite_288x160_pyr_gs16.bin",
    "rife425_lite_256x160_pyr_gs16_b34.bin",
    "rife425_lite_256x160_pyr_gs16.bin",
)
FG_FUSED_GRAPHS = FG_RIFE_GRAPHS + (
    "mlfi_fg2_192_s160_3lvl_u8.bin",
    "mlfi_fg2_192_s128_3lvl_u8.bin",
    "mlfi_fused_320_w8a8.bin",
    "mlfi_fused.bin",
)
FG_FAST_GRAPHS = ("mlfi_fused.bin", "mlfi_s3_320.bin")
FG_SOCKETS = ("fsr4npud_mlfi_s1", "fsr4npud_mlfi_s3")
FG_HIRES_ULTRA_SOCKETS = (
    "fsr4npud_rife415_lite_576x320_pyr_gs16_b23",
    "fsr4npud_rife415_lite_448x256_pyr_gs16_b23",
)
FG_ULTRA_SOCKETS = FG_HIRES_ULTRA_SOCKETS + (
    "fsr4npud_rife425_lite_320_pyr_gs16_b34",
    "fsr4npud_rife425_lite_320_pyr_gs16",
)
FG_RIFE_SOCKETS = FG_HIRES_ULTRA_SOCKETS + (
    "fsr4npud_rife425_lite_320_pyr_gs16_b34",
    "fsr4npud_rife425_lite_320_pyr_gs16",
    "fsr4npud_rife415_lite_320x192_pyr_gs16_b23",
    "fsr4npud_rife415_lite_288x160_pyr_gs16_b23",
    "fsr4npud_rife415_lite_256x160_pyr_gs16_b23",
    "fsr4npud_rife415_lite_224x128_pyr_gs16_b23",
    "fsr4npud_rife425_lite_288x160_pyr_gs16_b34_split",
    "fsr4npud_rife425_lite_288x160_pyr_gs16_b34",
    "fsr4npud_rife425_lite_288x160_pyr_gs16",
    "fsr4npud_rife415_lite_288x160_pyr_gs16",
    "fsr4npud_rife425_lite_256x160_pyr_gs16_b34",
    "fsr4npud_rife425_lite_256x160_pyr_gs16",
)
FG_FUSED_SOCKETS = FG_RIFE_SOCKETS + (
    "fsr4npud_mlfi_fg2_192_s160_3lvl_u8",
    "fsr4npud_mlfi_fg2_192_s128_3lvl_u8",
    "fsr4npud_mlfi_fused_320_w8a8",
    "fsr4npud_mlfi_fused",
)
FG_FAST_SOCKETS = ("fsr4npud_mlfi_fused", "fsr4npud_mlfi_s3_320")
FG_RIFE_SOCKET = "fsr4npud_rife425_lite_320_pyr_gs16"
FG_QUALITIES = ("ultra", "quality", "fast")
FG_QUALITY_DEFAULT = "quality"
FG_MULTS = ("auto", 2, 3, 4)
FG_CAPS = (0, 30, 36, 40, 45, 60)
FG_TARGET_FPS = (0, 60, 90, 120, 144)
FG_OVERLAY_MODES = (0, 1, 2)
FG_LATENCY_MODES = ("microlag", "zerolag", "buffered")
FG_LATENCY_DEFAULT = "microlag"
LEGACY_FG_LATENCY_TOKENS = (
    "VKD3D_SWAPCHAIN_LATENCY_FRAMES=1",
    "DXVK_MAX_FRAME_LATENCY=1",
    "VKD3D_SWAPCHAIN_LATENCY_FRAMES=2",
    "DXVK_MAX_FRAME_LATENCY=2",
)
LIVE_DIR = "/tmp/vela-live"
TELEMETRY_TTL = 5.0


def _env_matches_appid(env, appid):
    aid = str(appid)
    for k in ("STEAM_COMPAT_APP_ID", "SteamAppId", "SteamGameId"):
        v = env.get(k, "").strip()
        if v == aid:
            return True
        if k == "SteamGameId" and v.isdigit() and int(v) >= 2 ** 32 and str(int(v) >> 32) == aid:
            return True
    compat = env.get("STEAM_COMPAT_DATA_PATH", "").strip().rstrip("/")
    return bool(compat and os.path.basename(compat) == aid)


_WINE_ORPHAN_HELPERS = (
    "plugplay.exe", "svchost.exe", "explorer.exe", "rpcss.exe",
    "tabtip.exe", "xalia.exe", "winedevice.exe", "services.exe",
)


def _is_orphaned_wine_helper(proc, pid):
    try:
        with open(os.path.join(proc, pid, "status"), "r", encoding="utf-8", errors="ignore") as f:
            ppid = None
            for line in f:
                if line.startswith("PPid:"):
                    ppid = line.split()[1]
                    break
        if ppid != "1":
            return False
        with open(os.path.join(proc, pid, "cmdline"), "rb") as f:
            cmd = f.read().replace(b"\0", b" ").decode("utf-8", "ignore").lower()
        return any(h in cmd for h in _WINE_ORPHAN_HELPERS)
    except OSError:
        return False


def running_layer_state(appid, proc="/proc", check_maps=True):
    """Inspect /proc/<pid>/environ (and optionally /proc/<pid>/maps) of running processes for `appid` to see whether the FG / SR Vulkan layers are attached."""
    out = {"fg_loaded": False, "fg_live": False, "fg_anti_lag_loaded": False, "sr_mode": "off", "sr_live": False, "sr_standby": False, "pid": None}
    try:
        pids = [p for p in os.listdir(proc) if p.isdigit()]
    except OSError:
        return out
    for pid in pids:
        try:
            with open(os.path.join(proc, pid, "environ"), "rb") as f:
                raw = f.read()
        except OSError:
            continue
        if not raw:
            continue
        env = {}
        for item in raw.split(b"\0"):
            if b"=" in item:
                k, _, v = item.partition(b"=")
                ks = k.decode("utf-8", "ignore")
                if ks in ("STEAM_COMPAT_APP_ID", "SteamAppId", "SteamGameId", "STEAM_COMPAT_DATA_PATH",
                          "VELA_NPUFG", "DISABLE_VELA_NPUFG", "VELA_NPUFG_LIVE_FILE", "VELA_ANTI_LAG",
                          "VELA_NPUSR", "DISABLE_VELA_NPUSR", "VELA_NPUSR_15X", "VELA_NPUSR_ULTRA",
                          "VELA_NPUSR_MODEL", "VELA_NPUSR_RES", "VELA_NPUSR_LIVE_FILE"):
                    env[ks] = v.decode("utf-8", "ignore")
        if not _env_matches_appid(env, appid):
            continue
        if _is_orphaned_wine_helper(proc, pid):
            continue
        if out["pid"] is None:
            out["pid"] = pid
        if env.get("VELA_NPUFG") == "1" and env.get("DISABLE_VELA_NPUFG") != "1":
            out["fg_loaded"] = True
            if env.get("VELA_NPUFG_LIVE_FILE"):
                out["fg_live"] = True
            if env.get("VELA_ANTI_LAG") == "1":
                out["fg_anti_lag_loaded"] = True
        if env.get("DISABLE_VELA_NPUSR") != "1":
            if env.get("VELA_NPUSR") == "1":
                if env.get("VELA_NPUSR_MODEL"):
                    out["sr_mode"], _ = normalize_sr_state(env.get("VELA_NPUSR_MODEL"))
                elif env.get("VELA_NPUSR_ULTRA") == "1":
                    out["sr_mode"] = "cunny"
                else:
                    out["sr_mode"] = "qsr"
                if env.get("VELA_NPUSR_LIVE_FILE"):
                    out["sr_live"] = True
            elif check_maps and not out["sr_standby"]:
                try:
                    with open(os.path.join(proc, pid, "maps"), "r", encoding="utf-8", errors="ignore") as mf:
                        if SR_LIB in mf.read():
                            out["sr_standby"] = True
                            out["sr_live"] = True
                except OSError:
                    pass
    return out


_LSFG_ENVS = {"ENABLE_LSFG", "LSFG_PROCESS", "LSFG_MULTIPLIER", "LSFG_FLOW_SCALE"}
_LSFG_BINS = {"lsfg", "lsfg-vk", ".lsfg-arm64", "lsfg-arm64"}
_RX_MH_FPS = re.compile(r"(?:^|[,\s])fps_limit\s*=\s*([0-9]+)")


def _before_cmd_words(launch_options):
    words = launchopts.words(launch_options or "")
    for i, w in enumerate(words):
        if w == launchopts.CMD or launchopts.CMD in w:
            return words[:i]
    return words


def _env_val(tok):
    name = launchopts.env_name(tok)
    if not name:
        return None, None
    val = tok.split("=", 1)[1].strip().strip('"').strip("'")
    return name, val


def _read_mangohud_fps_limit(before_words, home=None):
    """Return external MangoHud fps_limit (1..59) if configured inline or via MANGOHUD_CONFIGFILE, else 0."""
    for tok in before_words:
        name, val = _env_val(tok)
        if name == "MANGOHUD_CONFIG" and val:
            m = _RX_MH_FPS.search(val)
            if m:
                cap = int(m.group(1))
                if 0 < cap < 60:
                    return cap
        elif name == "MANGOHUD_CONFIGFILE" and val:
            path = val
            if path.startswith("~/") and home:
                path = os.path.join(home, path[2:])
            elif path.startswith("~"):
                path = os.path.expanduser(path)
            try:
                with open(path, "r", encoding="utf-8", errors="ignore") as f:
                    raw = f.read(16384)
            except OSError:
                continue
            for line in raw.splitlines():
                s = line.strip()
                if not s or s.startswith("#"):
                    continue
                m = _RX_MH_FPS.search(s)
                if m:
                    cap = int(m.group(1))
                    if 0 < cap < 60:
                        return cap
    return 0


def detect_conflicts(launch_options, sr="off", fg=False, home=None):
    """Detect known conflicting launch options / external FPS limiters for Universal NPU Upscale (sr) and FrameGen (fg)."""
    if not launch_options or (sr == "off" and not fg):
        return []
    before = _before_cmd_words(launch_options)
    out = []

    if fg:
        rp6 = []
        for tok in before:
            name, val = _env_val(tok)
            if name == "RP6FG" and val not in ("", "0", "false", "False"):
                rp6.append(tok)
        if rp6:
            out.append({
                "id": "rp6fg",
                "scope": "fg",
                "title": "RP6FG=1",
                "detail": "Armada FrameGen (RP6FG=1) is in launch options. Stacking two frame generators halves base FPS (e.g. 15 FPS on 60 Hz).",
                "tokens": rp6,
            })

    lsfg_toks = []
    for tok in before:
        name, val = _env_val(tok)
        if name in _LSFG_ENVS:
            if val not in ("", "0", "false", "False"):
                lsfg_toks.append(tok)
        elif name is None:
            base = os.path.basename(tok.strip('"').strip("'"))
            if base in _LSFG_BINS:
                lsfg_toks.append(tok)
    if lsfg_toks:
        if fg and sr != "off":
            scope = "both"
            detail = "Lossless Scaling (lsfg) is in launch options. It conflicts with Vela FrameGen and causes Universal Upscale Surface cap."
        elif fg:
            scope = "fg"
            detail = "Lossless Scaling (lsfg) is in launch options. Stacking two frame generators breaks pacing and cuts base FPS."
        else:
            scope = "sr"
            detail = "Lossless Scaling (lsfg) is in launch options. It blocks Gamescope WSI and causes Universal Upscale Surface cap."
        out.append({
            "id": "lsfg",
            "scope": scope,
            "title": "Lossless Scaling (lsfg)",
            "detail": detail,
            "tokens": lsfg_toks,
        })

    if sr != "off":
        wsi_toks = []
        for tok in before:
            name, val = _env_val(tok)
            if name == "DISABLE_GAMESCOPE_WSI" and val not in ("", "0", "false", "False"):
                wsi_toks.append(tok)
            elif name in ("ENABLE_GAMESCOPE_WSI", "GAMESCOPE_WSI_FORCE_BYPASS") and val in ("0", "false", "False"):
                wsi_toks.append(tok)
        if wsi_toks:
            out.append({
                "id": "wsi_disabled",
                "scope": "sr",
                "title": "Gamescope WSI disabled",
                "detail": "Launch options disable Gamescope WSI. Universal NPU Upscale needs Gamescope WSI to open a 1080p surface.",
                "tokens": wsi_toks,
            })

    if fg:
        mh_cap = _read_mangohud_fps_limit(before, home=home)
        if mh_cap > 0:
            out.append({
                "id": "mangohud_fps_cap",
                "scope": "fg",
                "title": f"MangoHud {mh_cap} FPS cap",
                "detail": f"External MangoHud / Aparejo limit ({mh_cap} FPS) caps output after FrameGen (cutting base FPS to ~{mh_cap // 2}). Disable it and use Vela's Base FPS Cap.",
                "tokens": [],
            })

    return out


class NpuExtra:
    def __init__(self, assets_dir, home, settings_dir, log=print, proc_net_unix="/proc/net/unix",
                 graph_dir=npu.GRAPH_DIR, chip=None, live_dir=LIVE_DIR, proc_root="/proc",
                 service_ok=None, fg_service_ok=None):
        self.assets = assets_dir
        self.home = home
        self.dir = os.path.join(settings_dir, "npu_extra")
        self.layer_dir = os.path.join(home, ".local", "share", "vulkan", "implicit_layer.d")
        self.log = log
        self._proc = proc_net_unix
        self._graph_dir = graph_dir
        self.chip = chip
        self._live_dir = live_dir
        self._proc_root = proc_root
        self._service_ok = service_ok
        self._fg_service_ok = fg_service_ok
        self._rt_cache = {}  # appid -> (ts, pid, rt_dict) for real /proc mid-game zero-overhead caching

    def _socks(self):
        return npu.listening_sockets(self._proc)

    def _running_state(self, appid, running):
        if not running:
            self._rt_cache.pop(appid, None)
            return {"fg_loaded": False, "fg_live": False, "sr_mode": "off", "sr_live": False, "sr_standby": False}
        if self._proc_root != "/proc":
            return running_layer_state(appid, self._proc_root)
        hit = self._rt_cache.get(appid)
        now = time.monotonic()
        if hit is not None:
            ts, pid, rt = hit
            if pid and os.path.isdir(os.path.join(self._proc_root, str(pid))):
                # Process environ is immutable; never re-scan /proc or acquire mmap_lock on /proc/<pid>/maps mid-game.
                if rt.get("fg_loaded") or rt.get("sr_mode") != "off" or rt.get("sr_standby") or (now - ts) < 15.0:
                    return rt
            elif (now - ts) < 10.0:
                return rt
        rt = running_layer_state(appid, self._proc_root, check_maps=False)
        self._rt_cache[appid] = (now, rt.get("pid"), rt)
        return rt

    def _graph_dirs(self):
        dirs = [self._graph_dir]
        if self._graph_dir == npu.GRAPH_DIR and self.home:
            ug = npu.user_graph_dir(self.home)
            for d in (ug, os.path.join(ug, "v75"), os.path.join(ug, "v79"), os.path.join(ug, "v81")):
                if d not in dirs:
                    dirs.append(d)
        gd = self.chip.get("graph_dir") if isinstance(self.chip, dict) else None
        if gd and gd not in dirs:
            dirs.append(gd)
        return dirs

    def _pack_dirs(self):
        dirs = [os.path.join(self._graph_dir, "packs")]
        if self._graph_dir == npu.GRAPH_DIR and self.home:
            up = npu.user_pack_dir(self.home)
            if up and up not in dirs:
                dirs.append(up)
        return dirs

    def _has_pack(self, pack_name):
        return any(os.path.isfile(os.path.join(d, pack_name)) for d in self._pack_dirs())

    # -- availability (layer files in plugin + graphs / sockets in NPU package 21+)

    def sr_layer_found(self):
        return os.path.isfile(os.path.join(self.assets, SR_LIB)) and os.path.isfile(os.path.join(self.assets, SR_MANIFEST))

    def fg_layer_found(self):
        return os.path.isfile(os.path.join(self.assets, FG_LIB)) and os.path.isfile(os.path.join(self.assets, FG_MANIFEST))

    def _chip_ok(self):
        return self.chip is None or bool(self.chip.get("npu"))

    def _svc_ok(self):
        if self._service_ok is None:
            return True
        try:
            return bool(self._service_ok())
        except Exception:
            return False

    def _fg_svc_ok(self):
        if self._fg_service_ok is not None:
            try:
                return bool(self._fg_service_ok())
            except Exception:
                return False
        return self._svc_ok()

    def sr_installed(self):
        if self._has_pack("sr.wpack"):
            return True
        socks = self._socks()
        if any(s in socks for s in SR_SOCKETS):
            return True
        return any(os.path.isfile(os.path.join(d, g)) for d in self._graph_dirs() for g in SR_GRAPHS)

    def fg_installed(self):
        if self._has_pack("fg.wpack"):
            return True
        socks = self._socks()
        if any(s in socks for s in FG_FUSED_SOCKETS):
            return True
        if all(s in socks for s in FG_SOCKETS):
            return True
        if all(s in socks for s in FG_FAST_SOCKETS):
            return True
        if any(os.path.isfile(os.path.join(d, g)) for d in self._graph_dirs() for g in FG_FUSED_GRAPHS):
            return True
        if any(all(os.path.isfile(os.path.join(d, g)) for g in FG_GRAPHS) for d in self._graph_dirs()):
            return True
        return any(all(os.path.isfile(os.path.join(d, g)) for g in FG_FAST_GRAPHS) for d in self._graph_dirs())

    def sr_cunny_installed(self):
        if self._has_pack("sr.wpack"):
            return True
        socks = self._socks()
        if any(s in socks for s in SR_CUNNY_SOCKETS):
            return True
        return any(os.path.isfile(os.path.join(d, g)) for d in self._graph_dirs() for g in SR_CUNNY_GRAPHS)

    def sr_cunny_hq_installed(self):
        if self._has_pack("sr.wpack"):
            return True
        socks = self._socks()
        if any(s in socks for s in SR_CUNNY_HQ_SOCKETS):
            return True
        return any(os.path.isfile(os.path.join(d, g)) for d in self._graph_dirs() for g in SR_CUNNY_HQ_GRAPHS)

    def sr_ultra_installed(self):
        if self._has_pack("sr.wpack"):
            return True
        socks = self._socks()
        if any(s in socks for s in SR_ULTRA_SOCKETS):
            return True
        return any(os.path.isfile(os.path.join(d, g)) for d in self._graph_dirs() for g in SR_ULTRA_GRAPHS)

    def sr_ready(self):
        return self._chip_ok() and self._svc_ok() and self.sr_layer_found() and self.sr_installed()

    def sr_cunny_ready(self):
        return self._chip_ok() and self._svc_ok() and self.sr_layer_found() and self.sr_cunny_installed()

    def sr_cunny_hq_ready(self):
        return self._chip_ok() and self._svc_ok() and self.sr_layer_found() and self.sr_cunny_hq_installed()

    def sr_ultra_ready(self):
        return self._chip_ok() and self._svc_ok() and self.sr_layer_found() and self.sr_ultra_installed()

    def sr_models(self):
        """Return list of Universal NPU SR / Enhance models available for selection on this device."""
        models = [
            {"id": "enhance", "name": "Enhance", "tag": "0 ms NPU · Crisp AA", "ready": self.sr_layer_found()},
            {"id": "cunny", "name": "CuNNy", "tag": "Recommended · ~1.7 ms", "ready": self.sr_cunny_ready()},
        ]
        if self.sr_cunny_hq_installed():
            models.append({"id": "cunny_hq", "name": "CuNNy Quality", "tag": "Best quality · ~3.3 ms", "ready": self.sr_cunny_hq_ready()})
        return models

    def fg_ready(self):
        return self._chip_ok() and self._fg_svc_ok() and self.fg_layer_found() and self.fg_installed()

    def fg_rife_ready(self):
        socks = self._socks()
        return (
            self._chip_ok()
            and self._fg_svc_ok()
            and self.fg_layer_found()
            and any(s in socks for s in FG_RIFE_SOCKETS)
        )

    def fg_ultra_ready(self):
        """True when High-Res Ultra RIFE (576x320 / 448x256, Pkg 41+) is available on any supported chip,
        or legacy 320p RIFE on v79/v81."""
        if not (self._chip_ok() and self._fg_svc_ok() and self.fg_layer_found()):
            return False
        socks = self._socks()
        if any(s in socks for s in FG_HIRES_ULTRA_SOCKETS):
            return True
        if any(os.path.isfile(os.path.join(d, g)) for d in self._graph_dirs() for g in FG_HIRES_ULTRA_GRAPHS):
            return True
        graphs = self.chip.get("npu_graphs") if isinstance(self.chip, dict) else None
        if graphs not in ("v79", "v81"):
            return False
        if any(s in socks for s in FG_ULTRA_SOCKETS):
            return True
        return any(os.path.isfile(os.path.join(d, g)) for d in self._graph_dirs() for g in FG_ULTRA_GRAPHS)

    # -- live ON/OFF control files & 1Hz telemetry (/tmp/vela-live/npufg-<appid>.ini, npusr-<appid>.ini)

    def live_fg_path(self, appid):
        return os.path.join(self._live_dir, f"npufg-{appid}.ini")

    def live_sr_path(self, appid):
        return os.path.join(self._live_dir, f"npusr-{appid}.ini")

    def fg_status_path(self, appid):
        return os.path.join(self._live_dir, f"npufg-{appid}.status.json")

    def sr_status_path(self, appid):
        return os.path.join(self._live_dir, f"npusr-{appid}.status.json")

    def _read_telemetry(self, path):
        try:
            with open(path, encoding="utf-8") as f:
                data = json.load(f)
            if not isinstance(data, dict):
                return None
            ts = float(data.get("ts") or 0)
            if ts > 0 and (time.time() - ts) > TELEMETRY_TTL:
                return None
            return data
        except (OSError, ValueError, TypeError):
            return None

    def write_live_fg(self, appid, on, mult=2, cap=0, quality=FG_QUALITY_DEFAULT, lowfps_guard=True, target_fps=0,
                      overlay=0, latency=FG_LATENCY_DEFAULT, reflex=True, crt_beam=False, hud_auto=False,
                      hud_offset=0, hud_debug=False, crop_4x3="auto", hw_pacing="auto", compare=0,
                      depth_guide=FG_DEPTH_GUIDE_DEFAULT):
        path = self.live_fg_path(appid)
        m = normalize_fg_mult(mult)
        c = normalize_fg_cap(cap)
        q = normalize_fg_quality(quality)
        lfg = 1 if (lowfps_guard is None or bool(lowfps_guard)) else 0
        tfps = normalize_fg_target_fps(target_fps)
        ov = normalize_fg_overlay(overlay)
        lat = normalize_fg_latency(latency)
        rfx = 1 if (reflex is None or bool(reflex)) else 0
        crt = 1 if bool(crt_beam) else 0
        ha = 1 if bool(hud_auto) else 0
        ho = normalize_hud_offset(hud_offset)
        hd = 1 if bool(hud_debug) else 0
        c43 = auto_tri_ini(crop_4x3)
        hwp = auto_tri_ini(hw_pacing)
        cmp_v = normalize_compare(compare)
        dg = depth_guide_ini(depth_guide)
        if tfps > 0 and c > 0:
            c = 0
        try:
            os.makedirs(self._live_dir, exist_ok=True)
            tmp = path + ".new"
            with open(tmp, "w", encoding="utf-8") as f:
                f.write(f"fg={1 if on else 0}\n")
                if on:
                    f.write(f"mult={m}\n")
                    f.write(f"cap={c}\n")
                    f.write(f"fg_quality={q}\n")
                    f.write(f"lowfps_guard={lfg}\n")
                    f.write(f"target_fps={tfps}\n")
                    f.write(f"overlay={ov}\n")
                    f.write(f"fg_latency={lat}\n")
                    f.write(f"reflex={rfx}\n")
                    f.write(f"crt_beam={crt}\n")
                    f.write(f"hud_auto={ha}\n")
                    f.write(f"hud_offset={ho}\n")
                    f.write(f"hud_debug={hd}\n")
                    f.write(f"crop_4x3={c43}\n")
                    f.write(f"hw_pacing={hwp}\n")
                    f.write(f"compare={cmp_v}\n")
                    f.write(f"depth_guide={dg}\n")
            os.replace(tmp, path)
            return True
        except OSError as e:
            self.log(f"npu_extra: live file {path}: {e}")
            return False

    def write_live_sr(self, appid, mode, res="auto", temporal=False, sharp=SR_SHARP_DEFAULT,
                      in_res=SR_IN_RES_DEFAULT, edge_aa=SR_EDGE_AA_DEFAULT, compare=0,
                      deblock=SR_DEBLOCK_DEFAULT):
        path = self.live_sr_path(appid)
        m, r = normalize_sr_state(mode, res)
        t_on = 1 if bool(temporal) else 0
        sh = normalize_sr_sharp(sharp)
        ea = normalize_sr_edge_aa(edge_aa)
        ir = normalize_sr_in_res(in_res)
        cmp_v = normalize_compare(compare)
        db = normalize_sr_deblock(deblock)
        try:
            os.makedirs(self._live_dir, exist_ok=True)
            tmp = path + ".new"
            with open(tmp, "w", encoding="utf-8") as f:
                f.write(f"sr={m}\n")
                if m != "off":
                    f.write(f"res={r}\n")
                    f.write(f"temporal={t_on}\n")
                    f.write(f"sharp={sh}\n")
                    f.write(f"edgeaa={ea}\n")
                    f.write(f"in_res={ir}\n")
                    f.write(f"compare={cmp_v}\n")
                    f.write(f"deblock={db}\n")
            os.replace(tmp, path)
            return True
        except OSError as e:
            self.log(f"npu_extra: live file {path}: {e}")
            return False

    def ensure_live(self):
        """Ensure every game with FrameGen or SR enabled has its /tmp/vela-live/*.ini (e.g. after boot or /tmp cleanup)."""
        written = []
        for appid, st in self._all_states().items():
            did = False
            if st.get("fg"):
                path = self.live_fg_path(appid)
                if not os.path.exists(path):
                    if self.write_live_fg(
                        appid, not bool(st.get("esports_bypass", False)), st.get("fg_mult", 2), st.get("fg_cap", 0),
                        normalize_fg_quality(st.get("fg_quality")),
                        lowfps_guard=st.get("fg_lowfps_guard", True),
                        target_fps=normalize_fg_target_fps(st.get("fg_target_fps")),
                        overlay=normalize_fg_overlay(st.get("fg_overlay")),
                        latency=normalize_fg_latency(st.get("fg_latency")),
                        reflex=st.get("fg_reflex", True),
                        crt_beam=bool(st.get("fg_crt_beam", False)),
                        hud_auto=bool(st.get("fg_hud_auto", False)),
                        hud_offset=normalize_hud_offset(st.get("fg_hud_offset")),
                        hud_debug=bool(st.get("fg_hud_debug", False)),
                        crop_4x3=normalize_auto_tri(st.get("fg_crop_4x3")),
                        hw_pacing=normalize_auto_tri(st.get("fg_hw_pacing")),
                        compare=normalize_compare(st.get("compare")),
                        depth_guide=normalize_fg_depth_guide(st.get("fg_depth_guide")),
                    ):
                        did = True
            sr_m, sr_r = normalize_sr_state(st.get("sr", "off"), st.get("sr_res"))
            if sr_m != "off":
                sr_path = self.live_sr_path(appid)
                if not os.path.exists(sr_path):
                    if self.write_live_sr(
                        appid, sr_m, sr_r, bool(st.get("sr_temporal")),
                        normalize_sr_sharp(st.get("sr_sharp")),
                        in_res=normalize_sr_in_res(st.get("sr_in_res")),
                        edge_aa=normalize_sr_edge_aa(st.get("sr_edge_aa")),
                        compare=normalize_compare(st.get("compare")),
                        deblock=normalize_sr_deblock(st.get("sr_deblock")),
                    ):
                        did = True
            if did:
                written.append(appid)
        return written

    # -- manifests in ~/.local/share/vulkan/implicit_layer.d

    def _manifest_text(self, manifest_name, layer_name, lib_name, enable_env, disable_env):
        with open(os.path.join(self.assets, manifest_name), encoding="utf-8") as f:
            m = json.load(f)
        layer = m.setdefault("layer", {})
        layer["name"] = layer_name
        layer["library_path"] = os.path.join(os.path.abspath(self.assets), lib_name)
        if enable_env:
            layer["enable_environment"] = {enable_env[0]: enable_env[1]}
        else:
            layer.pop("enable_environment", None)
        layer["disable_environment"] = {disable_env[0]: disable_env[1]}
        return json.dumps(m, indent=2) + "\n"

    def _sync_one(self, want, asset_manifest, installed_manifest, layer_name, lib_name, enable_env, disable_env):
        # Clean up legacy unprefixed manifest so Vulkan always chains npu -> npu_20_sr -> npu_30_fg
        legacy = os.path.join(self.layer_dir, asset_manifest)
        if asset_manifest != installed_manifest and os.path.exists(legacy):
            try:
                os.remove(legacy)
                self.log(f"npu_extra: removed legacy manifest ({legacy})")
            except OSError:
                pass
        path = os.path.join(self.layer_dir, installed_manifest)
        if want:
            text = self._manifest_text(asset_manifest, layer_name, lib_name, enable_env, disable_env)
            try:
                with open(path, encoding="utf-8") as f:
                    if f.read() == text:
                        return True
            except OSError:
                pass
            os.makedirs(self.layer_dir, exist_ok=True)
            tmp = path + ".upscale-tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                f.write(text)
            os.replace(tmp, path)
            self.log(f"npu_extra: manifest -> {path}")
            return True
        if os.path.exists(path):
            os.remove(path)
            self.log(f"npu_extra: manifest removed ({path})")
        return False

    def sync_manifests(self):
        games = self._all_states()
        # Gate SR and FG implicit manifests behind explicit enable_environment vars so Vulkan NEVER loads them into
        # Vela-off or anti-cheat processes.
        want_sr = self.sr_layer_found() and (self.sr_ready() or any(st.get("sr", "off") != "off" for st in games.values()))
        # The FG layer is loaded in standby by vela-launch for games whose FG is enabled; a manifest left
        # behind after the last FG game is turned off makes it load into every Vela game (and can crash
        # games like Enshrouded at swapchain creation). Keep it only while a game actually wants FG.
        want_fg = self.fg_layer_found() and any(bool(st.get("fg")) for st in games.values())
        sr_ok = self._sync_one(want_sr, SR_MANIFEST, SR_INSTALLED_MANIFEST, SR_LAYER, SR_LIB, ("VELA_NPUSR", "1"), ("DISABLE_VELA_NPUSR", "1"))
        fg_ok = self._sync_one(want_fg, FG_MANIFEST, FG_INSTALLED_MANIFEST, FG_LAYER, FG_LIB, ("VELA_NPUFG", "1"), ("DISABLE_VELA_NPUFG", "1"))
        return {"sr": sr_ok, "fg": fg_ok}

    def manifest_out(self):
        removed = False
        for name in (SR_MANIFEST, FG_MANIFEST, SR_INSTALLED_MANIFEST, FG_INSTALLED_MANIFEST):
            path = os.path.join(self.layer_dir, name)
            if os.path.exists(path):
                os.remove(path)
                self.log(f"npu_extra: manifest removed at uninstall ({path})")
                removed = True
        return removed

    # -- per-game state & launch options

    def _state_path(self, appid):
        return os.path.join(self.dir, f"{appid}.json")

    def read(self, appid):
        try:
            with open(self._state_path(appid), encoding="utf-8") as f:
                return json.load(f)
        except (OSError, ValueError):
            return None

    def has_anticheat_override(self, appid):
        st = self.read(str(appid))
        return bool(isinstance(st, dict) and st.get("anticheat_override") is True)

    def set_anticheat_override(self, appid, enabled):
        appid = str(appid)
        flag = bool(enabled)
        st = self.read(appid)
        if not isinstance(st, dict):
            st = {}
        has_active = bool(st.get("tokens") or st.get("fg") or str(st.get("sr") or "off").lower() != "off")
        if flag:
            st["anticheat_override"] = True
            self._write(appid, st)
        elif has_active:
            st.pop("anticheat_override", None)
            self._write(appid, st)
        else:
            try:
                os.remove(self._state_path(appid))
            except OSError:
                pass
        self.log(f"npu_extra: {appid} anticheat_override={int(flag)}")
        return flag

    def _write(self, appid, st):
        os.makedirs(self.dir, exist_ok=True)
        tmp = self._state_path(appid) + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(st, f, indent=2)
        os.replace(tmp, self._state_path(appid))

    def _all_states(self):
        out = {}
        try:
            names = [f[:-5] for f in os.listdir(self.dir) if f.endswith(".json")]
        except OSError:
            return out
        for a in names:
            st = self.read(a)
            if isinstance(st, dict):
                out[a] = st
        return out

    def tokens_for(self, sr, fg, appid=None, fg_mult=2, sr_res="auto", sr_sharp=SR_SHARP_DEFAULT,
                   fg_quality=FG_QUALITY_DEFAULT, sr_in_res=SR_IN_RES_DEFAULT, fg_target_fps=0,
                   sr_edge_aa=SR_EDGE_AA_DEFAULT, fg_anti_lag=False, fg_overlay=0, fg_latency=FG_LATENCY_DEFAULT,
                   fg_reflex=True, fg_crt_beam=False, fg_hud_auto=False, fg_hud_offset=0, fg_hud_debug=False,
                   fg_crop_4x3="auto", fg_hw_pacing="auto", compare=0, sr_deblock=SR_DEBLOCK_DEFAULT,
                   fg_depth_guide=FG_DEPTH_GUIDE_DEFAULT):
        out = []
        sr_m, sr_r = normalize_sr_state(sr, sr_res)
        sh = normalize_sr_sharp(sr_sharp)
        ea = normalize_sr_edge_aa(sr_edge_aa)
        ir = normalize_sr_in_res(sr_in_res)
        fq = normalize_fg_quality(fg_quality)
        tfps = normalize_fg_target_fps(fg_target_fps)
        ov = normalize_fg_overlay(fg_overlay)
        fl = normalize_fg_latency(fg_latency)
        rfx = True if fg_reflex is None else bool(fg_reflex)
        crt = bool(fg_crt_beam)
        ha = bool(fg_hud_auto)
        ho = normalize_hud_offset(fg_hud_offset)
        hd = bool(fg_hud_debug)
        c43 = auto_tri_ini(fg_crop_4x3)
        hwp = auto_tri_ini(fg_hw_pacing)
        cmp_v = normalize_compare(compare)
        db = normalize_sr_deblock(sr_deblock)
        dg = depth_guide_ini(fg_depth_guide)
        if sr_m != "off":
            out.extend([
                "ENABLE_GAMESCOPE_WSI=1",
                "GAMESCOPE_WSI_FORCE_BYPASS=1",
                "VELA_NPUSR=1",
                f"VELA_NPUSR_MODEL={sr_m}",
                f"VELA_NPUSR_RES={sr_r}",
                f"VELA_NPUSR_SHARP={sh}",
                f"VELA_NPUSR_EDGEAA={ea}",
            ])
            if db > 0:
                out.append(f"VELA_NPUSR_DEBLOCK={db}")
            if ir != SR_IN_RES_DEFAULT:
                out.append(f"VELA_NPUSR_IN_RES={ir}")
            if cmp_v > 0:
                out.append(f"VELA_NPUSR_COMPARE={cmp_v}")
            if appid is not None:
                out.append(f"VELA_NPUSR_LIVE_FILE={self.live_sr_path(appid)}")
                out.append(f"VELA_NPUSR_LOG_FILE={os.path.join(self._live_dir, f'npusr-{appid}.log')}")
        if fg:
            out.extend([
                "VELA_NPUFG=1",
                "VELA_NPUFG_ASYNC=1",
                f"VELA_FG_QUALITY={fq}",
            ])
            if isinstance(self.chip, dict) and (
                self.chip.get("npu_graphs") in ("v79", "v81")
                or str(self.chip.get("soc") or "").upper() in ("SM8750", "SM8850")
            ):
                out.append("VELA_FG_HIGH_HTP=1")
            m = normalize_fg_mult(fg_mult)
            if m == "auto":
                out.append("VELA_FG_MULT=auto")
            elif m >= 3:
                out.append(f"VELA_NPUFG_MULT={m}")
            if tfps > 0:
                out.append(f"VELA_NPUFG_TARGET_FPS={tfps}")
            if bool(fg_anti_lag):
                out.append("VELA_ANTI_LAG=1")
            if ov > 0:
                out.append(f"VELA_NPUFG_OVERLAY={ov}")
            if fl != FG_LATENCY_DEFAULT:
                out.append(f"VELA_FG_LATENCY={fl}")
            if not rfx:
                out.append("VELA_FG_REFLEX=0")
            if crt:
                out.append("VELA_FG_CRT_BEAM=1")
            if ha:
                out.append("VELA_FG_HUD_AUTO=1")
                if ho > 0:
                    out.append(f"VELA_FG_HUD_OFFSET={ho}")
                if hd:
                    out.append("VELA_FG_HUD_DEBUG=1")
            if c43 != "auto":
                out.append(f"VELA_FG_CROP_4X3={c43}")
            if hwp != "auto":
                out.append(f"VELA_FG_HW_PACING={hwp}")
            if cmp_v > 0:
                out.append(f"VELA_FG_COMPARE={cmp_v}")
            if dg != "0":
                out.append(f"VELA_NPUFG_DEPTH_GUIDE={dg}")
            if appid is not None:
                out.append(f"VELA_NPUFG_LIVE_FILE={self.live_fg_path(appid)}")
                out.append(f"VELA_NPUFG_LOG_FILE={os.path.join(self._live_dir, f'npufg-{appid}.log')}")
        return out

    def tokens_lost(self, appid, launch_options):
        """True when saved SR/FG state expects VELA_NPUSR=1 / VELA_NPUFG=1 in Steam launch options but they were wiped."""
        if not isinstance(launch_options, str):
            return False
        st = self.read(str(appid))
        if not isinstance(st, dict):
            return False
        sr_m, _ = normalize_sr_state(st.get("sr", "off"), st.get("sr_res"))
        fg_on = bool(st.get("fg"))
        if sr_m == "off" and not fg_on:
            return False
        before = set(_before_cmd_words(launch_options))
        if sr_m != "off" and "VELA_NPUSR=1" not in before:
            return True
        if fg_on and "VELA_NPUFG=1" not in before:
            return True
        return False

    @staticmethod
    def record(st):
        st = st or {}
        if isinstance(st.get("added"), dict):
            rec = {**launchopts.empty_record(), **st["added"]}
            env = list(rec.get("env") or ())
            prev_words = launchopts.words(st.get("launch_prev") or "")
            for tok in LEGACY_FG_LATENCY_TOKENS:
                if tok in (st.get("tokens") or ()) and tok not in env and tok not in prev_words:
                    env.append(tok)
            rec["env"] = env
            return rec
        if isinstance(st.get("tokens"), list):
            return {"env": list(st["tokens"]), "args": [], "cmd": False}
        return launchopts.empty_record()

    @staticmethod
    def _strip_managed_env(launch_options, drop):
        if not drop:
            return launch_options
        cleaned = launchopts.remove(launch_options, {"env": drop, "args": [], "cmd": False})
        if cleaned.strip() == launchopts.CMD:
            return ""
        return cleaned

    @staticmethod
    def clean_orphaned_sr(launch_options):
        """Strip orphaned VELA_NPUSR* (+ accompanying WSI bypass) tokens left in Steam launch options after state removal (VELA-2WACV2)."""
        if not isinstance(launch_options, str) or "VELA_NPUSR" not in launch_options:
            return launch_options
        before = _before_cmd_words(launch_options)
        has_npusr = any(
            (n == "VELA_NPUSR" or n.startswith("VELA_NPUSR_"))
            for n in (launchopts.env_name(tok) or "" for tok in before)
        )
        if not has_npusr:
            return launch_options
        drop = []
        for tok in before:
            name = launchopts.env_name(tok)
            if name and (name == "VELA_NPUSR" or name.startswith("VELA_NPUSR_")
                         or tok in ("ENABLE_GAMESCOPE_WSI=1", "GAMESCOPE_WSI_FORCE_BYPASS=1")):
                drop.append(tok)
        return NpuExtra._strip_managed_env(launch_options, drop)

    @staticmethod
    def clean_orphaned_fg(launch_options):
        """Strip orphaned VELA_NPUFG* / VELA_FG_* / VELA_ANTI_LAG tokens left in Steam launch options after state drift or removal."""
        if not isinstance(launch_options, str):
            return launch_options
        if "VELA_FG" not in launch_options and "VELA_NPUFG" not in launch_options and "VELA_ANTI_LAG" not in launch_options:
            return launch_options
        drop = []
        for tok in _before_cmd_words(launch_options):
            name = launchopts.env_name(tok)
            if name and (
                name == "VELA_NPUFG" or name.startswith("VELA_NPUFG_")
                or name == "VELA_FG" or name.startswith("VELA_FG_")
                or name == "VELA_ANTI_LAG"
            ):
                drop.append(tok)
        return NpuExtra._strip_managed_env(launch_options, drop)

    def apply(self, appid, launch_options, sr=None, fg=None, fg_mult=None, fg_cap=None,
              sr_res=None, sr_temporal=None, sr_sharp=None, fg_quality=None,
              sr_in_res=None, fg_lowfps_guard=None, npu_upscaler_active=False, fg_target_fps=None,
              sr_edge_aa=None, fg_anti_lag=None, fg_overlay=None, fg_latency=None,
              fg_reflex=None, fg_crt_beam=None, fg_hud_auto=None, fg_hud_offset=None,
              fg_hud_debug=None, fg_crop_4x3=None, fg_hw_pacing=None, compare=None,
              ac_auto_switch=None, intent_preset=None, last_ac_state=None,
              sr_deblock=None, esports_bypass=None, sr_preset=None, fg_preset=None,
              fg_depth_guide=None):
        """Update per-game Universal NPU Upscaler and NPU FrameGen settings + Wave 1-4 live options."""
        appid = str(appid)
        st = self.read(appid) or {}
        cur_sr, cur_res = normalize_sr_state(st.get("sr", "off"), st.get("sr_res"))
        if sr is not None and str(sr) not in SR_MODES:
            raise ValueError(f"unknown npu_sr mode {sr}")
        if sr_res is not None and str(sr_res) not in (*SR_RESOLUTIONS, "auto"):
            raise ValueError(f"unknown npu_sr res {sr_res}")
        if sr_in_res is not None and str(sr_in_res).strip().lower() not in SR_IN_RESES:
            raise ValueError(f"unknown npu_sr in_res {sr_in_res}")
        if sr_sharp is not None:
            if isinstance(sr_sharp, bool):
                raise ValueError(f"unknown npu_sr sharp {sr_sharp}")
            try:
                sharp_int = int(sr_sharp)
            except (TypeError, ValueError) as exc:
                raise ValueError(f"unknown npu_sr sharp {sr_sharp}") from exc
            if sharp_int not in SR_SHARP_LEVELS:
                raise ValueError(f"unknown npu_sr sharp {sr_sharp}")
        if sr_edge_aa is not None:
            if isinstance(sr_edge_aa, bool):
                raise ValueError(f"unknown npu_sr edge_aa {sr_edge_aa}")
            try:
                ea_int = int(sr_edge_aa)
            except (TypeError, ValueError) as exc:
                raise ValueError(f"unknown npu_sr edge_aa {sr_edge_aa}") from exc
            if ea_int not in SR_EDGE_AA_LEVELS:
                raise ValueError(f"unknown npu_sr edge_aa {sr_edge_aa}")
        if fg_quality is not None and str(fg_quality).strip().lower() not in FG_QUALITIES:
            raise ValueError(f"unknown npu_fg quality {fg_quality}")
        if fg_target_fps is not None:
            if isinstance(fg_target_fps, bool):
                raise ValueError(f"unknown npu_fg target_fps {fg_target_fps}")
            try:
                tfps_int = int(fg_target_fps)
            except (TypeError, ValueError) as exc:
                raise ValueError(f"unknown npu_fg target_fps {fg_target_fps}") from exc
            if tfps_int not in FG_TARGET_FPS:
                raise ValueError(f"unknown npu_fg target_fps {fg_target_fps}")
        if sr_deblock is not None:
            if isinstance(sr_deblock, bool):
                raise ValueError(f"unknown npu_sr deblock {sr_deblock}")
            try:
                db_int = int(sr_deblock)
            except (TypeError, ValueError) as exc:
                raise ValueError(f"unknown npu_sr deblock {sr_deblock}") from exc
            if db_int not in SR_DEBLOCK_LEVELS:
                raise ValueError(f"unknown npu_sr deblock {sr_deblock}")
        new_sr, new_res = normalize_sr_state(cur_sr if sr is None else sr, cur_res if sr_res is None else sr_res)
        new_temporal = bool(st.get("sr_temporal")) if sr_temporal is None else bool(sr_temporal)
        new_sharp = normalize_sr_sharp(st.get("sr_sharp")) if sr_sharp is None else normalize_sr_sharp(sr_sharp)
        new_deblock = normalize_sr_deblock(st.get("sr_deblock")) if sr_deblock is None else normalize_sr_deblock(sr_deblock)
        new_edge_aa = normalize_sr_edge_aa(st.get("sr_edge_aa")) if sr_edge_aa is None else normalize_sr_edge_aa(sr_edge_aa)
        new_in_res = normalize_sr_in_res(st.get("sr_in_res")) if sr_in_res is None else normalize_sr_in_res(sr_in_res)
        was_fg = bool(st.get("fg"))
        new_fg = was_fg if fg is None else bool(fg)
        new_esports = bool(st.get("esports_bypass", False)) if esports_bypass is None else bool(esports_bypass)
        cur_mult = normalize_fg_mult(st.get("fg_mult"))
        new_mult = cur_mult if fg_mult is None else normalize_fg_mult(fg_mult)
        cur_cap = normalize_fg_cap(st.get("fg_cap"))
        new_cap = cur_cap if fg_cap is None else normalize_fg_cap(fg_cap)
        cur_tfps = normalize_fg_target_fps(st.get("fg_target_fps"))
        new_tfps = cur_tfps if fg_target_fps is None else normalize_fg_target_fps(fg_target_fps)
        # Base FPS Cap and Target FPS (Fractional PLL) are mutually exclusive so they never fight each other
        if fg_target_fps is not None and new_tfps > 0 and (fg_cap is None or normalize_fg_cap(fg_cap) == cur_cap):
            new_cap = 0
        elif fg_cap is not None and new_cap > 0 and (fg_target_fps is None or normalize_fg_target_fps(fg_target_fps) == cur_tfps):
            new_tfps = 0
        if new_tfps > 0 and new_cap > 0:
            new_cap = 0
        pinned = bool(st.get("fg_quality_pinned"))
        if fg_quality is not None:
            new_fg_quality = normalize_fg_quality(fg_quality)
            pinned = True
        elif fg is True and not was_fg and not pinned:
            any_npu_sr = bool(npu_upscaler_active) or (new_sr != "off")
            high_htp = isinstance(self.chip, dict) and (
                self.chip.get("npu_graphs") in ("v79", "v81")
                or str(self.chip.get("soc") or "").upper() in ("SM8750", "SM8850")
            )
            new_fg_quality = FG_QUALITY_DEFAULT if (high_htp or not any_npu_sr) else "fast"
        else:
            new_fg_quality = normalize_fg_quality(st.get("fg_quality"))
        cur_lfg = bool(st.get("fg_lowfps_guard", True))
        new_lfg = cur_lfg if fg_lowfps_guard is None else bool(fg_lowfps_guard)
        cur_al = bool(st.get("fg_anti_lag", False))
        new_al = cur_al if fg_anti_lag is None else bool(fg_anti_lag)
        if fg_overlay is not None:
            if isinstance(fg_overlay, bool):
                raise ValueError(f"unknown npu_fg overlay {fg_overlay}")
            if isinstance(fg_overlay, str):
                if fg_overlay.strip().lower() not in ("off", "none", "0", "compact", "pill", "1", "graph", "full", "2"):
                    raise ValueError(f"unknown npu_fg overlay {fg_overlay}")
            else:
                try:
                    ov_i = int(fg_overlay)
                except (TypeError, ValueError) as exc:
                    raise ValueError(f"unknown npu_fg overlay {fg_overlay}") from exc
                if ov_i not in FG_OVERLAY_MODES:
                    raise ValueError(f"unknown npu_fg overlay {fg_overlay}")
        new_ov = normalize_fg_overlay(st.get("fg_overlay")) if fg_overlay is None else normalize_fg_overlay(fg_overlay)
        if fg_latency is not None:
            if isinstance(fg_latency, bool):
                raise ValueError(f"unknown npu_fg latency {fg_latency}")
            if isinstance(fg_latency, int):
                if fg_latency not in (0, 1, 2):
                    raise ValueError(f"unknown npu_fg latency {fg_latency}")
            elif str(fg_latency).strip().lower() not in ("microlag", "micro", "0", "zerolag", "zero", "0ms", "1", "buffered", "1f", "classic", "2"):
                raise ValueError(f"unknown npu_fg latency {fg_latency}")
        new_lat = normalize_fg_latency(st.get("fg_latency")) if fg_latency is None else normalize_fg_latency(fg_latency)
        new_reflex = bool(st.get("fg_reflex", True)) if fg_reflex is None else bool(fg_reflex)
        new_crt = bool(st.get("fg_crt_beam", False)) if fg_crt_beam is None else bool(fg_crt_beam)
        new_hud_auto = bool(st.get("fg_hud_auto", False)) if fg_hud_auto is None else bool(fg_hud_auto)
        new_hud_offset = normalize_hud_offset(st.get("fg_hud_offset")) if fg_hud_offset is None else normalize_hud_offset(fg_hud_offset)
        new_hud_debug = bool(st.get("fg_hud_debug", False)) if fg_hud_debug is None else bool(fg_hud_debug)
        new_crop_4x3 = normalize_auto_tri(st.get("fg_crop_4x3")) if fg_crop_4x3 is None else normalize_auto_tri(fg_crop_4x3)
        new_hw_pacing = normalize_auto_tri(st.get("fg_hw_pacing")) if fg_hw_pacing is None else normalize_auto_tri(fg_hw_pacing)
        new_depth_guide = normalize_fg_depth_guide(st.get("fg_depth_guide")) if fg_depth_guide is None else normalize_fg_depth_guide(fg_depth_guide)
        new_compare = normalize_compare(st.get("compare")) if compare is None else normalize_compare(compare)
        new_ac_auto = bool(st.get("ac_auto_switch", False)) if ac_auto_switch is None else bool(ac_auto_switch)
        manual_tune = any(x is not None for x in (sr, fg, fg_mult, fg_cap, sr_res, sr_temporal, sr_sharp, fg_quality, sr_in_res, fg_target_fps, fg_crt_beam, sr_deblock, esports_bypass))
        if intent_preset is not None:
            new_intent = normalize_intent_preset(intent_preset)
        elif manual_tune:
            new_intent = "custom"
        else:
            new_intent = normalize_intent_preset(st.get("intent_preset"))
        sr_manual = any(x is not None for x in (sr, sr_res, sr_in_res, sr_temporal, sr_sharp, sr_edge_aa, sr_deblock))
        fg_manual = any(x is not None for x in (
            fg, fg_mult, fg_cap, fg_quality, fg_target_fps, fg_latency, fg_crt_beam, esports_bypass,
            fg_anti_lag, fg_reflex, fg_hud_auto, fg_hud_offset, fg_hud_debug, fg_crop_4x3, fg_hw_pacing,
            fg_depth_guide,
        ))
        cur_sr_p = st.get("sr_preset") if "sr_preset" in st else (
            st.get("intent_preset") if st.get("intent_preset") in SR_PRESETS and st.get("intent_preset") != "custom" else None
        )
        cur_fg_p = st.get("fg_preset") if "fg_preset" in st else (
            st.get("intent_preset") if st.get("intent_preset") in FG_PRESETS and st.get("intent_preset") != "custom" else None
        )
        if sr_preset is not None:
            new_sr_preset = normalize_sr_preset(sr_preset)
        elif sr_manual:
            new_sr_preset = "custom"
        else:
            new_sr_preset = cur_sr_p
        if fg_preset is not None:
            new_fg_preset = normalize_fg_preset(fg_preset)
        elif fg_manual:
            new_fg_preset = "custom"
        else:
            new_fg_preset = cur_fg_p
        new_last_ac = st.get("last_ac_state") if last_ac_state is None else last_ac_state
        if new_sr != "off" and not self.sr_layer_found():
            raise RuntimeError(f"plugin files assets/npu ({SR_LIB}, {SR_MANIFEST}) are missing")
        if new_fg and not self.fg_layer_found():
            raise RuntimeError(f"plugin files assets/npu ({FG_LIB}, {FG_MANIFEST}) are missing")

        # Always update the live control files so a running game reacts immediately
        fg_live_touch = (
            fg is not None or fg_mult is not None or fg_cap is not None or fg_quality is not None
            or fg_lowfps_guard is not None or fg_target_fps is not None or fg_overlay is not None
            or fg_latency is not None or fg_reflex is not None or fg_crt_beam is not None
            or fg_hud_auto is not None or fg_hud_offset is not None or fg_hud_debug is not None
            or fg_crop_4x3 is not None or fg_hw_pacing is not None or compare is not None
            or esports_bypass is not None or fg_depth_guide is not None
        )
        if fg_live_touch:
            self.write_live_fg(
                appid, bool(new_fg and not new_esports), new_mult, new_cap, new_fg_quality,
                lowfps_guard=new_lfg, target_fps=new_tfps, overlay=new_ov, latency=new_lat,
                reflex=new_reflex, crt_beam=new_crt, hud_auto=new_hud_auto,
                hud_offset=new_hud_offset, hud_debug=new_hud_debug,
                crop_4x3=new_crop_4x3, hw_pacing=new_hw_pacing, compare=new_compare,
                depth_guide=new_depth_guide,
            )
        if sr is not None or sr_res is not None or sr_temporal is not None or sr_sharp is not None or sr_in_res is not None or sr_edge_aa is not None or compare is not None or sr_deblock is not None:
            self.write_live_sr(
                appid, new_sr, new_res, new_temporal, new_sharp,
                in_res=new_in_res, edge_aa=new_edge_aa, compare=new_compare,
                deblock=new_deblock,
            )

        tokens = self.tokens_for(
            new_sr, new_fg, appid=appid, fg_mult=new_mult, sr_res=new_res,
            sr_sharp=new_sharp, fg_quality=new_fg_quality, sr_in_res=new_in_res,
            fg_target_fps=new_tfps, sr_edge_aa=new_edge_aa,
            fg_anti_lag=new_al, fg_overlay=new_ov, fg_latency=new_lat,
            fg_reflex=new_reflex, fg_crt_beam=new_crt, fg_hud_auto=new_hud_auto,
            fg_hud_offset=new_hud_offset, fg_hud_debug=new_hud_debug,
            fg_crop_4x3=new_crop_4x3, fg_hw_pacing=new_hw_pacing, compare=new_compare,
            sr_deblock=new_deblock, fg_depth_guide=new_depth_guide,
        )
        had = bool(st.get("tokens"))
        if not tokens:
            if not had:
                return self.clean_orphaned_fg(self.clean_orphaned_sr(launch_options))
            if launch_options is None or launch_options == st.get("launch_set"):
                restored = st.get("launch_prev") or ""
            else:
                restored = launchopts.remove(launch_options, self.record(st))
            restored = self.clean_orphaned_fg(self.clean_orphaned_sr(restored))
            if st.get("anticheat_override") is True:
                self._write(appid, {"anticheat_override": True})
            else:
                try:
                    os.remove(self._state_path(appid))
                except OSError:
                    pass
            self.sync_manifests()
            self.log(f"npu_extra: {appid} off, launch: {restored}")
            return restored

        prev_ac_ov = bool(st.get("anticheat_override") is True)
        if had:
            prev_rec = self.record(st)
            base = launchopts.remove(launch_options or "", prev_rec)
            base = self.clean_orphaned_fg(self.clean_orphaned_sr(base))
            if launch_options is not None:
                st["launch_prev"] = base
            new, rec = launchopts.add(base, tokens)
            if prev_rec.get("cmd") and not rec["cmd"] and launchopts.CMD in launchopts.words(base):
                rec["cmd"] = True
        else:
            base = self.clean_orphaned_fg(self.clean_orphaned_sr(launch_options)) if isinstance(launch_options, str) else launch_options
            st = {"launch_prev": base, "installed_at": time.time()}
            if prev_ac_ov:
                st["anticheat_override"] = True
            new, rec = launchopts.add(base or "", tokens)

        st.update({
            "sr": new_sr,
            "sr_res": new_res,
            "sr_in_res": new_in_res,
            "sr_temporal": new_temporal,
            "sr_sharp": new_sharp,
            "sr_deblock": new_deblock,
            "sr_edge_aa": new_edge_aa,
            "fg": new_fg,
            "esports_bypass": new_esports,
            "fg_mult": new_mult,
            "fg_cap": new_cap,
            "fg_target_fps": new_tfps,
            "fg_quality": new_fg_quality,
            "fg_quality_pinned": pinned,
            "fg_lowfps_guard": new_lfg,
            "fg_anti_lag": new_al,
            "fg_overlay": new_ov,
            "fg_latency": new_lat,
            "fg_reflex": new_reflex,
            "fg_crt_beam": new_crt,
            "fg_hud_auto": new_hud_auto,
            "fg_hud_offset": new_hud_offset,
            "fg_hud_debug": new_hud_debug,
            "fg_crop_4x3": new_crop_4x3,
            "fg_hw_pacing": new_hw_pacing,
            "fg_depth_guide": new_depth_guide,
            "compare": new_compare,
            "ac_auto_switch": new_ac_auto,
            "intent_preset": new_intent,
            "sr_preset": new_sr_preset,
            "fg_preset": new_fg_preset,
            "last_ac_state": new_last_ac,
            "tokens": tokens,
            "added": rec,
            "launch_set": new,
            "updated_at": time.time(),
        })
        self._write(appid, st)
        self.sync_manifests()
        mult_lbl = f"{new_mult}x" if isinstance(new_mult, int) else str(new_mult)
        self.log(
            f"npu_extra: {appid} sr={new_sr} res={new_res} in_res={new_in_res} temporal={int(new_temporal)} sharp={new_sharp} "
            f"fg={int(new_fg)} mult={mult_lbl} cap={new_cap} target_fps={new_tfps} fg_quality={new_fg_quality} lowfps_guard={int(new_lfg)}, launch: {new}"
        )
        return new

    def apply_intent_preset(self, appid, launch_options, preset, builtin_upscaler=False):
        """Apply one-tap handheld intent preset: off | custom | endurance | balanced | sharpest | streamboost."""
        key = str(preset or "").strip().lower()
        if key == "off":
            return self.apply(
                appid, launch_options,
                sr="off", sr_res="game", fg=False,
                ac_auto_switch=False, intent_preset="custom",
                sr_preset="custom", fg_preset="custom",
            )
        if key == "custom":
            st = self.read(str(appid))
            if isinstance(st, dict) and (st.get("sr", "off") != "off" or st.get("fg")):
                return self.apply(
                    appid, launch_options,
                    ac_auto_switch=False, intent_preset="custom",
                    sr_preset="custom", fg_preset="custom",
                )
            return launch_options
        if key not in INTENT_PRESET_CFG:
            raise ValueError(f"unknown intent preset {preset}")
        cfg = dict(INTENT_PRESET_CFG[key])
        if builtin_upscaler and key != "streamboost":
            cfg["sr"] = "off"
            cfg["sr_res"] = "game"
        elif key == "sharpest" and not self.sr_cunny_hq_ready():
            cfg["sr"] = "cunny"
        if cfg.get("sr") != "off" and not self.sr_ready():
            cfg["sr"] = "enhance" if self.sr_layer_found() else "off"
        if cfg.get("fg") and not self.fg_ready():
            cfg["fg"] = False
        return self.apply(
            appid, launch_options,
            sr=cfg["sr"], sr_res=cfg["sr_res"], sr_temporal=cfg["sr_temporal"],
            sr_sharp=cfg["sr_sharp"], sr_edge_aa=cfg["sr_edge_aa"],
            sr_deblock=cfg.get("sr_deblock", SR_DEBLOCK_DEFAULT),
            esports_bypass=cfg.get("esports_bypass", False),
            fg=cfg["fg"], fg_mult=cfg["fg_mult"], fg_quality=cfg["fg_quality"],
            fg_cap=cfg["fg_cap"], fg_latency=cfg["fg_latency"],
            fg_crt_beam=cfg["fg_crt_beam"], intent_preset=key,
            sr_preset=(key if key in SR_PRESETS else "custom"),
            fg_preset=(key if key in FG_PRESETS else "custom"),
        )

    def apply_sr_preset(self, appid, launch_options, preset, builtin_upscaler=False):
        """Apply independent Upscale preset: off | custom | light | balanced | sharpest | streamboost."""
        key = str(preset or "").strip().lower()
        if key == "off":
            return self.apply(
                appid, launch_options,
                sr="off", sr_res="game", sr_deblock=0,
                sr_preset="custom",
            )
        if key == "custom":
            st = self.read(str(appid))
            if isinstance(st, dict) and (st.get("sr", "off") != "off" or st.get("fg")):
                return self.apply(appid, launch_options, sr_preset="custom")
            return launch_options
        if key not in SR_PRESET_CFG:
            raise ValueError(f"unknown sr preset {preset}")
        cfg = dict(SR_PRESET_CFG[key])
        if builtin_upscaler and key != "streamboost":
            return self.apply(
                appid, launch_options,
                sr="off", sr_res="game", sr_deblock=0,
                sr_preset=key,
            )
        if cfg["sr"] == "cunny_hq" and not self.sr_cunny_hq_ready():
            cfg["sr"] = "cunny"
        if cfg["sr"] not in ("off", "enhance") and not self.sr_ready():
            cfg["sr"] = "enhance" if self.sr_layer_found() else "off"
        return self.apply(
            appid, launch_options,
            sr=cfg["sr"], sr_res=cfg["sr_res"], sr_in_res=cfg["sr_in_res"],
            sr_temporal=cfg["sr_temporal"], sr_sharp=cfg["sr_sharp"],
            sr_edge_aa=cfg["sr_edge_aa"], sr_deblock=cfg["sr_deblock"],
            sr_preset=key,
        )

    def apply_fg_preset(self, appid, launch_options, preset):
        """Apply independent FrameGen preset: off | custom | endurance | balanced | sharpest | streamboost."""
        key = str(preset or "").strip().lower()
        if key == "off":
            return self.apply(
                appid, launch_options,
                fg=False, esports_bypass=False,
                ac_auto_switch=False, fg_preset="custom",
            )
        if key == "custom":
            st = self.read(str(appid))
            if isinstance(st, dict) and (st.get("sr", "off") != "off" or st.get("fg")):
                return self.apply(appid, launch_options, ac_auto_switch=False, fg_preset="custom")
            return launch_options
        if key not in FG_PRESET_CFG:
            raise ValueError(f"unknown fg preset {preset}")
        cfg = dict(FG_PRESET_CFG[key])
        if cfg["fg_quality"] == "ultra" and not self.fg_ultra_ready():
            cfg["fg_quality"] = "quality"
        if cfg["fg"] and not self.fg_ready():
            cfg["fg"] = False
        return self.apply(
            appid, launch_options,
            fg=cfg["fg"], fg_mult=cfg["fg_mult"], fg_quality=cfg["fg_quality"],
            fg_cap=cfg["fg_cap"], fg_target_fps=cfg["fg_target_fps"],
            fg_latency=cfg["fg_latency"], fg_crt_beam=cfg["fg_crt_beam"],
            esports_bypass=cfg["esports_bypass"], fg_preset=key,
        )

    def apply_ac_auto_switch(self, appid, launch_options, on_ac):
        """Automatically switch FrameGen between AC ('balanced') and Battery ('endurance') when enabled."""
        appid = str(appid)
        st = self.read(appid)
        if not isinstance(st, dict) or not st.get("ac_auto_switch"):
            return None
        if not st.get("fg"):
            return None
        tag = "ac" if on_ac else "battery"
        if st.get("last_ac_state") == tag:
            return None
        preset = "balanced" if on_ac else "endurance"
        cfg = FG_PRESET_CFG[preset]
        fg_on = bool(cfg["fg"]) and self.fg_ready()
        return self.apply(
            appid, launch_options,
            fg=fg_on,
            fg_mult=cfg["fg_mult"],
            fg_quality=cfg["fg_quality"],
            fg_cap=cfg["fg_cap"],
            fg_target_fps=0,
            ac_auto_switch=True, fg_preset=preset, intent_preset=preset, last_ac_state=tag,
        )

    def remove_conflict(self, appid, launch_options, tokens):
        """Remove player-confirmed conflicting launch tokens cleanly without touching any other option."""
        appid = str(appid)
        toks = [str(t) for t in (tokens or ()) if isinstance(t, str) and t.strip()]
        if not toks or launch_options is None:
            return launch_options
        rec = {"env": toks, "args": [], "cmd": False}
        cleaned = launchopts.remove(launch_options, rec)
        st = self.read(appid)
        if isinstance(st, dict):
            changed = False
            if isinstance(st.get("launch_prev"), str):
                prev_clean = launchopts.remove(st["launch_prev"], rec)
                if prev_clean != st["launch_prev"]:
                    st["launch_prev"] = prev_clean
                    changed = True
            if isinstance(st.get("launch_set"), str):
                set_clean = launchopts.remove(st["launch_set"], rec)
                if set_clean != st["launch_set"]:
                    st["launch_set"] = set_clean
                    changed = True
            if changed:
                st["updated_at"] = time.time()
                self._write(appid, st)
        self.log(f"npu_extra: {appid} removed conflict tokens {toks}, launch: {cleaned}")
        return cleaned

    def status(self, appid, running=False, launch_options=None, window=None, app_name=None, install_dir=None):
        appid = str(appid)
        st = self.read(appid) or {}
        sr, sr_res = normalize_sr_state(st.get("sr", "off"), st.get("sr_res"))
        fg = bool(st.get("fg"))
        esports_bypass = bool(st.get("esports_bypass", False))
        fg_mult = normalize_fg_mult(st.get("fg_mult"))
        fg_target_fps = normalize_fg_target_fps(st.get("fg_target_fps"))
        fg_cap = 0 if fg_target_fps > 0 else normalize_fg_cap(st.get("fg_cap"))
        rt = self._running_state(appid, running)
        fg_live = bool(rt["fg_live"])
        fg_loaded = bool(rt["fg_loaded"])
        fg_anti_lag = bool(st.get("fg_anti_lag", False))
        fg_overlay = normalize_fg_overlay(st.get("fg_overlay"))
        fg_latency = normalize_fg_latency(st.get("fg_latency"))
        fg_running = bool(running and ((fg_live and fg and not esports_bypass) or (fg_loaded and not fg_live)))
        fg_needs_restart = bool(running and (
            (fg and not fg_loaded)
            or (not fg and fg_loaded and not fg_live)
            or (fg and fg_loaded and bool(fg_anti_lag) != bool(rt.get("fg_anti_lag_loaded")))
        ))
        sr_live = bool(rt.get("sr_live"))
        sr_standby = bool(rt.get("sr_standby"))
        sr_loaded = rt["sr_mode"] if running else "off"
        if not running:
            sr_running = "off"
            sr_needs_restart = False
        elif sr_live and (sr_loaded != "off" or sr_standby):
            # Live SR (explicit or zero-restart standby) hot-swaps models (QuickSRNet <-> SESR-M11) and Off/On without forcing restart.
            sr_needs_restart = False
            sr_running = sr
        else:
            sr_running = sr_loaded
            sr_needs_restart = bool(sr != sr_running)
        sr_tel = self._read_telemetry(self.sr_status_path(appid)) if running else None
        fg_tel = self._read_telemetry(self.fg_status_path(appid)) if running else None
        sr_tokens_stale = bool(sr != "off" and (
            "GAMESCOPE_WSI_FORCE_BYPASS=1" not in (st.get("tokens") or []) or
            not any(t.startswith("VELA_NPUSR_MODEL=") for t in (st.get("tokens") or []))
        ))
        win_str = str(window).strip() if isinstance(window, str) else ""
        sr_res_stale = bool(sr != "off" and sr_res == "game" and win_str in V015_STEAM_RESES)
        fg_tokens_stale = bool(fg and any(tok in (st.get("tokens") or []) for tok in LEGACY_FG_LATENCY_TOKENS))
        lo_check = launch_options if isinstance(launch_options, str) else st.get("launch_set")
        conflicts = detect_conflicts(lo_check, sr=sr, fg=fg, home=self.home)
        gs_fps, gs_refresh = read_gamescope_limits() if (fg and running) else (0, 0)
        if fg and gs_fps > 0:
            mult_num = 2 if fg_mult == "auto" else int(fg_mult or 2)
            eff_mult_div = 3 if (fg_target_fps > 0) else max(2, mult_num)
            tel_active = isinstance(fg_tel, dict) and fg_tel.get("state") == "active"
            shown_fps = float(fg_tel.get("shownFps") or 0.0) if tel_active else 0.0
            base_fps = float(fg_tel.get("baseFps") or 0.0) if tel_active else 0.0
            exceeding_atom = tel_active and (shown_fps > gs_fps + 3.0 or base_fps > (gs_fps / max(2, mult_num)) + 3.0)
            pinned_to_cap = tel_active and ((gs_fps - 4.0) <= shown_fps <= (gs_fps + 3.0)) and (base_fps >= (gs_fps / eff_mult_div) - 3.0)
            # When display is at >gs_fps Hz (e.g. 120 Hz panel with stale GAMESCOPE_FPS_LIMIT=60),
            # suppress the cap warning unless live telemetry confirms output is actively pinned near gs_fps.
            stale_high_hz = bool(gs_refresh > gs_fps and not pinned_to_cap)
            over_cap = (fg_cap > 0 and fg_cap * mult_num > gs_fps + 5)
            over_tfps = (fg_target_fps > 0 and fg_target_fps > gs_fps + 5)
            low_gs = (mult_num >= 3 and gs_fps <= 60)
            if (over_cap or over_tfps or low_gs) and not exceeding_atom and not stale_high_hz:
                conflicts.append({
                    "id": "gamescope_fps_cap",
                    "scope": "fg",
                    "title": f"Gamescope {gs_fps} FPS limit",
                    "detail": (
                        f"Steam frame rate limit ({gs_fps} FPS) caps FrameGen output below {mult_num}x pacing "
                        "and adds queue latency. Set Steam Frame Limit to Off or 120 FPS (use Vela Base FPS Cap instead)."
                    ),
                    "tokens": [],
                })
        return {
            "sr": sr,
            "sr_res": sr_res,
            "sr_in_res": normalize_sr_in_res(st.get("sr_in_res")),
            "sr_temporal": bool(st.get("sr_temporal")),
            "sr_sharp": normalize_sr_sharp(st.get("sr_sharp")),
            "sr_deblock": normalize_sr_deblock(st.get("sr_deblock")),
            "sr_edge_aa": normalize_sr_edge_aa(st.get("sr_edge_aa")),
            "sr_models": self.sr_models(),
            "fg": fg,
            "esports_bypass": esports_bypass,
            "streaming_app": detect_streaming_app(app_name, install_dir, lo_check),
            "fg_mult": fg_mult,
            "fg_cap": fg_cap,
            "fg_target_fps": fg_target_fps,
            "fg_quality": normalize_fg_quality(st.get("fg_quality")),
            "fg_quality_pinned": bool(st.get("fg_quality_pinned")),
            "fg_lowfps_guard": bool(st.get("fg_lowfps_guard", True)),
            "fg_anti_lag": fg_anti_lag,
            "fg_overlay": fg_overlay,
            "fg_latency": fg_latency,
            "fg_reflex": bool(st.get("fg_reflex", True)),
            "fg_crt_beam": bool(st.get("fg_crt_beam", False)),
            "fg_hud_auto": bool(st.get("fg_hud_auto", False)),
            "fg_hud_offset": normalize_hud_offset(st.get("fg_hud_offset")),
            "fg_hud_debug": bool(st.get("fg_hud_debug", False)),
            "fg_crop_4x3": normalize_auto_tri(st.get("fg_crop_4x3")),
            "fg_hw_pacing": normalize_auto_tri(st.get("fg_hw_pacing")),
            "fg_depth_guide": normalize_fg_depth_guide(st.get("fg_depth_guide")),
            "compare": normalize_compare(st.get("compare")),
            "ac_auto_switch": bool(st.get("ac_auto_switch", False)),
            "intent_preset": normalize_intent_preset(st.get("intent_preset")),
            "sr_preset": (
                normalize_sr_preset(st["sr_preset"])
                if "sr_preset" in st and st["sr_preset"] is not None
                else (st.get("intent_preset") if st.get("intent_preset") in SR_PRESETS and st.get("intent_preset") != "custom" else None)
            ),
            "fg_preset": (
                normalize_fg_preset(st["fg_preset"])
                if "fg_preset" in st and st["fg_preset"] is not None
                else (st.get("intent_preset") if st.get("intent_preset") in FG_PRESETS and st.get("intent_preset") != "custom" else None)
            ),
            "fg_rife_ready": self.fg_rife_ready(),
            "fg_ultra_ready": self.fg_ultra_ready(),
            "gs_fps_limit": gs_fps,
            "gs_refresh": gs_refresh,
            "sr_layer": self.sr_layer_found(),
            "fg_layer": self.fg_layer_found(),
            "sr_installed": self.sr_installed(),
            "fg_installed": self.fg_installed(),
            "sr_ready": self.sr_ready(),
            "sr_cunny_ready": self.sr_cunny_ready(),
            "sr_cunny_hq_ready": self.sr_cunny_hq_ready(),
            "sr_ultra_ready": self.sr_ultra_ready(),
            "fg_ready": self.fg_ready(),
            "active": sr != "off" or fg,
            "fg_live": fg_live,
            "fg_loaded": fg_loaded,
            "fg_running": fg_running,
            "fg_needs_restart": fg_needs_restart,
            "sr_live": sr_live,
            "sr_running": sr_running,
            "sr_needs_restart": sr_needs_restart,
            "sr_tokens_stale": sr_tokens_stale,
            "sr_res_stale": sr_res_stale,
            "fg_tokens_stale": fg_tokens_stale,
            "conflicts": conflicts,
            "sr_telemetry": sr_tel,
            "fg_telemetry": fg_tel,
            "anticheat_override": bool(st.get("anticheat_override", False)),
        }
