#pragma once
// Vela: QNN HTP SoC compatibility shim for derivative Snapdragon handheld SKUs
// (for example Snapdragon G3 Gen 3 / KONKR Pocket FIT with soc_id 682) whose
// QNN HTP hardware is SM8650/v75-compatible but whose soc_id is missing from
// libQnnHtp.so's hardcoded table ("No Snapdragon SOC detected", error 0xfa0).

#if defined(__linux__) && !defined(__ANDROID__) && !defined(FSR4NPUD_AS_LIBRARY)

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <atomic>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace vela_soc_compat {

inline std::atomic<const char*> gVelaSocIdSpoof{nullptr};
inline char gVelaSocIdPayload[32] = {};

inline ssize_t readRawFile(const char* path, char* buf, size_t cap) {
  if (!path || !buf || cap == 0) return -1;
  int fd = static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0));
  if (fd < 0) return -1;
  size_t off = 0;
  while (off + 1 < cap) {
    ssize_t n = read(fd, buf + off, cap - 1 - off);
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
  close(fd);
  buf[off] = '\0';
  return static_cast<ssize_t>(off);
}

inline int readRealSocId() {
  static const char* kPaths[] = {
      "/sys/devices/soc0/soc_id",
      "/sys/devices/system/soc/soc0/id",
  };
  for (const char* p : kPaths) {
    char buf[64];
    if (readRawFile(p, buf, sizeof(buf)) > 0) {
      char* end = nullptr;
      long v = strtol(buf, &end, 10);
      if (end != buf && v > 0 && v < 1000000L) return static_cast<int>(v);
    }
  }
  return 0;
}

inline const char* compatCanonicalFromCompatible() {
  char buf[512];
  ssize_t n = readRawFile("/proc/device-tree/compatible", buf, sizeof(buf) - 1);
  if (n <= 0) return nullptr;
  for (ssize_t i = 0; i < n;) {
    const char* s = buf + i;
    if (!strcmp(s, "qcom,sm8650") || !strcmp(s, "qcom,sm8650p") ||
        !strcmp(s, "qcom,sm8650q") || !strcmp(s, "qcom,sm8650-q") ||
        !strcmp(s, "qcom,qcs8650")) {
      return "557";
    }
    if (!strcmp(s, "qcom,sm8550") || !strcmp(s, "qcom,qcs8550")) {
      return "519";
    }
    if (!strcmp(s, "qcom,eliza") || !strcmp(s, "retroidpocket,duo")) {
      // QAIRT 2.47 libQnnHtp.so rejects SM7750/CQ7790S (733) in HTP platform-info init
      // (0xfa0 Unsupported SnapdragonModel); spoof SM8550 (519), same HTP v73 architecture.
      return "519";
    }
    if (!strcmp(s, "qcom,sm8750") || !strcmp(s, "qcom,sun") || !strcmp(s, "qcom,sunp")) return "618";
    if (!strcmp(s, "qcom,sm8850") || !strcmp(s, "qcom,kaanapali") ||
        !strcmp(s, "qcom,canoe") || !strcmp(s, "qcom,canoep")) {
      return "660";
    }
    i += static_cast<ssize_t>(strlen(s)) + 1;
  }
  return nullptr;
}

inline bool isNativeQnnSocId(int sid) {
  switch (sid) {
    case 519:
    case 536:
    case 603:  // SM8550 / SM8550P / QCS8550
    case 557:
    case 577:  // SM8650 / SM8650P
    case 618:
    case 639:  // SM8750 / SM8750P
    case 660:
    case 661:  // SM8850 / SM8850P
    case 655:
    case 694:
      return true;
    // Intentionally exclude 733/757 (SM7750 / SM7750P / CQ7790S): QAIRT 2.47 HTP backend
    // rejects 733 with 0xfa0 during platform-info init, so they spoof SM8550 (519, HTP v73).
    default:
      return false;
  }
}

inline bool isSocIdPath(const char* p) {
  return p && (!strcmp(p, "/sys/devices/soc0/soc_id") ||
               !strcmp(p, "/sys/devices/system/soc/soc0/id"));
}

inline int makeSocIdFd(const char* payload) {
  if (!payload || !payload[0]) return -1;
  size_t len = strlen(payload);
  int fd = -1;
#ifdef SYS_memfd_create
  fd = static_cast<int>(syscall(SYS_memfd_create, "vela-soc-id", MFD_CLOEXEC));
  if (fd >= 0) {
    size_t off = 0;
    while (off < len) {
      ssize_t w = write(fd, payload + off, len - off);
      if (w <= 0) break;
      off += static_cast<size_t>(w);
    }
    lseek(fd, 0, SEEK_SET);
    return fd;
  }
#endif
  int pfd[2] = {-1, -1};
  if (pipe2(pfd, O_CLOEXEC) == 0) {
    size_t off = 0;
    while (off < len) {
      ssize_t w = write(pfd[1], payload + off, len - off);
      if (w <= 0) break;
      off += static_cast<size_t>(w);
    }
    close(pfd[1]);
    return pfd[0];
  }
  return -1;
}

}  // namespace vela_soc_compat

