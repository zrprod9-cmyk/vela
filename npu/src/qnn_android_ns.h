// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-Vela-Qualcomm-QNN-linking-exception
#pragma once

#ifdef __ANDROID__
#include <dlfcn.h>
#include <android/dlext.h>

// A process started with /system/bin/linker64 from the DroidDeck guest lands in the
// default linker namespace. That namespace cannot see the public vendor library
// libcdsprpc.so, and the HTP stub lists it as a needed library. The sphal namespace
// can load it. Link the two for that soname before QNN opens the stub.
static inline void velaAllowVendorCdsp() {
    static bool done = false;
    if (done) return;
    done = true;
    void* lib = dlopen("libdl_android.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    using GetNs = android_namespace_t* (*)(const char*);
    using LinkNs = bool (*)(android_namespace_t*, android_namespace_t*, const char*);
    auto getNs = reinterpret_cast<GetNs>(dlsym(lib, "android_get_exported_namespace"));
    auto linkNs = reinterpret_cast<LinkNs>(dlsym(lib, "android_link_namespaces"));
    if (!getNs || !linkNs) return;
    android_namespace_t* def = getNs("default");
    android_namespace_t* sphal = getNs("sphal");
    if (def && sphal) linkNs(def, sphal, "libcdsprpc.so");
}
#endif
