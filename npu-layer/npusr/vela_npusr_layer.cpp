/* Prototype 1: Universal Any-Game Spatial Neural Upscaler Vulkan Swapchain Layer
 * Intercepts any Vulkan / DXVK / VKD3D game's swapchain (no engine hooks!),
 * lets the game render at half-res (960x540 for 1080p or 640x360 for 720p),
 * runs zero-copy Adreno pack_rgb8 -> Hexagon NPU QuickSRNet 2x -> Adreno unpack_rgb8 -> real swapchain! */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include "fsr4npu.h"
#include "pack_rgb8_spv.h"
#include "pack_s2d4_spv.h"
#include "pack_s2d4_fast_spv.h"
#include "unpack_rgb8_spv.h"
#include "unpack_rgba8_spv.h"
#include "unpack_d2s2_spv.h"
#include "unpack_d2s3_spv.h"
#include "pyr_luma0_spv.h"
#include "pyr_down_spv.h"
#include "flow_coarse_spv.h"
#include "flow_cand_spv.h"
#include "flow_lk_iter_spv.h"
#include "unpack_temporal_d2s2_spv.h"
#include "unpack_temporal_d2s3_spv.h"
#include "temporal_resolve_spv.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include "../vela_excluded_procs.h"
#include "../vela_vk_pipe_cache.h"
#include "../vela_clockwork_ipc.h"
#include "enhance_resolve_spv.h"
#include "scrgb_reconstruct_spv.h"
#include "compare_wipe_spv.h"
#include "stream_deblock_spv.h"

static uint32_t computeNpusrPipeCacheBuildHash() {
  uint32_t h = vela_pcache::fnv1a_str("vela-npusr-v0.30.2");
  auto mixArr = [&](const void* ptr, size_t bytes) {
    h = vela_pcache::fnv1a_step(h, &bytes, sizeof(bytes));
    h = vela_pcache::fnv1a_step(h, ptr, bytes);
  };
  mixArr(pack_rgb8_spv, sizeof(pack_rgb8_spv));
  mixArr(kPackS2d4Spv, sizeof(kPackS2d4Spv));
  mixArr(kPackS2d4FastSpv, sizeof(kPackS2d4FastSpv));
  mixArr(unpack_rgb8_spv, sizeof(unpack_rgb8_spv));
  mixArr(unpack_rgba8_spv, sizeof(unpack_rgba8_spv));
  mixArr(unpack_d2s2_spv, sizeof(unpack_d2s2_spv));
  mixArr(unpack_d2s3_spv, sizeof(unpack_d2s3_spv));
  mixArr(kPyrLuma0Spv, sizeof(kPyrLuma0Spv));
  mixArr(kPyrDownSpv, sizeof(kPyrDownSpv));
  mixArr(kFlowCoarseSpv, sizeof(kFlowCoarseSpv));
  mixArr(kFlowCandSpv, sizeof(kFlowCandSpv));
  mixArr(kFlowLkIterSpv, sizeof(kFlowLkIterSpv));
  mixArr(kUnpackTemporalD2s2Spv, sizeof(kUnpackTemporalD2s2Spv));
  mixArr(kUnpackTemporalD2s3Spv, sizeof(kUnpackTemporalD2s3Spv));
  mixArr(kTemporalResolveSpv, sizeof(kTemporalResolveSpv));
  mixArr(kEnhanceResolveSpv, sizeof(kEnhanceResolveSpv));
  mixArr(kScRgbReconstructSpv, sizeof(kScRgbReconstructSpv));
  mixArr(kCompareWipeSpv, sizeof(kCompareWipeSpv));
  mixArr(kStreamDeblockSpv, sizeof(kStreamDeblockSpv));
  return h;
}

static void pinWorkerOffPrimeCore() {
  static std::once_flag sOnce;
  static cpu_set_t sMask;
  static bool sValid = false;
  std::call_once(sOnce, []() {
    CPU_ZERO(&sMask);
    long nCpu = sysconf(_SC_NPROCESSORS_CONF);
    if (nCpu <= 1) return;
    if (nCpu > CPU_SETSIZE) nCpu = CPU_SETSIZE;
    unsigned long freqs[128] = {};
    long lim = (nCpu < 128) ? nCpu : 128;
    unsigned long maxFreq = 0, minFreq = ~0UL;
    int validFreqs = 0;
    for (long c = 0; c < lim; c++) {
      char path[96];
      snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", c);
      if (FILE* f = fopen(path, "r")) {
        unsigned long khz = 0;
        if (fscanf(f, "%lu", &khz) == 1 && khz > 0) {
          freqs[c] = khz;
          if (khz > maxFreq) maxFreq = khz;
          if (khz < minFreq) minFreq = khz;
          validFreqs++;
        }
        fclose(f);
      }
    }
    int setCnt = 0;
    if (validFreqs >= 2 && maxFreq > minFreq) {
      for (long c = 0; c < lim; c++) {
        if (freqs[c] > minFreq && freqs[c] < maxFreq) {
          CPU_SET((int)c, &sMask);
          setCnt++;
        }
      }
      if (setCnt == 0) {
        for (long c = 0; c < lim; c++) {
          if (freqs[c] > 0 && freqs[c] < maxFreq) {
            CPU_SET((int)c, &sMask);
            setCnt++;
          }
        }
      }
    }
    if (setCnt > 0) sValid = true;
  });
  if (sValid) {
    pthread_setaffinity_np(pthread_self(), sizeof(sMask), &sMask);
  }
}

static double now_ms() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static std::mutex gLogMu;
static FILE* gLogFp = nullptr;
static bool gLogInit = false;

static bool isExcludedLauncherProcess() {
  static int sCached = -1;
  if (sCached >= 0) return sCached != 0;
  if (const char* allow = getenv("VELA_NPUSR_ALLOW_LAUNCHERS"); allow && atoi(allow) != 0) {
    sCached = 0;
    return false;
  }
  bool excluded = vela_proc::is_excluded_process("VELA_NPUSR_FORCE_ENABLE");
  sCached = excluded ? 1 : 0;
  return excluded;
}

struct BlitRect {
  int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  bool fullCover = true;
};

static BlitRect computeAspectDstRect(uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH) {
  if (inW == 0 || inH == 0 || outW == 0 || outH == 0) {
    return {0, 0, (int32_t)outW, (int32_t)outH, true};
  }
  double inAR  = (double)inW  / (double)inH;
  double outAR = (double)outW / (double)outH;
  if (fabs(inAR - outAR) / outAR <= 0.02) {
    return {0, 0, (int32_t)outW, (int32_t)outH, true};
  }
  int32_t dw = (int32_t)outW;
  int32_t dh = (int32_t)outH;
  if (inAR > outAR) {
    dh = (int32_t)lround((double)outW / inAR);
    if (dh < 2) dh = 2;
    if (dh > (int32_t)outH) dh = (int32_t)outH;
  } else {
    dw = (int32_t)lround((double)outH * inAR);
    if (dw < 2) dw = 2;
    if (dw > (int32_t)outW) dw = (int32_t)outW;
  }
  int32_t x0 = ((int32_t)outW - dw) / 2;
  int32_t y0 = ((int32_t)outH - dh) / 2;
  bool full = (x0 == 0 && y0 == 0 && dw == (int32_t)outW && dh == (int32_t)outH);
  return {x0, y0, x0 + dw, y0 + dh, full};
}
static std::string detectSteamAppId() {
  const char* keys[3] = {"STEAM_COMPAT_APP_ID", "SteamAppId", "SteamGameId"};
  for (int i = 0; i < 3; i++) {
    const char* v = getenv(keys[i]);
    if (!v || !v[0] || !strcmp(v, "0")) continue;
    bool digits = true;
    for (const char* p = v; *p; p++) {
      if (*p < '0' || *p > '9') { digits = false; break; }
    }
    if (!digits) continue;
    unsigned long long num = strtoull(v, nullptr, 10);
    if (num == 0) continue;
    if (i == 2 && num >= (1ULL << 32)) num >>= 32;
    if (num == 0) continue;
    return std::to_string(num);
  }
  return "";
}

static bool resolveSrLiveContext(std::string& outLivePath, bool& outImplicitStandby) {
  outLivePath.clear();
  outImplicitStandby = false;
  if (isExcludedLauncherProcess()) return false;
  if (const char* dis = getenv("DISABLE_VELA_NPUSR"); dis && atoi(dis) != 0) return false;
  if (const char* lf = getenv("VELA_NPUSR_LIVE_FILE"); lf && lf[0]) {
    outLivePath = lf;
    return true;
  }
  if (const char* on = getenv("VELA_NPUSR"); on && atoi(on) != 0) {
    return true;
  }
  std::string aid = detectSteamAppId();
  if (aid.empty()) return false;
  outLivePath = "/tmp/vela-live/npusr-" + aid + ".ini";
  outImplicitStandby = true;
  return true;
}

static void logSr(const char* fmt, ...) {
  std::lock_guard<std::mutex> lk(gLogMu);
  if (!gLogInit) {
    gLogInit = true;
    const char* p = getenv("VELA_NPUSR_LOG_FILE");
    if (p && p[0]) {
      gLogFp = fopen(p, "a");
    } else {
      std::string aid = detectSteamAppId();
      if (!aid.empty()) {
        std::string autoLog = "/tmp/vela-live/npusr-" + aid + ".log";
        gLogFp = fopen(autoLog.c_str(), "a");
      }
    }
  }
  FILE* out = gLogFp ? gLogFp : stderr;
  fprintf(out, "[VELA_NPUSR] ");
  va_list ap; va_start(ap, fmt); vfprintf(out, fmt, ap); va_end(ap);
  fputc('\n', out);
  fflush(out);
}
#define LOGF(fmt, ...) logSr(fmt, ##__VA_ARGS__)

struct LiveCfg {
  std::string sr;
  std::string res;
  std::string inRes;
  std::string outRes;
  int preAA = -1; // -1 = unspecified, 0 = off, 1 = on
  int edgeAA = -1; // -1 = unspecified, 0 = off, 1 = pre-aa, 2 = pre+post aa
  int temporal = -1; // -1 = unspecified, 0 = off, 1 = on
  float temporalAlpha = -1.0f; // < 0 = unspecified
  int flowMode = -1; // -1 = unspecified, 0 = auto, 1 = hq (480p), 2 = fast (240p), 3 = off
  int sharp = -1; // -1 = unspecified, 0 = off, 1 = low, 2 = medium, 3 = high
  int compare = -1; // -1 = unspecified, 0..100 = split wipe %
  int deblock = -1; // -1 = unspecified, 0 = off, 1..3 = stream deblock/deband strength, 4 = auto adaptive 8x8
};

static int parseFlowMode(const std::string& v) {
  if (v == "auto" || v == "0") return 0;
  if (v == "hq" || v == "480" || v == "480p" || v == "1") return 1;
  if (v == "fast" || v == "240" || v == "240p" || v == "2") return 2;
  if (v == "off" || v == "none" || v == "static" || v == "3") return 3;
  return -1;
}

static const char* flowModeName(int m) {
  if (m == 1) return "hq";
  if (m == 2) return "fast";
  if (m == 3) return "off";
  return "auto";
}

static int parseDeblockLevel(const std::string& raw) {
  std::string v = raw;
  for (char& c : v) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  }
  if (v == "0" || v == "off" || v == "none" || v == "false") return 0;
  if (v == "1" || v == "light" || v == "low" || v == "subtle") return 1;
  if (v == "2" || v == "on" || v == "true" || v == "std" || v == "standard" || v == "med" || v == "medium") return 2;
  if (v == "3" || v == "strong" || v == "high" || v == "max") return 3;
  if (v == "4" || v == "auto" || v == "adaptive") return 4;
  return -1;
}

static int parseSharpLevel(const std::string& raw) {
  std::string v = raw;
  for (char& c : v) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  }
  if (v == "0" || v == "off" || v == "none" || v == "false") return 0;
  if (v == "1" || v == "low" || v == "subtle") return 1;
  if (v == "2" || v == "med" || v == "medium" || v == "default" || v == "normal") return 2;
  if (v == "3" || v == "high" || v == "crisp" || v == "max") return 3;
  return -1;
}

static int parseLegacyRcasLevel(const std::string& raw) {
  std::string v = raw;
  for (char& c : v) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  }
  if (v == "0" || v == "off" || v == "none" || v == "false") return 0;
  if (v == "1" || v == "on" || v == "true" || v == "2" || v == "med" || v == "medium") return 2;
  if (v == "3" || v == "high") return 3;
  if (v == "low") return 1;
  return -1;
}

static std::string normalizeSrModel(const std::string& m) {
  if (m == "off" || m == "0" || m == "false") return "off";
  if (m == "enhance" || m == "aa" || m == "native_aa" || m == "sharpen") return "enhance";
  if (m == "cunny_hq" || m == "cunny_quality") return "cunny_hq";
  if (m == "cunny" || m == "1" || m == "on") return "cunny";
  if (m == "sesr" || m == "ultra") return "sesr";
  if (m == "qsr" || m == "performance" || m == "quality") return "qsr";
  return "";
}

static uint32_t parseInResHeight(const std::string& raw, bool* specified = nullptr) {
  if (specified) *specified = false;
  if (raw.empty()) return 0;
  std::string v = raw;
  for (char& c : v) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  }
  if (v == "auto" || v == "0" || v == "off" || v == "game" || v == "native" || v == "none") {
    if (specified) *specified = true;
    return 0;
  }
  unsigned pw = 0, ph = 0;
  if (sscanf(v.c_str(), "%ux%u", &pw, &ph) == 2 && ph >= 360u && ph <= 1200u) {
    if (specified) *specified = true;
    return (uint32_t)ph;
  }
  if (!v.empty() && v.back() == 'p') v.pop_back();
  if (v == "360" || v == "480" || v == "540" || v == "600" || v == "720" || v == "800" || v == "810" || v == "900" || v == "960") {
    if (specified) *specified = true;
    return (uint32_t)atoi(v.c_str());
  }
  return 0;
}

static bool sameExtentOverrideAllowed(uint32_t inW, uint32_t inH, uint32_t ovH) {
  if (ovH == 0 || ovH >= inH) return false;
  if (inW < 640u || inW > 3840u || inH < 540u || inH > 2160u) return false;
  return (inH <= 800u) ? (ovH <= 480u) : (ovH * 5u <= inH * 4u);
}

static bool is900To1080Dims(uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH, uint32_t ovH) {
  return (ovH == 0u && outW == 1920u && outH == 1080u &&
          inW >= 1520u && inW < 1920u && inH >= 855u && inH < 1080u);
}

static bool resolveRenderRes(const std::string& resSpec, uint32_t dispW, uint32_t dispH,
                             const std::string& rawSr, uint32_t& wantW, uint32_t& wantH) {
  if (dispW < 640 || dispH < 360 || dispW == 0xFFFFFFFFu || dispH == 0xFFFFFFFFu) return false;
  std::string r = resSpec;
  if (r.empty()) {
    const char* re = getenv("VELA_NPUSR_RES");
    if (re && re[0]) r = re;
  }
  if (r == "game" || r == "native" || r == "none") return false;
  uint32_t w = 0, h = 0;
  if (r == "480p")      { w = 854;  h = 480; }
  else if (r == "540p") { w = 960;  h = 540; }
  else if (r == "600p") { w = 960;  h = 600; }
  else if (r == "648p") { w = 1152; h = 648; }
  else if (r == "720p") { w = 1280; h = 720; }
  else if (r == "800p") { w = 1280; h = 800; }
  else if (r == "960p") { w = 1708; h = 960; }
  else if (!r.empty() && r != "auto") {
    unsigned pw = 0, ph = 0;
    if (sscanf(r.c_str(), "%ux%u", &pw, &ph) == 2 || sscanf(r.c_str(), "%uX%u", &pw, &ph) == 2) {
      w = pw; h = ph;
    }
  }
  if (w == 0 || h == 0) {
    bool want15x = (rawSr == "quality") || (getenv("VELA_NPUSR_15X") && atoi(getenv("VELA_NPUSR_15X")) != 0);
    bool isUltrawide = (dispW * 10u > dispH * 19u); // > 1.9:1 (e.g. 2560x1080, 2400x1080, 3440x1440)
    bool is4x3 = (dispW * 10u <= dispH * 14u); // <= 1.4:1 (4:3, 5:4, 1:1 e.g. 1024x768, 1280x960, 1440x1080, 1600x1200)
    if ((isUltrawide && dispW >= 1920 && dispH >= 800) || (is4x3 && dispW >= 960 && dispH >= 720)) {
      w = (want15x ? (dispW * 2u / 3u) : (dispW / 2u)) & ~7u;
      h = (want15x ? (dispH * 2u / 3u) : (dispH / 2u)) & ~7u;
    } else if (dispW >= 2560 && dispH >= 1600) {
      w = 1280;
      h = 800;
    } else if (dispW >= 2560 && dispH >= 1440) {
      w = want15x ? 1708 : 1280;
      h = want15x ? 960  : 720;
    } else if (dispW >= 1920 && dispH >= 1200) {
      w = want15x ? 1280 : 960;
      h = want15x ? 800  : 600;
    } else if (dispW >= 1920 && dispH >= 1080) {
      w = want15x ? 1280 : 960;
      h = want15x ? 720  : 540;
    } else if (dispW >= 1280 && dispH >= 800 && !want15x) {
      w = 640;
      h = 400;
    } else if (dispW >= 1280 && dispH >= 720 && !want15x) {
      w = 640;
      h = 360;
    } else {
      return false;
    }
  }
  if (w < 320 || h < 180 || w >= dispW || h >= dispH) return false;
  wantW = w;
  wantH = h;
  return true;
}

static LiveCfg readLiveCfg(const std::string& path) {
  LiveCfg cfg{};
  FILE* f = fopen(path.c_str(), "r");
  if (!f) return cfg;
  int sharpVal = -1;
  int rcasVal = -1;
  char buf[256];
  while (fgets(buf, sizeof(buf), f)) {
    char* p = buf;
    while (*p) {
      while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
      if (!*p) break;
      if (*p == '#') break;
      char* tok = p;
      while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
      size_t len = (size_t)(p - tok);
      if (len > 3 && strncmp(tok, "sr=", 3) == 0) {
        cfg.sr.assign(tok + 3, len - 3);
        if (cfg.sr == "0") cfg.sr = "off";
      } else if (len > 4 && strncmp(tok, "res=", 4) == 0) {
        cfg.res.assign(tok + 4, len - 4);
      } else if (len > 7 && strncmp(tok, "in_res=", 7) == 0) {
        cfg.inRes.assign(tok + 7, len - 7);
      } else if (len > 11 && strncmp(tok, "override_h=", 11) == 0) {
        cfg.inRes.assign(tok + 11, len - 11);
      } else if (len > 4 && strncmp(tok, "out=", 4) == 0) {
        cfg.outRes.assign(tok + 4, len - 4);
      } else if (len > 6 && strncmp(tok, "preaa=", 6) == 0) {
        std::string v(tok + 6, len - 6);
        if (v == "0" || v == "off" || v == "false") cfg.preAA = 0;
        else if (v == "1" || v == "on" || v == "true") cfg.preAA = 1;
      } else if (len > 7 && strncmp(tok, "edgeaa=", 7) == 0) {
        std::string v(tok + 7, len - 7);
        if (v == "0" || v == "off" || v == "false") cfg.edgeAA = 0;
        else if (v == "1" || v == "pre" || v == "preaa") cfg.edgeAA = 1;
        else if (v == "2" || v == "on" || v == "true" || v == "both" || v == "prepost") cfg.edgeAA = 2;
      } else if (len > 9 && strncmp(tok, "temporal=", 9) == 0) {
        std::string v(tok + 9, len - 9);
        if (v == "0" || v == "off" || v == "false") cfg.temporal = 0;
        else if (v == "1" || v == "on" || v == "true") cfg.temporal = 1;
      } else if (len > 15 && strncmp(tok, "temporal_alpha=", 15) == 0) {
        std::string v(tok + 15, len - 15);
        char* endp = nullptr;
        float a = strtof(v.c_str(), &endp);
        if (endp != v.c_str()) {
          if (a < 0.05f) a = 0.05f;
          if (a > 1.0f) a = 1.0f;
          cfg.temporalAlpha = a;
        }
      } else if (len > 10 && strncmp(tok, "flow_mode=", 10) == 0) {
        std::string v(tok + 10, len - 10);
        int fm = parseFlowMode(v);
        if (fm >= 0) cfg.flowMode = fm;
      } else if (len > 6 && strncmp(tok, "sharp=", 6) == 0) {
        std::string v(tok + 6, len - 6);
        int sh = parseSharpLevel(v);
        if (sh >= 0) sharpVal = sh;
      } else if (len > 5 && strncmp(tok, "rcas=", 5) == 0) {
        std::string v(tok + 5, len - 5);
        int rc = parseLegacyRcasLevel(v);
        if (rc >= 0) rcasVal = rc;
      } else if (len > 8 && strncmp(tok, "compare=", 8) == 0) {
        int cp = atoi(std::string(tok + 8, len - 8).c_str());
        cfg.compare = std::clamp(cp, 0, 100);
      } else if (len > 8 && strncmp(tok, "deblock=", 8) == 0) {
        std::string v(tok + 8, len - 8);
        int db = parseDeblockLevel(v);
        if (db >= 0) cfg.deblock = db;
      }
    }
  }
  fclose(f);
  if (sharpVal >= 0) cfg.sharp = sharpVal;
  else if (rcasVal >= 0) cfg.sharp = rcasVal;
  return cfg;
}

struct DevData;

struct InstData {
  VkInstance inst;
  PFN_vkGetInstanceProcAddr gipa;
  PFN_vkDestroyInstance destroyInstance;
  PFN_vkGetPhysicalDeviceProperties getPhysProps;
  PFN_vkGetPhysicalDeviceMemoryProperties getPhysMemProps;
  PFN_vkGetPhysicalDeviceFeatures getPhysFeats;
  PFN_vkGetPhysicalDeviceFormatProperties getPhysFmtProps;
  PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR getSurfCaps;
  PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR getSurfCaps2;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties getQueueFamProps;
};

struct SwapState {
  DevData* ownerDev = nullptr;
  std::mutex opMu;
  bool tornDown = false;
  VkSwapchainKHR sc = VK_NULL_HANDLE;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  bool isGamescopeUpscaled = false;
  VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
  VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  bool isHdr10Pq = false;
  bool isScRgb = false;
  int compareSplit = 0;
  int streamDeblock = 0;
  uint32_t outW = 0, outH = 0, inW = 0, inH = 0;
  uint32_t netInW = 0, netInH = 0, netOutW = 0, netOutH = 0;
  uint32_t overrideInH = 0;
  bool sameExtentOverride = false;
  bool pendingGraphReload = false;
  bool wantRecreateToPass = false;
  bool sentRecreateOod = false;
  BlitRect dstRect{};
  bool isS2d4 = false;
  bool isD2s2 = false;
  bool isD2s3 = false;
  bool isRgba4 = false;
  int rcas = 2; // 0 = Off, 1 = Low, 2 = Medium (default), 3 = High
  bool canCopyOut = false;
  bool swapHasStorage = false;
  bool swapHasMutable = false;
  bool swapFmtListHasUnorm = false;
  bool canDirectOut = false;
  bool canDirectUnpack = false;
  bool hasNpuPipe = false;
  bool is900SsaaCapable = false;
  bool wantRecreateToNpu = false;
  int swapRB = 0;
  bool loggedSuboptimal = false;
  double lastSuboptCheckMs = -1e9;
  bool lastSuboptExpected = false;
  int acqErrLogCount = 0;
  double lastAcqErrLogMs = -1e9;
  bool loggedFrame0 = false;
  bool dbgLog = false;
  std::vector<VkImage> realImgs;
  std::vector<VkImageView> realViews;
  std::vector<VkImage> virtImgs;
  std::vector<VkDeviceMemory> virtMems;
  std::vector<VkImageView> virtViews;
  std::mutex acqMu;
  uint32_t virtCursor = 0;
  std::vector<uint32_t> virtToReal;
  std::vector<bool> virtBusy;
  std::vector<int> virtPackSlot;
  std::vector<int> virtUnpackSlot;
  std::vector<uint64_t> virtPackGen;
  std::vector<uint64_t> virtUnpackGen;
  std::atomic<uint64_t> packSubmitGen[2]{};
  std::atomic<uint64_t> packDoneGen[2]{};
  std::atomic<uint64_t> unpackSubmitGen[2]{};
  std::atomic<uint64_t> unpackDoneGen[2]{};
  VkImage outTmpImg[2] = {};
  VkDeviceMemory outTmpMem[2] = {};
  VkImageView outTmpView[2] = {};
  VkImage dummyLumaImg = VK_NULL_HANDLE;
  VkDeviceMemory dummyLumaMem = VK_NULL_HANDLE;
  VkImageView dummyLumaView = VK_NULL_HANDLE;
  bool dummyLumaInited = false;
  /* 512x2 1D HDR10 PQ LUT (R16_UNORM preferred / R16_SFLOAT fallback, 2 KB; 0 B on SDR!) */
  VkImage pqLutImg = VK_NULL_HANDLE;
  VkDeviceMemory pqLutMem = VK_NULL_HANDLE;
  VkImageView pqLutView = VK_NULL_HANDLE;
  VkBuffer pqLutStageBuf = VK_NULL_HANDLE;
  VkDeviceMemory pqLutStageMem = VK_NULL_HANDLE;
  bool pqLutUploaded = false;
  int pqLutStageSlot = -1;
  VkSampler samp = VK_NULL_HANDLE;

  fsr4npu* npu = nullptr;
  bool firstNpuDone = false;
  int dmabufFd = -1;
  uint64_t npuTot = 0, npuOff[FSR4NPU_MAXT] = {}, npuBytes[FSR4NPU_MAXT] = {};
  bool hasPp2 = false;
  uint64_t inOff[2] = {}, outOff[2] = {};
  VkBuffer npuBuf = VK_NULL_HANDLE;
  VkDeviceMemory npuMem = VK_NULL_HANDLE;

  VkDescriptorPool dpool = VK_NULL_HANDLE;
  VkDescriptorSetLayout dslPack = VK_NULL_HANDLE, dslPackFast = VK_NULL_HANDLE, dslUnpack = VK_NULL_HANDLE;
  VkPipelineLayout plPack = VK_NULL_HANDLE, plPackFast = VK_NULL_HANDLE, plUnpack = VK_NULL_HANDLE;
  VkPipeline pPack = VK_NULL_HANDLE, pPackFast[4] = {}, pUnpack[2] = {};
  std::vector<VkDescriptorSet> dsPack[2];
  std::vector<VkDescriptorSet> dsPackFast[2];
  VkDescriptorSet dsUnpack[2][2] = {};
  std::vector<VkDescriptorSet> dsUnpackDir[2];

  VkImage scRgbPerceptImg[2] = {};
  VkDeviceMemory scRgbPerceptMem[2] = {};
  VkImageView scRgbPerceptView[2] = {};
  VkDescriptorPool extraDpool = VK_NULL_HANDLE;
  VkDescriptorSetLayout dslScRgb = VK_NULL_HANDLE, dslCompare = VK_NULL_HANDLE;
  VkPipelineLayout plScRgb = VK_NULL_HANDLE, plCompare = VK_NULL_HANDLE;
  VkPipeline pScRgb = VK_NULL_HANDLE, pCompare = VK_NULL_HANDLE, pStreamDeblock = VK_NULL_HANDLE;
  VkDescriptorSet dsUnpackScRgb[2][2] = {};
  VkDescriptorSet dsUnpackTempScRgbWork[2] = {};
  VkDescriptorSet dsScRgbWork[2] = {};
  VkDescriptorSet dsCompareWork[2] = {};
  bool streamResInited = false;
  VkImage streamCleanImg[2] = {};
  VkDeviceMemory streamCleanMem[2] = {};
  VkImageView streamCleanView[2] = {};
  bool streamCleanInited[2] = {false, false};
  VkDescriptorPool streamDpool = VK_NULL_HANDLE;
  VkDescriptorSet dsStreamDeblock[2] = {};
  VkDescriptorSet dsPackFastStream[2] = {};
  VkDescriptorSet dsPackStream[2] = {};
  VkDescriptorSet dsEnhanceStream[2] = {};

  VkCommandPool cmdPool = VK_NULL_HANDLE;
  VkCommandBuffer cbPack[2] = {}, cbUnpack[2] = {};
  VkFence fencePack[2] = {}, fenceUnpack[2] = {};
  bool packInFlight[2] = {false, false};
  bool unpackInFlight[2] = {false, false};
  VkSemaphore semPackDone[2] = {};
  std::vector<VkSemaphore> semDone;
  std::vector<int> imgLastParity;
  int parity = 0;
  int npuSlot = 0;

  uint64_t frames = 0;
  double sumPack = 0, sumNpu = 0, sumUnpack = 0;
  bool active = false;

  /* Live ON/OFF & live Performance<->Ultra hot-swap via VELA_NPUSR_LIVE_FILE */
  bool liveMode = false;
  std::string livePath;
  std::string statusPath;
  double lastStatusWrite = 0.0;
  uint64_t liveStamp = 0;
  double lastLivePoll = 0.0;
  bool srEnabled = true;
  std::string srModel = "cunny";
  bool wantUltra = false;
  int preAA = 0;
  bool preAAExplicit = false;
  int edgeAA = 0; // 0 = off, 1 = pre-aa, 2 = pre+post aa (default for CuNNy 2x)
  bool edgeAAExplicit = false;
  bool rcasExplicit = false;
  bool postAaInited = false;
  VkImage postAaImg[2] = {};
  VkDeviceMemory postAaMem[2] = {};
  VkImageView postAaView[2] = {};
  VkDescriptorPool postAaDpool = VK_NULL_HANDLE;
  VkDescriptorSetLayout dslPostAa = VK_NULL_HANDLE;
  VkPipelineLayout plPostAa = VK_NULL_HANDLE;
  VkPipeline pPostAa = VK_NULL_HANDLE;
  VkDescriptorSet dsUnpackPostAa[2][2] = {};
  VkDescriptorSet dsPostAaTmp[2] = {};
  std::vector<VkDescriptorSet> dsPostAaDir[2];

  /* Unified Enhance / EWA / 900p SSAA Resolve (kMode 0=1:1 AA, 1=EWA-Jinc2, 2=5:4 SSAA Lanczos2) */
  bool enhancePipeInited = false;
  VkDescriptorSetLayout dslEnhance = VK_NULL_HANDLE;
  VkPipelineLayout plEnhance = VK_NULL_HANDLE;
  VkPipeline pEnhance[3][2] = {}; // [kMode 0..2][kRcasOn 0..1]
  bool enhanceResInited = false;
  VkDescriptorPool enhanceDpool = VK_NULL_HANDLE;
  std::vector<std::vector<VkDescriptorSet>> dsEnhanceVirtDir; // [vIdx][realIdx]
  std::vector<VkDescriptorSet> dsEnhanceVirtTmp[2];           // [p][vIdx]
  VkImage ssaaImg[2] = {};
  VkDeviceMemory ssaaMem[2] = {};
  VkImageView ssaaView[2] = {};
  VkDescriptorSet dsUnpackSsaa[2][2] = {}; // [sl][p] -> ssaaView[p]
  VkDescriptorSet dsEnhanceSsaaTmp[2] = {};
  std::vector<VkDescriptorSet> dsEnhanceSsaaDir[2];
  std::vector<VkDescriptorSet> dsEnhanceToSrCur; // [vIdx] -> srCurView (when native 1:1 enhance + temporal)

  /* Shared clockwork SHM with npufg */
  VelaClockworkShm* cw = nullptr;
  double cwSrNpuEmaUs = 0.0;
  bool prevFgLive900 = false;
  std::string activeSock;
  std::string pendingSrModel;
  double retryBackoffMs = 2000.0;
  double nextRetryMs = 0.0;

  /* Detect whether VELA_NPUFG is actively interpolating (so we overlap SR NPU with VBlank when FG is off!) */
  bool fgEnvPresent = false;
  std::string fgLivePath;
  uint64_t fgLiveStamp = 0;
  double fgLastPoll = 0.0;
  bool fgActive = false;

  /* 1-frame async background NPU worker (overlaps NPU SR 100% with game rendering!) */
  bool asyncSr = true;
  std::thread srWorker;
  std::mutex srMu;
  std::condition_variable srCv;
  bool srStop = false;
  bool srPending = false;
  bool srDone = false;
  bool srHasOutput = false;
  bool srLastJobOk = true;
  int srLastRc = 0;
  std::atomic<int> srConsecFails{0};
  bool npuDisconnected = false;
  bool wroteBypassStatus = false;
  double lastNpuErrLogMs = -1e9;
  int srKickSlot = 0;
  uint64_t srKickPackGen = 0;
  VkFence srWaitUnpack = VK_NULL_HANDLE;
  uint64_t srTargetFgSeq = 0;
  double srLastNpuMs = 0.0;

  /* Opt-in Temporal Universal NPU Upscale v2 (T-NPUSR v2):
   * GPU-Only 5-Level Pyramid LK-HS (<=480x300 RG16F, 0 ms NPU) + Fused unpack_temporal (RGB10A2 history).
   * Default OFF (0 overhead, 0 allocations when off; lazy zero-restart allocation on live temporal=1). */
  bool temporalEnabled = false;
  bool temporalInited = false;
  float temporalAlpha = 0.25f;
  float temporalFlowScale = 1.0f;
  int flowMode = 0; // 0=auto (480p solo / 240p when FG active), 1=hq, 2=fast, 3=off
  bool histValid = false;
  bool histImgInited[2] = {false, false};
  int histParity = 0;

  uint32_t pyrW[5] = {}, pyrH[5] = {};
  VkImage lumaPyrImg[2][5] = {};
  VkDeviceMemory lumaPyrMem[2][5] = {};
  VkImageView lumaPyrView[2][5] = {};
  bool lumaPyrInited[2][5] = {};
  bool lumaPyrValid = false;
  int lumaPyrParity = 0;
  int packLumaSp[2] = {0, 0};
  bool packHadPrev[2] = {false, false};

  /* Per-level RG16F ping-pong scratch images (A=0, B=1) for L0..L4 (<1.4 MB VRAM, L2-resident) */
  VkImage flowScrImg[2][5] = {};
  VkDeviceMemory flowScrMem[2][5] = {};
  VkImageView flowScrView[2][5] = {};
  bool flowScrInited[2][5] = {};
  int l4FlowParity = 0;
  bool l4FlowValid = false;

  /* Double-buffered final RG16F flow fields: tier 0 = HQ (L0 <=480x300), tier 1 = Fast (L1 <=240x150) */
  VkImage flowOutImg[2][2] = {};
  VkDeviceMemory flowOutMem[2][2] = {};
  VkImageView flowOutView[2][2] = {};
  bool flowOutInited[2][2] = {};
  int flowParity = 0;
  int slotFlowIdx[2] = {0, 0};
  int slotFlowTier[2] = {0, 0};
  bool flowSlotReady[2] = {false, false};

  VkCommandBuffer cbFlow[2] = {};
  VkFence fenceFlow[2] = {};
  bool flowInFlight[2] = {false, false};

  /* 10-bit RGB10A2 UBWC history ping-pong (zero 8-bit temporal stalling) */
  VkImage histImg[2] = {};
  VkDeviceMemory histMem[2] = {};
  VkImageView histView[2] = {};

  VkDescriptorPool tDpool = VK_NULL_HANDLE;
  VkDescriptorSetLayout dslPyr = VK_NULL_HANDLE;
  VkDescriptorSetLayout dslPyrSpd = VK_NULL_HANDLE;
  VkDescriptorSetLayout dslFlowLk = VK_NULL_HANDLE;
  VkDescriptorSetLayout dslUnpackTemp = VK_NULL_HANDLE;
  VkPipelineLayout plPyr = VK_NULL_HANDLE;
  VkPipelineLayout plPyrSpd = VK_NULL_HANDLE;
  VkPipelineLayout plFlowLk = VK_NULL_HANDLE;
  VkPipelineLayout plUnpackTemp = VK_NULL_HANDLE;
  VkPipeline pPyrLuma0 = VK_NULL_HANDLE;
  VkPipeline pPyrDown = VK_NULL_HANDLE;
  VkPipeline pFlowCoarse = VK_NULL_HANDLE;
  VkPipeline pFlowCand[2] = {}; // 0: kFast5Tap=0 (L3/L2), 1: kFast5Tap=1 (L1/L0)
  VkPipeline pFlowLkIter = VK_NULL_HANDLE;
  VkPipeline pUnpackTempD2s2[2] = {};
  VkPipeline pUnpackTempD2s3[2] = {};

  int packLumaMode = 0;                              // 0=use pyr_luma0, 1=fused 1x1 block avg, 2=fused 2x2 quadrant avg
  std::vector<VkDescriptorSet> dsPackFastLuma[2][2]; // [sl][sp][virtIdx]
  std::vector<VkDescriptorSet> dsPyrLuma0[2];        // [sp][virtIdx]
  VkDescriptorSet dsPyrSpd[2] = {};                  // [sp]: L0 -> L1..L4 single-pass SPD
  VkDescriptorSet dsFlowCoarseL4[2][2] = {};         // [curSp][curL4]: prevL4 -> curL4 (with temporal prior!)
  VkDescriptorSet dsFlowCandL3[2][2] = {};           // [curSp][curL4]: curL4 -> A[3]
  VkDescriptorSet dsFlowCand[2][3] = {};             // [curSp][lvl 0..2]
  VkDescriptorSet dsFlowLkPP[2][4][2] = {};          // [curSp][lvl 0..3][0: A->B, 1: B->A]
  VkDescriptorSet dsFlowLkOut[2][2][2] = {};         // [curSp][tier 0=L0,1=L1][flowIdx]: B[tier] -> flowOut[tier][flowIdx] (with fused median5!)

  VkDescriptorSet dsUnpackTempTmp[2][2][2][2][2] = {};       // [sl][tier][flowIdx][hCur][p]
  VkDescriptorSet dsUnpackTempSsaa[2][2][2][2][2] = {};      // [sl][tier][flowIdx][hCur][p] for 900p SSAA
  std::vector<VkDescriptorSet> dsUnpackTempDir[2][2][2][2];  // [sl][tier][flowIdx][hCur][realIdx]

  /* Legacy non-d2s2/d2s3 fallback ONLY (never allocated for CuNNy / d2s2 / d2s3!) */
  bool hasLegacySrCur = false;
  VkImage srCurImg = VK_NULL_HANDLE;
  VkDeviceMemory srCurMem = VK_NULL_HANDLE;
  VkImageView srCurView = VK_NULL_HANDLE;
  bool srCurInited = false;
  VkDescriptorSetLayout dslTempRes = VK_NULL_HANDLE;
  VkPipelineLayout plTempRes = VK_NULL_HANDLE;
  VkPipeline pTempRes[2] = {};
  VkDescriptorSet dsUnpackLegacy[2] = {};
  VkDescriptorSet dsTempResTmp[2][2][2][2] = {};       // [tier][flowIdx][hCur][p]
  std::vector<VkDescriptorSet> dsTempResDir[2][2][2];  // [tier][flowIdx][hCur][realIdx]
};

struct DevData {
  VkDevice dev;
  VkPhysicalDevice pdev;
  InstData* id;
  uint32_t qf = 0;
  bool hasSwapMutableFmt = false;
  bool hasImageFmtList = false;
  bool hasWriteWithoutFmt = false;
  bool hasExtendedStorageFmts = false;
  VkPhysicalDeviceProperties physProps{};
  VkPhysicalDeviceMemoryProperties mp{};
  std::mutex pipeCacheMu;
  vela_pcache::DiskCache pipeCache;
  PFN_vkCreatePipelineCache createPipeCache = nullptr;
  PFN_vkDestroyPipelineCache destroyPipeCache = nullptr;
  PFN_vkGetPipelineCacheData getPipeCacheData = nullptr;
  vela_pcache::Fns pipeCacheFns() const {
    return {createPipeCache, destroyPipeCache, getPipeCacheData};
  }
  PFN_vkGetDeviceProcAddr gdpa;
  PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
  void initCbLoaderData(VkCommandBuffer cb) const {
    if (!cb) return;
    if (setLoaderData) setLoaderData(dev, cb);
    else *(void**)cb = *(void**)dev;
  }
  PFN_vkDestroyDevice destroyDevice;
  PFN_vkCreateSwapchainKHR createSwapchain;
  PFN_vkDestroySwapchainKHR destroySwapchain;
  PFN_vkGetSwapchainImagesKHR getSwapchainImages;
  PFN_vkAcquireNextImageKHR acquireNextImage;
  PFN_vkAcquireNextImage2KHR acquireNextImage2;
  PFN_vkQueuePresentKHR queuePresent;
  using ReleaseSwapchainImagesFn = VkResult (VKAPI_PTR *)(VkDevice, const void*);
  ReleaseSwapchainImagesFn releaseSwapchainImagesExt = nullptr;
  ReleaseSwapchainImagesFn releaseSwapchainImagesKhr = nullptr;
  PFN_vkGetMemoryFdPropertiesKHR getMemFdProps;
  /* Core device functions fetched via gdpa */
  PFN_vkCreateImage createImage;
  PFN_vkDestroyImage destroyImage;
  PFN_vkGetImageMemoryRequirements getImageMemReq;
  PFN_vkAllocateMemory allocMem;
  PFN_vkFreeMemory freeMem;
  PFN_vkMapMemory mapMem;
  PFN_vkUnmapMemory unmapMem;
  PFN_vkBindImageMemory bindImageMem;
  PFN_vkCreateImageView createImageView;
  PFN_vkDestroyImageView destroyImageView;
  PFN_vkCreateBuffer createBuffer;
  PFN_vkDestroyBuffer destroyBuffer;
  PFN_vkGetBufferMemoryRequirements getBufMemReq;
  PFN_vkBindBufferMemory bindBufMem;
  PFN_vkCreateSampler createSampler;
  PFN_vkDestroySampler destroySampler;
  PFN_vkCreateShaderModule createShaderModule;
  PFN_vkDestroyShaderModule destroyShaderModule;
  PFN_vkCreateDescriptorPool createDescPool;
  PFN_vkDestroyDescriptorPool destroyDescPool;
  PFN_vkCreateDescriptorSetLayout createDsl;
  PFN_vkDestroyDescriptorSetLayout destroyDsl;
  PFN_vkAllocateDescriptorSets allocDs;
  PFN_vkUpdateDescriptorSets updateDs;
  PFN_vkCreatePipelineLayout createPl;
  PFN_vkDestroyPipelineLayout destroyPl;
  PFN_vkCreateComputePipelines createCompPipes;
  PFN_vkDestroyPipeline destroyPipe;
  PFN_vkCreateCommandPool createCmdPool;
  PFN_vkDestroyCommandPool destroyCmdPool;
  PFN_vkAllocateCommandBuffers allocCb;
  PFN_vkFreeCommandBuffers freeCb;
  PFN_vkBeginCommandBuffer beginCb;
  PFN_vkEndCommandBuffer endCb;
  PFN_vkResetCommandBuffer resetCb;
  PFN_vkCmdPipelineBarrier cmdBarrier;
  PFN_vkCmdBindPipeline cmdBindPipe;
  PFN_vkCmdBindDescriptorSets cmdBindDs;
  PFN_vkCmdPushConstants cmdPushConst;
  PFN_vkCmdDispatch cmdDispatch;
  PFN_vkCmdBlitImage cmdBlitImage;
  PFN_vkCmdCopyImage cmdCopyImage;
  PFN_vkCmdCopyBufferToImage cmdCopyBufToImg;
  PFN_vkCmdClearColorImage cmdClearColorImage;
  PFN_vkQueueSubmit queueSubmit;
  PFN_vkGetDeviceQueue getDeviceQueue;
  PFN_vkGetDeviceQueue2 getDeviceQueue2;
  PFN_vkCreateFence createFence;
  PFN_vkDestroyFence destroyFence;
  PFN_vkWaitForFences waitFences;
  PFN_vkResetFences resetFences;
  PFN_vkCreateSemaphore createSem;
  PFN_vkDestroySemaphore destroySem;
  PFN_vkDeviceWaitIdle devWaitIdle;
};

struct PassSwap {
  DevData* ownerDev = nullptr;
  uint32_t inW = 0, inH = 0;
  uint32_t outW = 0, outH = 0;
  uint32_t targetOutW = 0, targetOutH = 0;
  VkFormat fmt = VK_FORMAT_UNDEFINED;
  VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  bool isHdrFloat = false;
  bool canUpscaleRes = false;
  bool canOverrideRes = false;
  bool canEnhance = false;
  uint32_t lastTriedOvH = 0;
  bool sentOod = false;
  bool implicitStandby = false;
  std::string state = "idle_res";
  std::string livePath;
  std::string statusPath;
  uint64_t liveStamp = 0;
  double lastLivePoll = 0.0;
  double lastStatusWrite = 0.0;
};

static std::mutex gMu;
static std::unordered_map<void*, InstData*> gInst;
static std::unordered_map<void*, DevData*> gDev;
static std::unordered_map<VkSwapchainKHR, std::shared_ptr<SwapState>> gSwap;
static std::unordered_map<VkSwapchainKHR, std::shared_ptr<PassSwap>> gPassSwap;

static VkPipelineCache ensureDevPipeCache(DevData* d) {
  if (!d) return VK_NULL_HANDLE;
  std::lock_guard<std::mutex> lk(d->pipeCacheMu);
  if (d->pipeCache.handle == VK_NULL_HANDLE && d->createPipeCache) {
    static const uint32_t kBuildHash = computeNpusrPipeCacheBuildHash();
    if (d->pipeCache.init(d->dev, d->pipeCacheFns(), "npusr", d->physProps, kBuildHash, 0)) {
      if (d->pipeCache.loadedBytes > 0) {
        LOGF("VelaVkPipeCache: loaded %zu B warm cache (%s)", d->pipeCache.loadedBytes, d->pipeCache.path.c_str());
      }
    }
  }
  return d->pipeCache.handle;
}

static void saveDevPipeCache(DevData* d) {
  if (!d) return;
  std::lock_guard<std::mutex> lk(d->pipeCacheMu);
  if (d->pipeCache.handle != VK_NULL_HANDLE) {
    d->pipeCache.save(d->dev, d->pipeCacheFns(), false);
  }
}

static inline void* dispKey(const void* o) { return *(void* const*)o; }

static uint32_t findMem(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags req) {
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if (bits & (1u << i)) return i;
  return 0;
}

static bool hasFormatFeature(DevData* d, VkFormat fmt, VkFormatFeatureFlags feat) {
  if (!d || !d->id || !d->id->getPhysFmtProps) return true;
  VkFormatProperties fp{};
  d->id->getPhysFmtProps(d->pdev, fmt, &fp);
  return (fp.optimalTilingFeatures & feat) == feat;
}

static VkImageMemoryBarrier makeImgBar(VkImage img, VkImageLayout o, VkImageLayout n,
                                       VkAccessFlags sa, VkAccessFlags da) {
  return {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, sa, da, o, n,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
}

static bool fillWriteBar(VkImage img, bool& inited, VkImageMemoryBarrier& out) {
  if (inited) {
    out = makeImgBar(img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
  } else {
    out = makeImgBar(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     0, VK_ACCESS_SHADER_WRITE_BIT);
    inited = true;
  }
  return true;
}

static bool fillEnsureReadBar(VkImage img, bool& inited, VkImageMemoryBarrier& out) {
  if (inited) return false;
  out = makeImgBar(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   0, VK_ACCESS_SHADER_READ_BIT);
  inited = true;
  return true;
}

static void imgBar(DevData* d, VkCommandBuffer cb, VkImage img, VkImageLayout o, VkImageLayout n,
                   VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
  VkImageMemoryBarrier b = makeImgBar(img, o, n, sa, da);
  d->cmdBarrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static void barToWrite(DevData* d, VkCommandBuffer cb, VkImage img, bool& inited) {
  VkImageMemoryBarrier b{};
  VkPipelineStageFlags ss = inited ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  fillWriteBar(img, inited, b);
  d->cmdBarrier(cb, ss, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static void barToRead(DevData* d, VkCommandBuffer cb, VkImage img) {
  imgBar(d, cb, img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
}

static void barEnsureRead(DevData* d, VkCommandBuffer cb, VkImage img, bool& inited) {
  VkImageMemoryBarrier b{};
  if (fillEnsureReadBar(img, inited, b))
    d->cmdBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

static std::string statusPathFromLive(const std::string& lp) {
  if (lp.empty()) return "";
  if (lp.size() > 4 && lp.substr(lp.size() - 4) == ".ini") return lp.substr(0, lp.size() - 4) + ".status.json";
  return lp + ".status.json";
}

static void writeSrStatus(const std::string& path, const char* state, const char* mode,
                          uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH,
                          double npuMs, const std::string& sock, bool isOverride = false, int deblock = 0) {
  if (path.empty()) return;
  std::string tmp = path + ".tmp";
  FILE* f = fopen(tmp.c_str(), "w");
  if (!f) return;
  std::string g = sock;
  if (g.rfind("fsr4npud_", 0) == 0) g = g.substr(9);
  fprintf(f, "{\"state\":\"%s\",\"mode\":\"%s\",\"inW\":%u,\"inH\":%u,\"outW\":%u,\"outH\":%u,\"npuMs\":%.2f,\"graph\":\"%s\",\"override\":%d,\"deblock\":%d,\"ts\":%lld}\n",
          state, mode, inW, inH, outW, outH, npuMs, g.c_str(), isOverride ? 1 : 0, deblock, (long long)time(nullptr));
  fclose(f);
  rename(tmp.c_str(), path.c_str());
}

static void effectiveStatusIn(const SwapState* s, uint32_t& outInW, uint32_t& outInH, bool& outIsOverride) {
  outIsOverride = (s->srEnabled && s->overrideInH > 0 && s->overrideInH < s->inH && s->netInW > 0 && s->netInH > 0);
  if (outIsOverride) {
    outInW = s->netInW;
    outInH = s->netInH;
  } else {
    outInW = s->inW;
    outInH = s->inH;
  }
}

static void waitSrAsync(SwapState* s) {
  if (!s->asyncSr || !s->srWorker.joinable()) return;
  std::unique_lock<std::mutex> lk(s->srMu);
  s->srCv.wait(lk, [&] { return !s->srPending || s->srStop; });
}

static inline void advanceAtomicMax(std::atomic<uint64_t>& a, uint64_t val) {
  uint64_t cur = a.load(std::memory_order_acquire);
  while (cur < val && !a.compare_exchange_weak(cur, val, std::memory_order_acq_rel, std::memory_order_acquire)) {}
}

static void kickSrAsync(SwapState* s, int slot, VkFence waitUnpack, uint64_t targetFgSeq = 0ULL, uint64_t packGen = 0ULL) {
  {
    std::lock_guard<std::mutex> lk(s->srMu);
    s->srKickSlot = slot;
    s->srKickPackGen = packGen;
    s->srWaitUnpack = waitUnpack;
    s->srTargetFgSeq = targetFgSeq;
    s->srDone = false;
    s->srPending = true;
  }
  s->srCv.notify_one();
}

static bool isFgLiveActive(SwapState* s) {
  if (s && s->cw && s->cw->fgPresent.load(std::memory_order_acquire) != 0) {
    bool on = (s->cw->fgActiveNow.load(std::memory_order_acquire) != 0 &&
               s->cw->fgBypassNow.load(std::memory_order_acquire) == 0);
    s->fgActive = on;
    return on;
  }
  if (!s->fgEnvPresent) return false;
  if (s->fgLivePath.empty()) return true;
  double now = now_ms();
  if (now - s->fgLastPoll < 250.0) return s->fgActive;
  s->fgLastPoll = now;
  struct stat st{};
  if (stat(s->fgLivePath.c_str(), &st) != 0) {
    s->fgActive = false;
    return false;
  }
  uint64_t stamp = ((uint64_t)st.st_mtim.tv_sec * 1000000000ULL + (uint64_t)st.st_mtim.tv_nsec) ^ ((uint64_t)st.st_size << 1);
  if (stamp == s->fgLiveStamp) return s->fgActive;
  s->fgLiveStamp = stamp;
  bool on = false;
  if (FILE* f = fopen(s->fgLivePath.c_str(), "r")) {
    char buf[256];
    while (fgets(buf, sizeof(buf), f)) {
      const char* p = buf;
      while (*p == ' ' || *p == '\t') ++p;
      if (*p == '#' || *p == ';') continue;
      const char* hit = strstr(p, "fg=");
      if (hit && (hit == p || hit[-1] == ' ' || hit[-1] == '\t' || hit[-1] == ';' || hit[-1] == ',')) {
        on = (atoi(hit + 3) != 0);
        break;
      }
    }
    fclose(f);
  }
  s->fgActive = on;
  return on;
}

static void srWorkerLoop(DevData* d, SwapState* s) {
  prctl(PR_SET_TIMERSLACK, 1000ul, 0, 0, 0);
  pinWorkerOffPrimeCore();
  while (true) {
    int slot = 0;
    uint64_t kickPackGen = 0;
    VkFence waitUnp = VK_NULL_HANDLE;
    uint64_t targetFgSeq = 0ULL;
    {
      std::unique_lock<std::mutex> lk(s->srMu);
      s->srCv.wait(lk, [&] { return s->srStop || s->srPending; });
      if (s->srStop) break;
      slot = s->srKickSlot;
      kickPackGen = s->srKickPackGen;
      waitUnp = s->srWaitUnpack;
      targetFgSeq = s->srTargetFgSeq;
    }
    /* With pp2 (hardware ping-pong), waitUnp is NULL -> ZERO wait for previous GPU unpack!
     * T-NPUSR v2 flow runs 100% on GPU overlapped with CuNNy -> ZERO NPU contention! */
    VkFence fences[2] = { s->fencePack[slot], waitUnp };
    uint32_t fCnt = (waitUnp != VK_NULL_HANDLE) ? 2u : 1u;
    VkResult wfRc = d->waitFences(d->dev, fCnt, fences, VK_TRUE, 1000000000ULL);
    if (wfRc == VK_SUCCESS && slot >= 0 && slot < 2 && kickPackGen > 0ULL) {
      advanceAtomicMax(s->packDoneGen[slot], kickPackGen);
    }
    {
      std::lock_guard<std::mutex> lk(s->srMu);
      if (s->srStop) {
        s->srPending = false;
        s->srDone = true;
        s->srLastJobOk = false;
        s->srCv.notify_all();
        break;
      }
    }
    if (wfRc == VK_SUCCESS && s->npu != nullptr && targetFgSeq > 0ULL && s->cw &&
        s->cw->fgActiveNow.load(std::memory_order_acquire) != 0 &&
        s->cw->fgBypassNow.load(std::memory_order_acquire) == 0) {
      uint64_t fgNpuUs = s->cw->fgEmaNpuUs.load(std::memory_order_acquire);
      uint64_t budgetUs = fgNpuUs ? (fgNpuUs + 2500ULL) : 6500ULL;
      if (budgetUs < 4000ULL) budgetUs = 4000ULL;
      if (budgetUs > 9500ULL) budgetUs = 9500ULL;
      cwFutexWaitDeadline(s->cw->fgNpuDoneSeq, s->cw->fgNpuFutex, targetFgSeq,
                          cwNowNs() + budgetUs * 1000ULL, [&]() {
                            return s->srStop ||
                                   s->cw->fgActiveNow.load(std::memory_order_acquire) == 0 ||
                                   s->cw->fgBypassNow.load(std::memory_order_acquire) != 0;
                          });
    }
    double t1 = now_ms();
    double npuMs = 0.0;
    int rc = -1;
    if (wfRc == VK_SUCCESS && s->npu != nullptr) {
      const int npuTmo = s->firstNpuDone ? 1000 : 6000;
      s->firstNpuDone = true;
      if (s->hasPp2) {
        rc = fsr4npu_kick_slots(s->npu, slot, slot);
        if (rc == 0) {
          rc = fsr4npu_wait(s->npu, npuTmo);
        }
        npuMs = now_ms() - t1;
      } else {
        fsr4npu_stats nst{};
        rc = fsr4npu_run(s->npu, -1, npuTmo, &nst);
        double t2 = now_ms();
        npuMs = (nst.exec_ns > 0) ? (nst.exec_ns / 1e6) : (t2 - t1);
      }
    }
    bool jobOk = (wfRc == VK_SUCCESS && rc == 0);
    {
      std::lock_guard<std::mutex> lk(s->srMu);
      s->srLastNpuMs = npuMs;
      s->srLastJobOk = jobOk;
      s->srLastRc = (wfRc != VK_SUCCESS) ? -99 : rc;
      if (jobOk) {
        s->srConsecFails.store(0, std::memory_order_relaxed);
        s->srHasOutput = true;
      } else {
        s->srConsecFails.fetch_add(1, std::memory_order_relaxed);
        s->srHasOutput = false;
      }
      s->srPending = false;
      s->srDone = true;
    }
    s->srCv.notify_all();
  }
}

static void resetTemporalHistory(SwapState* s) {
  s->histValid = false;
  s->lumaPyrValid = false;
  s->l4FlowValid = false;
  s->l4FlowParity = 0;
  s->packHadPrev[0] = s->packHadPrev[1] = false;
  s->flowSlotReady[0] = s->flowSlotReady[1] = false;
}

static double cpuPqToNpu(double pq) {
  const double invM1 = 16384.0 / 2610.0;
  const double invM2 = 32.0 / 2523.0;
  const double c1 = 3424.0 / 4096.0;
  const double c2 = 2413.0 / 128.0;
  const double c3 = 2392.0 / 128.0;
  double x = pq < 0.0 ? 0.0 : (pq > 1.0 ? 1.0 : pq);
  double p = std::pow(x, invM2);
  double num = p > c1 ? (p - c1) : 0.0;
  double den = c2 - c3 * p;
  if (den < 1e-5) den = 1e-5;
  double lin = std::pow(num / den, invM1);
  double tm = (1.025 * lin) / (lin + 0.025);
  if (tm < 0.0) tm = 0.0; else if (tm > 1.0) tm = 1.0;
  return std::pow(tm, 1.0 / 2.2);
}

static double cpuNpuToPq(double enc) {
  const double m1 = 2610.0 / 16384.0;
  const double m2 = 2523.0 / 32.0;
  const double c1 = 3424.0 / 4096.0;
  const double c2 = 2413.0 / 128.0;
  const double c3 = 2392.0 / 128.0;
  double x = enc < 0.0 ? 0.0 : (enc > 1.0 ? 1.0 : enc);
  double tm = std::pow(x, 2.2);
  double den = 1.025 - tm;
  if (den < 1e-5) den = 1e-5;
  double lin = (0.025 * tm) / den;
  if (lin < 0.0) lin = 0.0; else if (lin > 1.0) lin = 1.0;
  double ym = std::pow(lin, m1);
  double pq = std::pow((c1 + c2 * ym) / (1.0 + c3 * ym), m2);
  return pq < 0.0 ? 0.0 : (pq > 1.0 ? 1.0 : pq);
}

static uint16_t floatToHalf(float f) {
  uint32_t x = 0;
  memcpy(&x, &f, sizeof(x));
  uint32_t sign = (x >> 16) & 0x8000u;
  int32_t exp = (int32_t)((x >> 23) & 0xFFu) - 127;
  uint32_t mant = x & 0x7FFFFFu;
  if (exp == 128) return (uint16_t)(sign | 0x7C00u | (mant ? 1u : 0u));
  if (exp > 15) return (uint16_t)(sign | 0x7BFFu);
  if (exp < -14) {
    if (exp < -24) return (uint16_t)sign;
    uint32_t full = mant | 0x800000u;
    int shift = -14 - exp + 13;
    uint32_t halfM = (full + (1u << (shift - 1))) >> shift;
    return (uint16_t)(sign | halfM);
  }
  uint32_t hExp = (uint32_t)(exp + 15) << 10;
  uint32_t hMant = (mant + 0x1000u) >> 13;
  if (hMant == 0x400u) { hExp += 0x400u; hMant = 0; }
  return (uint16_t)(sign | hExp | hMant);
}

static bool createPqLutResources(DevData* d, SwapState* s) {
  if (!s->isHdr10Pq) return true;
  if (!d->mapMem || !d->unmapMem || !d->cmdCopyBufToImg) {
    LOGF("HDR10 PQ LUT: missing mapMem/cmdCopyBufToImg proc");
    return false;
  }
  bool useUnorm = hasFormatFeature(d, VK_FORMAT_R16_UNORM,
                                   VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT);
  VkFormat lutFmt = useUnorm ? VK_FORMAT_R16_UNORM : VK_FORMAT_R16_SFLOAT;

  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, lutFmt,
                        {512, 2, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
  if (d->createImage(d->dev, &ici, nullptr, &s->pqLutImg) != VK_SUCCESS) return false;
  VkMemoryRequirements imr{}; d->getImageMemReq(d->dev, s->pqLutImg, &imr);
  VkMemoryAllocateInfo imai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imr.size,
                            findMem(d->mp, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  if (d->allocMem(d->dev, &imai, nullptr, &s->pqLutMem) != VK_SUCCESS) return false;
  d->bindImageMem(d->dev, s->pqLutImg, s->pqLutMem, 0);
  VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, s->pqLutImg, VK_IMAGE_VIEW_TYPE_2D, lutFmt,
                           {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  if (d->createImageView(d->dev, &iv, nullptr, &s->pqLutView) != VK_SUCCESS) return false;

  const VkDeviceSize lutBytes = 512u * 2u * sizeof(uint16_t);
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, lutBytes,
                         VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
  if (d->createBuffer(d->dev, &bci, nullptr, &s->pqLutStageBuf) != VK_SUCCESS) return false;
  VkMemoryRequirements bmr{}; d->getBufMemReq(d->dev, s->pqLutStageBuf, &bmr);
  VkMemoryAllocateInfo bmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size,
                            findMem(d->mp, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  if (d->allocMem(d->dev, &bmai, nullptr, &s->pqLutStageMem) != VK_SUCCESS) return false;
  d->bindBufMem(d->dev, s->pqLutStageBuf, s->pqLutStageMem, 0);

  void* ptr = nullptr;
  if (d->mapMem(d->dev, s->pqLutStageMem, 0, lutBytes, 0, &ptr) != VK_SUCCESS || !ptr) return false;
  uint16_t* dst = (uint16_t*)ptr;
  for (int k = 0; k < 512; k++) {
    double x = (double)k / 511.0;
    double v0 = cpuPqToNpu(x);
    double v1 = cpuNpuToPq(x);
    if (useUnorm) {
      long u0 = std::lround(v0 * 65535.0);
      long u1 = std::lround(v1 * 65535.0);
      dst[k]       = (uint16_t)(u0 < 0 ? 0 : (u0 > 65535 ? 65535 : u0));
      dst[512 + k] = (uint16_t)(u1 < 0 ? 0 : (u1 > 65535 ? 65535 : u1));
    } else {
      dst[k]       = floatToHalf((float)v0);
      dst[512 + k] = floatToHalf((float)v1);
    }
  }
  d->unmapMem(d->dev, s->pqLutStageMem);
  s->pqLutUploaded = false;
  s->pqLutStageSlot = -1;
  LOGF("HDR10 PQ LUT: prepared 512x2 %s (2 KB, row0=pqToNpu, row1=npuToPq)",
       useUnorm ? "R16_UNORM" : "R16_SFLOAT");
  return true;
}

static VkDescriptorImageInfo makePqLutDescInfo(const SwapState* s) {
  if (s->pqLutView != VK_NULL_HANDLE) {
    return {s->samp, s->pqLutView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  }
  return {s->samp, s->dummyLumaView, VK_IMAGE_LAYOUT_GENERAL};
}

static bool fusedTemporalDsReady(const SwapState* s) {
  if (!s || !s->temporalInited) return false;
  if (!s->hasNpuPipe || (!s->isD2s2 && !s->isD2s3)) return true;
  VkPipeline pipe = s->isD2s3 ? s->pUnpackTempD2s3[0] : s->pUnpackTempD2s2[0];
  if (pipe == VK_NULL_HANDLE) return false;
  if (s->is900SsaaCapable && s->ssaaView[0] != VK_NULL_HANDLE &&
      s->dsUnpackTempSsaa[0][0][0][0][0] == VK_NULL_HANDLE) {
    return false;
  }
  if (s->canDirectUnpack) {
    return !s->dsUnpackTempDir[0][0][0][0].empty() && s->dsUnpackTempDir[0][0][0][0][0] != VK_NULL_HANDLE;
  }
  return s->dsUnpackTempTmp[0][0][0][0][0] != VK_NULL_HANDLE;
}

static void destroyTemporalResources(DevData* d, SwapState* s) {
  if (!s) return;
  auto freeImg = [&](VkImage& im, VkDeviceMemory& mem, VkImageView& iv) {
    if (iv)  { d->destroyImageView(d->dev, iv, nullptr); iv = VK_NULL_HANDLE; }
    if (im)  { d->destroyImage(d->dev, im, nullptr);     im = VK_NULL_HANDLE; }
    if (mem) { d->freeMem(d->dev, mem, nullptr);         mem = VK_NULL_HANDLE; }
  };
  if (s->pPyrLuma0)       { d->destroyPipe(d->dev, s->pPyrLuma0, nullptr);       s->pPyrLuma0 = VK_NULL_HANDLE; }
  if (s->pPyrDown)        { d->destroyPipe(d->dev, s->pPyrDown, nullptr);        s->pPyrDown = VK_NULL_HANDLE; }
  if (s->pFlowCoarse)     { d->destroyPipe(d->dev, s->pFlowCoarse, nullptr);     s->pFlowCoarse = VK_NULL_HANDLE; }
  for (int fc = 0; fc < 2; fc++) {
    if (s->pFlowCand[fc]) { d->destroyPipe(d->dev, s->pFlowCand[fc], nullptr);   s->pFlowCand[fc] = VK_NULL_HANDLE; }
    if (s->pTempRes[fc])  { d->destroyPipe(d->dev, s->pTempRes[fc], nullptr);    s->pTempRes[fc] = VK_NULL_HANDLE; }
  }
  if (s->pFlowLkIter)     { d->destroyPipe(d->dev, s->pFlowLkIter, nullptr);     s->pFlowLkIter = VK_NULL_HANDLE; }
  for (int r = 0; r < 2; r++) {
    if (s->pUnpackTempD2s2[r]) { d->destroyPipe(d->dev, s->pUnpackTempD2s2[r], nullptr); s->pUnpackTempD2s2[r] = VK_NULL_HANDLE; }
    if (s->pUnpackTempD2s3[r]) { d->destroyPipe(d->dev, s->pUnpackTempD2s3[r], nullptr); s->pUnpackTempD2s3[r] = VK_NULL_HANDLE; }
  }

  if (s->plPyr)        { d->destroyPl(d->dev, s->plPyr, nullptr);        s->plPyr = VK_NULL_HANDLE; }
  if (s->plPyrSpd)     { d->destroyPl(d->dev, s->plPyrSpd, nullptr);     s->plPyrSpd = VK_NULL_HANDLE; }
  if (s->plFlowLk)     { d->destroyPl(d->dev, s->plFlowLk, nullptr);     s->plFlowLk = VK_NULL_HANDLE; }
  if (s->plUnpackTemp) { d->destroyPl(d->dev, s->plUnpackTemp, nullptr); s->plUnpackTemp = VK_NULL_HANDLE; }
  if (s->plTempRes)    { d->destroyPl(d->dev, s->plTempRes, nullptr);    s->plTempRes = VK_NULL_HANDLE; }

  if (s->dslPyr)        { d->destroyDsl(d->dev, s->dslPyr, nullptr);        s->dslPyr = VK_NULL_HANDLE; }
  if (s->dslPyrSpd)     { d->destroyDsl(d->dev, s->dslPyrSpd, nullptr);     s->dslPyrSpd = VK_NULL_HANDLE; }
  if (s->dslFlowLk)     { d->destroyDsl(d->dev, s->dslFlowLk, nullptr);     s->dslFlowLk = VK_NULL_HANDLE; }
  if (s->dslUnpackTemp) { d->destroyDsl(d->dev, s->dslUnpackTemp, nullptr); s->dslUnpackTemp = VK_NULL_HANDLE; }
  if (s->dslTempRes)    { d->destroyDsl(d->dev, s->dslTempRes, nullptr);    s->dslTempRes = VK_NULL_HANDLE; }

  if (s->tDpool) { d->destroyDescPool(d->dev, s->tDpool, nullptr); s->tDpool = VK_NULL_HANDLE; }
  if (s->cmdPool && s->cbFlow[0] && d->freeCb) {
    d->freeCb(d->dev, s->cmdPool, 2, s->cbFlow);
  }
  s->cbFlow[0] = s->cbFlow[1] = VK_NULL_HANDLE;
  for (int i = 0; i < 2; i++) {
    if (s->fenceFlow[i]) { d->destroyFence(d->dev, s->fenceFlow[i], nullptr); s->fenceFlow[i] = VK_NULL_HANDLE; }
    s->flowInFlight[i] = false;
    s->dsPackFastLuma[0][i].clear();
    s->dsPackFastLuma[1][i].clear();
    s->dsPyrLuma0[i].clear();
    s->dsPyrSpd[i] = VK_NULL_HANDLE;
    s->dsFlowCoarseL4[i][0] = s->dsFlowCoarseL4[i][1] = VK_NULL_HANDLE;
    s->dsFlowCandL3[i][0]   = s->dsFlowCandL3[i][1]   = VK_NULL_HANDLE;
    s->dsUnpackLegacy[i] = VK_NULL_HANDLE;
    for (int l = 0; l < 3; l++) {
      s->dsFlowCand[i][l] = VK_NULL_HANDLE;
    }
    for (int l = 0; l < 4; l++) {
      s->dsFlowLkPP[i][l][0] = s->dsFlowLkPP[i][l][1] = VK_NULL_HANDLE;
    }
    for (int l = 0; l < 5; l++) {
      freeImg(s->lumaPyrImg[i][l], s->lumaPyrMem[i][l], s->lumaPyrView[i][l]);
      freeImg(s->flowScrImg[i][l], s->flowScrMem[i][l], s->flowScrView[i][l]);
      s->lumaPyrInited[i][l] = false;
      s->flowScrInited[i][l] = false;
    }
    for (int j = 0; j < 2; j++) {
      s->dsFlowLkOut[i][0][j] = s->dsFlowLkOut[i][1][j] = VK_NULL_HANDLE;
      freeImg(s->flowOutImg[i][j], s->flowOutMem[i][j], s->flowOutView[i][j]);
      s->flowOutInited[i][j] = false;
    }
    freeImg(s->histImg[i], s->histMem[i], s->histView[i]);
    s->histImgInited[i] = false;
  }
  s->packLumaMode = 0;
  for (int sl = 0; sl < 2; sl++) {
    for (int t = 0; t < 2; t++) {
      for (int f = 0; f < 2; f++) {
        for (int h = 0; h < 2; h++) {
          s->dsUnpackTempTmp[sl][t][f][h][0] = s->dsUnpackTempTmp[sl][t][f][h][1] = VK_NULL_HANDLE;
          s->dsUnpackTempSsaa[sl][t][f][h][0] = s->dsUnpackTempSsaa[sl][t][f][h][1] = VK_NULL_HANDLE;
          s->dsUnpackTempDir[sl][t][f][h].clear();
        }
      }
    }
  }
  for (int t = 0; t < 2; t++) {
    for (int f = 0; f < 2; f++) {
      for (int h = 0; h < 2; h++) {
        s->dsTempResTmp[t][f][h][0] = s->dsTempResTmp[t][f][h][1] = VK_NULL_HANDLE;
        s->dsTempResDir[t][f][h].clear();
      }
    }
  }
  freeImg(s->srCurImg, s->srCurMem, s->srCurView);
  s->srCurInited = false;
  s->hasLegacySrCur = false;
  s->dsEnhanceToSrCur.clear();
  for (int l = 0; l < 5; l++) s->pyrW[l] = s->pyrH[l] = 0;
  resetTemporalHistory(s);
  s->temporalInited = false;
}

static bool createUbwcImg2D(DevData* d, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                            VkImage* outImg, VkDeviceMemory* outMem, VkImageView* outView) {
  VkImageFormatListCreateInfo fmtList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr, 1, &fmt};
  const void* nextPtr = d->hasImageFmtList ? (const void*)&fmtList : nullptr;
  VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nextPtr, 0, VK_IMAGE_TYPE_2D, fmt,
                        {w, h, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                        usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
  if (d->createImage(d->dev, &ici, nullptr, outImg) != VK_SUCCESS) return false;
  VkMemoryRequirements mr{}; d->getImageMemReq(d->dev, *outImg, &mr);
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                           findMem(d->mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
  if (d->allocMem(d->dev, &mai, nullptr, outMem) != VK_SUCCESS) return false;
  d->bindImageMem(d->dev, *outImg, *outMem, 0);
  VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, *outImg, VK_IMAGE_VIEW_TYPE_2D, fmt,
                           {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  return d->createImageView(d->dev, &iv, nullptr, outView) == VK_SUCCESS;
}

static bool initEnhancePipelines(DevData* d, SwapState* s);

static bool initTemporalResources(DevData* d, SwapState* s) {
  if (s->temporalInited) return true;
  uint32_t nVirt = (uint32_t)s->virtImgs.size();
  uint32_t nReal = (uint32_t)s->realImgs.size();
  if (nVirt == 0 || nReal == 0 || s->netOutW == 0 || s->netOutH == 0) return false;

  /* 5-level R16F luma pyramid (<= 480x300): when isS2d4, match pack_s2d4_fast fused L0 exact block/quadrant grid! */
  uint32_t w0 = 0, h0 = 0;
  if (s->isS2d4 && s->pPackFast[0] != VK_NULL_HANDLE && s->dslPackFast != VK_NULL_HANDLE) {
    uint32_t bw = s->netInW / 4u;
    uint32_t bh = s->netInH / 4u;
    if (bw * 2u <= 480u && bh * 2u <= 300u && bw * 2u >= 32u && bh * 2u >= 18u) {
      s->packLumaMode = 2;
      w0 = bw * 2u;
      h0 = bh * 2u;
    } else if (bw <= 480u && bh <= 300u && bw >= 32u && bh >= 18u) {
      s->packLumaMode = 1;
      w0 = bw;
      h0 = bh;
    }
  }
  if (w0 == 0 || h0 == 0) {
    s->packLumaMode = 0;
    w0 = 480u;
    h0 = (uint32_t)((480ULL * s->netOutH + s->netOutW / 2) / s->netOutW);
    if (h0 > 300u) {
      h0 = 300u;
      w0 = (uint32_t)((300ULL * s->netOutW + s->netOutH / 2) / s->netOutH);
    }
    if (w0 > 480u) w0 = 480u;
    if (w0 < 32u)  w0 = 32u;
    if (h0 < 18u)  h0 = 18u;
    w0 &= ~1u;
    h0 &= ~1u;
  }
  s->pyrW[0] = w0; s->pyrH[0] = h0;
  for (int l = 1; l < 5; l++) {
    s->pyrW[l] = (s->pyrW[l - 1] + 1u) / 2u;
    s->pyrH[l] = (s->pyrH[l - 1] + 1u) / 2u;
  }

  VkImageUsageFlags rwUse = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  const VkFormatFeatureFlags kRwFeat = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
  if (!hasFormatFeature(d, VK_FORMAT_A2B10G10R10_UNORM_PACK32, kRwFeat) ||
      !hasFormatFeature(d, VK_FORMAT_R16_SFLOAT, kRwFeat) ||
      !hasFormatFeature(d, VK_FORMAT_R16G16_SFLOAT, kRwFeat)) {
    LOGF("T-NPUSR v2: device lacks STORAGE/SAMPLED format features for RGB10A2/R16F/RG16F -> spatial-only");
    return false;
  }
  /* 10-bit RGB10A2 history images (same 32-bit/px UBWC BW as RGBA8, zero 8-bit quantization stalling) */
  for (int i = 0; i < 2; i++) {
    if (!createUbwcImg2D(d, s->netOutW, s->netOutH, VK_FORMAT_A2B10G10R10_UNORM_PACK32, rwUse,
                         &s->histImg[i], &s->histMem[i], &s->histView[i])) {
      destroyTemporalResources(d, s); return false;
    }
    s->histImgInited[i] = false;
  }
  /* 5-level R16F luma pyramids (2 snapshots, zero 8-bit dark-foliage stepping!) + RG16F per-level scratch (A/B) */
  for (int i = 0; i < 2; i++) {
    for (int l = 0; l < 5; l++) {
      if (!createUbwcImg2D(d, s->pyrW[l], s->pyrH[l], VK_FORMAT_R16_SFLOAT, rwUse,
                           &s->lumaPyrImg[i][l], &s->lumaPyrMem[i][l], &s->lumaPyrView[i][l])) {
        destroyTemporalResources(d, s); return false;
      }
      s->lumaPyrInited[i][l] = false;
      if (!createUbwcImg2D(d, s->pyrW[l], s->pyrH[l], VK_FORMAT_R16G16_SFLOAT, rwUse,
                           &s->flowScrImg[i][l], &s->flowScrMem[i][l], &s->flowScrView[i][l])) {
        destroyTemporalResources(d, s); return false;
      }
      s->flowScrInited[i][l] = false;
    }
    /* Double-buffered final flow fields: tier 0 = HQ (L0), tier 1 = Fast (L1) */
    for (int f = 0; f < 2; f++) {
      if (!createUbwcImg2D(d, s->pyrW[i], s->pyrH[i], VK_FORMAT_R16G16_SFLOAT, rwUse,
                           &s->flowOutImg[i][f], &s->flowOutMem[i][f], &s->flowOutView[i][f])) {
        destroyTemporalResources(d, s); return false;
      }
      s->flowOutInited[i][f] = false;
    }
  }

  bool needLegacy = (!s->isD2s2 && !s->isD2s3) || (!s->hasNpuPipe) || (s->srModel == "enhance") || s->is900SsaaCapable;
  if (needLegacy) {
    VkFormat curFmt = (s->isHdr10Pq && !s->hasNpuPipe && d->hasWriteWithoutFmt &&
                       hasFormatFeature(d, VK_FORMAT_A2B10G10R10_UNORM_PACK32, kRwFeat))
                      ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    if (!createUbwcImg2D(d, s->netOutW, s->netOutH, curFmt, rwUse,
                         &s->srCurImg, &s->srCurMem, &s->srCurView)) {
      destroyTemporalResources(d, s); return false;
    }
    s->srCurInited = false;
    s->hasLegacySrCur = true;
    if (!initEnhancePipelines(d, s)) {
      destroyTemporalResources(d, s); return false;
    }
  }

  /* Dedicated command buffers + fences for cbFlow[2] (overlapped with NPU execution) */
  VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                   s->cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
  if (d->allocCb(d->dev, &cbai, s->cbFlow) != VK_SUCCESS) {
    destroyTemporalResources(d, s); return false;
  }
  d->initCbLoaderData(s->cbFlow[0]);
  d->initCbLoaderData(s->cbFlow[1]);
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
  for (int i = 0; i < 2; i++) {
    if (d->createFence(d->dev, &fci, nullptr, &s->fenceFlow[i]) != VK_SUCCESS) {
      destroyTemporalResources(d, s); return false;
    }
    s->flowInFlight[i] = false;
  }

  uint32_t nPackFused = (s->packLumaMode != 0 && s->hasNpuPipe && s->dslPackFast != VK_NULL_HANDLE) ? (4u * nVirt) : 0u;
  uint32_t nUnpSets = s->hasNpuPipe ? ((!s->canDirectUnpack ? 32u : 0u) + (s->canDirectUnpack ? (16u * nReal) : 0u)) : 0u;
  uint32_t nUnpSsaaSets = (s->is900SsaaCapable && s->ssaaView[0] != VK_NULL_HANDLE && (s->isD2s2 || s->isD2s3)) ? 64u : 0u;
  uint32_t nLegSets = needLegacy ? ((!s->canDirectUnpack ? 16u : 0u) + (s->canDirectUnpack ? (8u * nReal) : 0u) + nVirt) : 0u;
  uint32_t maxSets  = nPackFused + 2u * nVirt + 64u + nUnpSets + nUnpSsaaSets + (needLegacy ? (2u + nLegSets) : 0u) + 16u;
  VkDescriptorPoolSize dps[] = {
    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2u * nPackFused + 2u * nVirt + 180u + 3u * (nUnpSets + nUnpSsaaSets) + 4u * nLegSets + 32u},
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nPackFused + nUnpSets + nUnpSsaaSets + (needLegacy ? 2u : 0u) + 16u},
    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          nPackFused + 2u * nVirt + 64u + 2u * (nUnpSets + nUnpSsaaSets) + (needLegacy ? (2u + 2u * nLegSets) : 0u) + 24u},
  };
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, maxSets, 3, dps};
  if (d->createDescPool(d->dev, &dpci, nullptr, &s->tDpool) != VK_SUCCESS) {
    destroyTemporalResources(d, s); return false;
  }

  VkPipelineCache pcache = ensureDevPipeCache(d);
  auto mkCompPipeSpec = [&](const uint32_t* spv, size_t sz, VkPipelineLayout pl, const VkSpecializationInfo* spec, VkPipeline* outP) -> bool {
    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sz, spv};
    if (d->createShaderModule(d->dev, &smci, nullptr, &sm) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                   {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", spec},
                                   pl, VK_NULL_HANDLE, -1};
    VkResult rc = d->createCompPipes(d->dev, pcache, 1, &cp, nullptr, outP);
    d->destroyShaderModule(d->dev, sm, nullptr);
    return rc == VK_SUCCESS;
  };
  auto mkCompPipe = [&](const uint32_t* spv, size_t sz, VkPipelineLayout pl, VkPipeline* outP) -> bool {
    return mkCompPipeSpec(spv, sz, pl, nullptr, outP);
  };

  /* 1) Luma0 fallback & median layout: [0]=sampler2D, [1]=storageImage2D, PC=16B */
  VkDescriptorSetLayoutBinding bPyr[2] = {
    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo dPyr{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bPyr};
  d->createDsl(d->dev, &dPyr, nullptr, &s->dslPyr);
  VkPushConstantRange pcrPyr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
  VkPipelineLayoutCreateInfo plPyrCI{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslPyr, 1, &pcrPyr};
  d->createPl(d->dev, &plPyrCI, nullptr, &s->plPyr);

  /* 1b) Single-Pass Downsample (SPD) layout: [0]=sampler2D L0, [1..4]=storageImage2D L1..L4, PC=16B */
  VkDescriptorSetLayoutBinding bSpd[5] = {
    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo dSpd{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 5, bSpd};
  d->createDsl(d->dev, &dSpd, nullptr, &s->dslPyrSpd);
  VkPipelineLayoutCreateInfo plSpdCI{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslPyrSpd, 1, &pcrPyr};
  d->createPl(d->dev, &plSpdCI, nullptr, &s->plPyrSpd);

  int pyrHdrVal = s->isScRgb ? 2 : (s->isHdr10Pq ? 1 : 0);
  VkSpecializationMapEntry pyrMap{0, 0, sizeof(int)};
  VkSpecializationInfo pyrSpec{1, &pyrMap, sizeof(pyrHdrVal), &pyrHdrVal};
  if (!mkCompPipeSpec(kPyrLuma0Spv, sizeof(kPyrLuma0Spv), s->plPyr, &pyrSpec, &s->pPyrLuma0) ||
      !mkCompPipe(kPyrDownSpv,  sizeof(kPyrDownSpv),  s->plPyrSpd, &s->pPyrDown)) {
    destroyTemporalResources(d, s); return false;
  }

  /* 2) Flow coarse, cand & LK-HS iter layout: [0..2]=sampler2D, [3]=storageImage2D, PC=24B */
  VkDescriptorSetLayoutBinding bLk[4] = {
    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo dLk{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, bLk};
  d->createDsl(d->dev, &dLk, nullptr, &s->dslFlowLk);
  VkPushConstantRange pcrLk{VK_SHADER_STAGE_COMPUTE_BIT, 0, 24};
  VkPipelineLayoutCreateInfo plLkCI{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslFlowLk, 1, &pcrLk};
  d->createPl(d->dev, &plLkCI, nullptr, &s->plFlowLk);
  int lkRadSpecVal = 2;
  VkSpecializationMapEntry lkMap{0, 0, sizeof(int)};
  VkSpecializationInfo lkSpec{1, &lkMap, sizeof(lkRadSpecVal), &lkRadSpecVal};
  int fcFast0 = 0, fcFast1 = 1;
  VkSpecializationInfo fcSpec0{1, &lkMap, sizeof(fcFast0), &fcFast0};
  VkSpecializationInfo fcSpec1{1, &lkMap, sizeof(fcFast1), &fcFast1};
  if (!mkCompPipe(kFlowCoarseSpv, sizeof(kFlowCoarseSpv), s->plFlowLk, &s->pFlowCoarse) ||
      !mkCompPipeSpec(kFlowCandSpv,   sizeof(kFlowCandSpv),   s->plFlowLk, &fcSpec0, &s->pFlowCand[0]) ||
      !mkCompPipeSpec(kFlowCandSpv,   sizeof(kFlowCandSpv),   s->plFlowLk, &fcSpec1, &s->pFlowCand[1]) ||
      !mkCompPipeSpec(kFlowLkIterSpv, sizeof(kFlowLkIterSpv), s->plFlowLk, &lkSpec, &s->pFlowLkIter)) {
    destroyTemporalResources(d, s); return false;
  }

  /* 3) Fused unpack_temporal layout: [0]=SSBO, [1]=histPrev, [2]=flow, [3]=histCur(rgb10_a2), [4]=finalOut, [5]=pqLut, PC=40B */
  VkDescriptorSetLayoutBinding bUt[6] = {
    {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo dUt{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 6, bUt};
  d->createDsl(d->dev, &dUt, nullptr, &s->dslUnpackTemp);
  VkPushConstantRange pcrUt{VK_SHADER_STAGE_COMPUTE_BIT, 0, 40};
  VkPipelineLayoutCreateInfo plUtCI{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslUnpackTemp, 1, &pcrUt};
  d->createPl(d->dev, &plUtCI, nullptr, &s->plUnpackTemp);
  VkSpecializationMapEntry utMaps[2] = {
    {0, 0,           sizeof(int)},
    {1, sizeof(int), sizeof(int)},
  };
  for (int r = 0; r < 2; r++) {
    int utVals[2] = {s->isHdr10Pq ? 1 : 0, r};
    VkSpecializationInfo utSpec{2, utMaps, sizeof(utVals), utVals};
    if (s->isD2s2) {
      if (!mkCompPipeSpec(kUnpackTemporalD2s2Spv, sizeof(kUnpackTemporalD2s2Spv), s->plUnpackTemp, &utSpec, &s->pUnpackTempD2s2[r])) {
        destroyTemporalResources(d, s); return false;
      }
    }
    if (s->isD2s3) {
      if (!mkCompPipeSpec(kUnpackTemporalD2s3Spv, sizeof(kUnpackTemporalD2s3Spv), s->plUnpackTemp, &utSpec, &s->pUnpackTempD2s3[r])) {
        destroyTemporalResources(d, s); return false;
      }
    }
  }

  auto mkPyrDs = [&](VkImageView srcV, VkImageView dstV, VkDescriptorSet* outDs) {
    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslPyr};
    d->allocDs(d->dev, &da, outDs);
    VkDescriptorImageInfo diS{s->samp, srcV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo diD{VK_NULL_HANDLE, dstV, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *outDs, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diS, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *outDs, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diD, nullptr, nullptr},
    };
    d->updateDs(d->dev, 2, w, 0, nullptr);
  };
  auto mkFlowDs = [&](VkImageView curV, VkImageView prevV, VkImageView flInV, VkImageView flOutV, VkDescriptorSet* outDs) {
    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslFlowLk};
    d->allocDs(d->dev, &da, outDs);
    VkDescriptorImageInfo di0{s->samp, curV,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo di1{s->samp, prevV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo di2{s->samp, flInV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo di3{VK_NULL_HANDLE, flOutV, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[4] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *outDs, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di0, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *outDs, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di1, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *outDs, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di2, nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, *outDs, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &di3, nullptr, nullptr},
    };
    d->updateDs(d->dev, 4, w, 0, nullptr);
  };

  /* Bind fused pack_s2d4_fast+L0 descriptor sets (when packLumaMode != 0) */
  VkDescriptorImageInfo diPqLut = makePqLutDescInfo(s);
  if (s->packLumaMode != 0 && s->hasNpuPipe && s->dslPackFast != VK_NULL_HANDLE) {
    for (int sl = 0; sl < 2; sl++) {
      VkDescriptorBufferInfo dbIn{s->npuBuf, s->inOff[sl], s->npuBytes[0]};
      for (int sp = 0; sp < 2; sp++) {
        s->dsPackFastLuma[sl][sp].resize(nVirt);
        VkDescriptorImageInfo diL0{VK_NULL_HANDLE, s->lumaPyrView[sp][0], VK_IMAGE_LAYOUT_GENERAL};
        for (uint32_t i = 0; i < nVirt; i++) {
          VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslPackFast};
          d->allocDs(d->dev, &da, &s->dsPackFastLuma[sl][sp][i]);
          VkDescriptorImageInfo diSrc{s->samp, s->virtViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
          VkWriteDescriptorSet w[4] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastLuma[sl][sp][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diSrc,   nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastLuma[sl][sp][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbIn,   nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastLuma[sl][sp][i], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diL0,    nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastLuma[sl][sp][i], 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
          };
          d->updateDs(d->dev, 4, w, 0, nullptr);
        }
      }
    }
  }

  /* Bind collapsed SPD pyramid + coarse/fine LK-HS flow descriptor sets */
  for (int sp = 0; sp < 2; sp++) {
    int prevSp = sp ^ 1;
    s->dsPyrLuma0[sp].resize(nVirt);
    for (uint32_t i = 0; i < nVirt; i++) {
      mkPyrDs(s->virtViews[i], s->lumaPyrView[sp][0], &s->dsPyrLuma0[sp][i]);
    }
    /* Single-Pass Downsample: L0 -> L1, L2, L3, L4 in 1 dispatch */
    {
      VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslPyrSpd};
      d->allocDs(d->dev, &da, &s->dsPyrSpd[sp]);
      VkDescriptorImageInfo di0{s->samp, s->lumaPyrView[sp][0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo di1{VK_NULL_HANDLE, s->lumaPyrView[sp][1], VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo di2{VK_NULL_HANDLE, s->lumaPyrView[sp][2], VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo di3{VK_NULL_HANDLE, s->lumaPyrView[sp][3], VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo di4{VK_NULL_HANDLE, s->lumaPyrView[sp][4], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet w[5] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPyrSpd[sp], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di0, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPyrSpd[sp], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &di1, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPyrSpd[sp], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &di2, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPyrSpd[sp], 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &di3, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPyrSpd[sp], 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &di4, nullptr, nullptr},
      };
      d->updateDs(d->dev, 5, w, 0, nullptr);
    }
    /* Coarse single-WG L4 solver (<=30x19, 7,800 B LM, ping-pong A[4]/B[4] for L4 temporal flow prior!)
     * and multi-WG L3 cand (curL4 -> A[3]) + 2x LK (A[3]->B[3]->A[3]) across all SPs/CUs! */
    for (int curL4 = 0; curL4 < 2; curL4++) {
      int prevL4 = curL4 ^ 1;
      mkFlowDs(s->lumaPyrView[sp][4], s->lumaPyrView[prevSp][4], s->flowScrView[prevL4][4], s->flowScrView[curL4][4], &s->dsFlowCoarseL4[sp][curL4]);
      mkFlowDs(s->lumaPyrView[sp][3], s->lumaPyrView[prevSp][3], s->flowScrView[curL4][4],  s->flowScrView[0][3],     &s->dsFlowCandL3[sp][curL4]);
    }
    /* Cand: L2 writes B[2] (1 LK+med -> A[2]); L1 writes A[1] (HQ: 1 LK+med -> B[1]; Fast: 2 LK -> flowOut); L0 reads B[1] -> A[0] (2 LK -> flowOut) */
    mkFlowDs(s->lumaPyrView[sp][2], s->lumaPyrView[prevSp][2], s->flowScrView[0][3], s->flowScrView[1][2], &s->dsFlowCand[sp][2]);
    mkFlowDs(s->lumaPyrView[sp][1], s->lumaPyrView[prevSp][1], s->flowScrView[0][2], s->flowScrView[0][1], &s->dsFlowCand[sp][1]);
    mkFlowDs(s->lumaPyrView[sp][0], s->lumaPyrView[prevSp][0], s->flowScrView[1][1], s->flowScrView[0][0], &s->dsFlowCand[sp][0]);
    /* Ping-pong LK iters at L0..L3: dir 0 = A->B, dir 1 = B->A */
    for (int l = 0; l < 4; l++) {
      mkFlowDs(s->lumaPyrView[sp][l], s->lumaPyrView[prevSp][l], s->flowScrView[0][l], s->flowScrView[1][l], &s->dsFlowLkPP[sp][l][0]);
      mkFlowDs(s->lumaPyrView[sp][l], s->lumaPyrView[prevSp][l], s->flowScrView[1][l], s->flowScrView[0][l], &s->dsFlowLkPP[sp][l][1]);
    }
    /* Final LK+fused-median write directly to flowOut[tier][fIdx] */
    for (int tier = 0; tier < 2; tier++) {
      for (int f = 0; f < 2; f++) {
        mkFlowDs(s->lumaPyrView[sp][tier], s->lumaPyrView[prevSp][tier], s->flowScrView[1][tier], s->flowOutView[tier][f], &s->dsFlowLkOut[sp][tier][f]);
      }
    }
  }

  /* Bind fused unpack_temporal descriptor sets whenever an NPU d2s2/d2s3 pipe exists,
   * even if needLegacy is also true (enhance or 900p SSAA), so live switches never bind VK_NULL_HANDLE. */
  if (s->hasNpuPipe && (s->isD2s2 || s->isD2s3)) {
    for (int sl = 0; sl < 2; sl++) {
      VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
      for (int tier = 0; tier < 2; tier++) {
        for (int f = 0; f < 2; f++) {
          VkDescriptorImageInfo diFl{s->samp, s->flowOutView[tier][f], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
          for (int hCur = 0; hCur < 2; hCur++) {
            int hPrev = hCur ^ 1;
            VkDescriptorImageInfo diHPrev{s->samp, s->histView[hPrev], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo diHCur{VK_NULL_HANDLE, s->histView[hCur], VK_IMAGE_LAYOUT_GENERAL};
            if (!s->canDirectUnpack) {
              for (int p = 0; p < 2; p++) {
                VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslUnpackTemp};
                d->allocDs(d->dev, &da, &s->dsUnpackTempTmp[sl][tier][f][hCur][p]);
                VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->outTmpView[p], VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w[6] = {
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempTmp[sl][tier][f][hCur][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempTmp[sl][tier][f][hCur][p], 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diHPrev, nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempTmp[sl][tier][f][hCur][p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diFl,    nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempTmp[sl][tier][f][hCur][p], 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diHCur,  nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempTmp[sl][tier][f][hCur][p], 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,   nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempTmp[sl][tier][f][hCur][p], 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
                };
                d->updateDs(d->dev, 6, w, 0, nullptr);
              }
            } else {
              s->dsUnpackTempDir[sl][tier][f][hCur].resize(nReal);
              for (uint32_t i = 0; i < nReal; i++) {
                VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslUnpackTemp};
                d->allocDs(d->dev, &da, &s->dsUnpackTempDir[sl][tier][f][hCur][i]);
                VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->realViews[i], VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w[6] = {
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempDir[sl][tier][f][hCur][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempDir[sl][tier][f][hCur][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diHPrev, nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempDir[sl][tier][f][hCur][i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diFl,    nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempDir[sl][tier][f][hCur][i], 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diHCur,  nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempDir[sl][tier][f][hCur][i], 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,   nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempDir[sl][tier][f][hCur][i], 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
                };
                d->updateDs(d->dev, 6, w, 0, nullptr);
              }
            }
            if (nUnpSsaaSets > 0 && s->ssaaView[0] != VK_NULL_HANDLE) {
              for (int p = 0; p < 2; p++) {
                VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslUnpackTemp};
                d->allocDs(d->dev, &da, &s->dsUnpackTempSsaa[sl][tier][f][hCur][p]);
                VkDescriptorImageInfo diSsaaW{VK_NULL_HANDLE, s->ssaaView[p], VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w[6] = {
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempSsaa[sl][tier][f][hCur][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempSsaa[sl][tier][f][hCur][p], 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diHPrev, nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempSsaa[sl][tier][f][hCur][p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diFl,    nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempSsaa[sl][tier][f][hCur][p], 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diHCur,  nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempSsaa[sl][tier][f][hCur][p], 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diSsaaW, nullptr, nullptr},
                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempSsaa[sl][tier][f][hCur][p], 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
                };
                d->updateDs(d->dev, 6, w, 0, nullptr);
              }
            }
          }
        }
      }
    }
  }

  /* Legacy or Native-Enhance intermediate srCur -> temporal_resolve (binding 5 = uPqLut, kRcasOn = 0/1) */
  if (needLegacy) {
    VkDescriptorSetLayoutBinding bTr[6] = {
      {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dTr{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 6, bTr};
    d->createDsl(d->dev, &dTr, nullptr, &s->dslTempRes);
    VkPushConstantRange pcrTr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo plTr{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslTempRes, 1, &pcrTr};
    d->createPl(d->dev, &plTr, nullptr, &s->plTempRes);
    for (int r = 0; r < 2; r++) {
      VkSpecializationInfo trSpec{1, &lkMap, sizeof(r), &r};
      if (!mkCompPipeSpec(kTemporalResolveSpv, sizeof(kTemporalResolveSpv), s->plTempRes, &trSpec, &s->pTempRes[r])) {
        destroyTemporalResources(d, s); return false;
      }
    }
    if (s->hasNpuPipe && s->dslUnpack != VK_NULL_HANDLE) {
      for (int sl = 0; sl < 2; sl++) {
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslUnpack};
        d->allocDs(d->dev, &da, &s->dsUnpackLegacy[sl]);
        VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
        VkDescriptorImageInfo diSr{VK_NULL_HANDLE, s->srCurView, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[3] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackLegacy[sl], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackLegacy[sl], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diSr,    nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackLegacy[sl], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
        };
        d->updateDs(d->dev, 3, w, 0, nullptr);
      }
    }
    if (s->dslEnhance != VK_NULL_HANDLE && s->netOutW == s->outW && s->netOutH == s->outH) {
      s->dsEnhanceToSrCur.resize(nVirt);
      VkDescriptorImageInfo diSr{VK_NULL_HANDLE, s->srCurView, VK_IMAGE_LAYOUT_GENERAL};
      for (uint32_t i = 0; i < nVirt; i++) {
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslEnhance};
        d->allocDs(d->dev, &da, &s->dsEnhanceToSrCur[i]);
        VkDescriptorImageInfo diV{s->samp, s->virtViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w[3] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsEnhanceToSrCur[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diV,     nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsEnhanceToSrCur[i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diSr,    nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsEnhanceToSrCur[i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
        };
        d->updateDs(d->dev, 3, w, 0, nullptr);
      }
    }
    VkDescriptorImageInfo diSrRead{s->samp, s->srCurView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    for (int tier = 0; tier < 2; tier++) {
      for (int f = 0; f < 2; f++) {
        VkDescriptorImageInfo diFlRead{s->samp, s->flowOutView[tier][f], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        for (int hCur = 0; hCur < 2; hCur++) {
          int hPrev = hCur ^ 1;
          VkDescriptorImageInfo diHPrev{s->samp, s->histView[hPrev], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
          VkDescriptorImageInfo diHCur{VK_NULL_HANDLE, s->histView[hCur], VK_IMAGE_LAYOUT_GENERAL};
          if (!s->canDirectUnpack) {
            for (int p = 0; p < 2; p++) {
              VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslTempRes};
              d->allocDs(d->dev, &da, &s->dsTempResTmp[tier][f][hCur][p]);
              VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->outTmpView[p], VK_IMAGE_LAYOUT_GENERAL};
              VkWriteDescriptorSet w[6] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResTmp[tier][f][hCur][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diSrRead, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResTmp[tier][f][hCur][p], 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diHPrev,  nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResTmp[tier][f][hCur][p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diFlRead, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResTmp[tier][f][hCur][p], 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diHCur,   nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResTmp[tier][f][hCur][p], 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,    nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResTmp[tier][f][hCur][p], 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut,  nullptr, nullptr},
              };
              d->updateDs(d->dev, 6, w, 0, nullptr);
            }
          } else {
            s->dsTempResDir[tier][f][hCur].resize(nReal);
            for (uint32_t i = 0; i < nReal; i++) {
              VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->tDpool, 1, &s->dslTempRes};
              d->allocDs(d->dev, &da, &s->dsTempResDir[tier][f][hCur][i]);
              VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->realViews[i], VK_IMAGE_LAYOUT_GENERAL};
              VkWriteDescriptorSet w[6] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResDir[tier][f][hCur][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diSrRead, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResDir[tier][f][hCur][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diHPrev,  nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResDir[tier][f][hCur][i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diFlRead, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResDir[tier][f][hCur][i], 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diHCur,   nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResDir[tier][f][hCur][i], 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,    nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsTempResDir[tier][f][hCur][i], 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut,  nullptr, nullptr},
              };
              d->updateDs(d->dev, 6, w, 0, nullptr);
            }
          }
        }
      }
    }
  }

  if (s->isScRgb && s->extraDpool != VK_NULL_HANDLE && s->dslUnpackTemp != VK_NULL_HANDLE &&
      s->dsUnpackTempScRgbWork[0] == VK_NULL_HANDLE) {
    for (int p = 0; p < 2; p++) {
      VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->extraDpool, 1, &s->dslUnpackTemp};
      if (d->allocDs(d->dev, &da, &s->dsUnpackTempScRgbWork[p]) != VK_SUCCESS) {
        s->dsUnpackTempScRgbWork[0] = s->dsUnpackTempScRgbWork[1] = VK_NULL_HANDLE;
        break;
      }
    }
  }
  resetTemporalHistory(s);
  s->temporalInited = true;
  saveDevPipeCache(d);
  LOGF("T-NPUSR v4: initialized (%ux%u RGB10A2 history, collapsed R16F 5-lvl SPD+LK-HS %ux%u/%ux%u->%ux%u packLuma=%d mode=%s fused=%d alpha=%.2f, 0ms NPU)",
       s->netOutW, s->netOutH, s->pyrW[0], s->pyrH[0], s->pyrW[1], s->pyrH[1], s->pyrW[4], s->pyrH[4],
       s->packLumaMode, flowModeName(s->flowMode), (int)!needLegacy, s->temporalAlpha);
  return true;
}

static void destroyEnhanceResources(DevData* d, SwapState* s) {
  if (!s) return;
  for (int m = 0; m < 3; m++) {
    for (int r = 0; r < 2; r++) {
      if (s->pEnhance[m][r]) { d->destroyPipe(d->dev, s->pEnhance[m][r], nullptr); s->pEnhance[m][r] = VK_NULL_HANDLE; }
    }
  }
  if (s->plEnhance)    { d->destroyPl(d->dev, s->plEnhance, nullptr); s->plEnhance = VK_NULL_HANDLE; }
  if (s->dslEnhance)   { d->destroyDsl(d->dev, s->dslEnhance, nullptr); s->dslEnhance = VK_NULL_HANDLE; }
  if (s->enhanceDpool) { d->destroyDescPool(d->dev, s->enhanceDpool, nullptr); s->enhanceDpool = VK_NULL_HANDLE; }
  for (int p = 0; p < 2; p++) {
    if (s->ssaaView[p]) { d->destroyImageView(d->dev, s->ssaaView[p], nullptr); s->ssaaView[p] = VK_NULL_HANDLE; }
    if (s->ssaaImg[p])  { d->destroyImage(d->dev, s->ssaaImg[p], nullptr); s->ssaaImg[p] = VK_NULL_HANDLE; }
    if (s->ssaaMem[p])  { d->freeMem(d->dev, s->ssaaMem[p], nullptr); s->ssaaMem[p] = VK_NULL_HANDLE; }
    s->dsUnpackSsaa[0][p] = s->dsUnpackSsaa[1][p] = VK_NULL_HANDLE;
    s->dsEnhanceSsaaTmp[p] = VK_NULL_HANDLE;
    s->dsEnhanceSsaaDir[p].clear();
    s->dsEnhanceVirtTmp[p].clear();
  }
  s->dsEnhanceVirtDir.clear();
  s->enhancePipeInited = false;
  s->enhanceResInited = false;
}

static bool initEnhancePipelines(DevData* d, SwapState* s) {
  if (!s || s->enhancePipeInited) return true;
  VkDescriptorSetLayoutBinding bEn[3] = {
    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo dEn{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, bEn};
  if (d->createDsl(d->dev, &dEn, nullptr, &s->dslEnhance) != VK_SUCCESS) return false;
  VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
  VkPipelineLayoutCreateInfo plCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslEnhance, 1, &pcr};
  if (d->createPl(d->dev, &plCi, nullptr, &s->plEnhance) != VK_SUCCESS) return false;
  VkShaderModule sm = VK_NULL_HANDLE;
  VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kEnhanceResolveSpv), kEnhanceResolveSpv};
  if (d->createShaderModule(d->dev, &smci, nullptr, &sm) != VK_SUCCESS) return false;
  VkSpecializationMapEntry maps[3] = {
    {0, 0,               sizeof(int)},
    {1, sizeof(int),     sizeof(int)},
    {2, 2 * sizeof(int), sizeof(int)},
  };
  VkPipelineCache pcache = ensureDevPipeCache(d);
  for (int m = 0; m < 3; m++) {
    for (int r = 0; r < 2; r++) {
      // Output images passed to enhance_resolve are already in transfer/swapchain space (kHdrPq=0 avoids double PQ decode)
      int vals[3] = {m, 0, r};
      VkSpecializationInfo spec{3, maps, sizeof(vals), vals};
      VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                     {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", &spec},
                                     s->plEnhance, VK_NULL_HANDLE, -1};
      if (d->createCompPipes(d->dev, pcache, 1, &cp, nullptr, &s->pEnhance[m][r]) != VK_SUCCESS) {
        d->destroyShaderModule(d->dev, sm, nullptr);
        return false;
      }
    }
  }
  d->destroyShaderModule(d->dev, sm, nullptr);
  s->enhancePipeInited = true;
  return true;
}

static bool initEnhanceResources(DevData* d, SwapState* s) {
  if (!s || s->enhanceResInited) return true;
  if (!initEnhancePipelines(d, s)) return false;
  uint32_t nVirt = (uint32_t)s->virtViews.size();
  uint32_t nReal = (uint32_t)s->realImgs.size();
  if (nVirt == 0 || nReal == 0) return false;

  bool wantSsaaBuf = (s->is900SsaaCapable && s->hasNpuPipe && s->netOutW > 0 && s->netOutH > 0);
  if (wantSsaaBuf) {
    VkFormat ssaaFmt = (s->isHdr10Pq && d->hasWriteWithoutFmt &&
                        hasFormatFeature(d, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                         VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
                       ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    VkImageUsageFlags rwUse = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    for (int p = 0; p < 2; p++) {
      if (!createUbwcImg2D(d, s->netOutW, s->netOutH, ssaaFmt, rwUse,
                           &s->ssaaImg[p], &s->ssaaMem[p], &s->ssaaView[p])) {
        return false;
      }
    }
  }

  uint32_t virtSets = s->canDirectOut ? (nVirt * nReal) : (nVirt * 2u);
  uint32_t ssaaSets = wantSsaaBuf ? (4u + (s->canDirectOut ? (2u * nReal) : 2u)) : 0u;
  uint32_t maxSets = virtSets + ssaaSets + 4u;
  VkDescriptorPoolSize dps[3] = {
    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, maxSets * 2u + 4u},
    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          maxSets + 4u},
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         8u},
  };
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, maxSets, 3, dps};
  if (d->createDescPool(d->dev, &dpci, nullptr, &s->enhanceDpool) != VK_SUCCESS) return false;

  VkDescriptorImageInfo diPqLut = makePqLutDescInfo(s);
  auto writeEnhanceDs = [&](VkDescriptorSet& outDs, VkImageView srcV, VkImageView dstV) -> bool {
    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->enhanceDpool, 1, &s->dslEnhance};
    if (d->allocDs(d->dev, &da, &outDs) != VK_SUCCESS) return false;
    VkDescriptorImageInfo diS{s->samp, srcV, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo diD{VK_NULL_HANDLE, dstV, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[3] = {
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, outDs, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diS,     nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, outDs, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diD,     nullptr, nullptr},
      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, outDs, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
    };
    d->updateDs(d->dev, 3, w, 0, nullptr);
    return true;
  };

  if (s->canDirectOut) {
    s->dsEnhanceVirtDir.assign(nVirt, std::vector<VkDescriptorSet>(nReal, VK_NULL_HANDLE));
    for (uint32_t vi = 0; vi < nVirt; vi++) {
      for (uint32_t ri = 0; ri < nReal; ri++) {
        if (!writeEnhanceDs(s->dsEnhanceVirtDir[vi][ri], s->virtViews[vi], s->realViews[ri])) return false;
      }
    }
  } else {
    for (int p = 0; p < 2; p++) {
      s->dsEnhanceVirtTmp[p].assign(nVirt, VK_NULL_HANDLE);
      for (uint32_t vi = 0; vi < nVirt; vi++) {
        if (!writeEnhanceDs(s->dsEnhanceVirtTmp[p][vi], s->virtViews[vi], s->outTmpView[p])) return false;
      }
    }
  }

  if (wantSsaaBuf) {
    if (s->dslUnpack != VK_NULL_HANDLE) {
      for (int sl = 0; sl < 2; sl++) {
        VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
        for (int p = 0; p < 2; p++) {
          VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->enhanceDpool, 1, &s->dslUnpack};
          if (d->allocDs(d->dev, &da, &s->dsUnpackSsaa[sl][p]) != VK_SUCCESS) return false;
          VkDescriptorImageInfo diSsaaW{VK_NULL_HANDLE, s->ssaaView[p], VK_IMAGE_LAYOUT_GENERAL};
          VkWriteDescriptorSet w[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackSsaa[sl][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackSsaa[sl][p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diSsaaW, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackSsaa[sl][p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
          };
          d->updateDs(d->dev, 3, w, 0, nullptr);
        }
      }
    }
    for (int p = 0; p < 2; p++) {
      if (s->canDirectOut) {
        s->dsEnhanceSsaaDir[p].assign(nReal, VK_NULL_HANDLE);
        for (uint32_t ri = 0; ri < nReal; ri++) {
          if (!writeEnhanceDs(s->dsEnhanceSsaaDir[p][ri], s->ssaaView[p], s->realViews[ri])) return false;
        }
      } else {
        if (!writeEnhanceDs(s->dsEnhanceSsaaTmp[p], s->ssaaView[p], s->outTmpView[p])) return false;
      }
    }
  }
  s->enhanceResInited = true;
  return true;
}

static void destroyPostAaResources(DevData* d, SwapState* s) {
  if (!s) return;
  if (s->pPostAa)    { d->destroyPipe(d->dev, s->pPostAa, nullptr); s->pPostAa = VK_NULL_HANDLE; }
  if (s->plPostAa)   { d->destroyPl(d->dev, s->plPostAa, nullptr); s->plPostAa = VK_NULL_HANDLE; }
  if (s->dslPostAa)  { d->destroyDsl(d->dev, s->dslPostAa, nullptr); s->dslPostAa = VK_NULL_HANDLE; }
  if (s->postAaDpool){ d->destroyDescPool(d->dev, s->postAaDpool, nullptr); s->postAaDpool = VK_NULL_HANDLE; }
  for (int p = 0; p < 2; p++) {
    if (s->postAaView[p]) { d->destroyImageView(d->dev, s->postAaView[p], nullptr); s->postAaView[p] = VK_NULL_HANDLE; }
    if (s->postAaImg[p])  { d->destroyImage(d->dev, s->postAaImg[p], nullptr); s->postAaImg[p] = VK_NULL_HANDLE; }
    if (s->postAaMem[p])  { d->freeMem(d->dev, s->postAaMem[p], nullptr); s->postAaMem[p] = VK_NULL_HANDLE; }
    s->dsUnpackPostAa[0][p] = VK_NULL_HANDLE;
    s->dsUnpackPostAa[1][p] = VK_NULL_HANDLE;
    s->dsPostAaTmp[p] = VK_NULL_HANDLE;
    s->dsPostAaDir[p].clear();
  }
  s->postAaInited = false;
}

static bool initPostAaResources(DevData* d, SwapState* s) {
  if (!s || s->postAaInited) return true;
  if (!s->hasNpuPipe || s->dslUnpack == VK_NULL_HANDLE) return false;
  if (s->netOutW < 64 || s->netOutH < 64) return false;
  if (!initEnhancePipelines(d, s)) { destroyPostAaResources(d, s); return false; }
  uint32_t nReal = (uint32_t)s->realImgs.size();
  VkFormat aaFmt = (s->isHdr10Pq && d->hasWriteWithoutFmt &&
                    hasFormatFeature(d, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                     VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
                   ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
  VkImageUsageFlags rwUse = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  for (int p = 0; p < 2; p++) {
    if (!createUbwcImg2D(d, s->netOutW, s->netOutH, aaFmt, rwUse,
                         &s->postAaImg[p], &s->postAaMem[p], &s->postAaView[p])) {
      destroyPostAaResources(d, s);
      return false;
    }
  }

  uint32_t maxSets = 4u + 2u * std::max<uint32_t>(nReal, 2u) + 4u;
  VkDescriptorPoolSize dps[3] = {
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         4u},
    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2u * maxSets + 8u},
    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          maxSets + 4u},
  };
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, maxSets, 3, dps};
  if (d->createDescPool(d->dev, &dpci, nullptr, &s->postAaDpool) != VK_SUCCESS) { destroyPostAaResources(d, s); return false; }

  VkDescriptorImageInfo diPqLut = makePqLutDescInfo(s);
  for (int sl = 0; sl < 2; sl++) {
    VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
    for (int p = 0; p < 2; p++) {
      VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->postAaDpool, 1, &s->dslUnpack};
      if (d->allocDs(d->dev, &da, &s->dsUnpackPostAa[sl][p]) != VK_SUCCESS) { destroyPostAaResources(d, s); return false; }
      VkDescriptorImageInfo diAaW{VK_NULL_HANDLE, s->postAaView[p], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet w[3] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackPostAa[sl][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr, &dbOut,   nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackPostAa[sl][p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diAaW,  nullptr,  nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackPostAa[sl][p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut,nullptr,  nullptr},
      };
      d->updateDs(d->dev, 3, w, 0, nullptr);
    }
  }
  for (int p = 0; p < 2; p++) {
    VkDescriptorImageInfo diAaR{s->samp, s->postAaView[p], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    if (s->canDirectUnpack) {
      s->dsPostAaDir[p].resize(nReal, VK_NULL_HANDLE);
      for (uint32_t i = 0; i < nReal; i++) {
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->postAaDpool, 1, &s->dslEnhance};
        if (d->allocDs(d->dev, &da, &s->dsPostAaDir[p][i]) != VK_SUCCESS) { destroyPostAaResources(d, s); return false; }
        VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->realViews[i], VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[3] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPostAaDir[p][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diAaR,   nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPostAaDir[p][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,   nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPostAaDir[p][i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
        };
        d->updateDs(d->dev, 3, w, 0, nullptr);
      }
    } else if (s->outTmpView[p] != VK_NULL_HANDLE) {
      VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->postAaDpool, 1, &s->dslEnhance};
      if (d->allocDs(d->dev, &da, &s->dsPostAaTmp[p]) != VK_SUCCESS) { destroyPostAaResources(d, s); return false; }
      VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->outTmpView[p], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet w[3] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPostAaTmp[p], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diAaR,   nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPostAaTmp[p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,   nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPostAaTmp[p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
      };
      d->updateDs(d->dev, 3, w, 0, nullptr);
    }
  }
  s->postAaInited = true;
  return true;
}

static void destroyExtraWave3Resources(DevData* d, SwapState* s) {
  if (!s) return;
  if (s->pScRgb)         { d->destroyPipe(d->dev, s->pScRgb, nullptr); s->pScRgb = VK_NULL_HANDLE; }
  if (s->pCompare)       { d->destroyPipe(d->dev, s->pCompare, nullptr); s->pCompare = VK_NULL_HANDLE; }
  if (s->pStreamDeblock) { d->destroyPipe(d->dev, s->pStreamDeblock, nullptr); s->pStreamDeblock = VK_NULL_HANDLE; }
  if (s->plScRgb)        { d->destroyPl(d->dev, s->plScRgb, nullptr); s->plScRgb = VK_NULL_HANDLE; }
  if (s->plCompare)      { d->destroyPl(d->dev, s->plCompare, nullptr); s->plCompare = VK_NULL_HANDLE; }
  if (s->dslScRgb)       { d->destroyDsl(d->dev, s->dslScRgb, nullptr); s->dslScRgb = VK_NULL_HANDLE; }
  if (s->dslCompare)     { d->destroyDsl(d->dev, s->dslCompare, nullptr); s->dslCompare = VK_NULL_HANDLE; }
  if (s->extraDpool)     { d->destroyDescPool(d->dev, s->extraDpool, nullptr); s->extraDpool = VK_NULL_HANDLE; }
  if (s->streamDpool)    { d->destroyDescPool(d->dev, s->streamDpool, nullptr); s->streamDpool = VK_NULL_HANDLE; }
  for (int i = 0; i < 2; i++) {
    if (s->scRgbPerceptView[i]) { d->destroyImageView(d->dev, s->scRgbPerceptView[i], nullptr); s->scRgbPerceptView[i] = VK_NULL_HANDLE; }
    if (s->scRgbPerceptImg[i])  { d->destroyImage(d->dev, s->scRgbPerceptImg[i], nullptr); s->scRgbPerceptImg[i] = VK_NULL_HANDLE; }
    if (s->scRgbPerceptMem[i])  { d->freeMem(d->dev, s->scRgbPerceptMem[i], nullptr); s->scRgbPerceptMem[i] = VK_NULL_HANDLE; }
    if (s->streamCleanView[i])  { d->destroyImageView(d->dev, s->streamCleanView[i], nullptr); s->streamCleanView[i] = VK_NULL_HANDLE; }
    if (s->streamCleanImg[i])   { d->destroyImage(d->dev, s->streamCleanImg[i], nullptr); s->streamCleanImg[i] = VK_NULL_HANDLE; }
    if (s->streamCleanMem[i])   { d->freeMem(d->dev, s->streamCleanMem[i], nullptr); s->streamCleanMem[i] = VK_NULL_HANDLE; }
    s->streamCleanInited[i] = false;
    s->dsUnpackScRgb[0][i] = VK_NULL_HANDLE;
    s->dsUnpackScRgb[1][i] = VK_NULL_HANDLE;
    s->dsUnpackTempScRgbWork[i] = VK_NULL_HANDLE;
    s->dsScRgbWork[i] = VK_NULL_HANDLE;
    s->dsCompareWork[i] = VK_NULL_HANDLE;
    s->dsStreamDeblock[i] = VK_NULL_HANDLE;
    s->dsPackFastStream[i] = VK_NULL_HANDLE;
    s->dsPackStream[i] = VK_NULL_HANDLE;
    s->dsEnhanceStream[i] = VK_NULL_HANDLE;
  }
  s->streamResInited = false;
}

static bool ensureStreamDeblockResources(DevData* d, SwapState* s) {
  if (!d || !s) return false;
  if (s->pStreamDeblock == VK_NULL_HANDLE || s->dslCompare == VK_NULL_HANDLE) return false;
  if (!s->streamResInited) {
    VkFormat stFmt = s->isScRgb
        ? VK_FORMAT_R16G16B16A16_SFLOAT
        : ((s->isHdr10Pq && d->hasWriteWithoutFmt &&
            hasFormatFeature(d, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                             VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
           ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM);
    for (int i = 0; i < 2; i++) {
      if (!createUbwcImg2D(d, s->inW, s->inH, stFmt,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           &s->streamCleanImg[i], &s->streamCleanMem[i], &s->streamCleanView[i])) {
        return false;
      }
      s->streamCleanInited[i] = false;
    }
    VkDescriptorPoolSize dps[3] = {
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 24u},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          16u},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         12u},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 16u, 3, dps};
    if (d->createDescPool(d->dev, &dpci, nullptr, &s->streamDpool) != VK_SUCCESS) return false;
    s->streamResInited = true;
    LOGF("StreamBoost deblock/deband buffers ready (%ux%u, lvl=%d)", s->inW, s->inH, s->streamDeblock);
  }
  VkDescriptorImageInfo diPqLut = makePqLutDescInfo(s);
  for (int i = 0; i < 2; i++) {
    if (s->dsStreamDeblock[i] == VK_NULL_HANDLE) {
      VkDescriptorSetAllocateInfo daDb{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->streamDpool, 1, &s->dslCompare};
      if (d->allocDs(d->dev, &daDb, &s->dsStreamDeblock[i]) != VK_SUCCESS) return false;
      VkDescriptorImageInfo diDst{VK_NULL_HANDLE, s->streamCleanView[i], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet wDb{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsStreamDeblock[i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &diDst, nullptr, nullptr};
      d->updateDs(d->dev, 1, &wDb, 0, nullptr);
    }
    if (s->dslPackFast != VK_NULL_HANDLE && s->dsPackFastStream[i] == VK_NULL_HANDLE && s->dummyLumaView != VK_NULL_HANDLE) {
      VkDescriptorSetAllocateInfo daPf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->streamDpool, 1, &s->dslPackFast};
      if (d->allocDs(d->dev, &daPf, &s->dsPackFastStream[i]) != VK_SUCCESS) return false;
      VkDescriptorImageInfo diClean{s->samp, s->streamCleanView[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo diDummy{VK_NULL_HANDLE, s->dummyLumaView, VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet wPf[3] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastStream[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diClean, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastStream[i], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diDummy, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastStream[i], 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
      };
      d->updateDs(d->dev, 3, wPf, 0, nullptr);
    }
    if (s->dslPack != VK_NULL_HANDLE && s->dsPackStream[i] == VK_NULL_HANDLE) {
      VkDescriptorSetAllocateInfo daPk{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->streamDpool, 1, &s->dslPack};
      if (d->allocDs(d->dev, &daPk, &s->dsPackStream[i]) != VK_SUCCESS) return false;
      VkDescriptorImageInfo diClean{s->samp, s->streamCleanView[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet wPk{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackStream[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diClean, nullptr, nullptr};
      d->updateDs(d->dev, 1, &wPk, 0, nullptr);
    }
    if (s->dslEnhance != VK_NULL_HANDLE && s->dsEnhanceStream[i] == VK_NULL_HANDLE) {
      VkDescriptorSetAllocateInfo daEn{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->streamDpool, 1, &s->dslEnhance};
      if (d->allocDs(d->dev, &daEn, &s->dsEnhanceStream[i]) != VK_SUCCESS) return false;
      VkDescriptorImageInfo diClean{s->samp, s->streamCleanView[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet wEn[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsEnhanceStream[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diClean, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsEnhanceStream[i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
      };
      d->updateDs(d->dev, 2, wEn, 0, nullptr);
    }
  }
  return true;
}

static bool initExtraWave3Resources(DevData* d, SwapState* s) {
  if (!d || !s) return false;
  VkPipelineCache pcache = ensureDevPipeCache(d);
  auto mkPipe = [&](const uint32_t* spv, size_t sz, VkPipelineLayout pl, VkPipeline* outP) -> bool {
    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sz, spv};
    if (d->createShaderModule(d->dev, &smci, nullptr, &sm) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                   {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr},
                                   pl, VK_NULL_HANDLE, -1};
    VkResult rc = d->createCompPipes(d->dev, pcache, 1, &cp, nullptr, outP);
    d->destroyShaderModule(d->dev, sm, nullptr);
    return rc == VK_SUCCESS;
  };

  VkDescriptorPoolSize dps[3] = {
    {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         8u},
    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 20u},
    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          16u},
  };
  VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 14u, 3, dps};
  if (d->createDescPool(d->dev, &dpci, nullptr, &s->extraDpool) != VK_SUCCESS) {
    destroyExtraWave3Resources(d, s);
    return false;
  }

  VkDescriptorSetLayoutBinding bCmp[2] = {
    {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
  };
  VkDescriptorSetLayoutCreateInfo dCmp{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, bCmp};
  d->createDsl(d->dev, &dCmp, nullptr, &s->dslCompare);
  VkPushConstantRange pcrCmp{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
  VkPipelineLayoutCreateInfo plCmpCI{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslCompare, 1, &pcrCmp};
  d->createPl(d->dev, &plCmpCI, nullptr, &s->plCompare);
  if (!mkPipe(kCompareWipeSpv, sizeof(kCompareWipeSpv), s->plCompare, &s->pCompare)) {
    destroyExtraWave3Resources(d, s);
    return false;
  }
  if (!mkPipe(kStreamDeblockSpv, sizeof(kStreamDeblockSpv), s->plCompare, &s->pStreamDeblock)) {
    destroyExtraWave3Resources(d, s);
    return false;
  }
  for (int p = 0; p < 2; p++) {
    VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->extraDpool, 1, &s->dslCompare};
    if (d->allocDs(d->dev, &da, &s->dsCompareWork[p]) != VK_SUCCESS) {
      destroyExtraWave3Resources(d, s);
      return false;
    }
  }

  if (s->isScRgb && s->hasNpuPipe) {
    for (int p = 0; p < 2; p++) {
      if (!createUbwcImg2D(d, s->netOutW, s->netOutH, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           &s->scRgbPerceptImg[p], &s->scRgbPerceptMem[p], &s->scRgbPerceptView[p])) {
        destroyExtraWave3Resources(d, s);
        return false;
      }
    }
    VkDescriptorSetLayoutBinding bSc[3] = {
      {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dSc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, bSc};
    d->createDsl(d->dev, &dSc, nullptr, &s->dslScRgb);
    VkPushConstantRange pcrSc{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo plScCI{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslScRgb, 1, &pcrSc};
    d->createPl(d->dev, &plScCI, nullptr, &s->plScRgb);
    if (!mkPipe(kScRgbReconstructSpv, sizeof(kScRgbReconstructSpv), s->plScRgb, &s->pScRgb)) {
      destroyExtraWave3Resources(d, s);
      return false;
    }
    VkDescriptorImageInfo diPqLut = makePqLutDescInfo(s);
    for (int p = 0; p < 2; p++) {
      VkDescriptorSetAllocateInfo daSc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->extraDpool, 1, &s->dslScRgb};
      if (d->allocDs(d->dev, &daSc, &s->dsScRgbWork[p]) != VK_SUCCESS) {
        destroyExtraWave3Resources(d, s);
        return false;
      }
    }
    for (int sl = 0; sl < 2; sl++) {
      VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
      for (int p = 0; p < 2; p++) {
        VkDescriptorSetAllocateInfo daU{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->extraDpool, 1, &s->dslUnpack};
        if (d->allocDs(d->dev, &daU, &s->dsUnpackScRgb[sl][p]) != VK_SUCCESS) {
          destroyExtraWave3Resources(d, s);
          return false;
        }
        VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->scRgbPerceptView[p], VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w[3] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackScRgb[sl][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackScRgb[sl][p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,   nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackScRgb[sl][p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
        };
        d->updateDs(d->dev, 3, w, 0, nullptr);
      }
    }
    LOGF("scRGB RGBA16F NPU SR pipeline active (%ux%u percept + FP16 reconstruct)", s->netOutW, s->netOutH);
  }
  return true;
}

static void teardownSwapState(DevData* d, SwapState* s) {
  if (!s) return;
  std::lock_guard<std::mutex> opLk(s->opMu);
  if (s->tornDown) return;
  s->tornDown = true;
  s->active = false;
  if (s->srWorker.joinable()) {
    {
      std::lock_guard<std::mutex> lk(s->srMu);
      s->srStop = true;
    }
    s->srCv.notify_all();
    s->srWorker.join();
  }
  if (d->devWaitIdle) d->devWaitIdle(d->dev);
  for (int i = 0; i < 2; i++) {
    advanceAtomicMax(s->packDoneGen[i], s->packSubmitGen[i].load(std::memory_order_acquire));
    advanceAtomicMax(s->unpackDoneGen[i], s->unpackSubmitGen[i].load(std::memory_order_acquire));
  }
  destroyExtraWave3Resources(d, s);
  destroyPostAaResources(d, s);
  destroyEnhanceResources(d, s);
  destroyTemporalResources(d, s);
  if (s->cw) {
    uint64_t expectedSc = (uint64_t)(uintptr_t)s->sc;
    uint64_t curSc = s->cw->srSwapchainHandle.load(std::memory_order_acquire);
    if (curSc == expectedSc) {
      s->cw->srActiveNow.store(0u, std::memory_order_release);
      s->cw->srUsingNpu.store(0u, std::memory_order_release);
      s->cw->srTemporalOn.store(0u, std::memory_order_release);
      s->cw->srPresent.store(0u, std::memory_order_release);
      s->cw->srSwapchainHandle.compare_exchange_strong(curSc, 0ULL, std::memory_order_acq_rel);
    }
    cwDetach(s->cw);
  }
  if (s->frames > 0) {
    LOGF("Swapchain closed after %llu NPU-upscaled frames (avg wait=%.2fms npu=%.2fms submit=%.2fms pp2=%d dir=%d)",
         (unsigned long long)s->frames, s->sumPack / s->frames, s->sumNpu / s->frames, s->sumUnpack / s->frames, (int)s->hasPp2, (int)s->canDirectUnpack);
  }
  for (auto sem : s->semDone) if (sem) d->destroySem(d->dev, sem, nullptr);
  s->semDone.clear();
  for (int i = 0; i < 2; i++) {
    if (s->semPackDone[i]) { d->destroySem(d->dev, s->semPackDone[i], nullptr); s->semPackDone[i] = VK_NULL_HANDLE; }
    if (s->fencePack[i]) { d->destroyFence(d->dev, s->fencePack[i], nullptr); s->fencePack[i] = VK_NULL_HANDLE; }
    if (s->fenceUnpack[i]) { d->destroyFence(d->dev, s->fenceUnpack[i], nullptr); s->fenceUnpack[i] = VK_NULL_HANDLE; }
    if (s->outTmpView[i]) { d->destroyImageView(d->dev, s->outTmpView[i], nullptr); s->outTmpView[i] = VK_NULL_HANDLE; }
    if (s->outTmpImg[i]) { d->destroyImage(d->dev, s->outTmpImg[i], nullptr); s->outTmpImg[i] = VK_NULL_HANDLE; }
    if (s->outTmpMem[i]) { d->freeMem(d->dev, s->outTmpMem[i], nullptr); s->outTmpMem[i] = VK_NULL_HANDLE; }
  }
  if (s->dummyLumaView) { d->destroyImageView(d->dev, s->dummyLumaView, nullptr); s->dummyLumaView = VK_NULL_HANDLE; }
  if (s->dummyLumaImg)  { d->destroyImage(d->dev, s->dummyLumaImg, nullptr); s->dummyLumaImg = VK_NULL_HANDLE; }
  if (s->dummyLumaMem)  { d->freeMem(d->dev, s->dummyLumaMem, nullptr); s->dummyLumaMem = VK_NULL_HANDLE; }
  if (s->pqLutStageBuf) { d->destroyBuffer(d->dev, s->pqLutStageBuf, nullptr); s->pqLutStageBuf = VK_NULL_HANDLE; }
  if (s->pqLutStageMem) { d->freeMem(d->dev, s->pqLutStageMem, nullptr); s->pqLutStageMem = VK_NULL_HANDLE; }
  if (s->pqLutView)     { d->destroyImageView(d->dev, s->pqLutView, nullptr); s->pqLutView = VK_NULL_HANDLE; }
  if (s->pqLutImg)      { d->destroyImage(d->dev, s->pqLutImg, nullptr); s->pqLutImg = VK_NULL_HANDLE; }
  if (s->pqLutMem)      { d->freeMem(d->dev, s->pqLutMem, nullptr); s->pqLutMem = VK_NULL_HANDLE; }
  for (auto v : s->realViews) if (v) d->destroyImageView(d->dev, v, nullptr);
  s->realViews.clear();
  if (s->cmdPool) { d->destroyCmdPool(d->dev, s->cmdPool, nullptr); s->cmdPool = VK_NULL_HANDLE; }
  if (s->pPack) { d->destroyPipe(d->dev, s->pPack, nullptr); s->pPack = VK_NULL_HANDLE; }
  for (int m = 0; m < 4; m++) {
    if (s->pPackFast[m]) { d->destroyPipe(d->dev, s->pPackFast[m], nullptr); s->pPackFast[m] = VK_NULL_HANDLE; }
  }
  for (int r = 0; r < 2; r++) {
    if (s->pUnpack[r]) { d->destroyPipe(d->dev, s->pUnpack[r], nullptr); s->pUnpack[r] = VK_NULL_HANDLE; }
  }
  if (s->plPack) { d->destroyPl(d->dev, s->plPack, nullptr); s->plPack = VK_NULL_HANDLE; }
  if (s->plPackFast) { d->destroyPl(d->dev, s->plPackFast, nullptr); s->plPackFast = VK_NULL_HANDLE; }
  if (s->plUnpack) { d->destroyPl(d->dev, s->plUnpack, nullptr); s->plUnpack = VK_NULL_HANDLE; }
  if (s->dslPack) { d->destroyDsl(d->dev, s->dslPack, nullptr); s->dslPack = VK_NULL_HANDLE; }
  if (s->dslPackFast) { d->destroyDsl(d->dev, s->dslPackFast, nullptr); s->dslPackFast = VK_NULL_HANDLE; }
  if (s->dslUnpack) { d->destroyDsl(d->dev, s->dslUnpack, nullptr); s->dslUnpack = VK_NULL_HANDLE; }
  if (s->dpool) { d->destroyDescPool(d->dev, s->dpool, nullptr); s->dpool = VK_NULL_HANDLE; }
  if (s->samp) { d->destroySampler(d->dev, s->samp, nullptr); s->samp = VK_NULL_HANDLE; }
  for (auto v : s->virtViews) if (v) d->destroyImageView(d->dev, v, nullptr);
  s->virtViews.clear();
  for (auto im : s->virtImgs) if (im) d->destroyImage(d->dev, im, nullptr);
  s->virtImgs.clear();
  for (auto m : s->virtMems) if (m) d->freeMem(d->dev, m, nullptr);
  s->virtMems.clear();
  if (s->npuBuf) { d->destroyBuffer(d->dev, s->npuBuf, nullptr); s->npuBuf = VK_NULL_HANDLE; }
  if (s->npuMem) { d->freeMem(d->dev, s->npuMem, nullptr); s->npuMem = VK_NULL_HANDLE; }
  if (s->npu) { fsr4npu_close(s->npu); s->npu = nullptr; }
  if (s->dmabufFd >= 0) { close(s->dmabufFd); s->dmabufFd = -1; }
}

static VkFormat toUnorm(VkFormat f) {
  if (f == VK_FORMAT_B8G8R8A8_SRGB) return VK_FORMAT_B8G8R8A8_UNORM;
  if (f == VK_FORMAT_R8G8B8A8_SRGB) return VK_FORMAT_R8G8B8A8_UNORM;
  if (f == VK_FORMAT_A8B8G8R8_SRGB_PACK32) return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
  return f;
}

static bool rebuildPackPipeline(DevData* d, SwapState* s) {
  if (s->pPack) {
    d->destroyPipe(d->dev, s->pPack, nullptr);
    s->pPack = VK_NULL_HANDLE;
  }
  for (int m = 0; m < 4; m++) {
    if (s->pPackFast[m]) {
      d->destroyPipe(d->dev, s->pPackFast[m], nullptr);
      s->pPackFast[m] = VK_NULL_HANDLE;
    }
  }
  VkPipelineCache pcache = ensureDevPipeCache(d);
  VkShaderModule sm1 = VK_NULL_HANDLE;
  VkShaderModuleCreateInfo smci1{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                 s->isS2d4 ? sizeof(kPackS2d4Spv) : sizeof(pack_rgb8_spv),
                                 s->isS2d4 ? kPackS2d4Spv : pack_rgb8_spv};
  if (d->createShaderModule(d->dev, &smci1, nullptr, &sm1) != VK_SUCCESS) return false;
  VkSpecializationMapEntry packMaps[2] = {
    {0, 0,           sizeof(int)},
    {1, sizeof(int), sizeof(int)},
  };
  int packVals[2] = {s->isHdr10Pq ? 1 : 0, 1};
  VkSpecializationInfo packSpec{2, packMaps, sizeof(packVals), packVals};
  VkComputePipelineCreateInfo cp1{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                  {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm1, "main", s->isS2d4 ? &packSpec : nullptr}, s->plPack, VK_NULL_HANDLE, -1};
  VkResult r = d->createCompPipes(d->dev, pcache, 1, &cp1, nullptr, &s->pPack);
  d->destroyShaderModule(d->dev, sm1, nullptr);
  if (r != VK_SUCCESS) return false;
  if (s->isS2d4 && s->plPackFast != VK_NULL_HANDLE) {
    VkShaderModule smFast = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smciF{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                   sizeof(kPackS2d4FastSpv), kPackS2d4FastSpv};
    if (d->createShaderModule(d->dev, &smciF, nullptr, &smFast) == VK_SUCCESS) {
      VkSpecializationMapEntry maps[2] = {
        {0, 0,           sizeof(int)},
        {1, sizeof(int), sizeof(int)},
      };
      int fastHdrMode = s->isScRgb ? 2 : (s->isHdr10Pq ? 1 : 0);
      for (int m = 0; m < 4; m++) {
        int vals[2] = {fastHdrMode, m};
        VkSpecializationInfo spec{2, maps, sizeof(vals), vals};
        VkComputePipelineCreateInfo cpF{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, smFast, "main", &spec}, s->plPackFast, VK_NULL_HANDLE, -1};
        if (d->createCompPipes(d->dev, pcache, 1, &cpF, nullptr, &s->pPackFast[m]) != VK_SUCCESS) {
          s->pPackFast[m] = VK_NULL_HANDLE;
        }
      }
      d->destroyShaderModule(d->dev, smFast, nullptr);
    }
  }
  return true;
}

static bool rebuildUnpackPipeline(DevData* d, SwapState* s) {
  for (int r = 0; r < 2; r++) {
    if (s->pUnpack[r]) {
      d->destroyPipe(d->dev, s->pUnpack[r], nullptr);
      s->pUnpack[r] = VK_NULL_HANDLE;
    }
  }
  VkPipelineCache pcache = ensureDevPipeCache(d);
  const uint32_t* spv = s->isD2s3 ? unpack_d2s3_spv : (s->isD2s2 ? unpack_d2s2_spv : (s->isRgba4 ? unpack_rgba8_spv : unpack_rgb8_spv));
  size_t spvSz = s->isD2s3 ? sizeof(unpack_d2s3_spv) : (s->isD2s2 ? sizeof(unpack_d2s2_spv) : (s->isRgba4 ? sizeof(unpack_rgba8_spv) : sizeof(unpack_rgb8_spv)));
  VkShaderModule sm2 = VK_NULL_HANDLE;
  VkShaderModuleCreateInfo smci2{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spvSz, spv};
  if (d->createShaderModule(d->dev, &smci2, nullptr, &sm2) != VK_SUCCESS) return false;
  VkResult r = VK_SUCCESS;
  if (s->isD2s2 || s->isD2s3) {
    VkSpecializationMapEntry maps[2] = {
      {0, 0,           sizeof(int)},
      {1, sizeof(int), sizeof(int)},
    };
    for (int rcasOn = 0; rcasOn < 2; rcasOn++) {
      int vals[2] = {s->isHdr10Pq ? 1 : 0, rcasOn};
      VkSpecializationInfo spec{2, maps, sizeof(vals), vals};
      VkComputePipelineCreateInfo cp2{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm2, "main", &spec}, s->plUnpack, VK_NULL_HANDLE, -1};
      r = d->createCompPipes(d->dev, pcache, 1, &cp2, nullptr, &s->pUnpack[rcasOn]);
      if (r != VK_SUCCESS) break;
    }
  } else {
    VkSpecializationMapEntry rgbMap{0, 0, sizeof(int)};
    int hdrVal = s->isHdr10Pq ? 1 : 0;
    VkSpecializationInfo rgbSpec{1, &rgbMap, sizeof(hdrVal), &hdrVal};
    const VkSpecializationInfo* specPtr = (!s->isRgba4) ? &rgbSpec : nullptr;
    VkComputePipelineCreateInfo cp2{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm2, "main", specPtr}, s->plUnpack, VK_NULL_HANDLE, -1};
    r = d->createCompPipes(d->dev, pcache, 1, &cp2, nullptr, &s->pUnpack[0]);
  }
  d->destroyShaderModule(d->dev, sm2, nullptr);
  return r == VK_SUCCESS;
}

struct SrGraphCand {
  std::string sock;
  uint32_t inW, inH, outW, outH;
};

static bool inferGraphDims(uint64_t b0, uint64_t b1, const std::string& sock,
                           uint32_t& inW, uint32_t& inH, uint32_t& outW, uint32_t& outH) {
  struct Known { uint32_t iw, ih, ow, oh; };
  static const Known kKnown[] = {
    {960,  540, 1920, 1080},
    {1280, 720, 1920, 1080},
    {960,  600, 1920, 1200},
    {1280, 800, 1920, 1200},
    {640,  360, 1280, 720},
    {1280, 720, 2560, 1440},
    {1280, 800, 2560, 1600},
    {1712, 960, 2560, 1440},
    {1708, 960, 2560, 1440},
    {1920, 1080, 2560, 1440},
    {1440, 900, 2880, 1800},
  };
  for (const auto& k : kKnown) {
    uint64_t inRgb  = (uint64_t)k.iw * k.ih * 3;
    uint64_t inS2d4 = (uint64_t)(k.iw / 4) * (k.ih / 4) * 64;
    bool inOk = (b0 == inRgb || b0 == inS2d4);
    if (!inOk) continue;
    uint64_t outRgb   = (uint64_t)k.ow * k.oh * 3;
    uint64_t outRgba4 = (uint64_t)k.ow * k.oh * 4;
    uint64_t outD2s2  = (uint64_t)(k.ow / 2) * (k.oh / 2) * 16;
    uint64_t outD2s3  = (uint64_t)(k.iw / 2) * (k.ih / 2) * 32;
    bool d2s3ShapeOk = ((k.iw == 1280 && k.ih == 720 && k.ow == 1920 && k.oh == 1080) ||
                        (k.iw == 1280 && k.ih == 800 && k.ow == 1920 && k.oh == 1200) ||
                        (k.iw == 1712 && k.ih == 960 && (k.ow == 2560 || k.ow == 2568) && k.oh == 1440) ||
                        (k.iw == 1708 && k.ih == 960 && k.ow == 2560 && k.oh == 1440));
    if (b1 == outRgb || b1 == outRgba4 ||
        (b1 == outD2s2 && (k.ow % 2 == 0) && (k.oh % 2 == 0) && sock.find("d2s2") != std::string::npos) ||
        (b1 == outD2s3 && d2s3ShapeOk)) {
      inW = k.iw; inH = k.ih; outW = k.ow; outH = k.oh;
      return true;
    }
  }
  return false;
}

static bool isNpuDaemonListening() {
  FILE* f = fopen("/proc/net/unix", "r");
  if (!f) return true;
  const char* sockEnv = getenv("VELA_NPUSR_SOCK");
  std::string customNeedle;
  if (sockEnv && sockEnv[0]) {
    customNeedle = (sockEnv[0] == '@') ? std::string(sockEnv) : (std::string("@") + sockEnv);
  }
  char line[512];
  bool found = false;
  while (fgets(line, sizeof(line), f)) {
    if (strstr(line, "@fsr4npud_") != nullptr ||
        (!customNeedle.empty() && strstr(line, customNeedle.c_str()) != nullptr)) {
      found = true;
      break;
    }
  }
  fclose(f);
  return found;
}

static void logNpuDaemonDown() {
  static std::mutex sDownMu;
  static double sLastDownLog = -1e9;
  double now = now_ms();
  bool doLog = false;
  {
    std::lock_guard<std::mutex> lk(sDownMu);
    if (now - sLastDownLog >= 10000.0) {
      sLastDownLog = now;
      doLog = true;
    }
  }
  if (doLog) {
    LOGF("vela-npu daemon not listening -> instant passthrough");
  }
}

static void logHdrFloatBypass(VkFormat fmt, VkColorSpaceKHR cs, uint32_t w, uint32_t h) {
  static std::mutex sHdrMu;
  static bool sLogged = false;
  bool doLog = false;
  {
    std::lock_guard<std::mutex> lk(sHdrMu);
    if (!sLogged) {
      sLogged = true;
      doLog = true;
    }
  }
  if (doLog) {
    LOGF("RGBA16F scRGB HDR swapchain -> lossless bypass (fmt=%d cs=%d %ux%u)", (int)fmt, (int)cs, w, h);
  }
}

static std::string stripAtPrefix(const std::string& s) {
  return (!s.empty() && s[0] == '@') ? s.substr(1) : s;
}

static void advanceRetryBackoff(SwapState* s, double now) {
  s->nextRetryMs = now + s->retryBackoffMs;
  if (s->retryBackoffMs < 4000.0) s->retryBackoffMs = 4000.0;
  else if (s->retryBackoffMs < 8000.0) s->retryBackoffMs = 8000.0;
  else s->retryBackoffMs = 15000.0;
}

static bool detectDisplayRes(uint32_t& outW, uint32_t& outH) {
  outW = 0; outH = 0;
  const char* gw = getenv("GAMESCOPE_OUTPUT_WIDTH");
  const char* gh = getenv("GAMESCOPE_OUTPUT_HEIGHT");
  if (gw && gh) {
    unsigned pw = 0, ph = 0;
    if (sscanf(gw, "%u", &pw) == 1 && sscanf(gh, "%u", &ph) == 1) {
      if (ph > pw) { unsigned t = pw; pw = ph; ph = t; }
      if (pw >= 640 && ph >= 360) {
        outW = pw; outH = ph;
        return true;
      }
    }
  }
  DIR* dir = opendir("/sys/class/drm");
  if (!dir) return false;
  uint32_t bestEnW = 0, bestEnH = 0;
  uint32_t bestConnW = 0, bestConnH = 0;
  struct dirent* ent = nullptr;
  while ((ent = readdir(dir)) != nullptr) {
    const char* name = ent->d_name;
    if (strncmp(name, "card", 4) != 0 || strchr(name, '-') == nullptr) continue;
    std::string base = std::string("/sys/class/drm/") + name;
    char buf[128];
    bool connected = false;
    if (FILE* f = fopen((base + "/status").c_str(), "r")) {
      if (fgets(buf, sizeof(buf), f) && strncmp(buf, "connected", 9) == 0) connected = true;
      fclose(f);
    }
    if (!connected) continue;
    bool enabled = false;
    if (FILE* f = fopen((base + "/enabled").c_str(), "r")) {
      if (fgets(buf, sizeof(buf), f) && strncmp(buf, "enabled", 7) == 0) enabled = true;
      fclose(f);
    }
    unsigned mw = 0, mh = 0;
    if (FILE* f = fopen((base + "/modes").c_str(), "r")) {
      if (fgets(buf, sizeof(buf), f) && sscanf(buf, "%ux%u", &mw, &mh) == 2) {
        if (mh > mw) { unsigned t = mw; mw = mh; mh = t; }
        if (mw < 640 || mh < 360) { mw = 0; mh = 0; }
      } else {
        mw = 0; mh = 0;
      }
      fclose(f);
    }
    if (mw == 0 || mh == 0) continue;
    if (enabled) {
      if ((uint64_t)mw * mh > (uint64_t)bestEnW * bestEnH) { bestEnW = mw; bestEnH = mh; }
    } else {
      if ((uint64_t)mw * mh > (uint64_t)bestConnW * bestConnH) { bestConnW = mw; bestConnH = mh; }
    }
  }
  closedir(dir);
  if (bestEnW > 0 && bestEnH > 0) {
    outW = bestEnW; outH = bestEnH;
    return true;
  }
  if (bestConnW > 0 && bestConnH > 0) {
    outW = bestConnW; outH = bestConnH;
    return true;
  }
  return false;
}

static std::vector<SrGraphCand> buildSrCandidates(const SwapState* s, const std::string& model) {
  bool wantCunnyHq = (model == "cunny_hq");
  bool wantCunny   = (model == "cunny" || wantCunnyHq);
  bool wantUltra   = (model == "sesr");
  const char* sockEnv = getenv("VELA_NPUSR_SOCK");
  std::vector<SrGraphCand> candidates;
  auto add540 = [&]() {
    if (wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny_8x32_540_d2s2",   960, 540, 1920, 1080});
      candidates.push_back({"fsr4npud_cunny_4x32_540_d2s2",   960, 540, 1920, 1080});
      candidates.push_back({"fsr4npud_cunny_m2x_540_d2s2",    960, 540, 1920, 1080});
    } else if (wantCunny) {
      candidates.push_back({"fsr4npud_cunny_4x32_540_d2s2",   960, 540, 1920, 1080});
      candidates.push_back({"fsr4npud_cunny_m2x_540_d2s2",    960, 540, 1920, 1080});
    } else if (wantUltra) {
      candidates.push_back({"fsr4npud_sesr_m11_540_d2s2_fast", 960, 540, 1920, 1080});
      candidates.push_back({"fsr4npud_sesr_xl_540_aimet_c64",  960, 540, 1920, 1080});
      candidates.push_back({"fsr4npud_sesr_xl_540",            960, 540, 1920, 1080});
    }
    candidates.push_back({"fsr4npud_qsr_m2x_540_d2s2",      960, 540, 1920, 1080});
    candidates.push_back({"fsr4npud_qsr_m2x_540_aimet_c64", 960, 540, 1920, 1080});
    candidates.push_back({"fsr4npud_qsr_m2x_540_c64",       960, 540, 1920, 1080});
    candidates.push_back({"fsr4npud_qsr_m2x_540_qat",       960, 540, 1920, 1080});
  };
  auto add720 = [&]() {
    if (wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny8x32_m15x_720_d2s3", 1280, 720, 1920, 1080});
      candidates.push_back({"fsr4npud_cunny4x32_m15x_720_d2s3", 1280, 720, 1920, 1080});
      candidates.push_back({"fsr4npud_cunny_m15x_720_d2s3",     1280, 720, 1920, 1080});
    } else if (wantCunny) {
      candidates.push_back({"fsr4npud_cunny4x32_m15x_720_d2s3", 1280, 720, 1920, 1080});
      candidates.push_back({"fsr4npud_cunny_m15x_720_d2s3",     1280, 720, 1920, 1080});
    } else if (wantUltra) {
      candidates.push_back({"fsr4npud_sesr_m11_720_d2s3", 1280, 720, 1920, 1080});
    }
    candidates.push_back({"fsr4npud_qsr_l15x_720_v2",     1280, 720, 1920, 1080});
    candidates.push_back({"fsr4npud_qsr_m15x_720_f32_v2", 1280, 720, 1920, 1080});
    candidates.push_back({"fsr4npud_qsr_m15x_720_v2",     1280, 720, 1920, 1080});
    candidates.push_back({"fsr4npud_qsr_m15x_720",        1280, 720, 1920, 1080});
  };
  auto add600_1200 = [&]() {
    if (wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny8x32_m2x_600_d2s2", 960, 600, 1920, 1200});
      candidates.push_back({"fsr4npud_cunny4x32_m2x_600_d2s2", 960, 600, 1920, 1200});
    } else if (wantCunny) {
      candidates.push_back({"fsr4npud_cunny4x32_m2x_600_d2s2", 960, 600, 1920, 1200});
    }
  };
  auto add800_1200 = [&]() {
    if (wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny8x32_m15x_800_d2s3", 1280, 800, 1920, 1200});
      candidates.push_back({"fsr4npud_cunny4x32_m15x_800_d2s3", 1280, 800, 1920, 1200});
    } else if (wantCunny) {
      candidates.push_back({"fsr4npud_cunny4x32_m15x_800_d2s3", 1280, 800, 1920, 1200});
    }
  };
  auto add360 = [&]() {
    if (wantCunny) {
      candidates.push_back({"fsr4npud_cunny_m2x_360_d2s2",    640, 360, 1280, 720});
    } else if (wantUltra) {
      candidates.push_back({"fsr4npud_qsr_l2x_360_qat", 640, 360, 1280, 720});
    }
    candidates.push_back({"fsr4npud_qsr_m2x_360_d2s2",      640, 360, 1280, 720});
    candidates.push_back({"fsr4npud_qsr_m2x_360_aimet_c64", 640, 360, 1280, 720});
    candidates.push_back({"fsr4npud_qsr_m2x_360_c64",       640, 360, 1280, 720});
    candidates.push_back({"fsr4npud_qsr_m2x_360_qat",       640, 360, 1280, 720});
  };
  auto add1080_1440 = [&]() {
    if (wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny8x32_m133x_1080_d2s2", 1920, 1080, 2560, 1440});
    }
    if (wantCunny || wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny_m133x_1080_d2s2", 1920, 1080, 2560, 1440});
    }
  };
  auto add900_1800 = [&]() {
    if (wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny8x32_m2x_900_d2s2", 1440, 900, 2880, 1800});
    }
    if (wantCunny || wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny_m2x_900_d2s2", 1440, 900, 2880, 1800});
    }
  };
  auto add720_1440 = [&]() {
    if (wantCunnyHq) {
      candidates.push_back({"fsr4npud_cunny8x32_m2x_720_d2s2", 1280, 720, 2560, 1440});
      candidates.push_back({"fsr4npud_cunny4x32_m2x_720_d2s2", 1280, 720, 2560, 1440});
      candidates.push_back({"fsr4npud_cunny_m2x_720_d2s2",     1280, 720, 2560, 1440});
    } else if (wantCunny) {
      candidates.push_back({"fsr4npud_cunny4x32_m2x_720_d2s2", 1280, 720, 2560, 1440});
      candidates.push_back({"fsr4npud_cunny_m2x_720_d2s2",     1280, 720, 2560, 1440});
    }
  };
  auto add800_1600 = [&]() {
    if (wantCunny) {
      candidates.push_back({"fsr4npud_cunny_m2x_800_d2s2", 1280, 800, 2560, 1600});
    }
  };
  auto add960_1440 = [&]() {
    if (wantCunnyHq) {
      /* v79/v81 only: Pkg 37 stages cunny8x32_m15x_960_1712_d2s3 only on v79/v81; v73 falls back automatically to 4x24! */
      candidates.push_back({"fsr4npud_cunny8x32_m15x_960_1712_d2s3", 1712, 960, 2560, 1440});
      candidates.push_back({"fsr4npud_cunny_m15x_960_1712_d2s3",     1712, 960, 2560, 1440});
      candidates.push_back({"fsr4npud_cunny_m15x_960_d2s3_area",     1708, 960, 2560, 1440});
    } else if (wantCunny) {
      /* Wave 2 Crouton-8 width-aligned 1712x960 -> 2568x1440 (cropped cleanly to 2560x1440 in unpack_d2s3, 0 pending_dummy_ops, 25/25 bit-exact) */
      candidates.push_back({"fsr4npud_cunny_m15x_960_1712_d2s3", 1712, 960, 2560, 1440});
      candidates.push_back({"fsr4npud_cunny_m15x_960_d2s3_area", 1708, 960, 2560, 1440});
    }
  };

  double inAR = (s->inH > 0) ? ((double)s->inW / (double)s->inH) : 1.7778;
  bool is16x9In = (inAR >= 1.70);
  bool is4x3OrSquareIn = (inAR > 0.0 && inAR < 1.45);
  uint32_t effInW = s->inW;
  uint32_t effInH = s->inH;
  if (s->overrideInH > 0 && s->overrideInH < s->inH) {
    effInH = s->overrideInH;
    effInW = (uint32_t)lround((double)effInH * inAR);
  }

  if (sockEnv && sockEnv[0]) {
    candidates.push_back({sockEnv, 0, 0, 0, 0});
  } else if (is900To1080Dims(s->inW, s->inH, s->outW, s->outH, s->overrideInH)) {
    /* Solo 900p->1080p NPU SSAA: use 960p->1440p (1712x960->2560x1440 d2s3) + 5:4 EWA-Lanczos2 resolve; never downscale to 720p! */
    add960_1440();
  } else if (effInW == 640 && effInH == 360) {
    /* Exact 640x360: route through shipped 360p->720p 2x CuNNy + swapchain blit (+1.62/+1.66 dB vs GPU 3x!) */
    add360();
    add540();
  } else if (s->outW <= 1366 && s->outH <= 800) {
    add360();
    add540();
  } else if (s->outW >= 2400 && s->outH >= 1520) {
    /* 1600p / 1800p (2560x1600, 2880x1800): prefer native >=input graphs first; never crush 1080p/900p inputs down to 960p/800p. */
    if (effInW >= 1800 && effInH >= 1000) add1080_1440();
    if (!is16x9In && effInW >= 1360 && effInH >= 850 && s->outW >= 2800 && s->outH >= 1750) add900_1800();
    if (is16x9In) {
      bool prefer960 = (effInW >= 1500 && effInH >= 840);
      if (prefer960) { add960_1440(); add720_1440(); }
      else           { add720_1440(); add960_1440(); }
      add800_1600();
      add720();
      add540();
    } else {
      add800_1600();
      add720_1440();
      add720();
      add540();
    }
  } else if (s->outW >= 2400 && s->outH >= 1350) {
    /* 1440p (2560x1440 monitors/tablets): prefer native 1080p->1440p when input >=1000p, else 960p->1440p 1.5x or 720p->1440p 2x */
    if (effInW >= 1800 && effInH >= 1000) add1080_1440();
    bool prefer960 = (effInW >= 1500 && effInH >= 840);
    if (prefer960) {
      add960_1440();
      add720_1440();
    } else {
      add720_1440();
      add960_1440();
    }
    add720();
    add540();
  } else if (s->outW >= 1800 && s->outH >= 1150) {
    /* 16:10 1200p (1920x1200): if input is 16:9, prefer 16:9 graphs (+ clean letterbox); else native 16:10 600p/800p->1200p */
    bool prefer15x1200 = (effInW > 968 && effInH > 604);
    bool prefer15x1080 = (effInW > 968 && effInH > 544);
    if (is16x9In) {
      if (prefer15x1080) { add720(); add540(); }
      else               { add540(); add720(); }
      add600_1200();
      add800_1200();
    } else if (prefer15x1200) {
      add800_1200();
      add600_1200();
      add720();
      add540();
    } else {
      add600_1200();
      add800_1200();
      add540();
      add720();
    }
  } else {
    /* 1080p / ultrawide display: pick 1.5x (1280x720 -> 1920x1080) whenever input > 540p (e.g. 576p/648p/720p) to avoid Moire beat downscale! */
    bool prefer15x = (effInW > 968 && effInH > 544);
    if (prefer15x) {
      add720();
      add540();
    } else {
      add540();
      add720();
    }
  }
  if (!(sockEnv && sockEnv[0]) && !candidates.empty()) {
    std::vector<SrGraphCand> filtered;
    filtered.reserve(candidates.size());
    for (const auto& c : candidates) {
      if (is4x3OrSquareIn && c.inW > 0 && c.inH > 0) {
        double candAR = (double)c.inW / (double)c.inH;
        if (candAR >= 1.50) continue;
      }
      if (s->overrideInH == 0 && c.inW > 0 && c.inH > 0 && (c.inW < effInW || c.inH < effInH)) {
        continue;
      }
      filtered.push_back(c);
    }
    candidates.swap(filtered);
  }
  return candidates;
}

enum class LiveProbeResult {
  Ready,
  SameActive,
  NoCompatibleGraph,
  DaemonDown,
  Unknown
};

static LiveProbeResult probeLiveSrCandidate(const SwapState* s, const std::string& model, std::string& outSock) {
  outSock.clear();
  std::vector<SrGraphCand> all = buildSrCandidates(s, model);
  std::vector<SrGraphCand> compat;
  compat.reserve(all.size());
  for (const auto& c : all) {
    if (c.outW == 0 || (c.outW == s->netOutW && c.outH == s->netOutH)) {
      compat.push_back(c);
    }
  }
  if (compat.empty()) return LiveProbeResult::NoCompatibleGraph;

  FILE* f = fopen("/proc/net/unix", "r");
  if (!f) return LiveProbeResult::Unknown;

  const char* sockEnv = getenv("VELA_NPUSR_SOCK");
  std::string customBare = (sockEnv && sockEnv[0]) ? stripAtPrefix(sockEnv) : "";
  std::unordered_set<std::string> listening;
  bool daemonUp = false;
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    unsigned long flags = 0;
    char path[256] = {};
    if (sscanf(line, "%*x: %*x %*x %lx %*x %*x %*u %255s", &flags, path) == 2 && path[0] == '@') {
      if ((flags & 0x10000ul) != 0) {
        std::string bare(path + 1);
        listening.insert(bare);
        if (bare.rfind("fsr4npud_", 0) == 0 || (!customBare.empty() && bare == customBare)) {
          daemonUp = true;
        }
      }
    }
  }
  fclose(f);

  if (!daemonUp) return LiveProbeResult::DaemonDown;

  std::string curSock = stripAtPrefix(s->activeSock);
  for (const auto& c : compat) {
    std::string bare = stripAtPrefix(c.sock);
    if (listening.find(bare) != listening.end()) {
      outSock = bare;
      if (bare == curSock) return LiveProbeResult::SameActive;
      return LiveProbeResult::Ready;
    }
  }
  return LiveProbeResult::NoCompatibleGraph;
}

static bool connectSrNpuBuf(DevData* d, SwapState* s, const std::string& model, std::string& outSock, bool isLive = false) {
  if (!isNpuDaemonListening()) {
    logNpuDaemonDown();
    return false;
  }
  bool wantUltra = (model == "sesr");
  std::vector<SrGraphCand> candidates = buildSrCandidates(s, model);
  if (isLive && s->active) {
    std::vector<SrGraphCand> filtered;
    filtered.reserve(candidates.size());
    for (const auto& c : candidates) {
      if (c.outW == 0 || (c.outW == s->netOutW && c.outH == s->netOutH)) {
        filtered.push_back(c);
      }
    }
    candidates.swap(filtered);
  }
  if (candidates.empty()) return false;

  fsr4npu* newNpu = nullptr;
  fsr4npu_info info{};
  SrGraphCand chosen{};
  /* Non-blocking single pass on live reconnect (zero 300 ms Present-thread usleep freeze!) */
  double deadline = isLive ? 0.0 : (now_ms() + 800.0);
  for (;;) {
    for (size_t ci = 0; ci < candidates.size(); ci++) {
      if (fsr4npu_connect(candidates[ci].sock.c_str(), 0, &newNpu, &info) == 0) {
        chosen = candidates[ci];
        if (ci > 0) {
          LOGF("Graph @%s unavailable -> fell back to @%s", candidates[0].sock.c_str(), chosen.sock.c_str());
        }
        break;
      }
    }
    if (newNpu) break;
    if (isLive) {
      LOGF("Live connect to @%s unavailable -> will retry on backoff", candidates[0].sock.c_str());
      return false;
    }
    double remMs = deadline - now_ms();
    if (remMs <= 0.0) {
      LOGF("Could not connect to @%s -> passthrough", candidates[0].sock.c_str());
      return false;
    }
    usleep(remMs < 50.0 ? (useconds_t)(remMs * 1000.0) : 50000u);
  }
  std::string sockName = chosen.sock;
  uint32_t netInW = chosen.inW, netInH = chosen.inH, netOutW = chosen.outW, netOutH = chosen.outH;
  if (netInW == 0 && !inferGraphDims(info.bytes[0], info.bytes[1], sockName, netInW, netInH, netOutW, netOutH)) {
    LOGF("Graph @%s unknown tensor sizes (%llu / %llu)", sockName.c_str(),
         (unsigned long long)info.bytes[0], (unsigned long long)info.bytes[1]);
    fsr4npu_close(newNpu);
    return false;
  }
  if (s->active && (netOutW != s->netOutW || netOutH != s->netOutH)) {
    LOGF("Live switch @%s output %ux%u != active %ux%u -> keeping current graph",
         sockName.c_str(), netOutW, netOutH, s->netOutW, s->netOutH);
    fsr4npu_close(newNpu);
    return false;
  }
  int newFd = -1;
  uint64_t newTot = 0, newOff[FSR4NPU_MAXT] = {}, newIn1 = 0, newOut1 = 0;
  bool wantPp2 = !(getenv("VELA_NPUSR_NO_PP2") && atoi(getenv("VELA_NPUSR_NO_PP2")) != 0);
  bool hasPp2 = false;
  if (wantPp2 && fsr4npu_alloc_pp2(newNpu, 1, &newFd, &newTot, newOff, &newIn1, &newOut1) == 0) {
    hasPp2 = (newIn1 != 0 && newOut1 != 0);
  } else if (fsr4npu_alloc(newNpu, 1, &newFd, &newTot, newOff) != 0) {
    LOGF("fsr4npu_alloc failed -> passthrough");
    fsr4npu_close(newNpu);
    return false;
  }
  uint64_t wantInRgb = (uint64_t)netInW * netInH * 3;
  uint64_t wantInS2d4 = (uint64_t)(netInW / 4) * (netInH / 4) * 64;
  uint64_t wantOutRgb = (uint64_t)netOutW * netOutH * 3;
  uint64_t wantOutRgba4 = (uint64_t)netOutW * netOutH * 4;
  uint64_t wantOutD2s2 = (uint64_t)(netOutW / 2) * (netOutH / 2) * 16;
  uint64_t wantOutD2s3 = (uint64_t)(netInW / 2) * (netInH / 2) * 32;
  bool isS2d4 = false, isD2s2 = false, isD2s3 = false, isRgba4 = false, inOk = false;
  if (info.bytes[0] == wantInS2d4 && (netInW % 4 == 0) && (netInH % 4 == 0)) {
    isS2d4 = true; inOk = true;
  } else if (info.bytes[0] == wantInRgb) {
    isS2d4 = false; inOk = true;
  }
  bool d2s3ShapeOk = ((netInW == 1280 && netInH == 720 && netOutW == 1920 && netOutH == 1080) ||
                      (netInW == 1280 && netInH == 800 && netOutW == 1920 && netOutH == 1200) ||
                      (netInW == 1712 && netInH == 960 && (netOutW == 2560 || netOutW == 2568) && netOutH == 1440) ||
                      (netInW == 1708 && netInH == 960 && netOutW == 2560 && netOutH == 1440));
  if (inOk && info.bytes[1] == wantOutD2s3 && d2s3ShapeOk) {
    isD2s3 = true;
  } else if (inOk && info.bytes[1] == wantOutD2s2 && (netOutW % 2 == 0) && (netOutH % 2 == 0) && sockName.find("d2s2") != std::string::npos) {
    isD2s2 = true;
  } else if (inOk && info.bytes[1] == wantOutRgba4) {
    isRgba4 = true;
  } else if (inOk && info.bytes[1] == wantOutRgb) {
    isD2s2 = false; isD2s3 = false; isRgba4 = false;
  } else {
    LOGF("Graph @%s tensor size mismatch (%llu/%llu vs %llu/%llu)", sockName.c_str(),
         (unsigned long long)info.bytes[0], (unsigned long long)info.bytes[1],
         (unsigned long long)wantInRgb, (unsigned long long)wantOutRgb);
    fsr4npu_close(newNpu); close(newFd);
    return false;
  }

  VkExternalMemoryBufferCreateInfo emb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
  VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, newTot, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
  VkBuffer newBuf = VK_NULL_HANDLE;
  VkDeviceMemory newMem = VK_NULL_HANDLE;
  if (d->createBuffer(d->dev, &bci, nullptr, &newBuf) != VK_SUCCESS) { fsr4npu_close(newNpu); close(newFd); return false; }
  VkMemoryRequirements mr{}; d->getBufMemReq(d->dev, newBuf, &mr);
  uint32_t bits = mr.memoryTypeBits;
  if (d->getMemFdProps) {
    VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
    if (d->getMemFdProps(d->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, newFd, &fp) == VK_SUCCESS && fp.memoryTypeBits)
      bits &= fp.memoryTypeBits;
  }
  int dupfd = fcntl(newFd, F_DUPFD_CLOEXEC, 3);
  if (dupfd < 0) {
    d->destroyBuffer(d->dev, newBuf, nullptr);
    fsr4npu_close(newNpu);
    close(newFd);
    return false;
  }
  VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, VK_NULL_HANDLE, newBuf};
  VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &dai, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dupfd};
  VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, mr.size > newTot ? mr.size : newTot, findMem(d->mp, bits, 0)};
  if (d->allocMem(d->dev, &mai, nullptr, &newMem) != VK_SUCCESS) {
    close(dupfd);
    d->destroyBuffer(d->dev, newBuf, nullptr);
    fsr4npu_close(newNpu);
    close(newFd);
    return false;
  }
  if (d->bindBufMem(d->dev, newBuf, newMem, 0) != VK_SUCCESS) {
    d->freeMem(d->dev, newMem, nullptr);
    d->destroyBuffer(d->dev, newBuf, nullptr);
    fsr4npu_close(newNpu);
    close(newFd);
    return false;
  }

  if (s->npuBuf) d->destroyBuffer(d->dev, s->npuBuf, nullptr);
  if (s->npuMem) d->freeMem(d->dev, s->npuMem, nullptr);
  if (s->npu) fsr4npu_close(s->npu);
  if (s->dmabufFd >= 0) close(s->dmabufFd);

  bool oldS2d4 = s->isS2d4;
  bool oldD2s2 = s->isD2s2;
  bool oldD2s3 = s->isD2s3;
  bool oldRgba4 = s->isRgba4;
  s->npu = newNpu; s->firstNpuDone = false; s->dmabufFd = newFd; s->npuTot = newTot;
  for (int k = 0; k < FSR4NPU_MAXT; k++) s->npuOff[k] = newOff[k];
  s->hasPp2 = hasPp2;
  s->inOff[0] = newOff[0]; s->inOff[1] = hasPp2 ? newIn1 : newOff[0];
  s->outOff[0] = newOff[1]; s->outOff[1] = hasPp2 ? newOut1 : newOff[1];
  s->npuBytes[0] = info.bytes[0]; s->npuBytes[1] = info.bytes[1];
  s->netInW = netInW; s->netInH = netInH; s->netOutW = netOutW; s->netOutH = netOutH;
  s->isS2d4 = isS2d4; s->isD2s2 = isD2s2; s->isD2s3 = isD2s3; s->isRgba4 = isRgba4;
  s->npuBuf = newBuf; s->npuMem = newMem;
  s->srModel = model;
  s->wantUltra = wantUltra;
  s->activeSock = sockName;
  if (s->active && (isS2d4 != oldS2d4)) {
    rebuildPackPipeline(d, s);
  }
  if (s->active && (isRgba4 != oldRgba4 || isD2s2 != oldD2s2 || isD2s3 != oldD2s3)) {
    rebuildUnpackPipeline(d, s);
  }
  outSock = sockName;
  return true;
}

static void rebindSrDescriptors(DevData* d, SwapState* s) {
  for (int sl = 0; sl < 2; sl++) {
    VkDescriptorBufferInfo dbIn{s->npuBuf, s->inOff[sl], s->npuBytes[0]};
    for (size_t i = 0; i < s->dsPack[sl].size(); i++) {
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPack[sl][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr};
      d->updateDs(d->dev, 1, &w, 0, nullptr);
    }
    for (size_t i = 0; i < s->dsPackFast[sl].size(); i++) {
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFast[sl][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr};
      d->updateDs(d->dev, 1, &w, 0, nullptr);
    }
    for (int sp = 0; sp < 2; sp++) {
      for (size_t i = 0; i < s->dsPackFastLuma[sl][sp].size(); i++) {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastLuma[sl][sp][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr};
        d->updateDs(d->dev, 1, &w, 0, nullptr);
      }
    }
    VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
    for (int p = 0; p < 2; p++) {
      if (s->dsUnpack[sl][p] != VK_NULL_HANDLE) {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpack[sl][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
        d->updateDs(d->dev, 1, &w, 0, nullptr);
      }
    }
    for (size_t i = 0; i < s->dsUnpackDir[sl].size(); i++) {
      VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackDir[sl][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
      d->updateDs(d->dev, 1, &w, 0, nullptr);
    }
    if (s->postAaInited) {
      for (int p = 0; p < 2; p++) {
        if (s->dsUnpackPostAa[sl][p] != VK_NULL_HANDLE) {
          VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackPostAa[sl][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
          d->updateDs(d->dev, 1, &w, 0, nullptr);
        }
      }
    }
    if (s->enhanceResInited) {
      for (int p = 0; p < 2; p++) {
        if (s->dsUnpackSsaa[sl][p] != VK_NULL_HANDLE) {
          VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackSsaa[sl][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
          d->updateDs(d->dev, 1, &w, 0, nullptr);
        }
      }
    }
    if (s->temporalInited) {
      for (int tier = 0; tier < 2; tier++) {
        for (int f = 0; f < 2; f++) {
          for (int h = 0; h < 2; h++) {
            for (int p = 0; p < 2; p++) {
              if (s->dsUnpackTempTmp[sl][tier][f][h][p] != VK_NULL_HANDLE) {
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempTmp[sl][tier][f][h][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
                d->updateDs(d->dev, 1, &w, 0, nullptr);
              }
              if (s->dsUnpackTempSsaa[sl][tier][f][h][p] != VK_NULL_HANDLE) {
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempSsaa[sl][tier][f][h][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
                d->updateDs(d->dev, 1, &w, 0, nullptr);
              }
            }
            for (size_t i = 0; i < s->dsUnpackTempDir[sl][tier][f][h].size(); i++) {
              VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackTempDir[sl][tier][f][h][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
              d->updateDs(d->dev, 1, &w, 0, nullptr);
            }
          }
        }
      }
      if (s->hasLegacySrCur && s->dsUnpackLegacy[sl] != VK_NULL_HANDLE) {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackLegacy[sl], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
        d->updateDs(d->dev, 1, &w, 0, nullptr);
      }
    }
  }
}

static bool initSwapNpu(DevData* d, SwapState* s, const VkSwapchainCreateInfoKHR* origCI) {
  s->cw = cwAttachOrCreate();
  std::string wantModel = "cunny";
  if (const char* me = getenv("VELA_NPUSR_MODEL"); me && me[0]) {
    std::string nm = normalizeSrModel(me);
    if (!nm.empty() && nm != "off") wantModel = nm;
  } else if (getenv("VELA_NPUSR_ULTRA") && atoi(getenv("VELA_NPUSR_ULTRA")) != 0) {
    wantModel = "sesr";
  }

  const char* fgEnv = getenv("VELA_NPUFG");
  const char* fgDis = getenv("DISABLE_VELA_NPUFG");
  s->fgEnvPresent = (fgEnv && atoi(fgEnv) != 0) && !(fgDis && atoi(fgDis) != 0);
  if (const char* flp = getenv("VELA_NPUFG_LIVE_FILE"); flp && flp[0]) {
    s->fgLivePath = flp;
    s->fgActive = isFgLiveActive(s);
  } else {
    s->fgActive = s->fgEnvPresent;
  }
  s->fgActive = isFgLiveActive(s);

  std::string livePathStr;
  bool implicitStandby = false;
  resolveSrLiveContext(livePathStr, implicitStandby);
  int livePreAA = -1;
  int liveEdgeAA = -1;
  int liveTemporal = -1;
  float liveTemporalAlpha = -1.0f;
  int liveFlowMode = -1;
  int liveSharp = -1;
  int liveCompare = -1;
  int liveDeblock = -1;
  if (!livePathStr.empty()) {
    s->liveMode = true;
    s->livePath = livePathStr;
    s->statusPath = statusPathFromLive(s->livePath);
    struct stat st{};
    if (stat(s->livePath.c_str(), &st) == 0) {
      s->liveStamp = ((uint64_t)st.st_mtim.tv_sec * 1000000000ULL + (uint64_t)st.st_mtim.tv_nsec) ^ ((uint64_t)st.st_size << 1);
      LiveCfg lc = readLiveCfg(s->livePath);
      std::string nm = normalizeSrModel(lc.sr);
      if (nm == "off") s->srEnabled = false;
      else if (!nm.empty()) { s->srEnabled = true; wantModel = nm; }
      livePreAA = lc.preAA;
      liveEdgeAA = lc.edgeAA;
      liveTemporal = lc.temporal;
      liveTemporalAlpha = lc.temporalAlpha;
      liveFlowMode = lc.flowMode;
      liveSharp = lc.sharp;
      liveCompare = lc.compare;
      liveDeblock = lc.deblock;
    }
  }
  if (!s->srEnabled) {
    LOGF("initSwapNpu: live file sr=off before NPU connect -> standby passthrough");
    return false;
  }
  if (liveCompare >= 0) {
    s->compareSplit = liveCompare;
  } else if (const char* ce = getenv("VELA_NPUSR_COMPARE"); ce && ce[0]) {
    s->compareSplit = std::clamp(atoi(ce), 0, 100);
  } else {
    s->compareSplit = 0;
  }
  if (liveDeblock >= 0) {
    s->streamDeblock = liveDeblock;
  } else if (const char* de = getenv("VELA_NPUSR_DEBLOCK"); de && de[0]) {
    s->streamDeblock = std::clamp(atoi(de), 0, 4);
  } else {
    s->streamDeblock = 0;
  }
  bool is900Pair = is900To1080Dims(s->inW, s->inH, s->outW, s->outH, s->overrideInH);
  std::string sockName;
  if (wantModel == "enhance") {
    s->srModel = "enhance";
    s->wantUltra = false;
    s->hasNpuPipe = false;
    s->is900SsaaCapable = false;
    s->netInW = s->inW; s->netInH = s->inH;
    s->netOutW = s->outW; s->netOutH = s->outH;
    sockName = (s->inW == s->outW && s->inH == s->outH) ? "enhance_0ms" : "ewa_jinc2_0ms";
    s->activeSock = sockName;
  } else if (is900Pair && s->fgActive) {
    /* 900p->1080p + FG active at startup: start directly on 0.00ms NPU GPU EWA-Jinc2 so FG owns 100% of NPU */
    s->srModel = wantModel;
    s->hasNpuPipe = false;
    s->is900SsaaCapable = false;
    s->netInW = s->inW; s->netInH = s->inH;
    s->netOutW = s->outW; s->netOutH = s->outH;
    sockName = "ewa_jinc2_0ms";
    s->activeSock = sockName;
  } else if (!connectSrNpuBuf(d, s, wantModel, sockName)) {
    bool gpuEwaFallback = is900Pair || (s->inW < s->outW && s->inH < s->outH && isNpuDaemonListening());
    if (gpuEwaFallback) {
      /* No non-downscaling / aspect-compatible NPU graph (e.g. 1080p->1440p, 900p->1080p, 4:3) -> crisp 0ms GPU EWA-Jinc2 */
      LOGF("No non-downscaling NPU graph for %ux%u->%ux%u (model=%s) -> using 0ms GPU ewa_jinc2_0ms",
           s->inW, s->inH, s->outW, s->outH, wantModel.c_str());
      s->srModel = wantModel;
      s->hasNpuPipe = false;
      s->is900SsaaCapable = false;
      s->netInW = s->inW; s->netInH = s->inH;
      s->netOutW = s->outW; s->netOutH = s->outH;
      sockName = "ewa_jinc2_0ms";
      s->activeSock = sockName;
    } else {
      return false;
    }
  } else {
    s->hasNpuPipe = true;
    s->is900SsaaCapable = is900Pair && !s->isScRgb;
  }

  /* Opt-in T-NPUSR v2: default OFF (0 overhead, 0 allocations when off; lazy init on live temporal=1) */
  s->temporalEnabled = false;
  if (const char* te = getenv("VELA_NPUSR_TEMPORAL"); te && te[0]) {
    s->temporalEnabled = (atoi(te) != 0);
  }
  if (liveTemporal >= 0) s->temporalEnabled = (liveTemporal != 0);
  if (const char* tae = getenv("VELA_NPUSR_TEMPORAL_ALPHA"); tae && tae[0]) {
    float a = strtof(tae, nullptr);
    if (a >= 0.05f && a <= 1.0f) s->temporalAlpha = a;
  }
  if (liveTemporalAlpha >= 0.05f) s->temporalAlpha = liveTemporalAlpha;
  s->flowMode = 0; // auto (480x270 solo / 240x135 when FG is live)
  if (getenv("VELA_NPUSR_NO_FLOW") && atoi(getenv("VELA_NPUSR_NO_FLOW")) != 0) s->flowMode = 3;
  if (const char* fme = getenv("VELA_NPUSR_FLOW_MODE"); fme && fme[0]) {
    int fm = parseFlowMode(fme);
    if (fm >= 0) s->flowMode = fm;
  }
  if (liveFlowMode >= 0) s->flowMode = liveFlowMode;

  /* Default Edge Smoothing = Off (0: sharp + fast pack_s2d4_fast path, skips enhance_resolve/postAaImg, -43% GPU insns).
   * Overridable live via VELA_NPUSR_EDGEAA or live edgeaa= (1 = Pre-AA, 2 = Pre+Post AA). */
  s->edgeAA = 0;
  s->edgeAAExplicit = false;
  s->preAAExplicit = false;
  if (const char* eaEnv = getenv("VELA_NPUSR_EDGEAA"); eaEnv && eaEnv[0]) {
    int v = atoi(eaEnv);
    s->edgeAA = (v <= 0) ? 0 : ((v == 1) ? 1 : 2);
    s->edgeAAExplicit = true;
  } else if (const char* preAaEnv = getenv("VELA_NPUSR_PREAA"); preAaEnv && preAaEnv[0]) {
    s->edgeAA = (atoi(preAaEnv) != 0) ? 1 : 0;
    s->preAAExplicit = true;
    s->edgeAAExplicit = true;
  }
  if (liveEdgeAA >= 0) {
    s->edgeAA = liveEdgeAA;
    s->edgeAAExplicit = true;
  } else if (livePreAA >= 0) {
    s->edgeAA = (livePreAA != 0) ? 1 : 0;
    s->preAAExplicit = true;
    s->edgeAAExplicit = true;
  }
  s->preAA = (s->edgeAA >= 1) ? 1 : 0;

  /* Create virtual render images decoupled from FG's real swapchain (-9.9..17.6 MiB VRAM!),
   * matching origCI->minImageCount exactly for strict engines (id Tech 6, DOOM, Hades, UE4).
   * Only MUTABLE_FORMAT when sRGB; pass VkImageFormatListCreateInfo so Turnip keeps ~2.2x UBWC! */
  uint32_t nReal = (uint32_t)s->realImgs.size();
  uint32_t wantVirt = std::max<uint32_t>(1u, origCI->minImageCount);
  uint32_t nVirt = std::min<uint32_t>(nReal, wantVirt);
  if (nVirt == 0) nVirt = nReal;
  s->virtToReal.assign(nVirt, 0u);
  s->virtBusy.assign(nVirt, false);
  s->virtPackSlot.assign(nVirt, -1);
  s->virtUnpackSlot.assign(nVirt, -1);
  s->virtPackGen.assign(nVirt, 0ULL);
  s->virtUnpackGen.assign(nVirt, 0ULL);
  for (int i = 0; i < 2; i++) {
    s->packSubmitGen[i].store(0ULL, std::memory_order_relaxed);
    s->packDoneGen[i].store(0ULL, std::memory_order_relaxed);
    s->unpackSubmitGen[i].store(0ULL, std::memory_order_relaxed);
    s->unpackDoneGen[i].store(0ULL, std::memory_order_relaxed);
  }
  s->virtCursor = 0u;
  s->dbgLog = (getenv("VELA_NPUSR_DEBUG") && atoi(getenv("VELA_NPUSR_DEBUG")) != 0);
  VkFormat sampFmt = toUnorm(s->fmt);
  bool origMutable = (origCI->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) != 0;
  bool needVirtMut = origMutable || (sampFmt != s->fmt);
  VkImageCreateFlags vFlags = needVirtMut ? (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) : 0;
  std::vector<VkFormat> vViewFmts;
  auto addUniqueFmt = [&](VkFormat f) {
    if (f == VK_FORMAT_UNDEFINED) return;
    for (VkFormat ex : vViewFmts) if (ex == f) return;
    vViewFmts.push_back(f);
  };
  for (const auto* n = (const VkBaseInStructure*)origCI->pNext; n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
      const auto* fl = (const VkImageFormatListCreateInfo*)n;
      for (uint32_t fi = 0; fi < fl->viewFormatCount; fi++) addUniqueFmt(fl->pViewFormats[fi]);
      break;
    }
  }
  addUniqueFmt(s->fmt);
  addUniqueFmt(sampFmt);
  VkImageFormatListCreateInfo vFmtList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr,
                                       (uint32_t)vViewFmts.size(), vViewFmts.data()};
  const void* vNext = (needVirtMut && d->hasImageFmtList && !vViewFmts.empty()) ? (const void*)&vFmtList : nullptr;
  VkImageUsageFlags vUse = origCI->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  uint32_t vLayers = std::max<uint32_t>(1u, origCI->imageArrayLayers);
  if (s->dbgLog || origMutable) {
    LOGF("virtImgs create: nVirt=%u/%u fmt=%d samp=%d origFlags=0x%x vFlags=0x%x fmts=%zu layers=%u share=%d use=0x%x",
         nVirt, nReal, (int)s->fmt, (int)sampFmt, (unsigned)origCI->flags, (unsigned)vFlags,
         vViewFmts.size(), vLayers, (int)origCI->imageSharingMode, (unsigned)vUse);
  }
  s->virtImgs.resize(nVirt, VK_NULL_HANDLE); s->virtMems.resize(nVirt, VK_NULL_HANDLE); s->virtViews.resize(nVirt, VK_NULL_HANDLE);
  for (uint32_t i = 0; i < nVirt; i++) {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, vNext, vFlags, VK_IMAGE_TYPE_2D, s->fmt,
                          {s->inW, s->inH, 1}, 1, vLayers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                          vUse, origCI->imageSharingMode, origCI->queueFamilyIndexCount, origCI->pQueueFamilyIndices,
                          VK_IMAGE_LAYOUT_UNDEFINED};
    VkResult icr = d->createImage(d->dev, &ici, nullptr, &s->virtImgs[i]);
    if (icr != VK_SUCCESS && (vFlags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)) {
      ici.flags &= ~VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
      icr = d->createImage(d->dev, &ici, nullptr, &s->virtImgs[i]);
    }
    if (icr != VK_SUCCESS) {
      LOGF("virtImgs[%u] vkCreateImage failed rc=%d (fmt=%d flags=0x%x use=0x%x)",
           i, (int)icr, (int)s->fmt, (unsigned)ici.flags, (unsigned)vUse);
      return false;
    }
    VkMemoryRequirements imr{}; d->getImageMemReq(d->dev, s->virtImgs[i], &imr);
    VkMemoryAllocateInfo imai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, imr.size, findMem(d->mp, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (d->allocMem(d->dev, &imai, nullptr, &s->virtMems[i]) != VK_SUCCESS) return false;
    d->bindImageMem(d->dev, s->virtImgs[i], s->virtMems[i], 0);
    VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, s->virtImgs[i], VK_IMAGE_VIEW_TYPE_2D, sampFmt,
                             {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (d->createImageView(d->dev, &iv, nullptr, &s->virtViews[i]) != VK_SUCCESS) return false;
  }

  /* Aspect-preserving output rect (eliminates vertical/horizontal stretch on 16:10 / Ultrawide displays!) */
  s->dstRect = computeAspectDstRect(s->inW, s->inH, s->outW, s->outH);
  bool is8RGBA = (s->fmt == VK_FORMAT_R8G8B8A8_UNORM || s->fmt == VK_FORMAT_R8G8B8A8_SRGB);
  bool is10BitSwap = (s->fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || s->fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32);
  bool exactOut = (s->outW == s->netOutW && s->outH == s->netOutH && s->dstRect.fullCover);
  uint32_t tmpW = s->is900SsaaCapable ? s->outW : s->netOutW;
  uint32_t tmpH = s->is900SsaaCapable ? s->outH : s->netOutH;
  bool copyOutSizeOk = ((exactOut || s->is900SsaaCapable) && s->dstRect.fullCover);
  s->canCopyOut = copyOutSizeOk && ((is8RGBA || s->isScRgb) && d->cmdCopyImage != nullptr);
  s->swapRB = 0;

  /* Direct formatless compute write directly into native BGRA8 / RGBA8 / A2B10G10R10 / RGBA16F swapchain images! */
  bool noDir = (getenv("VELA_NPUSR_NO_DIRECT") && atoi(getenv("VELA_NPUSR_NO_DIRECT")) != 0);
  VkFormat unormFmt = toUnorm(s->fmt);
  bool fmtDirectOk = (unormFmt == VK_FORMAT_B8G8R8A8_UNORM ||
                      unormFmt == VK_FORMAT_R8G8B8A8_UNORM ||
                      unormFmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                      unormFmt == VK_FORMAT_R16G16B16A16_SFLOAT);
  bool needMutForUnorm = (unormFmt != s->fmt);
  if (!noDir && s->dstRect.fullCover && d->hasWriteWithoutFmt && s->swapHasStorage && fmtDirectOk &&
      (!needMutForUnorm || (s->swapHasMutable && s->swapFmtListHasUnorm)) &&
      hasFormatFeature(d, unormFmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
    bool okDir = true;
    s->realViews.resize(nReal, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < nReal; i++) {
      VkImageViewCreateInfo riv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, s->realImgs[i], VK_IMAGE_VIEW_TYPE_2D, unormFmt,
                                {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY},
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      if (d->createImageView(d->dev, &riv, nullptr, &s->realViews[i]) != VK_SUCCESS) { okDir = false; break; }
    }
    if (okDir) {
      s->canDirectOut = true;
      s->canDirectUnpack = exactOut;
      s->swapRB = 0;
    } else {
      for (auto& v : s->realViews) if (v) { d->destroyImageView(d->dev, v, nullptr); v = VK_NULL_HANDLE; }
      s->realViews.clear();
    }
  }

  /* Staging outTmpImg[2]: skipped when direct write is available for both NPU unpack and Enhance */
  bool needOutTmp = !s->canDirectOut || (s->hasNpuPipe && !s->canDirectUnpack && !s->is900SsaaCapable);
  if (needOutTmp) {
    bool use10BitTmp = !s->isScRgb && is10BitSwap && d->hasWriteWithoutFmt &&
                       hasFormatFeature(d, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT);
    VkFormat outImgFmt = s->isScRgb ? VK_FORMAT_R16G16B16A16_SFLOAT
        : (use10BitTmp ? VK_FORMAT_A2B10G10R10_UNORM_PACK32
           : ((s->fmt == VK_FORMAT_B8G8R8A8_SRGB || s->fmt == VK_FORMAT_R8G8B8A8_SRGB)
              ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM));
    VkFormat outViewFmt = s->isScRgb ? VK_FORMAT_R16G16B16A16_SFLOAT
        : (use10BitTmp ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM);
    VkImageCreateFlags outImgFlags = (outImgFmt != outViewFmt)
        ? (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) : 0;
    VkFormat outViewFmts[2] = { outImgFmt, outViewFmt };
    VkImageFormatListCreateInfo outFmtList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr, 2, outViewFmts};
    const void* outNext = ((outImgFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && d->hasImageFmtList) ? (const void*)&outFmtList : nullptr;
    if (use10BitTmp && s->fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && copyOutSizeOk && d->cmdCopyImage != nullptr) {
      s->canCopyOut = true;
    }
    for (int p = 0; p < 2; p++) {
      VkImageCreateInfo oci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, outNext, outImgFlags, VK_IMAGE_TYPE_2D, outImgFmt,
                            {tmpW, tmpH, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
      if (d->createImage(d->dev, &oci, nullptr, &s->outTmpImg[p]) != VK_SUCCESS) return false;
      VkMemoryRequirements omr{}; d->getImageMemReq(d->dev, s->outTmpImg[p], &omr);
      VkMemoryAllocateInfo omai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, omr.size, findMem(d->mp, omr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      if (d->allocMem(d->dev, &omai, nullptr, &s->outTmpMem[p]) != VK_SUCCESS) return false;
      d->bindImageMem(d->dev, s->outTmpImg[p], s->outTmpMem[p], 0);
      VkImageViewCreateInfo oiv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, s->outTmpImg[p], VK_IMAGE_VIEW_TYPE_2D, outViewFmt,
                                {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      if (d->createImageView(d->dev, &oiv, nullptr, &s->outTmpView[p]) != VK_SUCCESS) return false;
    }
  }

  /* Tiny 1x1 dummy R16F image for pack_s2d4_fast binding 2 (and unused uPqLut binding on SDR; 0 B extra VRAM!) */
  VkFormat dummyFmt = hasFormatFeature(d, VK_FORMAT_R16_SFLOAT, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
      ? VK_FORMAT_R16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
  createUbwcImg2D(d, 1, 1, dummyFmt, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &s->dummyLumaImg, &s->dummyLumaMem, &s->dummyLumaView);

  /* 512x2 1D HDR10 PQ LUT (2 KB, allocated ONLY when s->isHdr10Pq == true; 0 B on SDR!) */
  if (s->isHdr10Pq && !createPqLutResources(d, s)) {
    LOGF("HDR10 PQ LUT: failed to create 512x2 LUT");
    return false;
  }

  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, nullptr, 0, VK_FILTER_LINEAR, VK_FILTER_LINEAR,
                          VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                          VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, 0, VK_FALSE, 1, VK_FALSE, VK_COMPARE_OP_NEVER, 0, 0, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_FALSE};
  d->createSampler(d->dev, &sci, nullptr, &s->samp);

  /* Pipelines from embedded SPIR-V (allocated when NPU SR graph is active; 0ms enhance skips NPU descriptors!) */
  if (s->hasNpuPipe) {
    uint32_t nPool = std::max(nReal, nVirt);
    VkDescriptorPoolSize dps[] = {
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nPool * 8 + 16},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nPool * 6 + 16},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          nPool * 4 + 12},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, nPool * 6 + 16, 3, dps};
    d->createDescPool(d->dev, &dpci, nullptr, &s->dpool);

    VkDescriptorSetLayoutBinding b1[2] = {
      {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo d1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b1};
    d->createDsl(d->dev, &d1, nullptr, &s->dslPack);

    VkDescriptorSetLayoutBinding b1f[4] = {
      {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo d1f{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, b1f};
    d->createDsl(d->dev, &d1f, nullptr, &s->dslPackFast);

    VkDescriptorSetLayoutBinding b2[3] = {
      {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo d2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, b2};
    d->createDsl(d->dev, &d2, nullptr, &s->dslUnpack);

    VkPushConstantRange pcrPack{VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
    VkPushConstantRange pcrUnpack{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl1{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslPack, 1, &pcrPack};
    VkPipelineLayoutCreateInfo pl1f{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslPackFast, 1, &pcrPack};
    VkPipelineLayoutCreateInfo pl2{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &s->dslUnpack, 1, &pcrUnpack};
    d->createPl(d->dev, &pl1, nullptr, &s->plPack);
    d->createPl(d->dev, &pl1f, nullptr, &s->plPackFast);
    d->createPl(d->dev, &pl2, nullptr, &s->plUnpack);

    if (!rebuildPackPipeline(d, s)) return false;
    if (!rebuildUnpackPipeline(d, s)) return false;

    VkDescriptorImageInfo diPqLut = makePqLutDescInfo(s);
    for (int sl = 0; sl < 2; sl++) {
      s->dsPack[sl].resize(nVirt);
      s->dsPackFast[sl].resize(nVirt, VK_NULL_HANDLE);
      VkDescriptorBufferInfo dbIn{s->npuBuf, s->inOff[sl], s->npuBytes[0]};
      VkDescriptorImageInfo diDummy{VK_NULL_HANDLE, s->dummyLumaView, VK_IMAGE_LAYOUT_GENERAL};
      for (uint32_t i = 0; i < nVirt; i++) {
        VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->dpool, 1, &s->dslPack};
        d->allocDs(d->dev, &da, &s->dsPack[sl][i]);
        VkDescriptorImageInfo di{s->samp, s->virtViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w[2] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPack[sl][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di, nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPack[sl][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr},
        };
        d->updateDs(d->dev, 2, w, 0, nullptr);

        if (s->dummyLumaView != VK_NULL_HANDLE) {
          VkDescriptorSetAllocateInfo daf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->dpool, 1, &s->dslPackFast};
          d->allocDs(d->dev, &daf, &s->dsPackFast[sl][i]);
          VkWriteDescriptorSet wf[4] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFast[sl][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di,      nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFast[sl][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbIn,   nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFast[sl][i], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diDummy, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFast[sl][i], 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
          };
          d->updateDs(d->dev, 4, wf, 0, nullptr);
        }
      }
      VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
      if (!s->canDirectUnpack && !s->is900SsaaCapable && s->outTmpView[0] != VK_NULL_HANDLE) {
        for (int p = 0; p < 2; p++) {
          VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->dpool, 1, &s->dslUnpack};
          d->allocDs(d->dev, &da, &s->dsUnpack[sl][p]);
          VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->outTmpView[p], VK_IMAGE_LAYOUT_GENERAL};
          VkWriteDescriptorSet w[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpack[sl][p], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpack[sl][p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,   nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpack[sl][p], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
          };
          d->updateDs(d->dev, 3, w, 0, nullptr);
        }
      } else if (s->canDirectUnpack) {
        s->dsUnpackDir[sl].resize(nReal);
        for (uint32_t i = 0; i < nReal; i++) {
          VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, s->dpool, 1, &s->dslUnpack};
          d->allocDs(d->dev, &da, &s->dsUnpackDir[sl][i]);
          VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->realViews[i], VK_IMAGE_LAYOUT_GENERAL};
          VkWriteDescriptorSet w[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackDir[sl][i], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,  &dbOut,  nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackDir[sl][i], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,   nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsUnpackDir[sl][i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut, nullptr, nullptr},
          };
          d->updateDs(d->dev, 3, w, 0, nullptr);
        }
      }
    }
  }

  VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, d->qf};
  d->createCmdPool(d->dev, &cpci, nullptr, &s->cmdPool);
  VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, s->cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 4};
  VkCommandBuffer cbs[4]; d->allocCb(d->dev, &cbai, cbs);
  for (int i = 0; i < 4; i++) d->initCbLoaderData(cbs[i]);
  s->cbPack[0] = cbs[0]; s->cbPack[1] = cbs[1]; s->cbUnpack[0] = cbs[2]; s->cbUnpack[1] = cbs[3];

  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
  VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
  for (int p = 0; p < 2; p++) {
    d->createFence(d->dev, &fci, nullptr, &s->fencePack[p]);
    d->createFence(d->dev, &fci, nullptr, &s->fenceUnpack[p]);
    d->createSem(d->dev, &smci, nullptr, &s->semPackDone[p]);
    s->packInFlight[p] = false;
    s->unpackInFlight[p] = false;
  }
  s->semDone.resize(nReal, VK_NULL_HANDLE);
  s->imgLastParity.assign(nReal, -1);
  for (uint32_t i = 0; i < nReal; i++) {
    d->createSem(d->dev, &smci, nullptr, &s->semDone[i]);
  }

  s->asyncSr = !(getenv("VELA_NPUSR_ASYNC") && atoi(getenv("VELA_NPUSR_ASYNC")) == 0);
  s->rcasExplicit = false;
  s->rcas = (s->edgeAA >= 2) ? 0 : 2;
  if (const char* re = getenv("VELA_NPUSR_RCAS"); re && re[0]) {
    int lv = parseLegacyRcasLevel(re);
    if (lv >= 0) { s->rcas = lv; s->rcasExplicit = true; }
  }
  if (const char* se = getenv("VELA_NPUSR_SHARP"); se && se[0]) {
    int lv = parseSharpLevel(se);
    if (lv >= 0) { s->rcas = lv; s->rcasExplicit = true; }
  }
  if (liveSharp >= 0) { s->rcas = liveSharp; s->rcasExplicit = true; }
  if (!initEnhanceResources(d, s)) {
    LOGF("Enhance resolve pipeline init failed -> passthrough");
    return false;
  }
  if (!initExtraWave3Resources(d, s)) {
    LOGF("Wave3 scRGB/compare pipeline init failed -> passthrough");
    return false;
  }
  if (s->hasNpuPipe && s->edgeAA >= 2 && !initPostAaResources(d, s)) {
    LOGF("Post-AA init failed -> falling back to Pre-AA only");
    s->edgeAA = 1;
  }
  if (s->temporalEnabled) {
    if (!initTemporalResources(d, s)) {
      LOGF("T-NPUSR: init failed -> continuing in spatial-only mode");
      s->temporalEnabled = false;
    }
  }
  saveDevPipeCache(d);
  if (s->asyncSr && s->hasNpuPipe) s->srWorker = std::thread(srWorkerLoop, d, s);
  s->active = true;
  if (s->cw) {
    s->cw->srSwapchainHandle.store((uint64_t)(uintptr_t)s->sc, std::memory_order_release);
    s->cw->srPresent.store(1u, std::memory_order_release);
    s->cw->srActiveNow.store(s->srEnabled ? 1u : 0u, std::memory_order_release);
    s->cw->srUsingNpu.store((s->srEnabled && s->hasNpuPipe && !(is900Pair && s->fgActive)) ? 1u : 0u, std::memory_order_release);
    s->cw->srTemporalOn.store((s->temporalEnabled && s->temporalInited) ? 1u : 0u, std::memory_order_release);
    s->cw->srInW.store(s->inW, std::memory_order_release);
    s->cw->srInH.store(s->inH, std::memory_order_release);
    s->cw->srOutW.store(s->outW, std::memory_order_release);
    s->cw->srOutH.store(s->outH, std::memory_order_release);
  }
  if (!s->statusPath.empty()) {
    uint32_t stW, stH; bool stOv;
    effectiveStatusIn(s, stW, stH, stOv);
    const char* md = !s->srEnabled ? "off" : s->srModel.c_str();
    writeSrStatus(s->statusPath, s->srEnabled ? "active" : "bypass", md, stW, stH, s->outW, s->outH, 0.0, sockName, stOv, s->streamDeblock);
    s->lastStatusWrite = now_ms();
  }
  LOGF("ACTIVE! Virtual %ux%u -> NPU(%ux%u->%ux%u) @%s (model=%s ovInH=%u sameExt=%d s2d4=%d d2s2=%d d2s3=%d edgeAA=%d preAA=%d postAA=%d rcas=%d hdrPq=%d temporal=%d flow=%s async=%d pp2=%d dir=%d copy=%d swapRB=%d rect=%d,%d..%d,%d) -> Real Swapchain %ux%u (%u real / %u virt images, zero-copy dma-buf)",
       s->inW, s->inH, s->netInW, s->netInH, s->netOutW, s->netOutH, sockName.c_str(), s->srModel.c_str(),
       s->overrideInH, (int)s->sameExtentOverride,
       (int)s->isS2d4, (int)s->isD2s2, (int)s->isD2s3, s->edgeAA, s->temporalEnabled ? 0 : s->preAA, (int)(!s->temporalEnabled && s->edgeAA >= 2 && s->postAaInited), s->rcas,
       (int)s->isHdr10Pq, (int)s->temporalEnabled, flowModeName(s->flowMode), (int)s->asyncSr, (int)s->hasPp2,
       (int)s->canDirectUnpack, (int)s->canCopyOut, s->swapRB,
       s->dstRect.x0, s->dstRect.y0, s->dstRect.x1, s->dstRect.y1, s->outW, s->outH, nReal, nVirt);
  return true;
}

/* ---- Intercepted Vulkan Entrypoints ---- */

static void spoofSurfCaps(VkSurfaceCapabilitiesKHR* caps) {
  if (getenv("VELA_NPUSR_NO_SPOOF") && atoi(getenv("VELA_NPUSR_NO_SPOOF")) != 0) return;
  std::string livePath;
  bool implicitStandby = false;
  if (!resolveSrLiveContext(livePath, implicitStandby)) return;
  std::string rawSr, resSpec;
  if (!livePath.empty()) {
    LiveCfg lc = readLiveCfg(livePath);
    rawSr = lc.sr;
    resSpec = lc.res;
    std::string nm = normalizeSrModel(lc.sr);
    if (nm == "off" || (implicitStandby && nm.empty())) return;
    if (implicitStandby && (resSpec.empty() || resSpec == "game")) return;
  } else if (implicitStandby) {
    return;
  }
  uint32_t wantW = 0, wantH = 0;
  if (resolveRenderRes(resSpec, caps->currentExtent.width, caps->currentExtent.height, rawSr, wantW, wantH)) {
    caps->currentExtent.width  = wantW;
    caps->currentExtent.height = wantH;
    if (caps->minImageExtent.width  > wantW) caps->minImageExtent.width  = wantW;
    if (caps->minImageExtent.height > wantH) caps->minImageExtent.height = wantH;
    if (caps->maxImageExtent.width  > wantW) caps->maxImageExtent.width  = wantW;
    if (caps->maxImageExtent.height > wantH) caps->maxImageExtent.height = wantH;
  }
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_GetPhysSurfCaps(VkPhysicalDevice pdev, VkSurfaceKHR surf, VkSurfaceCapabilitiesKHR* caps) {
  InstData* id = nullptr;
  { std::lock_guard<std::mutex> lk(gMu); id = gInst[dispKey(pdev)]; }
  VkResult r = id->getSurfCaps(pdev, surf, caps);
  if (r == VK_SUCCESS) spoofSurfCaps(caps);
  return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_GetPhysSurfCaps2(VkPhysicalDevice pdev, const VkPhysicalDeviceSurfaceInfo2KHR* info, VkSurfaceCapabilities2KHR* caps2) {
  InstData* id = nullptr;
  { std::lock_guard<std::mutex> lk(gMu); id = gInst[dispKey(pdev)]; }
  if (!id || !id->getSurfCaps2) return VK_ERROR_EXTENSION_NOT_PRESENT;
  VkResult r = id->getSurfCaps2(pdev, info, caps2);
  if (r == VK_SUCCESS && caps2) spoofSurfCaps(&caps2->surfaceCapabilities);
  return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_CreateSwapchain(VkDevice dev, const VkSwapchainCreateInfoKHR* pCI, const VkAllocationCallbacks* pA, VkSwapchainKHR* pSC) {
  DevData* d = nullptr;
  std::shared_ptr<SwapState> oldSwapToTeardown;
  {
    std::lock_guard<std::mutex> lk(gMu);
    d = gDev[dispKey(dev)];
    if (pCI && pCI->oldSwapchain != VK_NULL_HANDLE) {
      auto oit = gSwap.find(pCI->oldSwapchain);
      if (oit != gSwap.end()) {
        oldSwapToTeardown = oit->second;
        gSwap.erase(oit);
      }
      gPassSwap.erase(pCI->oldSwapchain);
    }
  }
  /* Teardown oldSwapchain resources BEFORE creating new swapchain / initSwapNpu (-40..70 MiB resize spike & 0 daemon slot collision!) */
  if (oldSwapToTeardown && d) {
    teardownSwapState(d, oldSwapToTeardown.get());
    oldSwapToTeardown.reset();
  }

  std::string livePath;
  bool implicitStandby = false;
  if (!resolveSrLiveContext(livePath, implicitStandby)) {
    return d->createSwapchain(dev, pCI, pA, pSC);
  }
  LiveCfg initLc{};
  uint64_t initLiveStamp = 0;
  if (!livePath.empty()) {
    struct stat stInit{};
    if (stat(livePath.c_str(), &stInit) == 0) {
      initLiveStamp = ((uint64_t)stInit.st_mtim.tv_sec * 1000000000ULL + (uint64_t)stInit.st_mtim.tv_nsec) ^ ((uint64_t)stInit.st_size << 1);
    }
    initLc = readLiveCfg(livePath);
  }
  bool standbyOff = false;
  if (!livePath.empty()) {
    std::string nm = normalizeSrModel(initLc.sr);
    if (nm == "off" || (implicitStandby && nm.empty())) standbyOff = true;
  }
  uint32_t overrideInH = 0;
  if (!standbyOff) {
    if (const char* ire = getenv("VELA_NPUSR_IN_RES"); ire && ire[0]) {
      overrideInH = parseInResHeight(ire);
    }
    bool ovSpec = false;
    uint32_t liveOvH = parseInResHeight(initLc.inRes, &ovSpec);
    if (ovSpec) overrideInH = liveOvH;
  }

  VkSwapchainCreateInfoKHR modCI = *pCI;
  bool wantUpscale = false;
  uint32_t inW = pCI->imageExtent.width, inH = pCI->imageExtent.height;
  /* Allow exact 640x360 to route through shipped cunny_m2x_360_d2s2 (->720p) + swapchain blit (+1.62/+1.66 dB!) */
  bool allow360 = (inW == 640 && inH == 360);
  if ((inW < 640 || inH < 400) && !allow360) {
    /* Pure zero-overhead passthrough for tiny splash/launcher/helper windows (< 640x400) */
    return d->createSwapchain(dev, pCI, pA, pSC);
  }
  uint32_t outW = inW, outH = inH;
  bool want15x = getenv("VELA_NPUSR_15X") && atoi(getenv("VELA_NPUSR_15X")) != 0;
  uint32_t surfW = 0, surfH = 0, maxW = 0, maxH = 0;
  VkImageUsageFlags surfUsage = 0;
  if (d->id->getSurfCaps) {
    VkSurfaceCapabilitiesKHR caps{};
    if (d->id->getSurfCaps(d->pdev, pCI->surface, &caps) == VK_SUCCESS) {
      surfW = caps.currentExtent.width; surfH = caps.currentExtent.height;
      maxW = caps.maxImageExtent.width; maxH = caps.maxImageExtent.height;
      surfUsage = caps.supportedUsageFlags;
    }
  }
  bool isGamescope = (getenv("ENABLE_GAMESCOPE_WSI") && atoi(getenv("ENABLE_GAMESCOPE_WSI")) != 0) ||
                     (getenv("GAMESCOPE_WAYLAND_DISPLAY") != nullptr);
  uint32_t dispW = 0, dispH = 0;
  detectDisplayRes(dispW, dispH);
  auto surfFits = [&](uint32_t w, uint32_t h) {
    if (surfW == 0 || surfW == 0xFFFFFFFFu) return true;
    if (surfW >= w && surfH >= h) return true;
    /* Gamescope resizes the XWayland client window to match the game's chosen resolution
     * (e.g. surf=960x540 or 1280x720) even on a 1080p display, while gamescope-wsi allows
     * presenting a larger swapchain up to maxImageExtent (1920x1080). Try creating outW x outH;
     * if the surface rejects it, line below cleanly falls back to pCI. */
    if (isGamescope && (maxW == 0 || (maxW >= w && maxH >= h))) return true;
    return false;
  };
  bool isHdr10Pq = (pCI->imageColorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT);
  bool hdrBypassEnv = (getenv("VELA_NPUSR_HDR_BYPASS") && atoi(getenv("VELA_NPUSR_HDR_BYPASS")) != 0);
  bool isScRgb = !hdrBypassEnv && (pCI->imageFormat == VK_FORMAT_R16G16B16A16_SFLOAT);
  bool isHdrFloat = (isScRgb ? false : (pCI->imageFormat == VK_FORMAT_R16G16B16A16_SFLOAT)) ||
                     pCI->imageFormat == VK_FORMAT_R16G16B16A16_UNORM ||
                     pCI->imageFormat == VK_FORMAT_R32G32B32A32_SFLOAT ||
                     pCI->imageFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                     (!isScRgb && pCI->imageColorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) ||
                     (hdrBypassEnv && isHdr10Pq);
  bool is10BitSwap = (pCI->imageFormat == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                      pCI->imageFormat == VK_FORMAT_A2R10G10B10_UNORM_PACK32);
  bool fmtBlitOk = !is10BitSwap || hasFormatFeature(d, pCI->imageFormat, VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
  if (!standbyOff) {
    LOGF("vkCreateSwapchainKHR req %ux%u fmt=%d cs=%d usage=0x%x minImg=%u (15x=%d hdrPq=%d scRgb=%d surf=%ux%u max=%ux%u disp=%ux%u gs=%d)",
         inW, inH, (int)pCI->imageFormat, (int)pCI->imageColorSpace, (unsigned)pCI->imageUsage,
         (unsigned)pCI->minImageCount,
         (int)want15x, (int)isHdr10Pq, (int)isScRgb, surfW, surfH, maxW, maxH, dispW, dispH, (int)isGamescope);
    if (isHdrFloat) {
      logHdrFloatBypass(pCI->imageFormat, pCI->imageColorSpace, inW, inH);
    } else if (!fmtBlitOk) {
      LOGF("10-bit swapchain fmt=%d lacks BLIT_DST/SAMPLED feature -> lossless passthrough", (int)pCI->imageFormat);
    }
  } else if (!implicitStandby) {
    LOGF("vkCreateSwapchainKHR %ux%u: live file sr=off -> zero-copy standby passthrough (no NPU connection)", inW, inH);
  }
  bool isValidInput = false;
  bool canUpscaleRes = false;
  bool useInResOverride = false;
  bool npuInitFailed = false;
  uint32_t targetOutW = inW, targetOutH = inH;
  uint32_t forceOutW = 0, forceOutH = 0;
  std::string outSpec;
  if (const char* oe = getenv("VELA_NPUSR_OUT"); oe && oe[0]) outSpec = oe;
  if (outSpec.empty() && !initLc.outRes.empty()) {
    outSpec = initLc.outRes;
  }
  if (!outSpec.empty()) {
    unsigned pw = 0, ph = 0;
    if (sscanf(outSpec.c_str(), "%ux%u", &pw, &ph) == 2 || sscanf(outSpec.c_str(), "%uX%u", &pw, &ph) == 2) {
      forceOutW = pw; forceOutH = ph;
    }
  }
  bool dimsOk = ((inW <= 2560 && inH <= 1200) || (overrideInH > 0 && inW <= 3840 && inH <= 2160) ||
                 (inW >= 1280 && inH >= 720 && inW <= 3840 && inH <= 2160));
  std::string initSrNorm = normalizeSrModel(initLc.sr);
  if (initSrNorm.empty()) {
    if (const char* me = getenv("VELA_NPUSR_MODEL"); me && me[0]) initSrNorm = normalizeSrModel(me);
  }
  bool wantEnhanceModel = (initSrNorm == "enhance");
  bool canEnhanceNative = false;
  if (!isHdrFloat && fmtBlitOk && inW >= 640 && inH >= 360 && dimsOk) {
    bool is1440Disp = ((surfW != 0xFFFFFFFFu && surfW >= 2560 && surfH >= 1440) ||
                       (maxW == 2560 && maxH >= 1440 && maxH <= 1600) ||
                       (dispW >= 2560 && dispH >= 1440));
    bool is1600Disp = ((surfW != 0xFFFFFFFFu && surfW >= 2560 && surfH >= 1600) ||
                       (maxW == 2560 && maxH == 1600) ||
                       (dispW >= 2560 && dispH >= 1600));
    bool is1200Disp = ((surfH != 0xFFFFFFFFu && surfH >= 1200) || maxH == 1200 || dispH >= 1200);
    bool is800Disp  = ((surfW == 1280 && surfH == 800) || (maxW == 1280 && maxH == 800) || (dispW == 1280 && dispH == 800));
    bool isUltrawideDisp = (dispW > 0 && dispH > 0 && dispW * 10u > dispH * 19u && dispW > inW && dispH > inH);
    bool is4x3Disp = (dispW > 0 && dispH > 0 && dispW * 10u <= dispH * 14u && dispW > inW && dispH > inH);
    /* Accept ANY render resolution smaller than the real display surface (including 16:10, 4:3 Nova, & ultrawide!) */
    if (forceOutW > inW && forceOutH > inH && surfFits(forceOutW, forceOutH)) {
      targetOutW = forceOutW; targetOutH = forceOutH;
    } else if (surfW != 0 && surfW != 0xFFFFFFFFu && surfW > inW && surfH > inH) {
      targetOutW = surfW; targetOutH = surfH;
    } else if ((isUltrawideDisp || is4x3Disp) && dispW <= 3840 && dispH <= 2160 && surfFits(dispW, dispH)) {
      targetOutW = dispW; targetOutH = dispH;
    } else if (dispW > 2560 && dispH > 1600 && dispW <= 3840 && dispH <= 2160 && dispW > inW && dispH > inH && surfFits(dispW, dispH)) {
      targetOutW = dispW; targetOutH = dispH;
    } else if (isGamescope) {
      if (inW == 640 && inH == 400 && is800Disp && surfFits(1280, 800)) {
        targetOutW = 1280; targetOutH = 800;
      } else if (inW <= 640 && inH <= 400 && surfFits(1280, 720) && !surfFits(1920, 1080)) {
        targetOutW = 1280; targetOutH = 720;
      } else if (maxW == 2560 && maxH >= 1440 && maxH <= 1600 && inW < maxW && inH < maxH) {
        targetOutW = maxW; targetOutH = maxH;
      } else if (inW == 1280 && inH == 800 && surfFits(2560, 1600) && is1600Disp) {
        targetOutW = 2560; targetOutH = 1600;
      } else if (inW >= 1500 && inH >= 840 && surfFits(2560, 1440) && is1440Disp) {
        targetOutW = 2560; targetOutH = 1440;
      } else if (inW == 1280 && inH == 720 && surfFits(2560, 1440) && is1440Disp) {
        targetOutW = 2560; targetOutH = 1440;
      } else if (maxW == 1920 && maxH == 1200 && inW < 1920 && inH < 1200) {
        targetOutW = 1920; targetOutH = 1200;
      } else if (((inW == 960 && inH == 600) || (inW == 1280 && inH == 800)) && surfFits(1920, 1200) && is1200Disp) {
        targetOutW = 1920; targetOutH = 1200;
      } else if (surfFits(1920, 1080) && inW < 1920 && inH < 1080) {
        targetOutW = 1920; targetOutH = 1080;
      } else if (surfFits(1280, 800) && inW < 1280 && inH < 800 && is800Disp) {
        targetOutW = 1280; targetOutH = 800;
      } else if (surfFits(1280, 720) && inW < 1280 && inH < 720) {
        targetOutW = 1280; targetOutH = 720;
      }
    } else if ((inW == 960 && inH == 540) || (inW == 960 && inH == 600) || (inW == 640 && inH == 360) ||
               (inW == 640 && inH == 400) || (inW == 1280 && inH == 800)) {
      if (inW == 1280 && inH == 800 && !is1600Disp && surfFits(1920, 1200)) {
        targetOutW = 1920; targetOutH = 1200;
      } else {
        targetOutW = inW * 2; targetOutH = inH * 2;
      }
    } else if (inW >= 1500 && inH >= 840 && surfFits(2560, 1440) && is1440Disp) {
      targetOutW = 2560; targetOutH = 1440;
    } else if (inW < 1920 && inH < 1200 && surfFits(1920, 1200) && is1200Disp) {
      targetOutW = 1920; targetOutH = 1200;
    } else if (inW < 1920 && inH < 1080 && surfFits(1920, 1080)) {
      targetOutW = 1920; targetOutH = 1080;
    } else if (inW < 1280 && inH < 800 && surfFits(1280, 800) && is800Disp) {
      targetOutW = 1280; targetOutH = 800;
    }
    bool is900Pair = is900To1080Dims(inW, inH, targetOutW, targetOutH, overrideInH);
    if (targetOutW > inW && targetOutH > inH) {
      isValidInput = true;
      if (surfFits(targetOutW, targetOutH)) {
        canUpscaleRes = true;
        if (!standbyOff) {
          if (!is900Pair && !wantEnhanceModel && !isNpuDaemonListening()) {
            logNpuDaemonDown();
            npuInitFailed = true;
          } else {
            outW = targetOutW; outH = targetOutH;
            modCI.imageExtent = {outW, outH};
            modCI.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            wantUpscale = true;
          }
        }
      } else if (!standbyOff) {
        LOGF("Surface cap prevents %ux%u -> %ux%u (surf=%ux%u max=%ux%u gs=%d)",
             inW, inH, targetOutW, targetOutH, surfW, surfH, maxW, maxH, (int)isGamescope);
      }
    } else if (sameExtentOverrideAllowed(inW, inH, overrideInH)) {
      isValidInput = true;
      canUpscaleRes = true;
      targetOutW = inW;
      targetOutH = inH;
      if (!standbyOff) {
        if (!wantEnhanceModel && !isNpuDaemonListening()) {
          logNpuDaemonDown();
          npuInitFailed = true;
        } else {
          outW = inW; outH = inH;
          modCI.imageExtent = {outW, outH};
          modCI.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
          wantUpscale = true;
          useInResOverride = true;
        }
      }
    } else if (overrideInH == 0 && inW >= 1280u && inH >= 720u &&
               (targetOutW == inW || targetOutW == 0u) && (targetOutH == inH || targetOutH == 0u)) {
      canEnhanceNative = true;
      targetOutW = inW;
      targetOutH = inH;
      if (!standbyOff && wantEnhanceModel) {
        outW = inW; outH = inH;
        modCI.imageExtent = {outW, outH};
        modCI.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        wantUpscale = true;
      }
    }
  }

  /* Single-active-SR-swapchain-per-device guard: takeover replaced/same-surface/larger swapchains; only bypass strictly smaller secondary aux swapchains */
  if (wantUpscale) {
    bool anotherActive = false;
    std::vector<std::shared_ptr<SwapState>> replacedSwaps;
    uint64_t newArea = (uint64_t)inW * (uint64_t)inH;
    {
      std::lock_guard<std::mutex> lk(gMu);
      for (auto it = gSwap.begin(); it != gSwap.end(); ) {
        auto& st = it->second;
        if (st && st->ownerDev == d && st->active) {
          uint64_t exArea = (uint64_t)st->inW * (uint64_t)st->inH;
          if (st->surface == pCI->surface || newArea >= exArea) {
            replacedSwaps.push_back(st);
            it = gSwap.erase(it);
            continue;
          } else {
            anotherActive = true;
          }
        }
        ++it;
      }
    }
    for (auto& st : replacedSwaps) {
      LOGF("Single-active-SR takeover: tore down replaced %ux%u swapchain for %ux%u (sameSurf=%d)",
           st->inW, st->inH, inW, inH, (int)(st->surface == pCI->surface));
      teardownSwapState(d, st.get());
    }
    if (anotherActive) {
      LOGF("Single-active-SR guard: another SR swapchain is active on this device -> passthrough %ux%u", inW, inH);
      wantUpscale = false;
      modCI = *pCI;
    }
  }

  bool addedStorage = false, addedMutable = false;
  bool hasAppFmtList = false;
  VkFormat unormFmt = toUnorm(pCI->imageFormat);
  bool appFmtListHasUnorm = false;
  bool appFmtListAllStorage = true;
  for (const auto* n = (const VkBaseInStructure*)pCI->pNext; n; n = n->pNext) {
    if (n->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
      hasAppFmtList = true;
      const auto* fl = (const VkImageFormatListCreateInfo*)n;
      for (uint32_t fi = 0; fi < fl->viewFormatCount; fi++) {
        if (fl->pViewFormats[fi] == unormFmt) appFmtListHasUnorm = true;
        if (!hasFormatFeature(d, fl->pViewFormats[fi], VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
          appFmtListAllStorage = false;
        }
      }
      break;
    }
  }
  bool fmtListHasUnorm = !hasAppFmtList || appFmtListHasUnorm;
  VkFormat viewFmts[2] = { pCI->imageFormat, unormFmt };
  VkImageFormatListCreateInfo fmtList{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, modCI.pNext, 2, viewFmts};
  if (wantUpscale && d->hasWriteWithoutFmt && (surfUsage & VK_IMAGE_USAGE_STORAGE_BIT)) {
    bool isDirectNativeFmt = (pCI->imageFormat == VK_FORMAT_B8G8R8A8_UNORM ||
                              pCI->imageFormat == VK_FORMAT_R8G8B8A8_UNORM ||
                              pCI->imageFormat == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                              pCI->imageFormat == VK_FORMAT_R16G16B16A16_SFLOAT);
    bool isSrgbFmt = (pCI->imageFormat == VK_FORMAT_B8G8R8A8_SRGB ||
                      pCI->imageFormat == VK_FORMAT_R8G8B8A8_SRGB);
    if (isDirectNativeFmt && hasFormatFeature(d, pCI->imageFormat, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) &&
        (!hasAppFmtList || appFmtListAllStorage)) {
      /* Direct BGRA8 / RGBA8 / A2B10G10R10 storage write: skip when app format list includes non-storage sRGB views! */
      modCI.imageUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
      addedStorage = true;
      fmtListHasUnorm = true;
    } else if (isSrgbFmt && hasFormatFeature(d, unormFmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
      if ((pCI->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) && fmtListHasUnorm) {
        modCI.imageUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (!hasAppFmtList && d->hasSwapMutableFmt) modCI.pNext = &fmtList;
        addedStorage = true;
      } else if (d->hasSwapMutableFmt && !hasAppFmtList && !(pCI->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)) {
        modCI.imageUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
        modCI.flags |= VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
        modCI.pNext = &fmtList;
        addedStorage = true;
        addedMutable = true;
        fmtListHasUnorm = true;
      }
    }
  }

  struct SrCreatingVirtGuard {
    VelaClockworkShm* cw = nullptr;
    void release() {
      if (cw) {
        cw->srCreatingVirtSwap.fetch_sub(1u, std::memory_order_acq_rel);
        cwDetach(cw);
        cw = nullptr;
      }
    }
    ~SrCreatingVirtGuard() { release(); }
  } virtCreateGuard;
  if (wantUpscale) {
    if (VelaClockworkShm* cw = cwAttachOrCreate()) {
      cw->srCreatingVirtSwap.fetch_add(1u, std::memory_order_acq_rel);
      virtCreateGuard.cw = cw;
    }
  }
  VkResult r = d->createSwapchain(dev, &modCI, pA, pSC);
  if (r != VK_SUCCESS && wantUpscale && (addedStorage || addedMutable)) {
    addedStorage = false;
    modCI.imageUsage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
    if (addedMutable) {
      modCI.flags &= ~VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
      addedMutable = false;
    }
    modCI.pNext = pCI->pNext;
    r = d->createSwapchain(dev, &modCI, pA, pSC);
  }
  virtCreateGuard.release();
  if (r != VK_SUCCESS && wantUpscale) {
    /* Fallback to original createInfo if surface rejected 2x extent */
    LOGF("createSwapchain %ux%u rejected (rc=%d) -> fallback to %ux%u", outW, outH, (int)r, inW, inH);
    wantUpscale = false;
    r = d->createSwapchain(dev, pCI, pA, pSC);
  }
  if (r == VK_SUCCESS && wantUpscale) {
    auto s = std::make_shared<SwapState>();
    s->ownerDev = d;
    s->sc = *pSC; s->surface = pCI->surface; s->isGamescopeUpscaled = isGamescope;
    s->fmt = pCI->imageFormat; s->colorSpace = pCI->imageColorSpace; s->isHdr10Pq = isHdr10Pq; s->isScRgb = isScRgb;
    s->inW = inW; s->inH = inH; s->outW = outW; s->outH = outH;
    s->overrideInH = (overrideInH > 0 && overrideInH < inH) ? overrideInH : 0;
    s->sameExtentOverride = useInResOverride;
    s->swapHasStorage = addedStorage || ((pCI->imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) != 0);
    s->swapHasMutable = addedMutable || ((pCI->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) != 0);
    s->swapFmtListHasUnorm = fmtListHasUnorm;
    uint32_t cnt = 0; d->getSwapchainImages(dev, *pSC, &cnt, nullptr);
    s->realImgs.resize(cnt); d->getSwapchainImages(dev, *pSC, &cnt, s->realImgs.data());
    if (!initSwapNpu(d, s.get(), pCI)) {
      bool liveOff = !s->srEnabled;
      uint64_t offStamp = s->liveStamp;
      teardownSwapState(d, s.get());
      d->destroySwapchain(dev, *pSC, pA);
      *pSC = VK_NULL_HANDLE;
      VkSwapchainCreateInfoKHR fallbackCI = *pCI;
      fallbackCI.oldSwapchain = VK_NULL_HANDLE;
      r = d->createSwapchain(dev, &fallbackCI, pA, pSC);
      if (liveOff) {
        standbyOff = true;
        if (useInResOverride) {
          canUpscaleRes = false;
          canEnhanceNative = (inW >= 1280u && inH >= 720u &&
                              (targetOutW == inW || targetOutW == 0u) && (targetOutH == inH || targetOutH == 0u));
        }
        initLiveStamp = offStamp;
      } else {
        npuInitFailed = true;
      }
      wantUpscale = false;
    } else {
      std::lock_guard<std::mutex> lk(gMu);
      gSwap[*pSC] = s;
    }
  }
  if (r == VK_SUCCESS && (!wantUpscale || npuInitFailed) && inW >= 320 && inH >= 180) {
    if (!livePath.empty()) {
      auto ps = std::make_shared<PassSwap>();
      ps->ownerDev = d;
      ps->inW = inW; ps->inH = inH;
      ps->targetOutW = targetOutW; ps->targetOutH = targetOutH;
      ps->fmt = pCI->imageFormat;
      ps->colorSpace = pCI->imageColorSpace;
      ps->isHdrFloat = isHdrFloat;
      ps->canUpscaleRes = canUpscaleRes && !npuInitFailed && !isHdrFloat;
      ps->canOverrideRes = !isHdrFloat && fmtBlitOk && inW >= 640u && inW <= 3840u && inH >= 540u && inH <= 2160u;
      ps->canEnhance = !isHdrFloat && fmtBlitOk && canEnhanceNative;
      ps->lastTriedOvH = (overrideInH > 0 && npuInitFailed) ? overrideInH : 0u;
      ps->implicitStandby = implicitStandby;
      ps->livePath = livePath;
      ps->liveStamp = initLiveStamp;
      if (standbyOff) {
        ps->state = "standby_off";
        ps->outW = inW; ps->outH = inH;
      } else if (isHdrFloat) {
        ps->state = "hdr_bypass";
        ps->outW = inW; ps->outH = inH;
      } else if (npuInitFailed) {
        ps->state = "npu_err";
        ps->outW = inW; ps->outH = inH;
      } else if (isValidInput) {
        ps->state = "surf_cap";
        ps->outW = (maxW > 0 && maxW < 16384) ? maxW : surfW;
        ps->outH = (maxH > 0 && maxH < 16384) ? maxH : surfH;
      } else {
        ps->state = "idle_res";
        ps->outW = inW; ps->outH = inH;
      }
      ps->statusPath = statusPathFromLive(livePath);
      ps->lastStatusWrite = now_ms();
      bool hasActive = false;
      {
        std::lock_guard<std::mutex> lk(gMu);
        gPassSwap[*pSC] = ps;
        hasActive = !gSwap.empty();
      }
      if (!hasActive && ps->state != "standby_off") {
        writeSrStatus(ps->statusPath, ps->state.c_str(), "off", ps->inW, ps->inH, ps->outW, ps->outH, 0.0, "");
      } else if (!hasActive && !implicitStandby && ps->state == "standby_off" && !ps->statusPath.empty()) {
        unlink(ps->statusPath.c_str());
      }
    }
  }
  return r;
}

static VKAPI_ATTR void VKAPI_CALL vl_DestroySwapchain(VkDevice dev, VkSwapchainKHR sc, const VkAllocationCallbacks* pA) {
  DevData* d = nullptr; std::shared_ptr<SwapState> s; std::shared_ptr<PassSwap> ps; bool noMoreSwaps = false;
  {
    std::lock_guard<std::mutex> lk(gMu);
    d = gDev[dispKey(dev)];
    auto it = gSwap.find(sc);
    if (it != gSwap.end()) { s = it->second; gSwap.erase(it); }
    auto pit = gPassSwap.find(sc);
    if (pit != gPassSwap.end()) { ps = pit->second; gPassSwap.erase(pit); }
    noMoreSwaps = gSwap.empty() && gPassSwap.empty();
  }
  if (s) {
    if (noMoreSwaps && !s->statusPath.empty()) unlink(s->statusPath.c_str());
    teardownSwapState(d, s.get());
  }
  if (ps) {
    if (ps->sentOod && d && d->devWaitIdle) {
      d->devWaitIdle(d->dev);
    }
    if (noMoreSwaps && !ps->statusPath.empty()) unlink(ps->statusPath.c_str());
  }
  if (d && d->destroySwapchain) d->destroySwapchain(dev, sc, pA);
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_GetSwapchainImages(VkDevice dev, VkSwapchainKHR sc, uint32_t* cnt, VkImage* imgs) {
  DevData* d = nullptr; std::shared_ptr<SwapState> s;
  { std::lock_guard<std::mutex> lk(gMu); d = gDev[dispKey(dev)]; auto it = gSwap.find(sc); if (it != gSwap.end()) s = it->second; }
  if (s && s->active) {
    std::lock_guard<std::mutex> opLk(s->opMu);
    if (s->active) {
      uint32_t n = (uint32_t)s->virtImgs.size();
      if (!imgs) { *cnt = n; return VK_SUCCESS; }
      uint32_t w = *cnt < n ? *cnt : n;
      for (uint32_t i = 0; i < w; i++) imgs[i] = s->virtImgs[i];
      *cnt = w;
      return w < n ? VK_INCOMPLETE : VK_SUCCESS;
    }
  }
  return d->getSwapchainImages(dev, sc, cnt, imgs);
}

static bool isExpectedSuboptimal(DevData* d, SwapState* s) {
  if (!s || !s->surface || !d || !d->id || !d->id->getSurfCaps) return s && s->isGamescopeUpscaled;
  double now = now_ms();
  if (now - s->lastSuboptCheckMs < 200.0) return s->lastSuboptExpected;
  s->lastSuboptCheckMs = now;
  VkSurfaceCapabilitiesKHR caps{};
  if (d->id->getSurfCaps(d->pdev, s->surface, &caps) != VK_SUCCESS) {
    s->lastSuboptExpected = s->isGamescopeUpscaled;
    return s->lastSuboptExpected;
  }
  uint32_t cw = caps.currentExtent.width, ch = caps.currentExtent.height;
  bool sizeUnchanged = (cw == 0xFFFFFFFFu) ||
                       (cw == s->outW && ch == s->outH) ||
                       (s->isGamescopeUpscaled && cw == s->inW && ch == s->inH);
  s->lastSuboptExpected = sizeUnchanged;
  return sizeUnchanged;
}

static VkResult handleAcquireResult(DevData* d, SwapState* s, VkResult r, uint32_t* pIdx, const char* fnName) {
  if (!s || !s->active || r == VK_SUCCESS) return r;
  if (r == VK_SUBOPTIMAL_KHR) {
    if (isExpectedSuboptimal(d, s)) {
      if (!s->loggedSuboptimal) {
        s->loggedSuboptimal = true;
        LOGF("%s VK_SUBOPTIMAL_KHR (expected extent/transform match %ux%u->%ux%u; suppressing further per-frame logs)",
             fnName, s->inW, s->inH, s->outW, s->outH);
      }
      return VK_SUCCESS;
    }
    if (!s->loggedSuboptimal) {
      s->loggedSuboptimal = true;
      LOGF("%s VK_SUBOPTIMAL_KHR (surface resized -> propagating to app)", fnName);
    }
    return VK_SUBOPTIMAL_KHR;
  }
  if (r < 0) {
    double now = now_ms();
    if (s->acqErrLogCount < 3 || (now - s->lastAcqErrLogMs) >= 5000.0) {
      s->acqErrLogCount++;
      s->lastAcqErrLogMs = now;
      LOGF("%s error rc=%d (idx=%u)", fnName, (int)r, pIdx ? *pIdx : 999u);
    }
  }
  return r;
}

static void mapAcquiredIndexToVirt(DevData* d, SwapState* s, VkResult r, uint32_t* pIdx) {
  if (!s || !s->active || !pIdx) return;
  if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return;
  int needPackSl = -1, needUnpSl = -1;
  uint64_t needPackGen = 0ULL, needUnpGen = 0ULL;
  uint32_t chosen = 0u;
  uint32_t realIdx = *pIdx;
  uint32_t nVirt = 0u;
  {
    std::lock_guard<std::mutex> alk(s->acqMu);
    nVirt = (uint32_t)s->virtToReal.size();
    if (nVirt == 0 || nVirt >= s->realImgs.size()) return;
    chosen = s->virtCursor % nVirt;
    bool foundIdle = false;
    for (uint32_t k = 0; k < nVirt; k++) {
      uint32_t cand = (s->virtCursor + k) % nVirt;
      if (s->virtBusy[cand]) continue;
      int ps = (cand < s->virtPackSlot.size()) ? s->virtPackSlot[cand] : -1;
      uint64_t pg = (cand < s->virtPackGen.size()) ? s->virtPackGen[cand] : 0ULL;
      int us = (cand < s->virtUnpackSlot.size()) ? s->virtUnpackSlot[cand] : -1;
      uint64_t ug = (cand < s->virtUnpackGen.size()) ? s->virtUnpackGen[cand] : 0ULL;
      bool pOk = (ps < 0 || ps >= 2 || s->packDoneGen[ps].load(std::memory_order_acquire) >= pg);
      bool uOk = (us < 0 || us >= 2 || s->unpackDoneGen[us].load(std::memory_order_acquire) >= ug);
      if (pOk && uOk) { chosen = cand; foundIdle = true; break; }
    }
    if (!foundIdle) {
      for (uint32_t k = 0; k < nVirt; k++) {
        uint32_t cand = (s->virtCursor + k) % nVirt;
        if (!s->virtBusy[cand]) { chosen = cand; break; }
      }
    }
    needPackSl = (chosen < s->virtPackSlot.size()) ? s->virtPackSlot[chosen] : -1;
    needPackGen = (chosen < s->virtPackGen.size()) ? s->virtPackGen[chosen] : 0ULL;
    needUnpSl = (chosen < s->virtUnpackSlot.size()) ? s->virtUnpackSlot[chosen] : -1;
    needUnpGen = (chosen < s->virtUnpackGen.size()) ? s->virtUnpackGen[chosen] : 0ULL;
    s->virtBusy[chosen] = true;
    s->virtToReal[chosen] = realIdx;
    s->virtCursor = (chosen + 1u) % nVirt;
  }
  bool waitPack = (needPackSl >= 0 && needPackSl < 2 &&
                   s->packDoneGen[needPackSl].load(std::memory_order_acquire) < needPackGen);
  bool waitUnp = (needUnpSl >= 0 && needUnpSl < 2 &&
                  s->unpackDoneGen[needUnpSl].load(std::memory_order_acquire) < needUnpGen);
  if ((waitPack || waitUnp) && d && d->waitFences) {
    std::lock_guard<std::mutex> opLk(s->opMu);
    if (s->active) {
      if (waitPack && s->fencePack[needPackSl] != VK_NULL_HANDLE &&
          s->packDoneGen[needPackSl].load(std::memory_order_acquire) < needPackGen) {
        if (d->waitFences(d->dev, 1, &s->fencePack[needPackSl], VK_TRUE, 1000000000ULL) == VK_SUCCESS) {
          advanceAtomicMax(s->packDoneGen[needPackSl], needPackGen);
        }
      }
      if (waitUnp && s->fenceUnpack[needUnpSl] != VK_NULL_HANDLE &&
          s->unpackDoneGen[needUnpSl].load(std::memory_order_acquire) < needUnpGen) {
        if (d->waitFences(d->dev, 1, &s->fenceUnpack[needUnpSl], VK_TRUE, 1000000000ULL) == VK_SUCCESS) {
          advanceAtomicMax(s->unpackDoneGen[needUnpSl], needUnpGen);
        }
      }
    }
  }
  if (s->dbgLog && !s->loggedFrame0) {
    LOGF("Frame0 acquire map: realIdx=%u -> virtIdx=%u (nVirt=%u nReal=%zu rc=%d)",
         realIdx, chosen, nVirt, s->realImgs.size(), (int)r);
  }
  *pIdx = chosen;
}

struct VelaReleaseSwapchainImagesInfo {
  VkStructureType sType;
  const void* pNext;
  VkSwapchainKHR swapchain;
  uint32_t imageIndexCount;
  const uint32_t* pImageIndices;
};

static VkResult vl_ReleaseSwapchainImagesImpl(VkDevice dev, const void* pReleaseInfoPtr, bool isKhr) {
  DevData* d = nullptr;
  std::shared_ptr<SwapState> s;
  const auto* pInfo = (const VelaReleaseSwapchainImagesInfo*)pReleaseInfoPtr;
  {
    std::lock_guard<std::mutex> lk(gMu);
    d = gDev[dispKey(dev)];
    if (pInfo) {
      auto it = gSwap.find(pInfo->swapchain);
      if (it != gSwap.end()) s = it->second;
    }
  }
  auto fn = (d ? (isKhr ? d->releaseSwapchainImagesKhr : d->releaseSwapchainImagesExt) : nullptr);
  if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
  if (!s || !s->active || !pInfo || pInfo->imageIndexCount == 0 || !pInfo->pImageIndices) {
    return fn(dev, pReleaseInfoPtr);
  }
  if (s->virtImgs.size() >= s->realImgs.size()) {
    return fn(dev, pReleaseInfoPtr);
  }
  std::vector<uint32_t> realIndices(pInfo->imageIndexCount);
  {
    std::lock_guard<std::mutex> alk(s->acqMu);
    for (uint32_t i = 0; i < pInfo->imageIndexCount; i++) {
      uint32_t vIdx = pInfo->pImageIndices[i];
      if (vIdx < s->virtToReal.size()) {
        realIndices[i] = s->virtToReal[vIdx];
        s->virtBusy[vIdx] = false;
      } else {
        realIndices[i] = vIdx;
      }
      if (s->dbgLog && !s->loggedFrame0) {
        LOGF("Frame0 release%s: virtIdx=%u -> realIdx=%u", isKhr ? "KHR" : "EXT", vIdx, realIndices[i]);
      }
    }
  }
  VelaReleaseSwapchainImagesInfo localInfo = *pInfo;
  localInfo.pImageIndices = realIndices.data();
  return fn(dev, &localInfo);
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_ReleaseSwapchainImagesExt(VkDevice dev, const void* pReleaseInfo) {
  return vl_ReleaseSwapchainImagesImpl(dev, pReleaseInfo, false);
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_ReleaseSwapchainImagesKhr(VkDevice dev, const void* pReleaseInfo) {
  return vl_ReleaseSwapchainImagesImpl(dev, pReleaseInfo, true);
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_AcquireNextImage(VkDevice dev, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* pIdx) {
  DevData* d = nullptr; std::shared_ptr<SwapState> s;
  {
    std::lock_guard<std::mutex> lk(gMu);
    d = gDev[dispKey(dev)];
    auto it = gSwap.find(sc);
    if (it != gSwap.end()) s = it->second;
  }
  VkResult r = d->acquireNextImage(dev, sc, timeout, sem, fence, pIdx);
  if (s) {
    mapAcquiredIndexToVirt(d, s.get(), r, pIdx);
    return handleAcquireResult(d, s.get(), r, pIdx, "acquireNextImage");
  }
  return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_AcquireNextImage2(VkDevice dev, const VkAcquireNextImageInfoKHR* pInfo, uint32_t* pIdx) {
  DevData* d = nullptr; std::shared_ptr<SwapState> s;
  {
    std::lock_guard<std::mutex> lk(gMu);
    d = gDev[dispKey(dev)];
    if (pInfo) {
      auto it = gSwap.find(pInfo->swapchain);
      if (it != gSwap.end()) s = it->second;
    }
  }
  VkResult r = d->acquireNextImage2(dev, pInfo, pIdx);
  if (s) {
    mapAcquiredIndexToVirt(d, s.get(), r, pIdx);
    return handleAcquireResult(d, s.get(), r, pIdx, "acquireNextImage2");
  }
  return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_QueuePresent(VkQueue q, const VkPresentInfoKHR* pPI) {
  DevData* d = nullptr; std::shared_ptr<SwapState> sSp; std::shared_ptr<PassSwap> psSp; bool anyActive = false;
  {
    std::lock_guard<std::mutex> lk(gMu);
    d = gDev[dispKey(q)];
    anyActive = !gSwap.empty();
    if (pPI->swapchainCount >= 1) {
      auto it = gSwap.find(pPI->pSwapchains[0]);
      if (it != gSwap.end()) sSp = it->second;
      else {
        auto pit = gPassSwap.find(pPI->pSwapchains[0]);
        if (pit != gPassSwap.end()) psSp = pit->second;
      }
    }
  }
  std::unique_lock<std::mutex> opLk;
  SwapState* s = nullptr;
  if (sSp) {
    opLk = std::unique_lock<std::mutex>(sSp->opMu);
    if (sSp->active) s = sSp.get();
    else opLk.unlock();
  }
  PassSwap* ps = psSp.get();
  if (!s || !s->active || pPI->swapchainCount != 1) {
    bool triggerOod = false;
    if (ps && !anyActive) {
      double now = now_ms();
      if (!ps->livePath.empty() && (now - ps->lastLivePoll) >= 400.0) {
        ps->lastLivePoll = now;
        struct stat st{};
        if (stat(ps->livePath.c_str(), &st) == 0) {
          uint64_t stamp = ((uint64_t)st.st_mtim.tv_sec * 1000000000ULL + (uint64_t)st.st_mtim.tv_nsec) ^ ((uint64_t)st.st_size << 1);
          if (stamp != ps->liveStamp) {
            ps->liveStamp = stamp;
            LiveCfg lc = readLiveCfg(ps->livePath);
            std::string nm = normalizeSrModel(lc.sr);
            bool srOn = (!nm.empty() && nm != "off");
            uint32_t wantOvH = 0;
            if (const char* ire = getenv("VELA_NPUSR_IN_RES"); ire && ire[0]) wantOvH = parseInResHeight(ire);
            bool ovSpec = false;
            uint32_t liveOvH = parseInResHeight(lc.inRes, &ovSpec);
            if (ovSpec) wantOvH = liveOvH;
            bool ovAllowed = ps->canOverrideRes && sameExtentOverrideAllowed(ps->inW, ps->inH, wantOvH);
            bool enhanceOk = (nm == "enhance" && ps->canEnhance);
            bool is900PairPs = is900To1080Dims(ps->inW, ps->inH, ps->targetOutW, ps->targetOutH, 0u);
            bool needNpuDaemon = (nm != "enhance") && (ovAllowed || !is900PairPs);
            if (srOn && ps->state == "standby_off") {
              if (ps->isHdrFloat) {
                logHdrFloatBypass(ps->fmt, ps->colorSpace, ps->inW, ps->inH);
                ps->state = "hdr_bypass";
                ps->lastStatusWrite = now;
                if (!ps->statusPath.empty()) {
                  writeSrStatus(ps->statusPath, ps->state.c_str(), "off", ps->inW, ps->inH, ps->outW, ps->outH, 0.0, "");
                }
              } else if ((ps->canUpscaleRes || ovAllowed || enhanceOk) && !ps->sentOod) {
                if (!needNpuDaemon || isNpuDaemonListening()) {
                  ps->sentOod = true;
                  if (ovAllowed && !ps->canUpscaleRes) ps->lastTriedOvH = wantOvH;
                  triggerOod = true;
                  if (enhanceOk) {
                    LOGF("ZERO-RESTART LIVE ENHANCE (%ux%u native AA): requesting swapchain recreate", ps->inW, ps->inH);
                  } else if (ovAllowed && !ps->canUpscaleRes) {
                    LOGF("ZERO-RESTART LIVE ON + IN_RES (%s, %up on %ux%u): requesting swapchain recreate",
                         nm.c_str(), wantOvH, ps->inW, ps->inH);
                  } else {
                    LOGF("ZERO-RESTART LIVE ON (%s): requesting swapchain recreate %ux%u -> %ux%u",
                         nm.c_str(), ps->inW, ps->inH, ps->targetOutW, ps->targetOutH);
                  }
                } else {
                  logNpuDaemonDown();
                  ps->state = "npu_err";
                  ps->lastStatusWrite = now;
                  if (!ps->statusPath.empty()) {
                    writeSrStatus(ps->statusPath, ps->state.c_str(), "off", ps->inW, ps->inH, ps->outW, ps->outH, 0.0, "");
                  }
                }
              } else {
                ps->state = "idle_res";
                ps->lastStatusWrite = now;
                if (!ps->statusPath.empty()) {
                  writeSrStatus(ps->statusPath, ps->state.c_str(), "off", ps->inW, ps->inH, ps->outW, ps->outH, 0.0, "");
                }
              }
            } else if (srOn && ps->state != "standby_off") {
              if (enhanceOk && !ps->sentOod) {
                ps->sentOod = true;
                triggerOod = true;
                LOGF("ZERO-RESTART LIVE ENHANCE (%ux%u native AA): requesting swapchain recreate", ps->inW, ps->inH);
              } else if (ovAllowed && !ps->sentOod && wantOvH != ps->lastTriedOvH) {
                if (isNpuDaemonListening()) {
                  ps->sentOod = true;
                  ps->lastTriedOvH = wantOvH;
                  triggerOod = true;
                  LOGF("ZERO-RESTART IN_RES OVERRIDE (%up on %ux%u): requesting swapchain recreate",
                       wantOvH, ps->inW, ps->inH);
                } else {
                  logNpuDaemonDown();
                  ps->state = "npu_err";
                  ps->lastStatusWrite = now;
                  if (!ps->statusPath.empty()) {
                    writeSrStatus(ps->statusPath, ps->state.c_str(), "off", ps->inW, ps->inH, ps->outW, ps->outH, 0.0, "");
                  }
                }
              } else if (!ovAllowed && wantOvH == 0 && ps->lastTriedOvH != 0) {
                ps->lastTriedOvH = 0;
                ps->sentOod = false;
              }
            } else if (!srOn && (ps->implicitStandby || nm == "off") && ps->state != "standby_off") {
              ps->state = "standby_off";
              ps->sentOod = false;
              ps->lastTriedOvH = 0;
              if (!ps->statusPath.empty()) unlink(ps->statusPath.c_str());
            } else if (!srOn && (wantOvH == 0 || nm == "off")) {
              ps->sentOod = false;
              ps->lastTriedOvH = 0;
            }
          }
        } else if (ps->implicitStandby && ps->state != "standby_off") {
          ps->liveStamp = 0;
          ps->state = "standby_off";
          ps->sentOod = false;
          ps->lastTriedOvH = 0;
          if (!ps->statusPath.empty()) unlink(ps->statusPath.c_str());
        }
      }
      if (!triggerOod && ps->state != "standby_off" && !ps->statusPath.empty() && (now - ps->lastStatusWrite) >= 1000.0) {
        ps->lastStatusWrite = now;
        writeSrStatus(ps->statusPath, ps->state.c_str(), "off", ps->inW, ps->inH, ps->outW, ps->outH, 0.0, "");
      }
    }
    VkResult pr = d->queuePresent(q, pPI);
    if (triggerOod && (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR)) {
      if (d && d->devWaitIdle) d->devWaitIdle(d->dev);
      if (pPI->pResults && pPI->swapchainCount >= 1) pPI->pResults[0] = VK_ERROR_OUT_OF_DATE_KHR;
      return VK_ERROR_OUT_OF_DATE_KHR;
    }
    return pr;
  }

  uint32_t vIdx = pPI->pImageIndices[0];
  uint32_t idx = vIdx;
  bool isVirtMapped = (s->virtImgs.size() < s->realImgs.size());
  if (isVirtMapped) {
    std::lock_guard<std::mutex> alk(s->acqMu);
    if (vIdx < s->virtToReal.size()) {
      idx = s->virtToReal[vIdx];
    }
  }
  if (vIdx >= s->virtImgs.size() || idx >= s->realImgs.size()) {
    if (isVirtMapped && vIdx < s->virtBusy.size()) {
      std::lock_guard<std::mutex> alk(s->acqMu);
      s->virtBusy[vIdx] = false;
    }
    LOGF("queuePresent OOB index vIdx=%u (nVirt=%zu) idx=%u (nReal=%zu) -> passthrough",
         vIdx, s->virtImgs.size(), idx, s->realImgs.size());
    return d->queuePresent(q, pPI);
  }
  struct VirtBusyReleaseGuard {
    SwapState* s = nullptr;
    uint32_t vIdx = 0;
    bool active = false;
    void release() {
      if (active && s) {
        active = false;
        std::lock_guard<std::mutex> alk(s->acqMu);
        if (vIdx < s->virtBusy.size()) s->virtBusy[vIdx] = false;
      }
    }
    ~VirtBusyReleaseGuard() { release(); }
  } virtRelease{s, vIdx, isVirtMapped};
  auto recordVirtReaderPack = [&](int sl, uint64_t g) {
    if (!isVirtMapped) return;
    std::lock_guard<std::mutex> alk(s->acqMu);
    if (vIdx < s->virtPackSlot.size()) {
      s->virtPackSlot[vIdx] = sl;
      s->virtPackGen[vIdx] = g;
    }
  };
  auto recordVirtReaderUnpack = [&](int pSlot, uint64_t g) {
    if (!isVirtMapped) return;
    std::lock_guard<std::mutex> alk(s->acqMu);
    if (vIdx < s->virtUnpackSlot.size()) {
      s->virtUnpackSlot[vIdx] = pSlot;
      s->virtUnpackGen[vIdx] = g;
    }
  };
  if (!s->loggedFrame0) {
    s->loggedFrame0 = true;
    if (s->dbgLog) {
      LOGF("Frame0 present entered: vIdx=%u rIdx=%u %ux%u->%ux%u srEnabled=%d",
           vIdx, idx, s->inW, s->inH, s->outW, s->outH, (int)s->srEnabled);
    }
  }
  VkImage vImg = s->virtImgs[vIdx];
  VkImage rImg = s->realImgs[idx];

  /* Poll live toggle file (ON/OFF bilinear bypass, or Performance<->Ultra hot-swap) */
  if (s->liveMode) {
    double now = now_ms();
    if (now - s->lastLivePoll >= 150.0) {
      s->lastLivePoll = now;
      struct stat st{};
      if (stat(s->livePath.c_str(), &st) == 0) {
        uint64_t stamp = ((uint64_t)st.st_mtim.tv_sec * 1000000000ULL + (uint64_t)st.st_mtim.tv_nsec) ^ ((uint64_t)st.st_size << 1);
        if (stamp != s->liveStamp) {
          s->liveStamp = stamp;
          s->retryBackoffMs = 2000.0;
          s->nextRetryMs = 0.0;
          LiveCfg lc = readLiveCfg(s->livePath);
          if (lc.sharp >= 0 && lc.sharp != s->rcas) {
            s->rcas = lc.sharp;
            s->rcasExplicit = true;
            LOGF("LIVE SHARP %d", s->rcas);
          }
          if (lc.compare >= 0 && lc.compare != s->compareSplit) {
            s->compareSplit = lc.compare;
            LOGF("LIVE COMPARE %d%%", s->compareSplit);
          }
          if (lc.deblock >= 0 && lc.deblock != s->streamDeblock) {
            s->streamDeblock = lc.deblock;
            LOGF("LIVE DEBLOCK %d", s->streamDeblock);
          }
          if (lc.edgeAA >= 0 && lc.edgeAA != s->edgeAA) {
            int wantEa = lc.edgeAA;
            if (s->hasNpuPipe && wantEa >= 2 && !s->postAaInited) {
              waitSrAsync(s);
              if (d->devWaitIdle) d->devWaitIdle(d->dev);
              s->packInFlight[0] = s->packInFlight[1] = false;
              s->unpackInFlight[0] = s->unpackInFlight[1] = false;
              if (!initPostAaResources(d, s)) wantEa = 1;
            }
            s->edgeAA = wantEa;
            s->preAA = (s->edgeAA >= 1) ? 1 : 0;
            s->edgeAAExplicit = true;
            s->preAAExplicit = true;
            if (!s->rcasExplicit) s->rcas = (s->edgeAA >= 2) ? 0 : 2;
            LOGF("LIVE EDGEAA %d (preAA=%d postAA=%d rcas=%d)", s->edgeAA, s->preAA, (int)(s->edgeAA >= 2 && s->postAaInited), s->rcas);
          } else if (lc.preAA >= 0 && lc.preAA != s->preAA) {
            s->preAA = lc.preAA;
            s->edgeAA = lc.preAA ? 1 : 0;
            s->preAAExplicit = true;
            s->edgeAAExplicit = true;
            LOGF("LIVE PREAA %s (effective=%d while temporal=%d, %ux%u -> %ux%u)",
                 s->preAA ? "ON" : "OFF", s->temporalEnabled ? 0 : s->preAA, (int)s->temporalEnabled,
                 s->inW, s->inH, s->outW, s->outH);
          }
          if (lc.temporalAlpha >= 0.05f && lc.temporalAlpha != s->temporalAlpha) {
            s->temporalAlpha = lc.temporalAlpha;
            LOGF("LIVE TEMPORAL_ALPHA %.2f", s->temporalAlpha);
          }
          if (lc.flowMode >= 0 && lc.flowMode != s->flowMode) {
            s->flowMode = lc.flowMode;
            resetTemporalHistory(s);
            LOGF("LIVE FLOW_MODE %s", flowModeName(s->flowMode));
          }
          if (lc.temporal >= 0 && (lc.temporal != 0) != s->temporalEnabled) {
            bool wantTemp = (lc.temporal != 0);
            waitSrAsync(s);
            if (d->devWaitIdle) d->devWaitIdle(d->dev);
            s->packInFlight[0] = s->packInFlight[1] = false;
            s->unpackInFlight[0] = s->unpackInFlight[1] = false;
            s->flowInFlight[0] = s->flowInFlight[1] = false;
            resetTemporalHistory(s);
            if (wantTemp) {
              if (s->temporalInited || initTemporalResources(d, s)) {
                s->temporalEnabled = true;
                LOGF("LIVE TEMPORAL v2 ON (gpu-lk=%ux%u mode=%s fused=%d preAA=0 alpha=%.2f)",
                     s->pyrW[0], s->pyrH[0], flowModeName(s->flowMode), (int)(s->isD2s2 || s->isD2s3), s->temporalAlpha);
              } else {
                LOGF("LIVE TEMPORAL ON failed -> staying spatial-only");
                s->temporalEnabled = false;
              }
            } else {
              s->temporalEnabled = false;
              LOGF("LIVE TEMPORAL OFF (spatial preAA=%d)", s->preAA);
            }
          }
          bool liveSrOff = (!lc.sr.empty() && normalizeSrModel(lc.sr) == "off");
          if (!liveSrOff && (!lc.inRes.empty() || s->overrideInH > 0)) {
            bool ovSpec = false;
            uint32_t newOvH = parseInResHeight(lc.inRes, &ovSpec);
            if (!ovSpec) {
              if (const char* ire = getenv("VELA_NPUSR_IN_RES"); ire && ire[0]) newOvH = parseInResHeight(ire);
              else newOvH = 0;
            }
            if (newOvH >= s->inH) newOvH = 0;
            if (s->sameExtentOverride && !sameExtentOverrideAllowed(s->inW, s->inH, newOvH)) {
              if (!s->wantRecreateToPass) {
                s->overrideInH = 0;
                s->wantRecreateToPass = true;
                s->pendingGraphReload = false;
                waitSrAsync(s);
                s->srHasOutput = false;
                s->npuSlot = 0;
                resetTemporalHistory(s);
                s->srEnabled = false;
                s->wroteBypassStatus = false;
                if (s->npu) {
                  if (d->devWaitIdle) d->devWaitIdle(d->dev);
                  s->packInFlight[0] = s->packInFlight[1] = false;
                  s->unpackInFlight[0] = s->unpackInFlight[1] = false;
                  s->flowInFlight[0] = s->flowInFlight[1] = false;
                  fsr4npu_close(s->npu);
                  s->npu = nullptr;
                  s->npuDisconnected = s->hasNpuPipe;
                }
                LOGF("LIVE IN_RES AUTO on same-extent override %ux%u -> requesting recreate back to passthrough", s->inW, s->inH);
              }
            } else {
              if (s->wantRecreateToPass && !s->sentRecreateOod) {
                s->wantRecreateToPass = false;
                s->srEnabled = true;
              }
              if (newOvH != s->overrideInH) {
                s->overrideInH = newOvH;
                if (!s->hasNpuPipe && newOvH > 0 && s->srEnabled && s->srModel != "enhance" && s->inW < s->outW && s->inH < s->outH) {
                  s->wantRecreateToNpu = true;
                  LOGF("LIVE IN_RES OVERRIDE -> %up (on %ux%u -> %ux%u): requesting recreate for NPU pipeline", newOvH, s->inW, s->inH, s->outW, s->outH);
                } else {
                  s->pendingGraphReload = true;
                  LOGF("LIVE IN_RES OVERRIDE -> %up (on %ux%u -> %ux%u)", newOvH, s->inW, s->inH, s->outW, s->outH);
                }
              }
            }
          }
          if (!s->wantRecreateToPass && !s->wantRecreateToNpu && !lc.sr.empty()) {
            std::string nm = normalizeSrModel(lc.sr);
            bool newEn = (nm != "off" && !nm.empty());
            if (!newEn && s->inW == s->outW && s->inH == s->outH && !s->wantRecreateToPass) {
              s->wantRecreateToPass = true;
              s->pendingSrModel.clear();
              s->pendingGraphReload = false;
              waitSrAsync(s);
              s->srHasOutput = false;
              s->npuSlot = 0;
              resetTemporalHistory(s);
              s->srEnabled = false;
              s->wroteBypassStatus = false;
              if (s->npu) {
                if (d->devWaitIdle) d->devWaitIdle(d->dev);
                s->packInFlight[0] = s->packInFlight[1] = false;
                s->unpackInFlight[0] = s->unpackInFlight[1] = false;
                s->flowInFlight[0] = s->flowInFlight[1] = false;
                fsr4npu_close(s->npu);
                s->npu = nullptr;
                s->npuDisconnected = s->hasNpuPipe;
              }
              LOGF("LIVE OFF on native %ux%u %s -> requesting recreate back to passthrough",
                   s->inW, s->inH, s->sameExtentOverride ? "same-extent override" : "enhance");
            } else if (newEn != s->srEnabled) {
              waitSrAsync(s);
              s->srHasOutput = false;
              s->npuSlot = 0;
              resetTemporalHistory(s);
              s->srEnabled = newEn;
              s->wroteBypassStatus = false;
              if (!newEn) {
                /* Disconnect s->npu on live sr=off so fsr4npud releases the slot & NPU power vote! */
                if (d->devWaitIdle) d->devWaitIdle(d->dev);
                s->packInFlight[0] = s->packInFlight[1] = false;
                s->unpackInFlight[0] = s->unpackInFlight[1] = false;
                s->flowInFlight[0] = s->flowInFlight[1] = false;
                if (s->npu) {
                  fsr4npu_close(s->npu);
                  s->npu = nullptr;
                }
                s->npuDisconnected = s->hasNpuPipe;
                s->nextRetryMs = 0.0;
                s->retryBackoffMs = 2000.0;
                LOGF("LIVE OFF (%ux%u -> %ux%u bilinear bypass, NPU disconnected)", s->inW, s->inH, s->outW, s->outH);
              } else {
                if (!nm.empty()) s->srModel = nm;
                s->nextRetryMs = 0.0;
                s->retryBackoffMs = 2000.0;
                LOGF("LIVE ON (%ux%u -> %ux%u %s)", s->inW, s->inH, s->outW, s->outH, ("@" + s->activeSock).c_str());
              }
            }
            if (newEn && nm == "enhance") {
              waitSrAsync(s);
              s->srHasOutput = false;
              s->pendingSrModel.clear();
              s->pendingGraphReload = false;
              s->srModel = "enhance";
              s->activeSock = (s->inW == s->outW && s->inH == s->outH) ? "enhance_0ms" : "ewa_jinc2_0ms";
              if (!s->edgeAAExplicit) {
                s->edgeAA = 0;
                s->preAA = 0;
                if (!s->rcasExplicit) s->rcas = 2;
              }
              if (s->temporalEnabled && (!s->temporalInited || !s->hasLegacySrCur || s->dsEnhanceToSrCur.empty())) {
                if (d->devWaitIdle) d->devWaitIdle(d->dev);
                s->packInFlight[0] = s->packInFlight[1] = false;
                s->unpackInFlight[0] = s->unpackInFlight[1] = false;
                s->flowInFlight[0] = s->flowInFlight[1] = false;
                destroyTemporalResources(d, s);
                if (!initTemporalResources(d, s)) s->temporalEnabled = false;
              }
              resetTemporalHistory(s);
              LOGF("LIVE SWITCH %ux%u -> %s (0ms NPU, temporal=%d edgeAA=%d)", s->inW, s->inH, s->activeSock.c_str(), (int)s->temporalEnabled, s->edgeAA);
            } else if (newEn && nm != s->srModel) {
              if (!s->hasNpuPipe) {
                if (s->inW < s->outW && s->inH < s->outH) {
                  s->wantRecreateToNpu = true;
                  s->srModel = nm;
                  LOGF("LIVE SWITCH %ux%u enhance -> %s: requesting recreate for NPU pipeline", s->inW, s->inH, nm.c_str());
                } else {
                  s->wantRecreateToPass = true;
                  s->srEnabled = false;
                }
              } else {
                s->pendingSrModel = nm;
              }
            } else {
              s->pendingSrModel.clear();
            }
            if (s->pendingSrModel.empty() && !s->pendingGraphReload && !s->statusPath.empty()) {
              uint32_t stW, stH; bool stOv;
              effectiveStatusIn(s, stW, stH, stOv);
              const char* md = !s->srEnabled ? "off" : s->srModel.c_str();
              writeSrStatus(s->statusPath, s->srEnabled ? "active" : "bypass", md, stW, stH, s->outW, s->outH, s->srLastNpuMs, s->activeSock, stOv, s->streamDeblock);
              s->lastStatusWrite = now;
            }
          }
        }
      }
      bool wantReload = s->hasNpuPipe && (s->pendingGraphReload || (!s->pendingSrModel.empty() && s->pendingSrModel != s->srModel));
      if (s->srEnabled && wantReload && now >= s->nextRetryMs) {
        std::string targetModel = !s->pendingSrModel.empty() ? s->pendingSrModel : s->srModel;
        std::string candSock;
        LiveProbeResult pr = probeLiveSrCandidate(s, targetModel, candSock);
        if (pr == LiveProbeResult::DaemonDown) {
          logNpuDaemonDown();
          advanceRetryBackoff(s, now);
        } else if (pr == LiveProbeResult::SameActive) {
          LOGF("LIVE SWITCH '%s' (ovInH=%u) resolves to active graph @%s -> keeping current graph",
               targetModel.c_str(), s->overrideInH, s->activeSock.c_str());
          s->srModel = targetModel;
          s->pendingSrModel.clear();
          s->pendingGraphReload = false;
          s->retryBackoffMs = 2000.0;
          s->nextRetryMs = 0.0;
          if (s->temporalInited && !fusedTemporalDsReady(s)) {
            waitSrAsync(s);
            if (d->devWaitIdle) d->devWaitIdle(d->dev);
            s->packInFlight[0] = s->packInFlight[1] = false;
            s->unpackInFlight[0] = s->unpackInFlight[1] = false;
            s->flowInFlight[0] = s->flowInFlight[1] = false;
            destroyTemporalResources(d, s);
            if (!initTemporalResources(d, s)) s->temporalEnabled = false;
            else rebindSrDescriptors(d, s);
          }
        } else if (pr == LiveProbeResult::NoCompatibleGraph) {
          LOGF("LIVE SWITCH '%s' (ovInH=%u) unavailable for %ux%u (no compatible graph listening) -> keeping @%s",
               targetModel.c_str(), s->overrideInH, s->netOutW, s->netOutH, s->activeSock.c_str());
          s->pendingSrModel.clear();
          s->pendingGraphReload = false;
          s->retryBackoffMs = 2000.0;
          s->nextRetryMs = 0.0;
        } else {
          waitSrAsync(s);
          s->srHasOutput = false;
          s->npuSlot = 0;
          resetTemporalHistory(s);
          if (d->devWaitIdle) d->devWaitIdle(d->dev);
          s->packInFlight[0] = s->packInFlight[1] = false;
          s->unpackInFlight[0] = s->unpackInFlight[1] = false;
          s->flowInFlight[0] = s->flowInFlight[1] = false;
          uint32_t oldNetInW = s->netInW;
          uint32_t oldNetInH = s->netInH;
          uint32_t oldNetOutW = s->netOutW;
          uint32_t oldNetOutH = s->netOutH;
          bool oldD2s2 = s->isD2s2;
          bool oldD2s3 = s->isD2s3;
          std::string ns;
          if (connectSrNpuBuf(d, s, targetModel, ns, true)) {
            s->pendingSrModel.clear();
            s->pendingGraphReload = false;
            s->npuDisconnected = false;
            s->srConsecFails.store(0, std::memory_order_relaxed);
            s->retryBackoffMs = 2000.0;
            s->nextRetryMs = 0.0;
            if (!s->edgeAAExplicit) {
              s->edgeAA = 0;
              s->preAA = 0;
              if (!s->rcasExplicit) s->rcas = 2;
            }
            if (oldNetOutW != s->netOutW || oldNetOutH != s->netOutH) {
              destroyPostAaResources(d, s);
            }
            if (s->edgeAA >= 2 && !s->postAaInited && !initPostAaResources(d, s)) {
              s->edgeAA = 1;
            }
            bool netInChanged = (oldNetInW != s->netInW || oldNetInH != s->netInH || oldD2s2 != s->isD2s2 || oldD2s3 != s->isD2s3);
            if (s->temporalInited && (netInChanged || !fusedTemporalDsReady(s) || (!s->isD2s2 && !s->isD2s3 && !s->hasLegacySrCur))) {
              destroyTemporalResources(d, s);
              if (!initTemporalResources(d, s)) s->temporalEnabled = false;
            }
            rebindSrDescriptors(d, s);
            saveDevPipeCache(d);
            LOGF("LIVE SWITCH %ux%u -> NPU(%ux%u->%ux%u) @%s (model=%s ovInH=%u s2d4=%d edgeAA=%d preAA=%d postAA=%d pp2=%d)",
                 s->inW, s->inH, s->netInW, s->netInH, s->netOutW, s->netOutH, ns.c_str(),
                 s->srModel.c_str(), s->overrideInH, (int)s->isS2d4, s->edgeAA, s->temporalEnabled ? 0 : s->preAA, (int)(!s->temporalEnabled && s->edgeAA >= 2 && s->postAaInited), (int)s->hasPp2);
          } else {
            advanceRetryBackoff(s, now_ms());
          }
        }
        if (!s->statusPath.empty()) {
          uint32_t stW, stH; bool stOv;
          effectiveStatusIn(s, stW, stH, stOv);
          const char* md = !s->srEnabled ? "off" : s->srModel.c_str();
          writeSrStatus(s->statusPath, s->srEnabled ? "active" : "bypass", md, stW, stH, s->outW, s->outH, s->srLastNpuMs, s->activeSock, stOv, s->streamDeblock);
          s->lastStatusWrite = now_ms();
        }
      }
    }
  }

  auto maskPresentRes = [&](VkResult pr, VkPresentInfoKHR* piPtr) -> VkResult {
    if (pr == VK_SUBOPTIMAL_KHR && isExpectedSuboptimal(d, s)) {
      pr = VK_SUCCESS;
      if (piPtr->pResults && piPtr->pResults[0] == VK_SUBOPTIMAL_KHR) piPtr->pResults[0] = VK_SUCCESS;
    }
    /* Gamescope WSI commits the upscaled 1080p buffer cleanly, then returns VK_ERROR_OUT_OF_DATE_KHR
     * solely because swapchain extent (1920x1080) != XWayland window size (960x540). Mask it ONLY when
     * the underlying surface is still at our virtual input size (inW x inH); pass through real resizes! */
    bool fgWantOod = (s->cw && s->cw->fgRecreatePending.load(std::memory_order_acquire) != 0 &&
                      s->cw->fgSwapchainHandle.load(std::memory_order_acquire) == (uint64_t)(uintptr_t)s->sc);
    if (!fgWantOod && pr == VK_ERROR_OUT_OF_DATE_KHR && s->isGamescopeUpscaled && (s->inW != s->outW || s->inH != s->outH) && s->surface && d->id && d->id->getSurfCaps) {
      VkSurfaceCapabilitiesKHR caps{};
      if (d->id->getSurfCaps(d->pdev, s->surface, &caps) == VK_SUCCESS &&
          caps.currentExtent.width == s->inW && caps.currentExtent.height == s->inH) {
        pr = VK_SUCCESS;
        if (piPtr->pResults && piPtr->pResults[0] == VK_ERROR_OUT_OF_DATE_KHR) piPtr->pResults[0] = VK_SUCCESS;
      }
    }
    return pr;
  };

  /* Ensure semDone[idx] and cbUnpack[p] are completely idle before reuse (eliminates WSI semaphore race) */
  auto waitUnpackSlotReady = [&](int pSlot) {
    if (s->unpackInFlight[pSlot]) {
      if (d->waitFences(d->dev, 1, &s->fenceUnpack[pSlot], VK_TRUE, 1000000000ULL) == VK_SUCCESS) {
        advanceAtomicMax(s->unpackDoneGen[pSlot], s->unpackSubmitGen[pSlot].load(std::memory_order_acquire));
      }
      s->unpackInFlight[pSlot] = false;
    }
    if (idx < s->imgLastParity.size()) {
      int lp = s->imgLastParity[idx];
      if (lp >= 0 && lp != pSlot && s->unpackInFlight[lp]) {
        if (d->waitFences(d->dev, 1, &s->fenceUnpack[lp], VK_TRUE, 1000000000ULL) == VK_SUCCESS) {
          advanceAtomicMax(s->unpackDoneGen[lp], s->unpackSubmitGen[lp].load(std::memory_order_acquire));
        }
        s->unpackInFlight[lp] = false;
      }
    }
  };

  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};

  /* Clean aspect-preserving GPU bilinear blit vImg -> rImg (used for live OFF bypass & dead-daemon fallback!) */
  auto submitFallbackBlit = [&](int pSlot, bool waitAppSems) {
    waitUnpackSlotReady(pSlot);
    d->resetFences(d->dev, 1, &s->fenceUnpack[pSlot]);
    d->resetCb(s->cbUnpack[pSlot], 0);
    d->beginCb(s->cbUnpack[pSlot], &bi);
    {
      VkImageMemoryBarrier pre[2] = {
        makeImgBar(vImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        makeImgBar(rImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   0, VK_ACCESS_TRANSFER_WRITE_BIT),
      };
      d->cmdBarrier(s->cbUnpack[pSlot], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre);
    }
    if (!s->dstRect.fullCover && d->cmdClearColorImage) {
      VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
      VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      d->cmdClearColorImage(s->cbUnpack[pSlot], rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
      imgBar(d, s->cbUnpack[pSlot], rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {(int32_t)s->inW, (int32_t)s->inH, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {s->dstRect.x0, s->dstRect.y0, 0};
    blit.dstOffsets[1] = {s->dstRect.x1, s->dstRect.y1, 1};
    d->cmdBlitImage(s->cbUnpack[pSlot], vImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    {
      VkImageMemoryBarrier post[2] = {
        makeImgBar(vImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_ACCESS_TRANSFER_READ_BIT, 0),
        makeImgBar(rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                   VK_ACCESS_TRANSFER_WRITE_BIT, 0),
      };
      d->cmdBarrier(s->cbUnpack[pSlot], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 2, post);
    }
    d->endCb(s->cbUnpack[pSlot]);

    VkPipelineStageFlags wStagesBuf[8];
    std::vector<VkPipelineStageFlags> wStagesHeap;
    const VkPipelineStageFlags* wStagesPtr = nullptr;
    uint32_t wCnt = 0;
    const VkSemaphore* wSems = nullptr;
    if (waitAppSems && pPI->waitSemaphoreCount > 0) {
      wCnt = pPI->waitSemaphoreCount;
      wSems = pPI->pWaitSemaphores;
      if (wCnt <= 8) {
        for (uint32_t wi = 0; wi < wCnt; wi++) wStagesBuf[wi] = VK_PIPELINE_STAGE_TRANSFER_BIT;
        wStagesPtr = wStagesBuf;
      } else {
        wStagesHeap.assign(wCnt, VK_PIPELINE_STAGE_TRANSFER_BIT);
        wStagesPtr = wStagesHeap.data();
      }
    }
    VkSemaphore sigSem = s->semDone[idx];
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, wCnt, wSems,
                    wStagesPtr, 1, &s->cbUnpack[pSlot], 1, &sigSem};
    d->queueSubmit(q, 1, &si, s->fenceUnpack[pSlot]);
    uint64_t ug = s->unpackSubmitGen[pSlot].fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
    recordVirtReaderUnpack(pSlot, ug);
    s->unpackInFlight[pSlot] = true;
    if (idx < s->imgLastParity.size()) s->imgLastParity[idx] = pSlot;
  };

  /* Auto-reconnect if NPU daemon restarted or dropped earlier */
  bool fgLive = isFgLiveActive(s);
  bool useGpuEnhance = (!s->hasNpuPipe) || (s->srModel == "enhance") || (s->is900SsaaCapable && fgLive);
  if (s->cw) {
    s->cw->srActiveNow.store(s->srEnabled ? 1u : 0u, std::memory_order_release);
    s->cw->srUsingNpu.store((s->srEnabled && !useGpuEnhance && !s->npuDisconnected) ? 1u : 0u, std::memory_order_release);
    s->cw->srTemporalOn.store((s->temporalEnabled && s->temporalInited) ? 1u : 0u, std::memory_order_release);
  }
  if (s->srEnabled && s->hasNpuPipe && !useGpuEnhance && s->npuDisconnected) {
    double nowR = now_ms();
    if (nowR >= s->nextRetryMs) {
      if (isNpuDaemonListening()) {
        waitSrAsync(s);
        if (d->devWaitIdle) d->devWaitIdle(d->dev);
        s->packInFlight[0] = s->packInFlight[1] = false;
        s->unpackInFlight[0] = s->unpackInFlight[1] = false;
        s->flowInFlight[0] = s->flowInFlight[1] = false;
        resetTemporalHistory(s);
        uint32_t oldNetInW = s->netInW;
        uint32_t oldNetInH = s->netInH;
        bool oldD2s2 = s->isD2s2;
        bool oldD2s3 = s->isD2s3;
        std::string ns;
        if (connectSrNpuBuf(d, s, s->srModel, ns, true)) {
          bool shapeChanged = (oldNetInW != s->netInW || oldNetInH != s->netInH || oldD2s2 != s->isD2s2 || oldD2s3 != s->isD2s3);
          if (s->temporalInited && (shapeChanged || !fusedTemporalDsReady(s) || (!s->isD2s2 && !s->isD2s3 && !s->hasLegacySrCur))) {
            destroyTemporalResources(d, s);
            if (!initTemporalResources(d, s)) s->temporalEnabled = false;
          }
          rebindSrDescriptors(d, s);
          saveDevPipeCache(d);
          s->npuDisconnected = false;
          s->srConsecFails.store(0, std::memory_order_relaxed);
          s->srHasOutput = false;
          s->npuSlot = 0;
          s->retryBackoffMs = 2000.0;
          s->nextRetryMs = 0.0;
          LOGF("Reconnected to NPU daemon @%s -> resuming hardware SR", ns.c_str());
        } else {
          advanceRetryBackoff(s, nowR);
        }
      } else {
        advanceRetryBackoff(s, nowR);
      }
    }
    if (s->npuDisconnected && !useGpuEnhance) {
      int p = s->parity;
      s->parity = p ^ 1;
      submitFallbackBlit(p, true);
      VkPresentInfoKHR pi = *pPI;
      uint32_t realPresentIdx = idx;
      pi.pImageIndices = &realPresentIdx;
      pi.waitSemaphoreCount = 1;
      pi.pWaitSemaphores = &s->semDone[idx];
      return maskPresentRes(d->queuePresent(q, &pi), &pi);
    }
  }

  /* Live OFF bypass: fast GPU bilinear blit vImg -> rImg for instant zero-restart A/B comparison */
  if (!s->srEnabled) {
    int p = s->parity;
    s->parity = p ^ 1;
    submitFallbackBlit(p, true);

    VkPresentInfoKHR pi = *pPI;
    uint32_t realPresentIdx = idx;
    pi.pImageIndices = &realPresentIdx;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s->semDone[idx];
    if (!s->statusPath.empty() && !s->wroteBypassStatus) {
      s->wroteBypassStatus = true;
      s->lastStatusWrite = now_ms();
      writeSrStatus(s->statusPath, "bypass", "off", s->inW, s->inH, s->outW, s->outH, 0.0, s->activeSock, false, s->streamDeblock);
    }
    VkResult pr = maskPresentRes(d->queuePresent(q, &pi), &pi);
    if ((s->wantRecreateToPass || s->wantRecreateToNpu) && !s->sentRecreateOod && (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR)) {
      s->sentRecreateOod = true;
      if (pPI->pResults && pPI->swapchainCount >= 1) pPI->pResults[0] = VK_ERROR_OUT_OF_DATE_KHR;
      return VK_ERROR_OUT_OF_DATE_KHR;
    }
    return pr;
  }

  /* 0.00ms NPU GPU Enhance / EWA-Jinc2 fast path (native 1080p enhance OR 900p->1080p when FG active / enhance / no 960p graph) */
  if (s->is900SsaaCapable && useGpuEnhance != s->prevFgLive900) {
    s->prevFgLive900 = useGpuEnhance;
    waitSrAsync(s);
    s->srHasOutput = false;
    resetTemporalHistory(s);
    if (!s->statusPath.empty()) {
      uint32_t stW, stH; bool stOv;
      effectiveStatusIn(s, stW, stH, stOv);
      const char* gLabel = useGpuEnhance ? "ewa_jinc2_0ms" : s->activeSock.c_str();
      writeSrStatus(s->statusPath, "active", s->srModel.c_str(), stW, stH, s->outW, s->outH, useGpuEnhance ? 0.0 : s->srLastNpuMs, gLabel, stOv, s->streamDeblock);
      s->lastStatusWrite = now_ms();
    }
  }

  /* Helper to record collapsed 5-level SPD + optical flow commands into any command buffer */
  auto recordFlowDispatch = [&](VkCommandBuffer cb, int curSp, bool runLk, int tier, int fIdx) {
    auto makeWriteBar = [](VkImage img, bool& inited) -> VkImageMemoryBarrier {
      VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                             inited ? (VkAccessFlags)VK_ACCESS_SHADER_READ_BIT : 0u,
                             VK_ACCESS_SHADER_WRITE_BIT,
                             inited ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                             VK_IMAGE_LAYOUT_GENERAL,
                             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                             img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      inited = true;
      return b;
    };
    auto makeReadBar = [](VkImage img) -> VkImageMemoryBarrier {
      return {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
              VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
              VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
              img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    };
    auto stepBar = [&](VkImage prevWritten, VkImage nextToWrite, bool& nextInited) {
      VkImageMemoryBarrier bs[2] = { makeReadBar(prevWritten), makeWriteBar(nextToWrite, nextInited) };
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, bs);
    };

    /* 1) Single-Pass Downsample (SPD): build L1..L4 from L0 in 1 Wave128 dispatch (1 batched pre-barrier) */
    {
      VkImageMemoryBarrier prePyr[4];
      for (int l = 0; l < 4; l++) {
        prePyr[l] = makeWriteBar(s->lumaPyrImg[curSp][l + 1], s->lumaPyrInited[curSp][l + 1]);
      }
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 4, prePyr);
      d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pPyrDown);
      d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plPyrSpd, 0, 1, &s->dsPyrSpd[curSp], 0, nullptr);
      struct { int w0, h0; float invW1, invH1; } pcSpd = {
        (int)s->pyrW[0], (int)s->pyrH[0], 1.0f / (float)s->pyrW[1], 1.0f / (float)s->pyrH[1]
      };
      d->cmdPushConst(cb, s->plPyrSpd, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &pcSpd);
      d->cmdDispatch(cb, (s->pyrW[1] + 15) / 16, (s->pyrH[1] + 7) / 8, 1);
    }

    if (!runLk) {
      VkImageMemoryBarrier postPyr[4];
      for (int l = 0; l < 4; l++) postPyr[l] = makeReadBar(s->lumaPyrImg[curSp][l + 1]);
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 4, postPyr);
    } else {
      int curL4 = s->l4FlowValid ? (s->l4FlowParity ^ 1) : 0;
      int prevL4 = curL4 ^ 1;
      bool useL4Prior = s->l4FlowValid;
      VkImageMemoryBarrier bStart[6];
      uint32_t bCnt = 0;
      for (int l = 0; l < 4; l++) bStart[bCnt++] = makeReadBar(s->lumaPyrImg[curSp][l + 1]);
      if (!s->flowScrInited[prevL4][4]) {
        bStart[bCnt++] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_SHADER_READ_BIT,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                          s->flowScrImg[prevL4][4], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        s->flowScrInited[prevL4][4] = true;
      }
      bStart[bCnt++] = makeWriteBar(s->flowScrImg[curL4][4], s->flowScrInited[curL4][4]);
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, bCnt, bStart);

      auto dispCoarse = [&](int lvl, VkDescriptorSet ds, int flags) {
        uint32_t wl = s->pyrW[lvl], hl = s->pyrH[lvl];
        d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pFlowCoarse);
        d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plFlowLk, 0, 1, &ds, 0, nullptr);
        struct { int w, h, winRad, flags; float invW, invH; } pcC = {
          (int)wl, (int)hl, 3, flags, 1.0f / (float)wl, 1.0f / (float)hl
        };
        d->cmdPushConst(cb, s->plFlowLk, VK_SHADER_STAGE_COMPUTE_BIT, 0, 24, &pcC);
        d->cmdDispatch(cb, 1, 1, 1);
      };
      auto dispCandDs = [&](int lvl, VkDescriptorSet ds) {
        uint32_t wl = s->pyrW[lvl], hl = s->pyrH[lvl];
        d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pFlowCand[(lvl <= 1) ? 1 : 0]);
        d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plFlowLk, 0, 1, &ds, 0, nullptr);
        struct { int w, h; float invW, invH; } pcC = { (int)wl, (int)hl, 1.0f / (float)wl, 1.0f / (float)hl };
        d->cmdPushConst(cb, s->plFlowLk, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &pcC);
        d->cmdDispatch(cb, (wl + 15) / 16, (hl + 7) / 8, 1);
      };
      auto dispCand = [&](int lvl) { dispCandDs(lvl, s->dsFlowCand[curSp][lvl]); };
      auto dispLk = [&](int lvl, VkDescriptorSet ds, int winRad, int flags) {
        uint32_t wl = s->pyrW[lvl], hl = s->pyrH[lvl];
        d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pFlowLkIter);
        d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plFlowLk, 0, 1, &ds, 0, nullptr);
        struct { int w, h, winRad, flags; float invW, invH; } pcLk = {
          (int)wl, (int)hl, winRad, flags, 1.0f / (float)wl, 1.0f / (float)hl
        };
        d->cmdPushConst(cb, s->plFlowLk, VK_SHADER_STAGE_COMPUTE_BIT, 0, 24, &pcLk);
        d->cmdDispatch(cb, (wl + 15) / 16, (hl + 7) / 8, 1);
      };

      dispCoarse(4, s->dsFlowCoarseL4[curSp][curL4], (useL4Prior ? 2 : 1) | (4 << 4));
      s->l4FlowParity = curL4;
      s->l4FlowValid = true;
      stepBar(s->flowScrImg[curL4][4], s->flowScrImg[0][3], s->flowScrInited[0][3]);

      dispCandDs(3, s->dsFlowCandL3[curSp][curL4]);
      stepBar(s->flowScrImg[0][3], s->flowScrImg[1][3], s->flowScrInited[1][3]);
      dispLk(3, s->dsFlowLkPP[curSp][3][0], 2, 0);
      stepBar(s->flowScrImg[1][3], s->flowScrImg[0][3], s->flowScrInited[0][3]);
      dispLk(3, s->dsFlowLkPP[curSp][3][1], 2, 4);
      stepBar(s->flowScrImg[0][3], s->flowScrImg[1][2], s->flowScrInited[1][2]);

      dispCand(2);
      stepBar(s->flowScrImg[1][2], s->flowScrImg[0][2], s->flowScrInited[0][2]);
      dispLk(2, s->dsFlowLkPP[curSp][2][1], 2, 4);
      stepBar(s->flowScrImg[0][2], s->flowScrImg[0][1], s->flowScrInited[0][1]);

      dispCand(1);
      stepBar(s->flowScrImg[0][1], s->flowScrImg[1][1], s->flowScrInited[1][1]);

      if (tier == 1) {
        dispLk(1, s->dsFlowLkPP[curSp][1][0], 2, 2);
        stepBar(s->flowScrImg[1][1], s->flowOutImg[1][fIdx], s->flowOutInited[1][fIdx]);
        dispLk(1, s->dsFlowLkOut[curSp][1][fIdx], 2, 2 | 4);
        barToRead(d, cb, s->flowOutImg[1][fIdx]);
      } else {
        dispLk(1, s->dsFlowLkPP[curSp][1][0], 2, 2 | 4);
        stepBar(s->flowScrImg[1][1], s->flowScrImg[0][0], s->flowScrInited[0][0]);
        dispCand(0);
        stepBar(s->flowScrImg[0][0], s->flowScrImg[1][0], s->flowScrInited[1][0]);
        dispLk(0, s->dsFlowLkPP[curSp][0][0], 2, 2);
        stepBar(s->flowScrImg[1][0], s->flowOutImg[0][fIdx], s->flowOutInited[0][fIdx]);
        dispLk(0, s->dsFlowLkOut[curSp][0][fIdx], 2, 2 | 4);
        barToRead(d, cb, s->flowOutImg[0][fIdx]);
      }
    }
  };

  if (useGpuEnhance) {
    int p = s->parity;
    s->parity = p ^ 1;
    waitUnpackSlotReady(p);
    d->resetFences(d->dev, 1, &s->fenceUnpack[p]);
    d->resetCb(s->cbUnpack[p], 0);
    d->beginCb(s->cbUnpack[p], &bi);
    VkCommandBuffer cb = s->cbUnpack[p];

    bool doDir = s->canDirectOut && idx < s->realViews.size();
    VkImage dstImg = doDir ? rImg : s->outTmpImg[p];
    bool doTempEnh = (s->inW <= s->outW && s->inH <= s->outH && s->netOutW == s->outW && s->netOutH == s->outH &&
                      s->temporalEnabled && s->temporalInited &&
                      s->hasLegacySrCur && s->pTempRes[0] != VK_NULL_HANDLE &&
                      s->pPyrLuma0 != VK_NULL_HANDLE && s->pFlowLkIter != VK_NULL_HANDLE && s->pFlowCoarse != VK_NULL_HANDLE &&
                      vIdx < s->dsEnhanceToSrCur.size() && s->dsEnhanceToSrCur[vIdx] != VK_NULL_HANDLE &&
                      vIdx < s->dsPyrLuma0[0].size() && vIdx < s->dsPyrLuma0[1].size() &&
                      s->dsPyrLuma0[0][vIdx] != VK_NULL_HANDLE && s->dsPyrLuma0[1][vIdx] != VK_NULL_HANDLE &&
                      ((doDir && idx < s->dsTempResDir[0][0][0].size() && s->dsTempResDir[0][0][0][idx] != VK_NULL_HANDLE) ||
                       (!doDir && s->dsTempResTmp[0][0][0][p] != VK_NULL_HANDLE)));

    bool doDeblock = (s->streamDeblock > 0 && ensureStreamDeblockResources(d, s) && s->dsEnhanceStream[p] != VK_NULL_HANDLE);
    int dbFlags = (((s->frames & 1ULL) ? 1 : 0) << 1) | (s->isHdr10Pq ? 4 : 0) | (s->isScRgb ? 8 : 0);

    if (doTempEnh) {
      bool hadPrev = s->lumaPyrValid;
      int curSp = hadPrev ? (s->lumaPyrParity ^ 1) : 0;
      int tier = (s->flowMode == 2 || (s->flowMode == 0 && fgLive)) ? 1 : 0;
      int fIdx = s->flowParity;
      s->flowParity = fIdx ^ 1;
      if (doDeblock) {
        VkDescriptorImageInfo diSrc{s->samp, s->virtViews[vIdx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo diSrDst{VK_NULL_HANDLE, s->srCurView, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wDb[2] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsStreamDeblock[p], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diSrc,   nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsEnhanceStream[p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diSrDst, nullptr, nullptr},
        };
        d->updateDs(d->dev, 2, wDb, 0, nullptr);
      }
      VkImageMemoryBarrier preE[5]{};
      uint32_t pec = 0;
      preE[pec++] = makeImgBar(vImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      fillWriteBar(s->lumaPyrImg[curSp][0], s->lumaPyrInited[curSp][0], preE[pec++]);
      fillWriteBar(s->srCurImg, s->srCurInited, preE[pec++]);
      if (doDeblock) fillWriteBar(s->streamCleanImg[p], s->streamCleanInited[p], preE[pec++]);
      if (!s->dummyLumaInited && s->dummyLumaImg != VK_NULL_HANDLE) fillWriteBar(s->dummyLumaImg, s->dummyLumaInited, preE[pec++]);
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, pec, preE);

      if (doDeblock) {
        int pcDb[4] = {(int)s->inW, (int)s->inH, s->streamDeblock, dbFlags};
        d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pStreamDeblock);
        d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plCompare, 0, 1, &s->dsStreamDeblock[p], 0, nullptr);
        d->cmdPushConst(cb, s->plCompare, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pcDb);
        d->cmdDispatch(cb, (s->inW + 15) / 16, (s->inH + 7) / 8, 1);
        VkImageMemoryBarrier dbBar = makeImgBar(s->streamCleanImg[p], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &dbBar);
      }

      d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pPyrLuma0);
      d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plPyr, 0, 1, &s->dsPyrLuma0[curSp][vIdx], 0, nullptr);
      struct { int w, h; float invW, invH; } pcL0 = {
        (int)s->pyrW[0], (int)s->pyrH[0], 1.0f / (float)s->pyrW[0], 1.0f / (float)s->pyrH[0]
      };
      d->cmdPushConst(cb, s->plPyr, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &pcL0);
      d->cmdDispatch(cb, (s->pyrW[0] + 15) / 16, (s->pyrH[0] + 7) / 8, 1);

      int enhMode = (s->inW == s->outW && s->inH == s->outH) ? 0 : 1;
      int pcEn[8] = {(int)s->outW, (int)s->outH, (int)s->inW, (int)s->inH, 0, 0, std::clamp(s->edgeAA, 0, 2), 0};
      VkDescriptorSet enhToCurDs = doDeblock ? s->dsEnhanceStream[p] : s->dsEnhanceToSrCur[vIdx];
      d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pEnhance[enhMode][0]);
      d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plEnhance, 0, 1, &enhToCurDs, 0, nullptr);
      d->cmdPushConst(cb, s->plEnhance, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pcEn);
      d->cmdDispatch(cb, (s->outW + 15) / 16, (s->outH + 7) / 8, 1);

      VkImageMemoryBarrier mid0[2] = {
        makeImgBar(s->lumaPyrImg[curSp][0], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
        makeImgBar(s->srCurImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
      };
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, mid0);
      s->lumaPyrValid = true;
      s->lumaPyrParity = curSp;

      bool runLk = hadPrev && (s->flowMode != 3);
      if (s->flowMode != 3) {
        recordFlowDispatch(cb, curSp, runLk, tier, fIdx);
      }
      int hCur = s->histParity;
      int hPrev = hCur ^ 1;
      VkImageMemoryBarrier preTr[4]{};
      uint32_t ptc = 0;
      if (fillEnsureReadBar(s->flowOutImg[tier][fIdx], s->flowOutInited[tier][fIdx], preTr[ptc])) ptc++;
      if (fillEnsureReadBar(s->histImg[hPrev], s->histImgInited[hPrev], preTr[ptc])) ptc++;
      fillWriteBar(s->histImg[hCur], s->histImgInited[hCur], preTr[ptc++]);
      preTr[ptc++] = makeImgBar(dstImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, ptc, preTr);

      VkDescriptorSet tDs = (doDir && idx < s->dsTempResDir[tier][fIdx][hCur].size())
          ? s->dsTempResDir[tier][fIdx][hCur][idx]
          : s->dsTempResTmp[tier][fIdx][hCur][p];
      int rOn = (s->rcas > 0) ? 1 : 0;
      d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pTempRes[rOn]);
      d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plTempRes, 0, 1, &tDs, 0, nullptr);
      struct { int outW, outH, swapRB, hasFlow, histValid; float baseAlpha, flowScale; int rcas; } pcTr = {
        (int)s->outW, (int)s->outH, doDir ? s->swapRB : 0, (runLk && s->histValid) ? 1 : 0,
        (s->histValid ? 1 : 0) | (fgLive ? 4 : 0) | (std::clamp(s->edgeAA, 0, 2) << 3), s->temporalAlpha, s->temporalFlowScale, s->rcas
      };
      d->cmdPushConst(cb, s->plTempRes, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, &pcTr);
      d->cmdDispatch(cb, (s->outW + 15) / 16, (s->outH + 7) / 8, 1);

      s->histParity = hPrev;
      s->histValid = true;
      VkImageMemoryBarrier postTr[2]{};
      uint32_t pdc = 0;
      postTr[pdc++] = makeImgBar(vImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                 VK_ACCESS_SHADER_READ_BIT, 0);
      postTr[pdc++] = makeImgBar(s->histImg[hCur], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                    0, 0, nullptr, 0, nullptr, pdc, postTr);
    } else {
      if (doDeblock) {
        VkDescriptorImageInfo diSrc{s->samp, s->virtViews[vIdx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkImageView enhOutV = doDir ? s->realViews[idx] : s->outTmpView[p];
        VkDescriptorImageInfo diEnhOut{VK_NULL_HANDLE, enhOutV, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet wDb[2] = {
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsStreamDeblock[p], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diSrc,    nullptr, nullptr},
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsEnhanceStream[p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diEnhOut, nullptr, nullptr},
        };
        d->updateDs(d->dev, 2, wDb, 0, nullptr);
      }
      VkImageMemoryBarrier preE[4]{};
      uint32_t pec = 0;
      preE[pec++] = makeImgBar(vImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      preE[pec++] = makeImgBar(dstImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                               0, VK_ACCESS_SHADER_WRITE_BIT);
      if (doDeblock) fillWriteBar(s->streamCleanImg[p], s->streamCleanInited[p], preE[pec++]);
      if (!s->dummyLumaInited && s->dummyLumaImg != VK_NULL_HANDLE) fillWriteBar(s->dummyLumaImg, s->dummyLumaInited, preE[pec++]);
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, pec, preE);

      if (doDeblock) {
        int pcDb[4] = {(int)s->inW, (int)s->inH, s->streamDeblock, dbFlags};
        d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pStreamDeblock);
        d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plCompare, 0, 1, &s->dsStreamDeblock[p], 0, nullptr);
        d->cmdPushConst(cb, s->plCompare, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pcDb);
        d->cmdDispatch(cb, (s->inW + 15) / 16, (s->inH + 7) / 8, 1);
        VkImageMemoryBarrier dbBar = makeImgBar(s->streamCleanImg[p], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &dbBar);
      }

      int mode = (s->inW == s->outW && s->inH == s->outH) ? 0 : 1;
      int rOn = (s->rcas > 0) ? 1 : 0;
      VkDescriptorSet eDs = doDeblock ? s->dsEnhanceStream[p] : (doDir ? s->dsEnhanceVirtDir[vIdx][idx] : s->dsEnhanceVirtTmp[p][vIdx]);
      int pcEn[8] = {(int)s->outW, (int)s->outH, (int)s->inW, (int)s->inH, doDir ? s->swapRB : 0, s->rcas, std::clamp(s->edgeAA, 0, 2), 0};
      d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pEnhance[mode][rOn]);
      d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plEnhance, 0, 1, &eDs, 0, nullptr);
      d->cmdPushConst(cb, s->plEnhance, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pcEn);
      d->cmdDispatch(cb, (s->outW + 15) / 16, (s->outH + 7) / 8, 1);

      imgBar(d, cb, vImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_SHADER_READ_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }

    if (s->compareSplit > 0 && s->compareSplit < 100 &&
        s->pCompare != VK_NULL_HANDLE && s->dsCompareWork[p] != VK_NULL_HANDLE) {
      VkImageMemoryBarrier cmpPre[2] = {
        makeImgBar(vImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   0, VK_ACCESS_SHADER_READ_BIT),
        makeImgBar(dstImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT),
      };
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, cmpPre);
      VkDescriptorImageInfo diOrig{s->samp, s->virtViews[vIdx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo diOut{VK_NULL_HANDLE, doDir ? s->realViews[idx] : s->outTmpView[p], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet cw[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsCompareWork[p], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diOrig, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsCompareWork[p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,  nullptr, nullptr},
      };
      d->updateDs(d->dev, 2, cw, 0, nullptr);
      int splitX = (int)((s->outW * (uint32_t)s->compareSplit) / 100u);
      int pcCmp[4] = {(int)s->outW, (int)s->outH, splitX, (doDir ? s->swapRB : 0) | (s->isScRgb ? 2 : 0) | (s->isHdr10Pq ? 4 : 0)};
      d->cmdBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pCompare);
      d->cmdBindDs(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->plCompare, 0, 1, &s->dsCompareWork[p], 0, nullptr);
      d->cmdPushConst(cb, s->plCompare, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pcCmp);
      d->cmdDispatch(cb, (s->outW + 15) / 16, (s->outH + 7) / 8, 1);
      imgBar(d, cb, vImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_SHADER_READ_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }

    if (doDir) {
      imgBar(d, cb, rImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_SHADER_WRITE_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    } else {
      VkImageMemoryBarrier preCp[2] = {
        makeImgBar(s->outTmpImg[p], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT),
        makeImgBar(rImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   0, VK_ACCESS_TRANSFER_WRITE_BIT),
      };
      d->cmdBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, preCp);
      if (!s->dstRect.fullCover && d->cmdClearColorImage) {
        VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        d->cmdClearColorImage(cb, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
        imgBar(d, cb, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      }
      if (s->canCopyOut && s->dstRect.fullCover) {
        VkImageCopy cp{};
        cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.extent = {s->outW, s->outH, 1};
        d->cmdCopyImage(cb, s->outTmpImg[p], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
      } else {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {(int32_t)s->outW, (int32_t)s->outH, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {s->dstRect.x0, s->dstRect.y0, 0};
        blit.dstOffsets[1] = {s->dstRect.x1, s->dstRect.y1, 1};
        d->cmdBlitImage(cb, s->outTmpImg[p], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
      }
      imgBar(d, cb, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    d->endCb(cb);

    VkPipelineStageFlags wStagesBuf[8];
    std::vector<VkPipelineStageFlags> wStagesHeap;
    const VkPipelineStageFlags* wStagesPtr = nullptr;
    if (pPI->waitSemaphoreCount > 0) {
      if (pPI->waitSemaphoreCount <= 8) {
        for (uint32_t wi = 0; wi < pPI->waitSemaphoreCount; wi++) wStagesBuf[wi] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        wStagesPtr = wStagesBuf;
      } else {
        wStagesHeap.assign(pPI->waitSemaphoreCount, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        wStagesPtr = wStagesHeap.data();
      }
    }
    VkSemaphore sigSem = s->semDone[idx];
    VkSubmitInfo siE{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, pPI->waitSemaphoreCount, pPI->pWaitSemaphores,
                     wStagesPtr, 1, &cb, 1, &sigSem};
    d->queueSubmit(q, 1, &siE, s->fenceUnpack[p]);
    uint64_t ug = s->unpackSubmitGen[p].fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
    recordVirtReaderUnpack(p, ug);
    s->unpackInFlight[p] = true;
    if (idx < s->imgLastParity.size()) s->imgLastParity[idx] = p;

    if (!s->statusPath.empty()) {
      double nowA = now_ms();
      if (nowA - s->lastStatusWrite >= 1000.0) {
        s->lastStatusWrite = nowA;
        uint32_t stW, stH; bool stOv;
        effectiveStatusIn(s, stW, stH, stOv);
        const char* gLabel = (s->inW == s->outW && s->inH == s->outH) ? "enhance_0ms" : "ewa_jinc2_0ms";
        writeSrStatus(s->statusPath, "active", s->srModel.c_str(), stW, stH, s->outW, s->outH, 0.0, gLabel, stOv, s->streamDeblock);
      }
    }

    VkPresentInfoKHR pi = *pPI;
    uint32_t realPresentIdx = idx;
    pi.pImageIndices = &realPresentIdx;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s->semDone[idx];
    VkResult pr = maskPresentRes(d->queuePresent(q, &pi), &pi);
    if ((s->wantRecreateToPass || s->wantRecreateToNpu) && !s->sentRecreateOod && (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR)) {
      s->sentRecreateOod = true;
      if (pPI->pResults && pPI->swapchainCount >= 1) pPI->pResults[0] = VK_ERROR_OUT_OF_DATE_KHR;
      return VK_ERROR_OUT_OF_DATE_KHR;
    }
    return pr;
  }

  /* Helper to record GPU pack (vImg -> npuBuf[in[slot]], with fused R16F L0 luma output when T-NPUSR v2 active!) */
  int hdrPqPackBit = s->isHdr10Pq ? 2 : 0;
  uint64_t lastPackGen[2] = {0ULL, 0ULL};
  auto submitPack = [&](int sl, VkSemaphore sigPackSem) {
    if (s->packInFlight[sl]) {
      if (d->waitFences(d->dev, 1, &s->fencePack[sl], VK_TRUE, 1000000000ULL) == VK_SUCCESS) {
        advanceAtomicMax(s->packDoneGen[sl], s->packSubmitGen[sl].load(std::memory_order_acquire));
      }
      s->packInFlight[sl] = false;
      if (s->pqLutStageSlot == sl && s->pqLutStageBuf != VK_NULL_HANDLE) {
        d->destroyBuffer(d->dev, s->pqLutStageBuf, nullptr); s->pqLutStageBuf = VK_NULL_HANDLE;
        if (s->pqLutStageMem) { d->freeMem(d->dev, s->pqLutStageMem, nullptr); s->pqLutStageMem = VK_NULL_HANDLE; }
        s->pqLutStageSlot = -1;
      }
    }
    d->resetFences(d->dev, 1, &s->fencePack[sl]);
    d->resetCb(s->cbPack[sl], 0);
    d->beginCb(s->cbPack[sl], &bi);
    if (s->isHdr10Pq && !s->pqLutUploaded && s->pqLutImg != VK_NULL_HANDLE && s->pqLutStageBuf != VK_NULL_HANDLE && d->cmdCopyBufToImg) {
      imgBar(d, s->cbPack[sl], s->pqLutImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkBufferImageCopy bic{};
      bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      bic.imageExtent = {512, 2, 1};
      d->cmdCopyBufToImg(s->cbPack[sl], s->pqLutStageBuf, s->pqLutImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
      imgBar(d, s->cbPack[sl], s->pqLutImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      s->pqLutUploaded = true;
      s->pqLutStageSlot = sl;
    }
    bool wantTempLuma = (s->temporalEnabled && s->temporalInited && s->flowMode != 3);
    int effPreAA = ((s->temporalEnabled && s->temporalInited) || s->isScRgb) ? 0 : s->preAA;
    bool useFast = (s->isS2d4 && effPreAA == 0 && s->pPackFast[0] != VK_NULL_HANDLE && vIdx < s->dsPackFast[sl].size());
    bool fusedLuma = (useFast && wantTempLuma && s->packLumaMode != 0 && vIdx < s->dsPackFastLuma[sl][0].size());
    bool doDeblock = (s->streamDeblock > 0 && ensureStreamDeblockResources(d, s) &&
                      ((useFast && s->dsPackFastStream[sl] != VK_NULL_HANDLE) ||
                       (!useFast && s->dsPackStream[sl] != VK_NULL_HANDLE)));

    s->packHadPrev[sl] = false;
    int curSp = 0;
    bool hadPrev = false;
    if (fusedLuma) {
      hadPrev = s->lumaPyrValid;
      curSp = hadPrev ? (s->lumaPyrParity ^ 1) : 0;
    }
    if (doDeblock) {
      VkDescriptorImageInfo diSrc{s->samp, s->virtViews[vIdx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorBufferInfo dbIn{s->npuBuf, s->inOff[sl], s->npuBytes[0]};
      VkDescriptorImageInfo diL0{VK_NULL_HANDLE, (fusedLuma && s->lumaPyrView[curSp][0] != VK_NULL_HANDLE) ? s->lumaPyrView[curSp][0] : s->dummyLumaView, VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet wDb[4]{};
      uint32_t wc = 0;
      wDb[wc++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsStreamDeblock[sl], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diSrc, nullptr, nullptr};
      if (useFast) {
        wDb[wc++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastStream[sl], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr};
        wDb[wc++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackFastStream[sl], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  &diL0, nullptr, nullptr};
      } else {
        wDb[wc++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsPackStream[sl], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr};
      }
      d->updateDs(d->dev, wc, wDb, 0, nullptr);
    }
    {
      VkImageMemoryBarrier pre[3]{};
      pre[0] = makeImgBar(vImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      uint32_t pc = 1;
      VkPipelineStageFlags ss = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      if (fusedLuma) {
        if (s->lumaPyrInited[curSp][0]) ss |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        fillWriteBar(s->lumaPyrImg[curSp][0], s->lumaPyrInited[curSp][0], pre[pc++]);
      } else if (useFast && !s->dummyLumaInited && s->dummyLumaImg != VK_NULL_HANDLE) {
        fillWriteBar(s->dummyLumaImg, s->dummyLumaInited, pre[pc++]);
      }
      if (doDeblock) {
        if (s->streamCleanInited[sl]) ss |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        fillWriteBar(s->streamCleanImg[sl], s->streamCleanInited[sl], pre[pc++]);
      }
      d->cmdBarrier(s->cbPack[sl], ss, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, pc, pre);
    }

    if (doDeblock) {
      int dbFlags = (((s->frames & 1ULL) ? 1 : 0) << 1) | (s->isHdr10Pq ? 4 : 0) | (s->isScRgb ? 8 : 0);
      int pcDb[4] = {(int)s->inW, (int)s->inH, s->streamDeblock, dbFlags};
      d->cmdBindPipe(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->pStreamDeblock);
      d->cmdBindDs(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->plCompare, 0, 1, &s->dsStreamDeblock[sl], 0, nullptr);
      d->cmdPushConst(s->cbPack[sl], s->plCompare, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pcDb);
      d->cmdDispatch(s->cbPack[sl], (s->inW + 15) / 16, (s->inH + 7) / 8, 1);
      VkImageMemoryBarrier dbBar = makeImgBar(s->streamCleanImg[sl], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                              VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      d->cmdBarrier(s->cbPack[sl], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &dbBar);
    }

    if (s->isS2d4) {
      int edgeOnlyBit = (effPreAA && s->edgeAA >= 2) ? 4 : 0;
      int packFlags = (effPreAA ? 1 : 0) | hdrPqPackBit | (useFast ? (fusedLuma ? (s->packLumaMode << 2) : 0) : edgeOnlyBit);
      int pc1[3] = {(int)(s->netInW / 4), (int)(s->netInH / 4), packFlags};
      if (useFast) {
        int resampleMode = 3;
        bool ovMatch = (!s->sameExtentOverride || s->overrideInH == 0u ||
                        abs((int)s->overrideInH - (int)s->netInH) <= 4);
        bool exact15H = (s->inH * 2u == s->netInH * 3u);
        if (s->inH == s->netInH && s->inW <= s->netInW && (s->netInW - s->inW) <= 8u) {
          resampleMode = 0;
        } else if (exact15H && s->netInW * 3u >= s->inW * 2u && (s->netInW * 3u - s->inW * 2u) <= 24u && ovMatch) {
          resampleMode = 1;
        } else if (s->inW == s->netInW * 2u && s->inH == s->netInH * 2u && ovMatch) {
          resampleMode = 2;
        }
        VkPipeline packFastPipe = (s->pPackFast[resampleMode] != VK_NULL_HANDLE) ? s->pPackFast[resampleMode] : s->pPackFast[0];
        VkDescriptorSet pDs = doDeblock ? s->dsPackFastStream[sl] : (fusedLuma ? s->dsPackFastLuma[sl][curSp][vIdx] : s->dsPackFast[sl][vIdx]);
        d->cmdBindPipe(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, packFastPipe);
        d->cmdBindDs(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->plPackFast, 0, 1, &pDs, 0, nullptr);
        d->cmdPushConst(s->cbPack[sl], s->plPackFast, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc1);
        d->cmdDispatch(s->cbPack[sl], (s->netInW / 4 + 15) / 16, (s->netInH / 4 + 7) / 8, 1);
      } else {
        VkDescriptorSet pDs = doDeblock ? s->dsPackStream[sl] : s->dsPack[sl][vIdx];
        d->cmdBindPipe(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->pPack);
        d->cmdBindDs(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->plPack, 0, 1, &pDs, 0, nullptr);
        d->cmdPushConst(s->cbPack[sl], s->plPack, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc1);
        d->cmdDispatch(s->cbPack[sl], (s->netInW / 4 + 7) / 8, (s->netInH / 4 + 7) / 8, 1);
      }
    } else {
      int pc1[3] = {(int)s->netInW, (int)s->netInH, (effPreAA ? 1 : 0) | hdrPqPackBit};
      VkDescriptorSet pDs = doDeblock ? s->dsPackStream[sl] : s->dsPack[sl][vIdx];
      d->cmdBindPipe(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->pPack);
      d->cmdBindDs(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->plPack, 0, 1, &pDs, 0, nullptr);
      d->cmdPushConst(s->cbPack[sl], s->plPack, VK_SHADER_STAGE_COMPUTE_BIT, 0, 12, pc1);
      d->cmdDispatch(s->cbPack[sl], (s->netInW / 4 + 7) / 8, (s->netInH + 7) / 8, 1);
    }

    bool needPyrRead = false;
    if (fusedLuma) {
      needPyrRead = true;
      s->packLumaSp[sl] = curSp;
      s->packHadPrev[sl] = hadPrev;
      s->lumaPyrValid = true;
      s->lumaPyrParity = curSp;
    } else if (wantTempLuma && s->pPyrLuma0 && vIdx < s->dsPyrLuma0[0].size()) {
      hadPrev = s->lumaPyrValid;
      curSp = hadPrev ? (s->lumaPyrParity ^ 1) : 0;
      barToWrite(d, s->cbPack[sl], s->lumaPyrImg[curSp][0], s->lumaPyrInited[curSp][0]);
      d->cmdBindPipe(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->pPyrLuma0);
      d->cmdBindDs(s->cbPack[sl], VK_PIPELINE_BIND_POINT_COMPUTE, s->plPyr, 0, 1, &s->dsPyrLuma0[curSp][vIdx], 0, nullptr);
      struct { int w, h; float invW, invH; } pcL0 = {
        (int)s->pyrW[0], (int)s->pyrH[0], 1.0f / (float)s->pyrW[0], 1.0f / (float)s->pyrH[0]
      };
      d->cmdPushConst(s->cbPack[sl], s->plPyr, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &pcL0);
      d->cmdDispatch(s->cbPack[sl], (s->pyrW[0] + 15) / 16, (s->pyrH[0] + 7) / 8, 1);
      needPyrRead = true;
      s->packLumaSp[sl] = curSp;
      s->packHadPrev[sl] = hadPrev;
      s->lumaPyrValid = true;
      s->lumaPyrParity = curSp;
    }

    {
      VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
                               VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                               s->npuBuf, s->inOff[sl], s->npuBytes[0]};
      VkImageMemoryBarrier postImgs[2]{};
      uint32_t pic = 0;
      postImgs[pic++] = makeImgBar(vImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                   VK_ACCESS_SHADER_READ_BIT, 0);
      VkPipelineStageFlags ds = VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
      if (needPyrRead) {
        postImgs[pic++] = makeImgBar(s->lumaPyrImg[curSp][0], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        ds |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      }
      d->cmdBarrier(s->cbPack[sl], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ds, 0, 0, nullptr, 1, &bb, pic, postImgs);
    }
    d->endCb(s->cbPack[sl]);

    VkPipelineStageFlags wStagesBuf[8];
    std::vector<VkPipelineStageFlags> wStagesHeap;
    const VkPipelineStageFlags* wStagesPtr = nullptr;
    if (pPI->waitSemaphoreCount > 0) {
      if (pPI->waitSemaphoreCount <= 8) {
        for (uint32_t wi = 0; wi < pPI->waitSemaphoreCount; wi++) wStagesBuf[wi] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        wStagesPtr = wStagesBuf;
      } else {
        wStagesHeap.assign(pPI->waitSemaphoreCount, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        wStagesPtr = wStagesHeap.data();
      }
    }
    VkSubmitInfo si1{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, pPI->waitSemaphoreCount, pPI->pWaitSemaphores,
                     wStagesPtr, 1, &s->cbPack[sl],
                     (sigPackSem != VK_NULL_HANDLE) ? 1u : 0u,
                     (sigPackSem != VK_NULL_HANDLE) ? &sigPackSem : nullptr};
    d->queueSubmit(q, 1, &si1, s->fencePack[sl]);
    uint64_t pg = s->packSubmitGen[sl].fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
    lastPackGen[sl] = pg;
    recordVirtReaderPack(sl, pg);
    s->packInFlight[sl] = true;
  };

  /* Collapsed GPU-Only 5-Level Pyramid SPD + Single-WG Coarse + Wave128 LK-HS optical flow:
   * 8 dispatches / 9 barriers (Fast) or 10 dispatches / 11 barriers (HQ) vs old 31 dispatches / 63 barriers! */
  auto submitFlow = [&](int sl) {
    s->flowSlotReady[sl] = false;
    if (!s->temporalEnabled || !s->temporalInited || s->flowMode == 3 || !s->pFlowLkIter || !s->pFlowCoarse) return;

    int tier = 0; // 0 = HQ (L0 <=480x300), 1 = Fast (L1 <=240x150)
    if (s->flowMode == 2) tier = 1;
    else if (s->flowMode == 0 && isFgLiveActive(s)) tier = 1;

    int fIdx = s->flowParity;
    s->flowParity = fIdx ^ 1;
    if (s->flowInFlight[fIdx]) {
      d->waitFences(d->dev, 1, &s->fenceFlow[fIdx], VK_TRUE, 1000000000ULL);
      s->flowInFlight[fIdx] = false;
    }
    d->resetFences(d->dev, 1, &s->fenceFlow[fIdx]);
    d->resetCb(s->cbFlow[fIdx], 0);
    d->beginCb(s->cbFlow[fIdx], &bi);

    VkCommandBuffer cb = s->cbFlow[fIdx];
    int curSp = s->packLumaSp[sl];
    bool runLk = s->packHadPrev[sl];
    recordFlowDispatch(cb, curSp, runLk, tier, fIdx);

    d->endCb(cb);
    VkSubmitInfo siF{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    d->queueSubmit(q, 1, &siF, s->fenceFlow[fIdx]);
    s->flowInFlight[fIdx] = true;
    s->slotFlowIdx[sl] = fIdx;
    s->slotFlowTier[sl] = tier;
    s->flowSlotReady[sl] = runLk;
  };

  auto submitUnpack = [&](int sl, int p, VkSemaphore waitPackSem) {
    waitUnpackSlotReady(p);
    d->resetFences(d->dev, 1, &s->fenceUnpack[p]);
    d->resetCb(s->cbUnpack[p], 0);
    d->beginCb(s->cbUnpack[p], &bi);

    bool doScRgbPipe = (s->isScRgb && s->pScRgb != VK_NULL_HANDLE && s->dsScRgbWork[p] != VK_NULL_HANDLE);
    bool useFusedTemp = (s->temporalEnabled && s->temporalInited && (s->isD2s2 || s->isD2s3) && fusedTemporalDsReady(s) &&
                         (!doScRgbPipe || s->dsUnpackTempScRgbWork[p] != VK_NULL_HANDLE));
    bool useLegacyTemp = (!doScRgbPipe && s->temporalEnabled && s->temporalInited && !useFusedTemp && s->hasLegacySrCur && s->pTempRes[0] != VK_NULL_HANDLE &&
                          s->dsUnpackLegacy[sl] != VK_NULL_HANDLE &&
                          ((s->canDirectUnpack && idx < s->dsTempResDir[0][0][0].size() && s->dsTempResDir[0][0][0][idx] != VK_NULL_HANDLE) ||
                           (!s->canDirectUnpack && s->dsTempResTmp[0][0][0][p] != VK_NULL_HANDLE)));
    bool doTemporal = (useFusedTemp || useLegacyTemp);

    VkBufferMemoryBarrier bbInval{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
                                  VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                  VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                  s->npuBuf, s->outOff[sl], s->npuBytes[1]};

    bool doSsaa = (!s->isScRgb && s->is900SsaaCapable && s->ssaaView[p] != VK_NULL_HANDLE &&
                   ((s->canDirectOut && idx < s->dsEnhanceSsaaDir[p].size()) || (!s->canDirectOut && s->dsEnhanceSsaaTmp[p] != VK_NULL_HANDLE)));
    bool doDir = doSsaa ? s->canDirectOut : (s->canDirectUnpack && idx < s->dsUnpackDir[sl].size());
    int effSwapFlags = doScRgbPipe ? 0 : (((!doSsaa && doDir) ? s->swapRB : 0) | (s->isHdr10Pq ? 2 : 0));
    VkImage dstImg = doDir ? rImg : s->outTmpImg[p];
    VkImage unpTargetImg = doScRgbPipe ? s->scRgbPerceptImg[p] : (doSsaa ? s->ssaaImg[p] : dstImg);

    auto dispatchSpatialUnpack = [&](VkDescriptorSet uDs, int uSwapFlags, int uRcas) {
      VkPipeline uPipe = ((s->isD2s2 || s->isD2s3) && uRcas > 0 && s->pUnpack[1] != VK_NULL_HANDLE) ? s->pUnpack[1] : s->pUnpack[0];
      d->cmdBindPipe(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, uPipe);
      d->cmdBindDs(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->plUnpack, 0, 1, &uDs, 0, nullptr);
      if (s->isD2s3) {
        int pc2[4] = {(int)(s->netInW / 2), (int)(s->netInH / 2), uSwapFlags, uRcas};
        d->cmdPushConst(s->cbUnpack[p], s->plUnpack, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc2);
        d->cmdDispatch(s->cbUnpack[p], (s->netInW / 2 + 15) / 16, (s->netInH / 2 + 7) / 8, 1);
      } else if (s->isD2s2) {
        int pc2[4] = {(int)(s->netOutW / 2), (int)(s->netOutH / 2), uSwapFlags, uRcas};
        d->cmdPushConst(s->cbUnpack[p], s->plUnpack, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc2);
        d->cmdDispatch(s->cbUnpack[p], (s->netOutW / 2 + 15) / 16, (s->netOutH / 2 + 7) / 8, 1);
      } else if (s->isRgba4) {
        int pc2[4] = {(int)s->netOutW, (int)s->netOutH, uSwapFlags, uRcas};
        d->cmdPushConst(s->cbUnpack[p], s->plUnpack, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc2);
        d->cmdDispatch(s->cbUnpack[p], (s->netOutW + 15) / 16, (s->netOutH + 15) / 16, 1);
      } else {
        int pc2[4] = {(int)s->netOutW, (int)s->netOutH, uSwapFlags, uRcas};
        d->cmdPushConst(s->cbUnpack[p], s->plUnpack, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc2);
        d->cmdDispatch(s->cbUnpack[p], (s->netOutW / 4 + 15) / 16, (s->netOutH + 15) / 16, 1);
      }
    };

    int hCurPost = -1;
    if (!doTemporal) {
      bool doPostAA = (!doScRgbPipe && !doSsaa && s->edgeAA >= 2 && s->postAaInited && s->pEnhance[0][0] != VK_NULL_HANDLE &&
                       ((doDir && idx < s->dsPostAaDir[p].size()) || (!doDir && s->dsPostAaTmp[p] != VK_NULL_HANDLE)));
      if (doPostAA) {
        VkImageMemoryBarrier paImgs[2]{};
        uint32_t paCnt = 0;
        paImgs[paCnt++] = makeImgBar(s->postAaImg[p], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                     0, VK_ACCESS_SHADER_WRITE_BIT);
        if (!s->dummyLumaInited && s->dummyLumaImg != VK_NULL_HANDLE) fillWriteBar(s->dummyLumaImg, s->dummyLumaInited, paImgs[paCnt++]);
        d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &bbInval, paCnt, paImgs);
        dispatchSpatialUnpack(s->dsUnpackPostAa[sl][p], s->isHdr10Pq ? 2 : 0, s->rcas);
        VkImageMemoryBarrier mid[2] = {
          makeImgBar(s->postAaImg[p], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
          makeImgBar(dstImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     0, VK_ACCESS_SHADER_WRITE_BIT),
        };
        d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, mid);
        VkDescriptorSet paDs = doDir ? s->dsPostAaDir[p][idx] : s->dsPostAaTmp[p];
        int pcPa[8] = {(int)s->netOutW, (int)s->netOutH, (int)s->netOutW, (int)s->netOutH, doDir ? s->swapRB : 0, 0, 0, 0};
        d->cmdBindPipe(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->pEnhance[0][0]);
        d->cmdBindDs(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->plEnhance, 0, 1, &paDs, 0, nullptr);
        d->cmdPushConst(s->cbUnpack[p], s->plEnhance, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pcPa);
        d->cmdDispatch(s->cbUnpack[p], (s->netOutW + 15) / 16, (s->netOutH + 7) / 8, 1);
      } else {
        VkDescriptorSet uDs = doScRgbPipe ? s->dsUnpackScRgb[sl][p]
            : (doSsaa ? s->dsUnpackSsaa[sl][p] : (doDir ? s->dsUnpackDir[sl][idx] : s->dsUnpack[sl][p]));
        VkImageMemoryBarrier dstPre[2]{};
        uint32_t dpCnt = 0;
        dstPre[dpCnt++] = makeImgBar(unpTargetImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                     0, VK_ACCESS_SHADER_WRITE_BIT);
        if (!s->dummyLumaInited && s->dummyLumaImg != VK_NULL_HANDLE) fillWriteBar(s->dummyLumaImg, s->dummyLumaInited, dstPre[dpCnt++]);
        d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &bbInval, dpCnt, dstPre);
        dispatchSpatialUnpack(uDs, effSwapFlags, doSsaa ? 0 : s->rcas);
      }
    } else {
      int fTier = s->slotFlowTier[sl];
      int fIdx  = s->slotFlowIdx[sl];
      bool useFlow = (s->flowMode != 3 && s->flowSlotReady[sl] && s->histValid);
      int hCur = s->histParity;
      int hPrev = hCur ^ 1;
      VkImageMemoryBarrier preImgs[5]{};
      uint32_t pic = 0;
      VkPipelineStageFlags ss = VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
      if (fillEnsureReadBar(s->flowOutImg[fTier][fIdx], s->flowOutInited[fTier][fIdx], preImgs[pic])) pic++;
      if (fillEnsureReadBar(s->histImg[hPrev], s->histImgInited[hPrev], preImgs[pic])) pic++;
      if (s->histImgInited[hCur]) ss |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      fillWriteBar(s->histImg[hCur], s->histImgInited[hCur], preImgs[pic++]);
      if (!s->dummyLumaInited && s->dummyLumaImg != VK_NULL_HANDLE) fillWriteBar(s->dummyLumaImg, s->dummyLumaInited, preImgs[pic++]);
      preImgs[pic++] = makeImgBar(unpTargetImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                  0, VK_ACCESS_SHADER_WRITE_BIT);
      d->cmdBarrier(s->cbUnpack[p], ss, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &bbInval, pic, preImgs);

      if (useFusedTemp) {
        VkDescriptorSet tDs = VK_NULL_HANDLE;
        if (doScRgbPipe) {
          tDs = s->dsUnpackTempScRgbWork[p];
          VkDescriptorBufferInfo dbOut{s->npuBuf, s->outOff[sl], s->npuBytes[1]};
          VkDescriptorImageInfo diHPrev{s->samp, s->histView[hPrev], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
          VkDescriptorImageInfo diFlRead{s->samp, s->flowOutView[fTier][fIdx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
          VkDescriptorImageInfo diHCur{VK_NULL_HANDLE, s->histView[hCur], VK_IMAGE_LAYOUT_GENERAL};
          VkDescriptorImageInfo diOut{VK_NULL_HANDLE, s->scRgbPerceptView[p], VK_IMAGE_LAYOUT_GENERAL};
          VkDescriptorImageInfo diPqLut = makePqLutDescInfo(s);
          VkWriteDescriptorSet uw[6] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, tDs, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         nullptr,   &dbOut,  nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, tDs, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diHPrev,  nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, tDs, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diFlRead, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, tDs, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diHCur,   nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, tDs, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,    nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, tDs, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPqLut,  nullptr, nullptr},
          };
          d->updateDs(d->dev, 6, uw, 0, nullptr);
        } else {
          tDs = doSsaa
              ? s->dsUnpackTempSsaa[sl][fTier][fIdx][hCur][p]
              : ((doDir && idx < s->dsUnpackTempDir[sl][fTier][fIdx][hCur].size())
                  ? s->dsUnpackTempDir[sl][fTier][fIdx][hCur][idx]
                  : s->dsUnpackTempTmp[sl][fTier][fIdx][hCur][p]);
        }
        int effRcas = doSsaa ? 0 : s->rcas;
        int rIdx = (effRcas > 0) ? 1 : 0;
        VkPipeline pipe = s->isD2s3 ? s->pUnpackTempD2s3[rIdx] : s->pUnpackTempD2s2[rIdx];
        uint32_t blkW = s->isD2s3 ? (s->netInW / 2) : (s->netOutW / 2);
        uint32_t blkH = s->isD2s3 ? (s->netInH / 2) : (s->netOutH / 2);
        d->cmdBindPipe(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        d->cmdBindDs(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->plUnpackTemp, 0, 1, &tDs, 0, nullptr);
        struct {
          int blkW, blkH, outW, outH, swapRB, rcas, hasFlow, histValid;
          float baseAlpha, flowScale;
        } pcUt = {
          (int)blkW, (int)blkH, (int)s->netOutW, (int)s->netOutH,
          effSwapFlags, effRcas, useFlow ? 1 : 0,
          (s->histValid ? 1 : 0) | ((int)(s->frames & 1u) << 1) | (fgLive ? 4 : 0) | (std::clamp(s->edgeAA, 0, 2) << 3),
          s->temporalAlpha, s->temporalFlowScale
        };
        d->cmdPushConst(s->cbUnpack[p], s->plUnpackTemp, VK_SHADER_STAGE_COMPUTE_BIT, 0, 40, &pcUt);
        d->cmdDispatch(s->cbUnpack[p], (blkW + 15) / 16, (blkH + 7) / 8, 1);
      } else {
        barToWrite(d, s->cbUnpack[p], s->srCurImg, s->srCurInited);
        dispatchSpatialUnpack(s->dsUnpackLegacy[sl], 0, 0);
        barToRead(d, s->cbUnpack[p], s->srCurImg);

        VkDescriptorSet tDs = (doDir && idx < s->dsTempResDir[fTier][fIdx][hCur].size())
            ? s->dsTempResDir[fTier][fIdx][hCur][idx]
            : s->dsTempResTmp[fTier][fIdx][hCur][p];
        int rIdx = (s->rcas > 0) ? 1 : 0;
        d->cmdBindPipe(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->pTempRes[rIdx]);
        d->cmdBindDs(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->plTempRes, 0, 1, &tDs, 0, nullptr);
        struct {
          int outW, outH, swapRB, hasFlow, histValid;
          float baseAlpha, flowScale;
          int rcas;
        } pcTr = {
          (int)s->netOutW, (int)s->netOutH, effSwapFlags, useFlow ? 1 : 0,
          (s->histValid ? 1 : 0) | (fgLive ? 4 : 0) | (std::clamp(s->edgeAA, 0, 2) << 3),
          s->temporalAlpha, s->temporalFlowScale, s->rcas
        };
        d->cmdPushConst(s->cbUnpack[p], s->plTempRes, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, &pcTr);
        d->cmdDispatch(s->cbUnpack[p], (s->netOutW + 15) / 16, (s->netOutH + 7) / 8, 1);
      }

      hCurPost = hCur;
      s->histParity = hPrev;
      s->histValid = true;
    }
    if (doScRgbPipe) {
      VkImageMemoryBarrier scPre[3] = {
        makeImgBar(s->scRgbPerceptImg[p], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
        makeImgBar(vImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   0, VK_ACCESS_SHADER_READ_BIT),
        makeImgBar(dstImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                   0, VK_ACCESS_SHADER_WRITE_BIT),
      };
      d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 3, scPre);
      VkDescriptorImageInfo diPer{s->samp, s->scRgbPerceptView[p], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo diLow{s->samp, s->virtViews[vIdx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo diOut{VK_NULL_HANDLE, doDir ? s->realViews[idx] : s->outTmpView[p], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet sw[3] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsScRgbWork[p], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diPer, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsScRgbWork[p], 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diLow, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsScRgbWork[p], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut, nullptr, nullptr},
      };
      d->updateDs(d->dev, 3, sw, 0, nullptr);
      struct { int w, h; float invW, invH; } pcSc = {
        (int)s->netOutW, (int)s->netOutH, 1.0f / (float)s->netOutW, 1.0f / (float)s->netOutH
      };
      d->cmdBindPipe(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->pScRgb);
      d->cmdBindDs(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->plScRgb, 0, 1, &s->dsScRgbWork[p], 0, nullptr);
      d->cmdPushConst(s->cbUnpack[p], s->plScRgb, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, &pcSc);
      d->cmdDispatch(s->cbUnpack[p], (s->netOutW + 15) / 16, (s->netOutH + 7) / 8, 1);
    }
    if (doSsaa) {
      VkImageMemoryBarrier ssaaBar[2] = {
        makeImgBar(s->ssaaImg[p], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
        makeImgBar(dstImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                   0, VK_ACCESS_SHADER_WRITE_BIT),
      };
      d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, ssaaBar);
      int rOn = (s->rcas > 0) ? 1 : 0;
      VkDescriptorSet ssaaDs = doDir ? s->dsEnhanceSsaaDir[p][idx] : s->dsEnhanceSsaaTmp[p];
      int pcSsaa[8] = {(int)s->outW, (int)s->outH, (int)s->netOutW, (int)s->netOutH, doDir ? s->swapRB : 0, s->rcas, 0, 0};
      d->cmdBindPipe(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->pEnhance[2][rOn]);
      d->cmdBindDs(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->plEnhance, 0, 1, &ssaaDs, 0, nullptr);
      d->cmdPushConst(s->cbUnpack[p], s->plEnhance, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pcSsaa);
      d->cmdDispatch(s->cbUnpack[p], (s->outW + 15) / 16, (s->outH + 7) / 8, 1);
    }
    bool wantCompare = (s->compareSplit > 0 && s->compareSplit < 100 &&
                        s->pCompare != VK_NULL_HANDLE && s->dsCompareWork[p] != VK_NULL_HANDLE);
    if (wantCompare) {
      uint32_t cmpW = (doSsaa || doDir) ? s->outW : s->netOutW;
      uint32_t cmpH = (doSsaa || doDir) ? s->outH : s->netOutH;
      VkImageMemoryBarrier cmpPre[2]{};
      uint32_t cpc = 0;
      if (!doScRgbPipe) {
        cmpPre[cpc++] = makeImgBar(vImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   0, VK_ACCESS_SHADER_READ_BIT);
      }
      cmpPre[cpc++] = makeImgBar(dstImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                 VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
      d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, cpc, cmpPre);
      VkDescriptorImageInfo diOrig{s->samp, s->virtViews[vIdx], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo diOut{VK_NULL_HANDLE, doDir ? s->realViews[idx] : s->outTmpView[p], VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet cw[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsCompareWork[p], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diOrig, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s->dsCompareWork[p], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,          &diOut,  nullptr, nullptr},
      };
      d->updateDs(d->dev, 2, cw, 0, nullptr);
      int splitX = (int)((cmpW * (uint32_t)s->compareSplit) / 100u);
      int pcCmp[4] = {(int)cmpW, (int)cmpH, splitX, (doDir ? s->swapRB : 0) | (s->isScRgb ? 2 : 0) | (s->isHdr10Pq ? 4 : 0)};
      d->cmdBindPipe(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->pCompare);
      d->cmdBindDs(s->cbUnpack[p], VK_PIPELINE_BIND_POINT_COMPUTE, s->plCompare, 0, 1, &s->dsCompareWork[p], 0, nullptr);
      d->cmdPushConst(s->cbUnpack[p], s->plCompare, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pcCmp);
      d->cmdDispatch(s->cbUnpack[p], (cmpW + 15) / 16, (cmpH + 7) / 8, 1);
      imgBar(d, s->cbUnpack[p], vImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_SHADER_READ_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    } else if (doScRgbPipe) {
      imgBar(d, s->cbUnpack[p], vImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_SHADER_READ_BIT, 0, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    if (doDir) {
      VkImageMemoryBarrier postDir[2]{};
      uint32_t pdc = 0;
      if (hCurPost >= 0) {
        postDir[pdc++] = makeImgBar(s->histImg[hCurPost], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      }
      postDir[pdc++] = makeImgBar(rImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                  VK_ACCESS_SHADER_WRITE_BIT, 0);
      d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    (hCurPost >= 0 ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0) | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                    0, 0, nullptr, 0, nullptr, pdc, postDir);
    } else {
      VkImageMemoryBarrier preCp[3]{};
      uint32_t pcc = 0;
      if (hCurPost >= 0) {
        preCp[pcc++] = makeImgBar(s->histImg[hCurPost], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
      }
      preCp[pcc++] = makeImgBar(s->outTmpImg[p], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
      preCp[pcc++] = makeImgBar(rImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                0, VK_ACCESS_TRANSFER_WRITE_BIT);
      d->cmdBarrier(s->cbUnpack[p], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    (hCurPost >= 0 ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0) | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 0, nullptr, 0, nullptr, pcc, preCp);
      if (!s->dstRect.fullCover && d->cmdClearColorImage) {
        VkClearColorValue black = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        d->cmdClearColorImage(s->cbUnpack[p], rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
        imgBar(d, s->cbUnpack[p], rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      }
      if (s->canCopyOut && s->dstRect.fullCover) {
        VkImageCopy cp{};
        cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.extent = {s->outW, s->outH, 1};
        d->cmdCopyImage(s->cbUnpack[p], s->outTmpImg[p], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
      } else {
        uint32_t srcBlitW = doSsaa ? s->outW : s->netOutW;
        uint32_t srcBlitH = doSsaa ? s->outH : s->netOutH;
        int32_t dstW = s->dstRect.x1 - s->dstRect.x0;
        int32_t dstH = s->dstRect.y1 - s->dstRect.y0;
        bool exactDst = (dstW == (int32_t)srcBlitW && dstH == (int32_t)srcBlitH);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {(int32_t)srcBlitW, (int32_t)srcBlitH, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {s->dstRect.x0, s->dstRect.y0, 0};
        blit.dstOffsets[1] = {s->dstRect.x1, s->dstRect.y1, 1};
        d->cmdBlitImage(s->cbUnpack[p], s->outTmpImg[p], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, exactDst ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
      }
      imgBar(d, s->cbUnpack[p], rImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
    d->endCb(s->cbUnpack[p]);

    VkPipelineStageFlags wPackStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkSemaphore sigSem = s->semDone[idx];
    VkSubmitInfo si2{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr,
                     (waitPackSem != VK_NULL_HANDLE) ? 1u : 0u,
                     (waitPackSem != VK_NULL_HANDLE) ? &waitPackSem : nullptr,
                     (waitPackSem != VK_NULL_HANDLE) ? &wPackStage : nullptr,
                     1, &s->cbUnpack[p], 1, &sigSem};
    d->queueSubmit(q, 1, &si2, s->fenceUnpack[p]);
    if (doScRgbPipe || wantCompare) {
      uint64_t ug = s->unpackSubmitGen[p].fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
      recordVirtReaderUnpack(p, ug);
    }
    s->unpackInFlight[p] = true;
    if (idx < s->imgLastParity.size()) s->imgLastParity[idx] = p;
  };

  auto noteNpuFailure = [&](int rc) {
    resetTemporalHistory(s);
    int fails = s->srConsecFails.load(std::memory_order_relaxed);
    /* Close & reconnect immediately on E_TIMEOUT / E_DISCONNECTED / E_PROTO to eliminate 1-frame eventfd desync & stale FD leaks! */
    bool fatalConn = (rc == E_DISCONNECTED || rc == E_TIMEOUT || rc == E_PROTO);
    double nowE = now_ms();
    if (fatalConn || nowE - s->lastNpuErrLogMs >= 5000.0) {
      s->lastNpuErrLogMs = nowE;
      LOGF("NPU job failed (rc=%d, consec=%d%s) -> showing fresh GPU frame instead of stale NPU buffer",
           rc, fails, fatalConn ? ", closing stale conn" : "");
    }
    if (fatalConn || fails >= 3) {
      waitSrAsync(s);
      if (s->npu) {
        fsr4npu_close(s->npu);
        s->npu = nullptr;
      }
      s->srHasOutput = false;
      s->npuDisconnected = true;
      s->retryBackoffMs = 2000.0;
      s->nextRetryMs = nowE + (fatalConn ? 500.0 : 2000.0);
    }
  };

  int p = s->parity;
  s->parity = p ^ 1;
  double t0 = now_ms(), waitMs = 0.0, npuMs = 0.0, unpMs = 0.0;
  int deferKickSl = -1;
  VkFence deferKickFence = VK_NULL_HANDLE;
  int deferFlowSl = -1;
  bool frameUsedNpu = false;

  if (s->asyncSr && s->srWorker.joinable()) {
    if (!s->srHasOutput) {
      /* Bootstrap Frame 0 synchronously once on slot 0 */
      submitPack(0, VK_NULL_HANDLE);
      submitFlow(0);
      VkResult wfRc = d->waitFences(d->dev, 1, &s->fencePack[0], VK_TRUE, 1000000000ULL);
      if (wfRc == VK_SUCCESS) advanceAtomicMax(s->packDoneGen[0], s->packSubmitGen[0].load(std::memory_order_acquire));
      s->packInFlight[0] = false;
      double tn0 = now_ms();
      int rc = -1;
      if (wfRc == VK_SUCCESS && s->npu != nullptr) {
        if (s->hasPp2) {
          rc = fsr4npu_kick_slots(s->npu, 0, 0);
          if (rc == 0) rc = fsr4npu_wait(s->npu, 1000);
          npuMs = now_ms() - tn0;
        } else {
          fsr4npu_stats nst{};
          rc = fsr4npu_run(s->npu, -1, 1000, &nst);
          npuMs = nst.exec_ns ? (nst.exec_ns / 1e6) : (now_ms() - tn0);
        }
      }
      if (wfRc == VK_SUCCESS && rc == 0) {
        s->srConsecFails.store(0, std::memory_order_relaxed);
        s->srHasOutput = true;
        s->npuSlot = s->hasPp2 ? 1 : 0;
        submitUnpack(0, p, VK_NULL_HANDLE);
        frameUsedNpu = true;
      } else {
        s->srConsecFails.fetch_add(1, std::memory_order_relaxed);
        s->srHasOutput = false;
        noteNpuFailure(wfRc != VK_SUCCESS ? -99 : rc);
        /* submitPack already consumed pPI->pWaitSemaphores and fencePack[0] completed -> blit fresh vImg! */
        submitFallbackBlit(p, false);
      }
      unpMs = now_ms() - t0;
    } else if (s->hasPp2) {
      /* Hardware Ping-Pong 2-slot pipelining with strict WSI semaphore ordering:
       * 1) Wait for Frame N-1 NPU on prevSlot (already overlapped with GPU render!).
       * 2) If NPU failed/restarted -> show fresh GPU frame immediately (ZERO 30 Hz stale-frame strobe!).
       * 3) Submit Pack(N) FIRST waiting on appRenderSem and signaling semPackDone[p].
       * 4) Submit Unpack(N-1) waiting on semPackDone[p] and signaling semDone[idx] -> guarantees rImg[idx]
       *    is never written before acquireSem/appRenderSem and presentFence never signals early!
       * 5) Kick NPU(N) & submit collapsed cbFlow(N) in parallel with VBlank/NPU! */
      int sl = s->npuSlot;
      int prevSl = sl ^ 1;
      double tw0 = now_ms();
      waitSrAsync(s);
      double t1 = now_ms();
      waitMs = t1 - tw0;
      bool jobOk = false;
      int jobRc = 0;
      {
        std::lock_guard<std::mutex> lk(s->srMu);
        jobOk = s->srLastJobOk;
        jobRc = s->srLastRc;
        npuMs = s->srLastNpuMs;
      }
      if (!jobOk) {
        noteNpuFailure(jobRc);
        submitFallbackBlit(p, true);
      } else {
        s->npuSlot = prevSl;
        submitPack(sl, s->semPackDone[p]);
        submitUnpack(prevSl, p, s->semPackDone[p]);
        deferKickSl = sl;
        deferFlowSl = sl;
        frameUsedNpu = true;
      }
      unpMs = now_ms() - t1;
    } else {
      double tw0 = now_ms();
      waitSrAsync(s);
      double t1 = now_ms();
      waitMs = t1 - tw0;
      bool jobOk = false;
      int jobRc = 0;
      {
        std::lock_guard<std::mutex> lk(s->srMu);
        jobOk = s->srLastJobOk;
        jobRc = s->srLastRc;
        npuMs = s->srLastNpuMs;
      }
      if (!jobOk) {
        noteNpuFailure(jobRc);
        submitFallbackBlit(p, true);
      } else {
        submitPack(0, s->semPackDone[p]);
        submitUnpack(0, p, s->semPackDone[p]);
        deferKickSl = 0;
        deferFlowSl = 0;
        deferKickFence = s->fenceUnpack[p];
        frameUsedNpu = true;
      }
      unpMs = now_ms() - t1;
    }
  } else {
    submitPack(0, VK_NULL_HANDLE);
    submitFlow(0);
    VkResult wfRc = d->waitFences(d->dev, 1, &s->fencePack[0], VK_TRUE, 1000000000ULL);
    if (wfRc == VK_SUCCESS) advanceAtomicMax(s->packDoneGen[0], s->packSubmitGen[0].load(std::memory_order_acquire));
    s->packInFlight[0] = false;
    double t1 = now_ms();
    waitMs = t1 - t0;
    int prevP = p ^ 1;
    if (s->unpackInFlight[prevP]) {
      if (d->waitFences(d->dev, 1, &s->fenceUnpack[prevP], VK_TRUE, 1000000000ULL) == VK_SUCCESS) {
        advanceAtomicMax(s->unpackDoneGen[prevP], s->unpackSubmitGen[prevP].load(std::memory_order_acquire));
      }
      s->unpackInFlight[prevP] = false;
    }
    fsr4npu_stats nst{};
    int rc = (wfRc == VK_SUCCESS && s->npu != nullptr) ? fsr4npu_run(s->npu, -1, 1000, &nst) : -1;
    double t2 = now_ms();
    npuMs = (nst.exec_ns > 0) ? (nst.exec_ns / 1e6) : (t2 - t1);
    if (wfRc == VK_SUCCESS && rc == 0) {
      s->srConsecFails.store(0, std::memory_order_relaxed);
      submitUnpack(0, p, VK_NULL_HANDLE);
      frameUsedNpu = true;
    } else {
      s->srConsecFails.fetch_add(1, std::memory_order_relaxed);
      noteNpuFailure(wfRc != VK_SUCCESS ? -99 : rc);
      submitFallbackBlit(p, false);
    }
    unpMs = now_ms() - t2;
  }

  if (frameUsedNpu) {
    s->frames++; s->sumPack += waitMs; s->sumNpu += npuMs; s->sumUnpack += unpMs;
    if (s->cw) {
      double curUs = npuMs * 1000.0;
      s->cwSrNpuEmaUs = (s->cwSrNpuEmaUs > 0.0) ? (0.25 * curUs + 0.75 * s->cwSrNpuEmaUs) : curUs;
      s->cw->srEmaNpuUs.store((uint32_t)llround(s->cwSrNpuEmaUs), std::memory_order_release);
    }
  }
  if (!s->statusPath.empty()) {
    double nowA = now_ms();
    if (nowA - s->lastStatusWrite >= 1000.0) {
      s->lastStatusWrite = nowA;
      uint32_t stW, stH; bool stOv;
      effectiveStatusIn(s, stW, stH, stOv);
      const char* md = s->srModel.c_str();
      writeSrStatus(s->statusPath, frameUsedNpu ? "active" : "npu_err", md, stW, stH, s->outW, s->outH, npuMs, s->activeSock, stOv, s->streamDeblock);
    }
  }
  if (frameUsedNpu && s->frames % 300 == 0) {
    LOGF("%llu frames (async=%d pp2=%d dir=%d temporal=%d): avg wait=%.2fms npu=%.2fms submit=%.2fms",
         (unsigned long long)s->frames, (int)s->asyncSr, (int)s->hasPp2, (int)s->canDirectUnpack,
         (int)s->temporalEnabled, s->sumPack / s->frames, s->sumNpu / s->frames, s->sumUnpack / s->frames);
  }

  /* Overlap NPU SR + GPU flow with Gamescope VBlank wait whenever FrameGen is NOT actively running!
   * When FrameGen IS active, defer BOTH kickSrAsync and submitFlow AFTER queuePresent so FG's
   * cbPack -> RIFE NPU -> cbWarp critical path isn't stalled by ~0.45 ms of cbFlow! */
  if (!fgLive) {
    if (deferKickSl >= 0) {
      kickSrAsync(s, deferKickSl, deferKickFence, 0ULL, lastPackGen[deferKickSl]);
      deferKickSl = -1;
    }
    if (deferFlowSl >= 0) {
      submitFlow(deferFlowSl);
      deferFlowSl = -1;
    }
  }
  virtRelease.release();
  VkPresentInfoKHR pi = *pPI;
  uint32_t realPresentIdx = idx;
  pi.pImageIndices = &realPresentIdx;
  pi.waitSemaphoreCount = 1;
  pi.pWaitSemaphores = &s->semDone[idx];
  VkResult pr = maskPresentRes(d->queuePresent(q, &pi), &pi);
  uint64_t targetFgSeq = (fgLive && s->cw &&
                          s->cw->fgActiveNow.load(std::memory_order_acquire) != 0 &&
                          s->cw->fgBypassNow.load(std::memory_order_acquire) == 0)
                         ? s->cw->fgPresentSeq.load(std::memory_order_acquire) : 0ULL;
  if (deferKickSl >= 0) kickSrAsync(s, deferKickSl, deferKickFence, targetFgSeq, lastPackGen[deferKickSl]);
  if (deferFlowSl >= 0) submitFlow(deferFlowSl);
  return pr;
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_CreateInstance(const VkInstanceCreateInfo* pCI, const VkAllocationCallbacks* pA, VkInstance* pI) {
  auto* li = (VkLayerInstanceCreateInfo*)pCI->pNext;
  while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
    li = (VkLayerInstanceCreateInfo*)li->pNext;
  if (!li) return VK_ERROR_INITIALIZATION_FAILED;
  auto gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  li->u.pLayerInfo = li->u.pLayerInfo->pNext;
  auto createInst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
  VkResult r = createInst(pCI, pA, pI);
  if (r != VK_SUCCESS) return r;
  auto* id = new InstData{};
  id->inst = *pI; id->gipa = gipa;
  id->destroyInstance = (PFN_vkDestroyInstance)gipa(*pI, "vkDestroyInstance");
  id->getPhysProps = (PFN_vkGetPhysicalDeviceProperties)gipa(*pI, "vkGetPhysicalDeviceProperties");
  id->getPhysMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(*pI, "vkGetPhysicalDeviceMemoryProperties");
  id->getPhysFeats = (PFN_vkGetPhysicalDeviceFeatures)gipa(*pI, "vkGetPhysicalDeviceFeatures");
  id->getPhysFmtProps = (PFN_vkGetPhysicalDeviceFormatProperties)gipa(*pI, "vkGetPhysicalDeviceFormatProperties");
  id->getSurfCaps = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)gipa(*pI, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
  id->getSurfCaps2 = (PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR)gipa(*pI, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
  id->getQueueFamProps = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(*pI, "vkGetPhysicalDeviceQueueFamilyProperties");
  std::lock_guard<std::mutex> lk(gMu);
  gInst[dispKey(*pI)] = id;
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL vl_DestroyInstance(VkInstance inst, const VkAllocationCallbacks* pA) {
  InstData* id = nullptr;
  { std::lock_guard<std::mutex> lk(gMu); auto it = gInst.find(dispKey(inst)); if (it != gInst.end()) { id = it->second; gInst.erase(it); } }
  if (id) { id->destroyInstance(inst, pA); delete id; }
}

static VKAPI_ATTR VkResult VKAPI_CALL vl_CreateDevice(VkPhysicalDevice pdev, const VkDeviceCreateInfo* pCI, const VkAllocationCallbacks* pA, VkDevice* pD) {
  auto* li = (VkLayerDeviceCreateInfo*)pCI->pNext;
  while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
    li = (VkLayerDeviceCreateInfo*)li->pNext;
  if (!li) return VK_ERROR_INITIALIZATION_FAILED;
  PFN_vkSetDeviceLoaderData setLoaderDataFn = nullptr;
  for (auto* ld = (const VkLayerDeviceCreateInfo*)pCI->pNext; ld; ld = (const VkLayerDeviceCreateInfo*)ld->pNext) {
    if (ld->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && ld->function == VK_LOADER_DATA_CALLBACK) {
      setLoaderDataFn = ld->u.pfnSetDeviceLoaderData;
      break;
    }
  }
  auto gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  auto gdpa = li->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  li->u.pLayerInfo = li->u.pLayerInfo->pNext;

  /* Ensure dma-buf external memory extensions are enabled */
  std::vector<const char*> exts(pCI->ppEnabledExtensionNames, pCI->ppEnabledExtensionNames + pCI->enabledExtensionCount);
  auto addExt = [&](const char* e) {
    for (auto* x : exts) if (!strcmp(x, e)) return;
    exts.push_back(e);
  };
  addExt("VK_KHR_external_memory");
  addExt("VK_KHR_external_memory_fd");
  addExt("VK_EXT_external_memory_dma_buf");
  std::vector<const char*> extsMut = exts;
  auto addExtM = [&](const char* e) {
    for (auto* x : extsMut) if (!strcmp(x, e)) return;
    extsMut.push_back(e);
  };
  addExtM("VK_KHR_swapchain_mutable_format");
  addExtM("VK_KHR_image_format_list");

  auto createDev = (PFN_vkCreateDevice)gipa(VK_NULL_HANDLE, "vkCreateDevice");
  VkDeviceCreateInfo modCI = *pCI;
  /* Enable shaderStorageImageExtendedFormats (R16F/RG16F/RGB10A2 for T-NPUSR v2) AND
   * shaderStorageImageWriteWithoutFormat (native BGRA8/RGBA8/RGB10A2 direct unpack without blit on DX12!).
   * Properly walks pNext past VkLayerDeviceCreateInfo so VkPhysicalDeviceFeatures2 is NEVER dead code! */
  VkPhysicalDeviceFeatures modFeats{};
  VkPhysicalDeviceFeatures2 modFeats2{};
  std::vector<VkLayerDeviceCreateInfo> copiedLoaders;
  VkPhysicalDeviceFeatures2* patchedF2InPlace = nullptr;
  VkBool32 savedExtFmt = VK_FALSE;
  VkBool32 savedWriteNoFmt = VK_FALSE;
  bool wantExtFmt = false;
  bool wantWriteNoFmt = false;
  {
    InstData* idTmp = nullptr;
    { std::lock_guard<std::mutex> lk(gMu); idTmp = gInst[dispKey(pdev)]; }
    if (idTmp && idTmp->getPhysFeats) {
      VkPhysicalDeviceFeatures avail{};
      idTmp->getPhysFeats(pdev, &avail);
      wantExtFmt = (avail.shaderStorageImageExtendedFormats == VK_TRUE);
      wantWriteNoFmt = (avail.shaderStorageImageWriteWithoutFormat == VK_TRUE);
      if (wantExtFmt || wantWriteNoFmt) {
        const VkBaseInStructure* pNextCur = (const VkBaseInStructure*)pCI->pNext;
        const VkPhysicalDeviceFeatures2* f2Node = nullptr;
        bool allPrefixAreLoaders = true;
        while (pNextCur) {
          if (pNextCur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            f2Node = (const VkPhysicalDeviceFeatures2*)pNextCur;
            break;
          }
          if (pNextCur->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) {
            allPrefixAreLoaders = false;
          }
          pNextCur = pNextCur->pNext;
        }
        if (!f2Node) {
          if (pCI->pEnabledFeatures) modFeats = *pCI->pEnabledFeatures;
          if (wantExtFmt)     modFeats.shaderStorageImageExtendedFormats = VK_TRUE;
          if (wantWriteNoFmt) modFeats.shaderStorageImageWriteWithoutFormat = VK_TRUE;
          modCI.pEnabledFeatures = &modFeats;
        } else {
          bool needExt = wantExtFmt && !f2Node->features.shaderStorageImageExtendedFormats;
          bool needWnf = wantWriteNoFmt && !f2Node->features.shaderStorageImageWriteWithoutFormat;
          if (needExt || needWnf) {
            if (allPrefixAreLoaders) {
              const VkBaseInStructure* cur = (const VkBaseInStructure*)pCI->pNext;
              while (cur && cur != (const VkBaseInStructure*)f2Node) {
                copiedLoaders.push_back(*(const VkLayerDeviceCreateInfo*)cur);
                cur = cur->pNext;
              }
              modFeats2 = *f2Node;
              if (needExt) modFeats2.features.shaderStorageImageExtendedFormats = VK_TRUE;
              if (needWnf) modFeats2.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
              for (size_t i = 0; i < copiedLoaders.size(); i++) {
                copiedLoaders[i].pNext = (i + 1 < copiedLoaders.size()) ? (const void*)&copiedLoaders[i + 1] : (const void*)&modFeats2;
              }
              modCI.pNext = copiedLoaders.empty() ? (const void*)&modFeats2 : (const void*)copiedLoaders.data();
            } else {
              patchedF2InPlace = const_cast<VkPhysicalDeviceFeatures2*>(f2Node);
              savedExtFmt = patchedF2InPlace->features.shaderStorageImageExtendedFormats;
              savedWriteNoFmt = patchedF2InPlace->features.shaderStorageImageWriteWithoutFormat;
              if (needExt) patchedF2InPlace->features.shaderStorageImageExtendedFormats = VK_TRUE;
              if (needWnf) patchedF2InPlace->features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
            }
          }
        }
      }
    }
  }
  bool hasSwapMut = false;
  bool hasImgFmtList = false;
  bool usedOrigCI = false;
  modCI.enabledExtensionCount = (uint32_t)extsMut.size();
  modCI.ppEnabledExtensionNames = extsMut.data();
  VkResult r = createDev(pdev, &modCI, pA, pD);
  if (r == VK_SUCCESS) {
    hasSwapMut = true;
    hasImgFmtList = true;
  } else {
    std::vector<const char*> extsFmt = exts;
    bool alreadyFmt = false;
    for (auto* x : extsFmt) if (!strcmp(x, "VK_KHR_image_format_list")) { alreadyFmt = true; break; }
    if (!alreadyFmt) extsFmt.push_back("VK_KHR_image_format_list");
    modCI.enabledExtensionCount = (uint32_t)extsFmt.size();
    modCI.ppEnabledExtensionNames = extsFmt.data();
    r = createDev(pdev, &modCI, pA, pD);
    if (r == VK_SUCCESS) {
      hasImgFmtList = true;
    } else {
      modCI.enabledExtensionCount = (uint32_t)exts.size();
      modCI.ppEnabledExtensionNames = exts.data();
      r = createDev(pdev, &modCI, pA, pD);
      if (r != VK_SUCCESS) {
        usedOrigCI = true;
        r = createDev(pdev, pCI, pA, pD);
      }
    }
  }
  if (patchedF2InPlace) {
    patchedF2InPlace->features.shaderStorageImageExtendedFormats = savedExtFmt;
    patchedF2InPlace->features.shaderStorageImageWriteWithoutFormat = savedWriteNoFmt;
  }
  if (r != VK_SUCCESS) return r;

  auto* d = new DevData{};
  d->dev = *pD; d->pdev = pdev; d->gdpa = gdpa;
  d->setLoaderData = setLoaderDataFn;
  d->hasSwapMutableFmt = hasSwapMut;
  d->hasImageFmtList = hasImgFmtList;
  d->hasExtendedStorageFmts = (!usedOrigCI && wantExtFmt);
  d->hasWriteWithoutFmt = (!usedOrigCI && wantWriteNoFmt);
  { std::lock_guard<std::mutex> lk(gMu); d->id = gInst[dispKey(pdev)]; }
  if (d->id->getPhysProps) d->id->getPhysProps(pdev, &d->physProps);
  d->id->getPhysMemProps(pdev, &d->mp);
  d->qf = pCI->queueCreateInfoCount ? pCI->pQueueCreateInfos[0].queueFamilyIndex : 0;

#define LD(f, n) d->f = (decltype(d->f))gdpa(*pD, n)
  LD(destroyDevice, "vkDestroyDevice");
  LD(createSwapchain, "vkCreateSwapchainKHR");
  LD(destroySwapchain, "vkDestroySwapchainKHR");
  LD(getSwapchainImages, "vkGetSwapchainImagesKHR");
  LD(acquireNextImage, "vkAcquireNextImageKHR");
  LD(acquireNextImage2, "vkAcquireNextImage2KHR");
  LD(queuePresent, "vkQueuePresentKHR");
  d->releaseSwapchainImagesExt = (DevData::ReleaseSwapchainImagesFn)gdpa(*pD, "vkReleaseSwapchainImagesEXT");
  d->releaseSwapchainImagesKhr = (DevData::ReleaseSwapchainImagesFn)gdpa(*pD, "vkReleaseSwapchainImagesKHR");
  LD(getMemFdProps, "vkGetMemoryFdPropertiesKHR");
  LD(createImage, "vkCreateImage"); LD(destroyImage, "vkDestroyImage");
  LD(getImageMemReq, "vkGetImageMemoryRequirements");
  LD(allocMem, "vkAllocateMemory"); LD(freeMem, "vkFreeMemory");
  LD(mapMem, "vkMapMemory"); LD(unmapMem, "vkUnmapMemory");
  LD(bindImageMem, "vkBindImageMemory");
  LD(createImageView, "vkCreateImageView"); LD(destroyImageView, "vkDestroyImageView");
  LD(createBuffer, "vkCreateBuffer"); LD(destroyBuffer, "vkDestroyBuffer");
  LD(getBufMemReq, "vkGetBufferMemoryRequirements"); LD(bindBufMem, "vkBindBufferMemory");
  LD(createSampler, "vkCreateSampler"); LD(destroySampler, "vkDestroySampler");
  LD(createShaderModule, "vkCreateShaderModule"); LD(destroyShaderModule, "vkDestroyShaderModule");
  LD(createDescPool, "vkCreateDescriptorPool"); LD(destroyDescPool, "vkDestroyDescriptorPool");
  LD(createDsl, "vkCreateDescriptorSetLayout"); LD(destroyDsl, "vkDestroyDescriptorSetLayout");
  LD(allocDs, "vkAllocateDescriptorSets"); LD(updateDs, "vkUpdateDescriptorSets");
  LD(createPl, "vkCreatePipelineLayout"); LD(destroyPl, "vkDestroyPipelineLayout");
  LD(createPipeCache, "vkCreatePipelineCache"); LD(destroyPipeCache, "vkDestroyPipelineCache");
  LD(getPipeCacheData, "vkGetPipelineCacheData");
  LD(createCompPipes, "vkCreateComputePipelines"); LD(destroyPipe, "vkDestroyPipeline");
  LD(createCmdPool, "vkCreateCommandPool"); LD(destroyCmdPool, "vkDestroyCommandPool");
  LD(allocCb, "vkAllocateCommandBuffers"); LD(freeCb, "vkFreeCommandBuffers"); LD(beginCb, "vkBeginCommandBuffer");
  LD(endCb, "vkEndCommandBuffer"); LD(resetCb, "vkResetCommandBuffer");
  LD(cmdBarrier, "vkCmdPipelineBarrier"); LD(cmdBindPipe, "vkCmdBindPipeline");
  LD(cmdBindDs, "vkCmdBindDescriptorSets"); LD(cmdPushConst, "vkCmdPushConstants");
  LD(cmdDispatch, "vkCmdDispatch"); LD(cmdBlitImage, "vkCmdBlitImage"); LD(cmdCopyImage, "vkCmdCopyImage");
  LD(cmdCopyBufToImg, "vkCmdCopyBufferToImage");
  LD(cmdClearColorImage, "vkCmdClearColorImage");
  LD(queueSubmit, "vkQueueSubmit");
  LD(getDeviceQueue, "vkGetDeviceQueue");
  LD(getDeviceQueue2, "vkGetDeviceQueue2");
  LD(createFence, "vkCreateFence"); LD(destroyFence, "vkDestroyFence");
  LD(waitFences, "vkWaitForFences"); LD(resetFences, "vkResetFences");
  LD(createSem, "vkCreateSemaphore"); LD(destroySem, "vkDestroySemaphore");
  LD(devWaitIdle, "vkDeviceWaitIdle");
#undef LD

  std::lock_guard<std::mutex> lk(gMu);
  gDev[dispKey(*pD)] = d;
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL vl_GetDeviceQueue(VkDevice dev, uint32_t qf, uint32_t qi, VkQueue* pQ) {
  DevData* d = nullptr;
  { std::lock_guard<std::mutex> lk(gMu); d = gDev[dispKey(dev)]; }
  if (!d || !d->getDeviceQueue) return;
  d->getDeviceQueue(dev, qf, qi, pQ);
  if (pQ && *pQ) { std::lock_guard<std::mutex> lk(gMu); gDev[dispKey(*pQ)] = d; }
}

static VKAPI_ATTR void VKAPI_CALL vl_GetDeviceQueue2(VkDevice dev, const VkDeviceQueueInfo2* pInfo, VkQueue* pQ) {
  DevData* d = nullptr;
  { std::lock_guard<std::mutex> lk(gMu); d = gDev[dispKey(dev)]; }
  if (!d || !d->getDeviceQueue2) return;
  d->getDeviceQueue2(dev, pInfo, pQ);
  if (pQ && *pQ) { std::lock_guard<std::mutex> lk(gMu); gDev[dispKey(*pQ)] = d; }
}

static VKAPI_ATTR void VKAPI_CALL vl_DestroyDevice(VkDevice dev, const VkAllocationCallbacks* pA) {
  DevData* d = nullptr;
  std::vector<std::shared_ptr<SwapState>> liveSwaps;
  std::vector<std::shared_ptr<PassSwap>> livePass;
  bool noMoreSwaps = false;
  {
    std::lock_guard<std::mutex> lk(gMu);
    auto it = gDev.find(dispKey(dev));
    if (it != gDev.end()) d = it->second;
    if (d) {
      /* Erase device entry AND all dangling VkQueue entries belonging to d! */
      for (auto dit = gDev.begin(); dit != gDev.end(); ) {
        if (dit->second == d) dit = gDev.erase(dit);
        else ++dit;
      }
      for (auto sit = gSwap.begin(); sit != gSwap.end(); ) {
        if (sit->second && sit->second->ownerDev == d) {
          liveSwaps.push_back(sit->second);
          sit = gSwap.erase(sit);
        } else ++sit;
      }
      for (auto pit = gPassSwap.begin(); pit != gPassSwap.end(); ) {
        if (pit->second && pit->second->ownerDev == d) {
          livePass.push_back(pit->second);
          pit = gPassSwap.erase(pit);
        } else ++pit;
      }
      noMoreSwaps = gSwap.empty() && gPassSwap.empty();
    }
  }
  if (d) {
    for (auto& s : liveSwaps) {
      if (noMoreSwaps && !s->statusPath.empty()) unlink(s->statusPath.c_str());
      teardownSwapState(d, s.get());
    }
    for (auto& ps : livePass) {
      if (noMoreSwaps && !ps->statusPath.empty()) unlink(ps->statusPath.c_str());
    }
    {
      std::lock_guard<std::mutex> clk(d->pipeCacheMu);
      d->pipeCache.destroy(d->dev, d->pipeCacheFns(), true);
    }
    d->destroyDevice(dev, pA);
    delete d;
  }
}

extern "C" {
__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL npusr_GetDeviceProcAddr(VkDevice dev, const char* name) {
  if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)npusr_GetDeviceProcAddr;
  if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)vl_DestroyDevice;
  if (!strcmp(name, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)vl_CreateSwapchain;
  if (!strcmp(name, "vkDestroySwapchainKHR")) return (PFN_vkVoidFunction)vl_DestroySwapchain;
  if (!strcmp(name, "vkGetSwapchainImagesKHR")) return (PFN_vkVoidFunction)vl_GetSwapchainImages;
  if (!strcmp(name, "vkAcquireNextImageKHR")) return (PFN_vkVoidFunction)vl_AcquireNextImage;
  if (!strcmp(name, "vkQueuePresentKHR")) return (PFN_vkVoidFunction)vl_QueuePresent;
  if (!strcmp(name, "vkGetDeviceQueue")) return (PFN_vkVoidFunction)vl_GetDeviceQueue;
  DevData* d = nullptr;
  { std::lock_guard<std::mutex> lk(gMu); d = gDev[dispKey(dev)]; }
  if (!d) return nullptr;
  if (!strcmp(name, "vkAcquireNextImage2KHR")) return d->acquireNextImage2 ? (PFN_vkVoidFunction)vl_AcquireNextImage2 : nullptr;
  if (!strcmp(name, "vkReleaseSwapchainImagesEXT")) return d->releaseSwapchainImagesExt ? (PFN_vkVoidFunction)vl_ReleaseSwapchainImagesExt : nullptr;
  if (!strcmp(name, "vkReleaseSwapchainImagesKHR")) return d->releaseSwapchainImagesKhr ? (PFN_vkVoidFunction)vl_ReleaseSwapchainImagesKhr : nullptr;
  if (!strcmp(name, "vkGetDeviceQueue2")) return d->getDeviceQueue2 ? (PFN_vkVoidFunction)vl_GetDeviceQueue2 : nullptr;
  return d->gdpa(dev, name);
}

__attribute__((visibility("default")))
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL npusr_GetInstanceProcAddr(VkInstance inst, const char* name) {
  if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)npusr_GetInstanceProcAddr;
  if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)vl_CreateInstance;
  if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)vl_DestroyInstance;
  if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)vl_CreateDevice;
  if (!strcmp(name, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")) return (PFN_vkVoidFunction)vl_GetPhysSurfCaps;
  if (!strcmp(name, "vkGetPhysicalDeviceSurfaceCapabilities2KHR")) return (PFN_vkVoidFunction)vl_GetPhysSurfCaps2;
  if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)npusr_GetDeviceProcAddr;
  if (!inst) return nullptr;
  InstData* id = nullptr;
  { std::lock_guard<std::mutex> lk(gMu); id = gInst[dispKey(inst)]; }
  return id ? id->gipa(inst, name) : nullptr;
}
}