inline const char* velaSocCompatInit(int* outRealSid = nullptr, const char** outReason = nullptr) {
  int realSid = vela_soc_compat::readRealSocId();
  if (outRealSid) *outRealSid = realSid;

  const char* mapped = nullptr;
  const char* reason = nullptr;

  if (const char* envSid = getenv("VELA_NPU_SOC_ID"); envSid && envSid[0]) {
    char* end = nullptr;
    long v = strtol(envSid, &end, 10);
    if (end != envSid && v > 0 && v < 1000000L) {
      snprintf(vela_soc_compat::gVelaSocIdPayload, sizeof(vela_soc_compat::gVelaSocIdPayload), "%ld\n", v);
      vela_soc_compat::gVelaSocIdSpoof.store(vela_soc_compat::gVelaSocIdPayload, std::memory_order_release);
      if (outReason) *outReason = "VELA_NPU_SOC_ID";
      return vela_soc_compat::gVelaSocIdPayload;
    }
  }

  if (vela_soc_compat::isNativeQnnSocId(realSid)) {
    vela_soc_compat::gVelaSocIdSpoof.store(nullptr, std::memory_order_release);
    if (outReason) *outReason = "native";
    return nullptr;
  }

  if (realSid == 682 || realSid == 657 || realSid == 658) {
    mapped = "557";
    reason = (realSid == 682) ? "Snapdragon G3 Gen 3 (682 -> SM8650)" : "SM8650 derivative";
  } else if (realSid == 732 || realSid == 733 || realSid == 757) {
    // QAIRT 2.47 libQnnHtp.so rejects SM7750 (733) with 0xfa0; spoof SM8550 (519, same HTP v73).
    mapped = "519";
    reason = "Q-7790 / Eliza / SM7750 (HTP v73 -> SM8550)";
  } else if (realSid == 706) {
    mapped = "618";
    reason = "SM8750 derivative (706 -> 618)";
  } else if (const char* compatMapped = vela_soc_compat::compatCanonicalFromCompatible()) {
    mapped = compatMapped;
    reason = "device-tree compatible";
  }

  if (mapped) {
    snprintf(vela_soc_compat::gVelaSocIdPayload, sizeof(vela_soc_compat::gVelaSocIdPayload), "%s\n", mapped);
    vela_soc_compat::gVelaSocIdSpoof.store(vela_soc_compat::gVelaSocIdPayload, std::memory_order_release);
    if (outReason) *outReason = reason;
    return vela_soc_compat::gVelaSocIdPayload;
  }

  vela_soc_compat::gVelaSocIdSpoof.store(nullptr, std::memory_order_release);
  if (outReason) *outReason = "unmapped";
  return nullptr;
}

extern "C" {

__attribute__((visibility("default")))
FILE* fopen(const char* path, const char* mode) {
  if (const char* spoof = vela_soc_compat::gVelaSocIdSpoof.load(std::memory_order_acquire)) {
    if (vela_soc_compat::isSocIdPath(path)) {
      int fd = vela_soc_compat::makeSocIdFd(spoof);
      if (fd >= 0) {
        FILE* f = fdopen(fd, "r");
        if (f) return f;
        close(fd);
      }
    }
  }
  using Fn = FILE* (*)(const char*, const char*);
  static Fn realFn = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "fopen"));
  return realFn ? realFn(path, mode) : nullptr;
}

__attribute__((visibility("default")))
FILE* fopen64(const char* path, const char* mode) {
  if (const char* spoof = vela_soc_compat::gVelaSocIdSpoof.load(std::memory_order_acquire)) {
    if (vela_soc_compat::isSocIdPath(path)) {
      int fd = vela_soc_compat::makeSocIdFd(spoof);
      if (fd >= 0) {
        FILE* f = fdopen(fd, "r");
        if (f) return f;
        close(fd);
      }
    }
  }
  using Fn = FILE* (*)(const char*, const char*);
  static Fn realFn = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "fopen64"));
  if (!realFn) realFn = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "fopen"));
  return realFn ? realFn(path, mode) : nullptr;
}

__attribute__((visibility("default")))
int open(const char* path, int flags, ...) {
  if (const char* spoof = vela_soc_compat::gVelaSocIdSpoof.load(std::memory_order_acquire)) {
    if (vela_soc_compat::isSocIdPath(path)) {
      int fd = vela_soc_compat::makeSocIdFd(spoof);
      if (fd >= 0) return fd;
    }
  }
  mode_t mode = 0;
  int needMode = O_CREAT;
#ifdef O_TMPFILE
  needMode |= O_TMPFILE;
#endif
  if ((flags & needMode) != 0) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, unsigned int));
    va_end(ap);
  }
  return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
}

__attribute__((visibility("default")))
int open64(const char* path, int flags, ...) {
  if (const char* spoof = vela_soc_compat::gVelaSocIdSpoof.load(std::memory_order_acquire)) {
    if (vela_soc_compat::isSocIdPath(path)) {
      int fd = vela_soc_compat::makeSocIdFd(spoof);
      if (fd >= 0) return fd;
    }
  }
  mode_t mode = 0;
  int needMode = O_CREAT;
#ifdef O_TMPFILE
  needMode |= O_TMPFILE;
#endif
  if ((flags & needMode) != 0) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, unsigned int));
    va_end(ap);
  }
#ifdef O_LARGEFILE
  flags |= O_LARGEFILE;
#endif
  return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
}

__attribute__((visibility("default")))
int openat(int dirfd, const char* path, int flags, ...) {
  if (const char* spoof = vela_soc_compat::gVelaSocIdSpoof.load(std::memory_order_acquire)) {
    if (vela_soc_compat::isSocIdPath(path)) {
      int fd = vela_soc_compat::makeSocIdFd(spoof);
      if (fd >= 0) return fd;
    }
  }
  mode_t mode = 0;
  int needMode = O_CREAT;
#ifdef O_TMPFILE
  needMode |= O_TMPFILE;
#endif
  if ((flags & needMode) != 0) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, unsigned int));
    va_end(ap);
  }
  return static_cast<int>(syscall(SYS_openat, dirfd, path, flags, mode));
}

}  // extern "C"

#else

inline const char* velaSocCompatInit(int* outRealSid = nullptr, const char** outReason = nullptr) {
  if (outRealSid) *outRealSid = 0;
  if (outReason) *outReason = "disabled";
  return nullptr;
}

#endif
