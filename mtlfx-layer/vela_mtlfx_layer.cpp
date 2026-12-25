// Vela MetalFX layer: VK_LAYER_VELA_mtlfx (GPL-3.0-only, see ../LICENSING.md).
//
// macOS games on armadaOS run through Machlator (a Steam compatibility tool). Machlator answers MetalFX's temporal scaler
// (MTLFXTemporalScaler) with AMD FSR 3.1, recorded as eight compute passes of its own (runtime/graphics/metal/
// metal_runtime_mtlfx.inl, namespace mtlfx::fsr3). This implicit layer recognises those passes and replaces them with
// Vela's FSR 4 provider (amd_fidelityfx_upscaler_vk.so, built for aarch64 Linux), so FSR 4 runs for the game's MetalFX,
// on the Hexagon NPU when VK_LAYER_VELA_npu is enabled too (VELA_NPU=1). Machlator is not modified.
//
// How the passes are found (no names: Machlator strips the SPIR-V debug info):
//   - Machlator creates the FSR 3.1 pipelines in one vkCreateComputePipelines call of 9: passes 0..7 (prepare inputs ...
//     accumulate, RCAS) and a 9th that reuses pass 0's shader module with specialization constant 0 = VK_TRUE (the
//     prepare-inputs variant for standard, not inverted, depth). That batch shape is what this layer looks for.
//   - Each pass has its own descriptor set layout; the sets allocated with those layouts are followed through
//     vkUpdateDescriptorSets: pass 0's set holds the game's colour, depth and motion (told apart by format) and the
//     cbFSR3Upscaler uniform block (render / output size, jitter, motion vector scale, frame index, delta time), which
//     Machlator writes through a mapped, host-coherent buffer before it records the passes. Pass 7 (RCAS) holds the
//     output (its one storage image).
//   - At record time, pass 0..6's dispatches are held back; at pass 7 the layer records FSR 4 into the output instead.
//     When FSR 4 cannot run (provider missing, unsupported format, standard depth ...), the held passes are recorded
//     as they were, so the frame is Machlator's FSR 3.1 and nothing breaks.
//
// The provider is given the loader's vkGetDeviceProcAddr, so its commands go through every layer from the top
// (VK_LAYER_VELA_npu sees them whatever the layer order is); while it runs, this layer's hooks only forward.
//
// Environment (the plugin writes these into the game's launch options):
//   VELA_MTLFX=1                 enables the layer (manifest enable_environment); DISABLE_VELA_MTLFX=1 disables it
//   VELA_MTLFX_PROVIDER=<path>   the provider .so (default: amd_fidelityfx_upscaler_vk.so beside this library)
//   VELA_MTLFX_LOG=<path>        log file (default: stderr, a few lines)
//   VELA_MTLFX_OFF_FILE=<path>   while this file exists, FSR 3.1 runs (live off switch for the panel)
//   FSR4_VK_ASSET_ROOT           read by the provider (its FSR 4 networks and shaders)
//   VELA_NPU=1                   also chains Vela's "VELANPU1" description (mode 2: async), as Vela's OptiScaler bridge
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef __declspec
#define __declspec(x)  // (ffx_api.h is written for Windows: its entry declarations only)
#endif
#include "ffx_api.h"
#include "ffx_upscale.h"

#define VML_EXPORT extern "C" __attribute__((visibility("default")))
#define VML_BUILD 8

namespace {

// ---------------------------------------------------------------------------------------------------------------- log

std::mutex g_log_mtx;
FILE* g_log = nullptr;
bool g_log_init = false;

void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> l(g_log_mtx);
    if (!g_log_init) {
        g_log_init = true;
        const char* p = getenv("VELA_MTLFX_LOG");
        if (p && *p) g_log = fopen(p, "a");
        if (!g_log) g_log = stderr;
    }
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm lt{};
    localtime_r(&ts.tv_sec, &lt);
    fprintf(g_log, "[%02d:%02d:%02d.%03ld vela-mtlfx] ", lt.tm_hour, lt.tm_min, lt.tm_sec, ts.tv_nsec / 1000000);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

// Hooks only forward while the provider records or creates (its calls come back through the loader).
thread_local int t_inside = 0;
struct Inside {
    Inside() { ++t_inside; }
    ~Inside() { --t_inside; }
};

template <typename T>
void* key(T h) {
    return *reinterpret_cast<void**>(h);
}

// ----------------------------------------------------------------------------------------------- instance dispatch

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkDestroyInstance DestroyInstance = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;
    uint32_t api_version = VK_API_VERSION_1_1;
};

std::mutex g_inst_mtx;
std::unordered_map<void*, std::shared_ptr<InstanceData>> g_instances;

std::shared_ptr<InstanceData> instance_of(void* k) {
    std::lock_guard<std::mutex> l(g_inst_mtx);
    auto it = g_instances.find(k);
    return it == g_instances.end() ? nullptr : it->second;
}

// ------------------------------------------------------------------------------------------------- the provider

constexpr ffxStructType_t kBackendVkDescType = 3u;  // the backend description Vela's provider (fsr4vk) reads
constexpr ffxStructType_t kApiVersionDescType = 0x46535234564b4150ull;
constexpr ffxStructType_t kVelaNpuDescType = 0x56454C414E505531ull;  // "VELANPU1"

struct BackendVkDesc {
    ffxCreateContextDescHeader header;
    VkDevice device;
    VkPhysicalDevice physicalDevice;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;
};
struct ApiVersionDesc {
    ffxApiHeader header;
    uint32_t apiVersion;
};
struct VelaNpuDesc {
    ffxApiHeader header;
    uint32_t mode;
};

struct Provider {
    void* lib = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    bool tried = false;
};
Provider g_prov;
std::mutex g_prov_mtx;

std::string self_dir() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&self_dir), &info) && info.dli_fname) {
        std::string s = info.dli_fname;
        const size_t p = s.find_last_of('/');
        if (p != std::string::npos) return s.substr(0, p);
    }
    return ".";
}

std::string provider_path();

bool load_provider() {
    std::lock_guard<std::mutex> l(g_prov_mtx);
    if (g_prov.tried) return g_prov.lib != nullptr;
    g_prov.tried = true;
    const std::string path = provider_path();
    void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        logf("the FSR 4 provider %s did not load (%s): Machlator's FSR 3.1 stays", path.c_str(), dlerror());
        return false;
    }
    g_prov.create = reinterpret_cast<PfnFfxCreateContext>(dlsym(lib, "ffxCreateContext"));
    g_prov.destroy = reinterpret_cast<PfnFfxDestroyContext>(dlsym(lib, "ffxDestroyContext"));
    g_prov.query = reinterpret_cast<PfnFfxQuery>(dlsym(lib, "ffxQuery"));
    g_prov.dispatch = reinterpret_cast<PfnFfxDispatch>(dlsym(lib, "ffxDispatch"));
    if (!g_prov.create || !g_prov.destroy || !g_prov.query || !g_prov.dispatch) {
        logf("%s lacks the FFX API entry points", path.c_str());
        dlclose(lib);
        return false;
    }
    g_prov.lib = lib;
    logf("FSR 4 provider: %s", path.c_str());
    return true;
}

std::string provider_path() {
    if (const char* e = getenv("VELA_MTLFX_PROVIDER"); e && *e) return e;
    return self_dir() + "/amd_fidelityfx_upscaler_vk.so";
}

// The provider is loaded only when the game's MetalFX first runs (load_provider, from ensure_context): a game that never
// uses MetalFX never has it in its process.
bool provider_present() {
    const std::string p = provider_path();
    if (access(p.c_str(), R_OK) == 0) return true;
    logf("no FSR 4 provider at %s: Machlator's FSR 3.1 stays", p.c_str());
    return false;
}

// The loader's vkGetDeviceProcAddr: the top of the device's chain (every layer, VK_LAYER_VELA_npu included).
PFN_vkGetDeviceProcAddr loader_gdpa() {
    static PFN_vkGetDeviceProcAddr p = [] {
        void* h = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
        if (!h) h = dlopen("libvulkan.so.1", RTLD_NOW);
        return h ? reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(h, "vkGetDeviceProcAddr")) : nullptr;
    }();
    return p;
}

// The application's handle of a physical device. Inside the layer chain a VkPhysicalDevice is the layer-level one; the
// provider calls the loader's own entry points (vkGetPhysicalDeviceProperties ...), which take only the handle the
// application sees and abort on any other. It is found through the loader by the device UUID.
VkPhysicalDevice app_physical_device(InstanceData* inst, VkPhysicalDevice layer_phys) {
    void* h = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_NOLOAD);
    if (!h) return VK_NULL_HANDLE;
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(dlsym(h, "vkEnumeratePhysicalDevices"));
    auto props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(dlsym(h, "vkGetPhysicalDeviceProperties2"));
    auto next_props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
        inst->gipa(inst->instance, "vkGetPhysicalDeviceProperties2"));
    if (!enumerate || !props2 || !next_props2) return VK_NULL_HANDLE;
    auto uuid = [](PFN_vkGetPhysicalDeviceProperties2 f, VkPhysicalDevice p, uint8_t out[VK_UUID_SIZE]) {
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 pr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        f(p, &pr);
        std::memcpy(out, id.deviceUUID, VK_UUID_SIZE);
    };
    uint8_t want[VK_UUID_SIZE];
    uuid(next_props2, layer_phys, want);
    uint32_t n = 0;
    Inside in;  // (the calls go through every layer, this one included)
    if (enumerate(inst->instance, &n, nullptr) != VK_SUCCESS || !n) return VK_NULL_HANDLE;
    std::vector<VkPhysicalDevice> all(n);
    if (enumerate(inst->instance, &n, all.data()) < 0) return VK_NULL_HANDLE;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t u[VK_UUID_SIZE];
        uuid(props2, all[i], u);
        if (!std::memcmp(u, want, VK_UUID_SIZE)) return all[i];
    }
    return n == 1 ? all[0] : VK_NULL_HANDLE;
}

// --------------------------------------------------------------------------------------------- tracked objects

struct ImageInfo {
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, layers = 1, mips = 1;
    VkImageUsageFlags usage = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};
struct ViewInfo {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t base_layer = 0, base_mip = 0;
};
struct Binding {
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, range = 0;
};
struct SetInfo {
    int pass = -1;
    std::unordered_map<uint32_t, Binding> b;
};
struct BufferMem {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
};
struct Mapping {
    uint8_t* ptr = nullptr;
    VkDeviceSize offset = 0;
};

// Machlator's cbFSR3Upscaler (std140) = AMD's Fsr3UpscalerConstants, as metal_runtime_mtlfx.inl fills it.
struct Fsr3Constants {
    int32_t render[2], prev_render[2], upscale[2], prev_upscale[2], max_render[2], max_upscale[2];
    float device_to_view[4];
    float jitter[2], prev_jitter[2];
    float mv_scale[2], downscale[2];
    float mv_jitter_cancel[2];
    float tan_half_fov, jitter_phases;
    float delta_time, delta_pre_exposure, meters_factor, frame_index;
    float velocity_factor, reactiveness_scale, shading_change_scale, accumulation_per_frame, min_disocclusion;
};
static_assert(sizeof(Fsr3Constants) == 148, "Machlator's cbFSR3Upscaler");

constexpr int kPasses = 8;
constexpr int kRcas = 7;

// An image of the layer's own: an input converted for FSR 4 (format, size, inverted depth) or FSR 4's output for a game
// output texture in a format FSR 4 does not write. Always in GENERAL between uses.
struct Temp {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0;
    bool fresh = true;  // not yet moved out of UNDEFINED
};
struct Retired {
    Temp t;
    uint64_t at = 0;
};
struct RetiredCtx {  // an FSR 4 context of an earlier output size, destroyed once its frames are done
    ffxContext ctx = nullptr;
    uint64_t at = 0;
};
constexpr uint32_t kSetRing = 192;  // conversion descriptor sets: up to 4 a frame, far more frames than are in flight

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    std::shared_ptr<InstanceData> inst;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    bool provider_ready = false;  // the device was created with the provider's requirements

#define VML_DEV_FUNCS(X)                                                                                                \
    X(DestroyDevice) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateComputePipelines) X(DestroyPipeline)    \
    X(AllocateDescriptorSets) X(FreeDescriptorSets) X(ResetDescriptorPool) X(UpdateDescriptorSets) X(CreateImage)      \
    X(DestroyImage) X(CreateImageView) X(DestroyImageView) X(BindBufferMemory) X(BindBufferMemory2) X(MapMemory)       \
    X(UnmapMemory) X(FreeMemory) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdDispatch) X(CmdPipelineBarrier)       \
    X(AllocateMemory) X(BindImageMemory) X(GetImageMemoryRequirements) X(DeviceWaitIdle) X(CreateSampler)             \
    X(DestroySampler) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateShaderModule)                \
    X(DestroyShaderModule) X(CreateDescriptorPool) X(DestroyDescriptorPool) X(CmdPushConstants)
#define VML_DECL(n) PFN_vk##n n = nullptr;
    VML_DEV_FUNCS(VML_DECL)
#undef VML_DECL

    // tracked objects
    std::shared_mutex mtx;
    std::unordered_map<VkImage, ImageInfo> images;
    std::unordered_map<VkImageView, ViewInfo> views;
    std::unordered_map<VkPipelineLayout, VkDescriptorSetLayout> playouts;  // pipeline layout -> its set 0 layout
    std::unordered_map<VkDescriptorSetLayout, int> fsr3_dsl;                // FSR 3 set layout -> pass
    std::unordered_map<VkDescriptorSet, SetInfo> fsr3_sets;
    std::unordered_map<VkBuffer, BufferMem> buffers;
    std::unordered_map<VkDeviceMemory, Mapping> mapped;

    // Machlator's FSR 3.1 pipelines (set once, read without the lock)
    std::atomic<bool> fsr3_known{false};
    // [0..7] the passes; then the variants Machlator makes of them (prepare inputs for standard depth; Machlator 0.5:
    // prepare reactivity with the game's reactive mask, accumulate through the device's cubic filter)
    static constexpr int kMaxPipes = 12;
    VkPipeline fsr3_pipe[kMaxPipes]{};
    int fsr3_pass[kMaxPipes]{};
    bool fsr3_std[kMaxPipes]{};
    int fsr3_n = 0;

    // FSR 4 (the context is used under ctx_mtx: Machlator records its MetalFX passes on one thread at a time anyway)
    std::mutex ctx_mtx;
    ffxContext ctx = nullptr;
    uint32_t ctx_w = 0, ctx_h = 0;
    bool ctx_failed = false;
    bool disabled = false;
    uint64_t dispatches = 0, fallbacks = 0;
    std::string last_problem;
    Temp temp[4];  // colour, depth, motion, output
    std::vector<Retired> retired;
    std::vector<RetiredCtx> retired_ctx;
    // the conversion pass (vela_mtlfx_convert.comp)
    bool conv_ready = false, conv_failed = false;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout conv_dsl = VK_NULL_HANDLE;
    VkPipelineLayout conv_pl = VK_NULL_HANDLE;
    VkPipeline conv_pipe = VK_NULL_HANDLE;
    VkDescriptorPool conv_pool = VK_NULL_HANDLE;
    VkDescriptorSet conv_sets[kSetRing]{};
    uint32_t conv_next = 0;
    // views of the game's images made by the layer (2D, one aspect): image -> (kind -> view)
    std::mutex vmtx;
    std::unordered_map<VkImage, std::unordered_map<uint32_t, VkImageView>> own_views;
};

std::mutex g_dev_mtx;
std::unordered_map<void*, std::shared_ptr<DeviceData>> g_devices;

// A command buffer another layer allocated below the loader (Vela's VK_LAYER_VELA_npufg records its frame generation in
// its own) carries no loader dispatch pointer: its key is not a device's. Then the one device there is is meant (a
// game has one; with several the first created stands in, rather than a crash).
DeviceData* g_first_device = nullptr;

DeviceData* device_of(void* k) {
    std::lock_guard<std::mutex> l(g_dev_mtx);
    auto it = g_devices.find(k);
    if (it != g_devices.end()) return it->second.get();
    return g_first_device;
}

// ------------------------------------------------------------------------------------------- per-thread capture

struct Held {  // a pass whose dispatch was held back
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSet set;
    uint32_t x, y, z;
};
struct Capture {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    int pass = -1;  // the FSR 3 pass bound on cmd's compute bind point (-1: none)
    bool std_depth = false;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    // this frame (from pass 0 to pass 7)
    bool intercept = false;
    Binding color, depth, motion;
    Fsr3Constants c{};
    std::vector<Held> held;
};
thread_local Capture t_cap;

// ------------------------------------------------------------------------------------------------ format helpers

bool is_depth(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D16_UNORM ||
           f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D16_UNORM_S8_UINT;
}
bool has_stencil(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT;
}
bool two_channel(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UNORM:
        case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UNORM:
            return true;
        default:
            return false;
    }
}
VkImageAspectFlags aspect(VkFormat f) {
    if (!is_depth(f)) return VK_IMAGE_ASPECT_COLOR_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}
uint32_t ffx_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT;
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return FFX_API_SURFACE_FORMAT_R9G9B9E5_SHAREDEXP;
        case VK_FORMAT_R16G16_SFLOAT: return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
        case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return FFX_API_SURFACE_FORMAT_R32_FLOAT;
        default: return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

// ---------------------------------------------------------------------------------------------- FSR 4 recording

void barrier(DeviceData* d, VkCommandBuffer cmd, VkImage img, VkFormat f, VkImageLayout from, VkImageLayout to,
             VkAccessFlags src, VkAccessFlags dst) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect(f), 0, 1, 0, 1};
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                          nullptr, 1, &b);
}

void retire_temp(DeviceData* d, Temp& t) {
    if (t.image) d->retired.push_back({t, d->dispatches});
    t = {};
}

void destroy_temp(DeviceData* d, Temp& t) {
    if (t.view) d->DestroyImageView(d->device, t.view, nullptr);
    if (t.image) d->DestroyImage(d->device, t.image, nullptr);
    if (t.mem) d->FreeMemory(d->device, t.mem, nullptr);
    t = {};
}

void sweep_retired(DeviceData* d) {
    // FSR3UPSCALER_MAX_QUEUED_FRAMES is 16: an image is no longer in flight after that many more frames
    auto it = std::remove_if(d->retired.begin(), d->retired.end(), [&](Retired& r) {
        if (d->dispatches < r.at + 24) return false;
        destroy_temp(d, r.t);
        return true;
    });
    d->retired.erase(it, d->retired.end());
    auto ic = std::remove_if(d->retired_ctx.begin(), d->retired_ctx.end(), [&](RetiredCtx& r) {
        if (d->dispatches < r.at + 24) return false;
        Inside in;
        g_prov.destroy(&r.ctx, nullptr);
        return true;
    });
    d->retired_ctx.erase(ic, d->retired_ctx.end());
}

bool make_temp(DeviceData* d, Temp& t, VkFormat f, uint32_t w, uint32_t h) {
    if (t.image && t.format == f && t.w == w && t.h == h) return true;
    retire_temp(d, t);
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = f;
    ci.extent = {w, h, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    Temp n;
    if (d->CreateImage(d->device, &ci, nullptr, &n.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    d->GetImageMemoryRequirements(d->device, n.image, &req);
    VkPhysicalDeviceMemoryProperties mp{};
    d->inst->GetPhysicalDeviceMemoryProperties(d->phys, &mp);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            type = i;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size, type};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = f;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (type == UINT32_MAX || d->AllocateMemory(d->device, &ai, nullptr, &n.mem) != VK_SUCCESS ||
        d->BindImageMemory(d->device, n.image, n.mem, 0) != VK_SUCCESS ||
        (vi.image = n.image, d->CreateImageView(d->device, &vi, nullptr, &n.view) != VK_SUCCESS)) {
        destroy_temp(d, n);
        return false;
    }
    n.format = f, n.w = w, n.h = h, n.fresh = true;
    t = n;
    return true;
}

// A 2D view of one of the game's images: kind 0 = sampled (depth aspect for depth formats), 1 = storage
VkImageView game_view(DeviceData* d, VkImage img, VkFormat f, uint32_t kind) {
    std::lock_guard<std::mutex> l(d->vmtx);
    auto& m = d->own_views[img];
    auto it = m.find(kind);
    if (it != m.end()) return it->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = f;
    vi.subresourceRange = {is_depth(f) ? (VkImageAspectFlags)VK_IMAGE_ASPECT_DEPTH_BIT : (VkImageAspectFlags)VK_IMAGE_ASPECT_COLOR_BIT,
                           0, 1, 0, 1};
    VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usage.usage = kind == 1 ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
    vi.pNext = &usage;
    VkImageView v = VK_NULL_HANDLE;
    if (d->CreateImageView(d->device, &vi, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    m[kind] = v;
    return v;
}

void forget_game_views(DeviceData* d, VkImage img) {
    std::lock_guard<std::mutex> l(d->vmtx);
    auto it = d->own_views.find(img);
    if (it == d->own_views.end()) return;
    for (auto& [k, v] : it->second) d->DestroyImageView(d->device, v, nullptr);
    d->own_views.erase(it);
}

#include "vela_mtlfx_convert_spv.h"

bool ensure_conv(DeviceData* d) {
    if (d->conv_ready) return true;
    if (d->conv_failed) return false;
    d->conv_failed = true;
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (d->CreateSampler(d->device, &sci, nullptr, &d->sampler) != VK_SUCCESS) return false;
    VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &d->sampler},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b};
    if (d->CreateDescriptorSetLayout(d->device, &dl, nullptr, &d->conv_dsl) != VK_SUCCESS) return false;
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &d->conv_dsl, 1, &pr};
    if (d->CreatePipelineLayout(d->device, &pl, nullptr, &d->conv_pl) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kConvertSpv), kConvertSpv};
    VkShaderModule mod = VK_NULL_HANDLE;
    if (d->CreateShaderModule(d->device, &sm, nullptr, &mod) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cp.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main",
                nullptr};
    cp.layout = d->conv_pl;
    const VkResult r = d->CreateComputePipelines(d->device, VK_NULL_HANDLE, 1, &cp, nullptr, &d->conv_pipe);
    d->DestroyShaderModule(d->device, mod, nullptr);
    if (r != VK_SUCCESS) return false;
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSetRing},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kSetRing}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, kSetRing, 2, ps};
    if (d->CreateDescriptorPool(d->device, &dp, nullptr, &d->conv_pool) != VK_SUCCESS) return false;
    std::vector<VkDescriptorSetLayout> layouts(kSetRing, d->conv_dsl);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, d->conv_pool, kSetRing,
                                   layouts.data()};
    if (d->AllocateDescriptorSets(d->device, &ai, d->conv_sets) != VK_SUCCESS) return false;
    d->conv_failed = false;
    d->conv_ready = true;
    return true;
}

void conv_barrier(DeviceData* d, VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                          nullptr, 0, nullptr);
}

// One conversion: src (sampled, in src_layout) -> dst (storage, GENERAL), w x h texels from the top left.
void convert(DeviceData* d, VkCommandBuffer cmd, VkImageView src, VkImageLayout src_layout, VkImageView dst,
             uint32_t mode, uint32_t w, uint32_t h) {
    VkDescriptorSet set = d->conv_sets[d->conv_next++ % kSetRing];
    VkDescriptorImageInfo si{d->sampler, src, src_layout};
    VkDescriptorImageInfo di{VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w2[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &si, nullptr, nullptr},
                                  {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
                                   VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &di, nullptr, nullptr}};
    d->UpdateDescriptorSets(d->device, 2, w2, 0, nullptr);
    const uint32_t pc[4] = {mode, w, h, 0};
    d->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d->conv_pipe);
    d->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d->conv_pl, 0, 1, &set, 0, nullptr);
    d->CmdPushConstants(cmd, d->conv_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
    d->CmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
}

bool ensure_context(DeviceData* d, uint32_t ow, uint32_t oh) {
    if (d->ctx && d->ctx_w == ow && d->ctx_h == oh) return true;
    if (d->ctx_failed) return false;
    Inside in;
    if (!load_provider()) {
        d->ctx_failed = true;
        return false;
    }
    if (d->ctx) {  // a new output size: the old context goes once its frames are done (no vkDeviceWaitIdle here: other
                   // threads of the game may be submitting)
        d->retired_ctx.push_back({d->ctx, d->dispatches});
        d->ctx = nullptr;
    }
    const VkPhysicalDevice app_phys = app_physical_device(d->inst.get(), d->phys);
    if (!app_phys) {
        logf("the application's handle of the GPU was not found: Machlator's FSR 3.1 stays");
        d->ctx_failed = true;
        return false;
    }
    BackendVkDesc backend{};
    backend.header.type = kBackendVkDescType;
    backend.device = d->device;
    backend.physicalDevice = app_phys;
    backend.getDeviceProcAddr = loader_gdpa();
    ApiVersionDesc api{};
    api.header.type = kApiVersionDescType;
    api.apiVersion = d->inst->api_version;
    backend.header.pNext = &api.header;
    VelaNpuDesc npu{};
    const char* e = getenv("VELA_NPU");
    if (e && strcmp(e, "1") == 0) {
        npu.header.type = kVelaNpuDescType;
        npu.mode = 2;
        api.header.pNext = &npu.header;
    }
    ffxCreateContextDescUpscale up{};
    up.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    up.header.pNext = &backend.header;
    // Machlator's FSR 3.1 options (tools/build_fsr3_shaders.py): linear HDR colour, inverted depth, motion vectors at the
    // render size and not jittered. Its exposure is FSR's own or 1: auto exposure here.
    up.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
               FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    up.maxRenderSize = {ow, oh};
    up.maxUpscaleSize = {ow, oh};
    up.fpMessage = nullptr;
    ffxContext ctx = nullptr;
    const ffxReturnCode_t r = g_prov.create(&ctx, &up.header, nullptr);
    if (r != FFX_API_RETURN_OK || !ctx) {
        logf("FSR 4 context for %ux%u was not made (%d): Machlator's FSR 3.1 stays", ow, oh, (int)r);
        d->ctx_failed = true;
        return false;
    }
    d->ctx = ctx;
    d->ctx_w = ow;
    d->ctx_h = oh;
    ffxQueryGetProviderVersion pv{};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    const bool named = g_prov.query(&d->ctx, &pv.header) == FFX_API_RETURN_OK && pv.versionName;
    logf("FSR 4 (%s) made for %ux%u outputs%s", named ? pv.versionName : "?", ow, oh,
         npu.header.type ? ", Vela NPU requested" : "");
    return true;
}

FfxApiResource resource(VkImage img, VkFormat f, uint32_t w, uint32_t h, uint32_t state) {
    FfxApiResource r{};
    r.resource = reinterpret_cast<void*>(img);
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = ffx_format(f);
    r.description.width = w;
    r.description.height = h;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = 0;
    r.description.usage = is_depth(f) ? (FFX_API_RESOURCE_USAGE_DEPTHTARGET |
                                         (has_stencil(f) ? FFX_API_RESOURCE_USAGE_STENCILTARGET : 0))
                                      : FFX_API_RESOURCE_USAGE_READ_ONLY;
    if (state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS) r.description.usage |= FFX_API_RESOURCE_USAGE_UAV;
    r.state = state;
    return r;
}

bool off_file() {
    static const char* p = getenv("VELA_MTLFX_OFF_FILE");
    if (!p || !*p) return false;
    struct stat st;
    return stat(p, &st) == 0;
}

void note(DeviceData* d, const std::string& why) {
    ++d->fallbacks;
    if (why != d->last_problem || (d->fallbacks & 1023) == 0) {
        d->last_problem = why;
        logf("frame %llu: FSR 3.1 kept: %s", (unsigned long long)d->fallbacks, why.c_str());
    }
}

bool fsr4_color_format(VkFormat f) {
    return f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
}

// An input as FSR 4 reads it: the game's image, or a converted copy (layer image).
struct Input {
    VkImage image = VK_NULL_HANDLE;  // what FSR 4 reads
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImage src = VK_NULL_HANDLE;    // the game's image
    VkFormat src_format = VK_FORMAT_UNDEFINED;
    VkImageLayout src_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    Temp* temp = nullptr;            // set when converted
    uint32_t mode = 0;
};

// Records FSR 4 in place of Machlator's FSR 3.1 passes. False: nothing recorded (the caller records the held passes).
bool record_fsr4(DeviceData* d, VkCommandBuffer cmd, const Capture& c, const Binding& out) {
    std::lock_guard<std::mutex> l(d->ctx_mtx);
    if (d->disabled) return false;
    if (off_file()) return note(d, "off (VELA_MTLFX_OFF_FILE)"), false;
    const uint32_t rw = (uint32_t)c.c.render[0], rh = (uint32_t)c.c.render[1];
    const uint32_t ow = (uint32_t)c.c.upscale[0], oh = (uint32_t)c.c.upscale[1];
    if (!rw || !rh || !ow || !oh || rw > ow || rh > oh || ow > 3840 || oh > 2160 || rw < 64 || rh < 64)
        return note(d, "sizes " + std::to_string(rw) + "x" + std::to_string(rh) + " -> " + std::to_string(ow) + "x" +
                           std::to_string(oh) + " are outside FSR 4's range"), false;

    ViewInfo vcol, vdep, vmot, vout;
    ImageInfo icol, idep, imot, iout;
    {
        std::shared_lock<std::shared_mutex> s(d->mtx);
        auto view = [&](VkImageView v, ViewInfo& vi, ImageInfo& ii) {
            auto a = d->views.find(v);
            if (a == d->views.end()) return false;
            auto b = d->images.find(a->second.image);
            if (b == d->images.end()) return false;
            vi = a->second;
            ii = b->second;
            return true;
        };
        if (!view(c.color.view, vcol, icol) || !view(c.depth.view, vdep, idep) || !view(c.motion.view, vmot, imot) ||
            !view(out.view, vout, iout))
            return note(d, "an image of the frame is not known to the layer"), false;
    }
    auto single = [](const ViewInfo& v, const ImageInfo& i) {
        return v.base_layer == 0 && v.base_mip == 0 && i.samples == VK_SAMPLE_COUNT_1_BIT;
    };
    if (!single(vcol, icol) || !single(vdep, idep) || !single(vmot, imot) || !single(vout, iout))
        return note(d, "an input is not the first layer / mip of a single-sample image"), false;
    if (icol.w < rw || icol.h < rh || idep.w < rw || idep.h < rh || imot.w < rw || imot.h < rh)
        return note(d, "an input is smaller than the render size"), false;
    if (iout.w < ow || iout.h < oh) return note(d, "the output image is smaller than the output size"), false;
    if (!ensure_conv(d)) return note(d, "the conversion pass could not be made"), d->disabled = true, false;

    // Inputs: the game's image when FSR 4 takes it as it is, else a converted copy of the render size.
    Input in[3];
    in[0] = {vcol.image, icol.format, vcol.image, icol.format};
    in[1] = {vdep.image, idep.format, vdep.image, idep.format};
    in[2] = {vmot.image, imot.format, vmot.image, imot.format};
    const Binding* bind[3] = {&c.color, &c.depth, &c.motion};
    const ImageInfo* info[3] = {&icol, &idep, &imot};
    const bool exact[3] = {icol.w == rw && icol.h == rh, idep.w == rw && idep.h == rh, imot.w == rw && imot.h == rh};
    const bool direct[3] = {
        exact[0] && fsr4_color_format(icol.format),
        exact[1] && !c.std_depth &&
            (idep.format == VK_FORMAT_D32_SFLOAT || idep.format == VK_FORMAT_D32_SFLOAT_S8_UINT || idep.format == VK_FORMAT_R32_SFLOAT),
        exact[2] && imot.format == VK_FORMAT_R16G16_SFLOAT};
    const VkFormat conv_format[3] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16G16_SFLOAT};
    for (int i = 0; i < 3; ++i) {
        in[i].src_layout = bind[i]->layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : bind[i]->layout;
        if (direct[i]) continue;
        if (!(info[i]->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return note(d, "an input to convert is not sampled"), false;
        if (!make_temp(d, d->temp[i], conv_format[i], rw, rh))
            return note(d, "a converted input image could not be made"), false;
        in[i].temp = &d->temp[i];
        in[i].image = d->temp[i].image;
        in[i].format = conv_format[i];
        in[i].mode = (i == 1 && c.std_depth) ? 1u : 0u;
    }
    // Output: the game's when FSR 4 writes its format, else FSR 4 writes a layer image that is copied into it.
    const bool out_direct = (iout.format == VK_FORMAT_R16G16B16A16_SFLOAT || iout.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) &&
                            (iout.usage & VK_IMAGE_USAGE_STORAGE_BIT);
    if (!(iout.usage & VK_IMAGE_USAGE_STORAGE_BIT)) return note(d, "the output image is not a storage image"), false;
    if (!out_direct && !make_temp(d, d->temp[3], VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh))
        return note(d, "the output image of FSR 4 could not be made"), false;
    VkImageView src_view[3]{};
    for (int i = 0; i < 3; ++i)
        if (in[i].temp && !(src_view[i] = game_view(d, in[i].src, in[i].src_format, 0)))
            return note(d, "a view of an input could not be made"), false;
    VkImageView out_store = out_direct ? VK_NULL_HANDLE : game_view(d, vout.image, iout.format, 1);
    if (!out_direct && !out_store) return note(d, "a storage view of the output could not be made"), false;

    if (!ensure_context(d, ow, oh)) {
        d->disabled = true;
        return false;
    }
    sweep_retired(d);

    Inside inside;
    constexpr VkAccessFlags any = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    constexpr VkImageLayout RO = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, G = VK_IMAGE_LAYOUT_GENERAL;
    for (Temp& t : d->temp)
        if (t.image && t.fresh) barrier(d, cmd, t.image, t.format, VK_IMAGE_LAYOUT_UNDEFINED, G, 0, any), t.fresh = false;
    // conversions
    bool converted = false;
    for (int i = 0; i < 3; ++i)
        if (in[i].temp) convert(d, cmd, src_view[i], in[i].src_layout, in[i].temp->view, in[i].mode, rw, rh), converted = true;
    if (converted) conv_barrier(d, cmd);
    for (Input& x : in) {
        if (x.temp) barrier(d, cmd, x.image, x.format, G, RO, any, VK_ACCESS_SHADER_READ_BIT);
        else if (x.src_layout != RO) barrier(d, cmd, x.src, x.src_format, x.src_layout, RO, any, VK_ACCESS_SHADER_READ_BIT);
    }
    const VkImageLayout out_layout = out.layout == VK_IMAGE_LAYOUT_UNDEFINED ? G : out.layout;
    const VkImage fsr_out = out_direct ? vout.image : d->temp[3].image;
    const VkFormat fsr_out_format = out_direct ? iout.format : VK_FORMAT_R16G16B16A16_SFLOAT;
    if (out_direct) barrier(d, cmd, vout.image, iout.format, out_layout, G, any, any);
    else barrier(d, cmd, fsr_out, fsr_out_format, G, G, any, any);

    ffxDispatchDescUpscale u{};
    u.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    u.commandList = cmd;
    u.color = resource(in[0].image, in[0].format, rw, rh, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    u.depth = resource(in[1].image, in[1].format, rw, rh, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    u.motionVectors = resource(in[2].image, in[2].format, rw, rh, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    // (the output may be larger than the output size: FSR 4 writes its top-left ow x oh)
    u.output = resource(fsr_out, fsr_out_format, ow, oh, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    u.jitterOffset = {c.c.jitter[0], c.c.jitter[1]};  // MetalFX's jitter, as FSR's (Machlator passes it unchanged)
    // cbFSR3Upscaler holds the scale to UV units (MetalFX's motionVectorScale / render size): back to pixels
    u.motionVectorScale = {c.c.mv_scale[0] * (float)rw, c.c.mv_scale[1] * (float)rh};
    u.renderSize = {rw, rh};
    u.upscaleSize = {ow, oh};
    u.enableSharpening = false;
    u.sharpness = 0.0f;
    u.frameTimeDelta = std::clamp(c.c.delta_time, 0.0f, 1.0f) * 1000.0f;
    u.preExposure = 1.0f;
    u.reset = c.c.frame_index == 0.0f;
    // Machlator gives FSR 3.1 a 0.1 m near plane and an 80 degree horizontal field of view
    const float aspect_ratio = (float)rw / (float)rh;
    const float tan_half_x = c.c.tan_half_fov > 0.0f ? c.c.tan_half_fov : 0.8391f;
    u.cameraNear = 0.1f;
    u.cameraFar = 1000.0f;
    u.cameraFovAngleVertical = 2.0f * std::atan(tan_half_x / aspect_ratio);
    u.viewSpaceToMetersFactor = 1.0f;
    u.flags = 0;
    const ffxReturnCode_t r = g_prov.dispatch(&d->ctx, &u.header);

    for (Input& x : in) {
        if (x.temp) barrier(d, cmd, x.image, x.format, RO, G, VK_ACCESS_SHADER_READ_BIT, any);
        else if (x.src_layout != RO) barrier(d, cmd, x.src, x.src_format, RO, x.src_layout, VK_ACCESS_SHADER_READ_BIT, any);
    }
    if (out_direct) {
        barrier(d, cmd, vout.image, iout.format, G, out_layout, any, any);
    } else if (r == FFX_API_RETURN_OK) {
        conv_barrier(d, cmd);
        convert(d, cmd, d->temp[3].view, G, out_store, 2, ow, oh);  // into the game's output (GENERAL, as Machlator binds it)
        conv_barrier(d, cmd);
    }
    if (r != FFX_API_RETURN_OK) {
        // The provider records nothing when it refuses a dispatch (it validates first). A refusal for these inputs will
        // repeat: FSR 3.1 from now on.
        logf("FSR 4 refused the frame (%d): Machlator's FSR 3.1 from now on (FSR4_VK_LOG=1 says why)", (int)r);
        d->disabled = true;
        return false;
    }
    if (!d->last_problem.empty()) {  // FSR 4 again after frames of FSR 3.1 (the off file gone, say)
        logf("FSR 4: back after FSR 3.1 (%s)", d->last_problem.c_str());
        d->last_problem.clear();
    }
    if (d->dispatches++ == 0 || (u.reset && d->dispatches < 2000))
        logf("FSR 4: %ux%u -> %ux%u, jitter %+.3f %+.3f, mv scale %.1f %.1f%s | colour %s, depth %s, motion %s, output %s",
             rw, rh, ow, oh, u.jitterOffset.x, u.jitterOffset.y, u.motionVectorScale.x, u.motionVectorScale.y,
             u.reset ? " (history reset)" : "", in[0].temp ? "converted" : "direct",
             in[1].temp ? (in[1].mode == 1 ? "inverted" : "converted") : "direct", in[2].temp ? "converted" : "direct",
             out_direct ? "direct" : "copied");
    return true;
}

// The held passes as Machlator recorded them (FSR 3.1), then the current one.
void replay(DeviceData* d, VkCommandBuffer cmd, Capture& c) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    for (const Held& h : c.held) {
        d->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, h.pipe);
        d->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, h.layout, 0, 1, &h.set, 0, nullptr);
        d->CmdDispatch(cmd, h.x, h.y, h.z);
        d->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb,
                              0, nullptr, 0, nullptr);
    }
    if (!c.held.empty()) {
        d->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.pipe);
        d->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.layout, 0, 1, &c.set, 0, nullptr);
    }
    c.held.clear();
}

// Pass 0's set: the game's colour, depth and motion, and the constants.
bool capture_inputs(DeviceData* d, Capture& c, std::string& why) {
    SetInfo si;
    {
        std::shared_lock<std::shared_mutex> s(d->mtx);
        auto it = d->fsr3_sets.find(c.set);
        if (it == d->fsr3_sets.end()) return why = "pass 0's descriptor set is not known", false;
        si = it->second;
    }
    std::vector<std::pair<uint32_t, Binding>> sampled;
    const Binding* ubo = nullptr;
    for (auto& [n, b] : si.b) {
        if (b.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
            sampled.emplace_back(n, b);
        else if (b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b.range >= sizeof(Fsr3Constants))
            ubo = &b;
    }
    if (sampled.size() != 3 || !ubo) return why = "pass 0's set is not FSR 3.1's (3 inputs, 1 uniform block)", false;
    std::sort(sampled.begin(), sampled.end(), [](auto& a, auto& b) { return a.first < b.first; });
    // AMD's binding order is motion, depth, colour; the formats decide when they tell
    Binding by_order[3] = {sampled[0].second, sampled[1].second, sampled[2].second};
    c.motion = by_order[0];
    c.depth = by_order[1];
    c.color = by_order[2];
    {
        std::shared_lock<std::shared_mutex> s(d->mtx);
        VkFormat f[3];
        for (int i = 0; i < 3; ++i) {
            auto v = d->views.find(by_order[i].view);
            f[i] = v == d->views.end() ? VK_FORMAT_UNDEFINED : v->second.format;
        }
        int dep = -1, mot = -1;
        for (int i = 0; i < 3; ++i) {
            if (is_depth(f[i]) || f[i] == VK_FORMAT_R32_SFLOAT) dep = i;
            else if (two_channel(f[i])) mot = i;
        }
        if (dep >= 0 && mot >= 0 && dep != mot) {
            const int col = 3 - dep - mot;
            c.depth = by_order[dep];
            c.motion = by_order[mot];
            c.color = by_order[col];
        }
        auto bm = d->buffers.find(ubo->buffer);
        if (bm == d->buffers.end()) return why = "the uniform buffer is not known", false;
        auto mm = d->mapped.find(bm->second.mem);
        if (mm == d->mapped.end() || !mm->second.ptr) return why = "the uniform buffer is not mapped", false;
        const VkDeviceSize at = bm->second.offset + ubo->offset;
        if (at < mm->second.offset) return why = "the uniform block is outside the mapping", false;
        std::memcpy(&c.c, mm->second.ptr + (at - mm->second.offset), sizeof(Fsr3Constants));
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------- the hooks

VKAPI_ATTR VkResult VKAPI_CALL vml_CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* ci,
                                                        const VkAllocationCallbacks* a, VkPipelineLayout* out) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->CreatePipelineLayout(device, ci, a, out);
    if (r == VK_SUCCESS && !t_inside && ci->setLayoutCount == 1) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->playouts[*out] = ci->pSetLayouts[0];
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL vml_DestroyPipelineLayout(VkDevice device, VkPipelineLayout pl, const VkAllocationCallbacks* a) {
    DeviceData* d = device_of(key(device));
    if (!t_inside && pl) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->playouts.erase(pl);
    }
    d->DestroyPipelineLayout(device, pl, a);
}

bool spec_true(const VkSpecializationInfo* s, uint32_t id = 0) {
    if (!s || !s->pMapEntries || !s->pData) return false;
    for (uint32_t i = 0; i < s->mapEntryCount; ++i)
        if (s->pMapEntries[i].constantID == id && s->pMapEntries[i].size == 4 &&
            s->pMapEntries[i].offset + 4 <= s->dataSize) {
            uint32_t v;
            std::memcpy(&v, static_cast<const uint8_t*>(s->pData) + s->pMapEntries[i].offset, 4);
            return v != 0;
        }
    return false;
}

VKAPI_ATTR VkResult VKAPI_CALL vml_CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t n,
                                                          const VkComputePipelineCreateInfo* ci,
                                                          const VkAllocationCallbacks* a, VkPipeline* out) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->CreateComputePipelines(device, cache, n, ci, a, out);
    if (r != VK_SUCCESS || t_inside || n < kPasses + 1 || n > (uint32_t)DeviceData::kMaxPipes) return r;
    // Machlator's FSR 3.1 batch (runtime/graphics/metal/metal_runtime_mtlfx.inl, mtlfx::fsr3::ensure): the 8 passes with 8
    // different modules and layouts, then variants. A variant on a pass's module is that pass (specialization constant
    // 0 = true: prepare inputs for standard depth; 1 = true: prepare reactivity with a reactive mask, Machlator 0.5); one
    // on a module of its own is the accumulate pass through the device's cubic filter (Machlator 0.5, kAccumulateCubic).
    // The standard-depth variant of pass 0 is always there: it is what tells this batch from any other.
    for (uint32_t i = 0; i < kPasses; ++i) {
        if (spec_true(ci[i].stage.pSpecializationInfo, 0) || spec_true(ci[i].stage.pSpecializationInfo, 1)) return r;
        for (uint32_t j = i + 1; j < kPasses; ++j)
            if (ci[i].stage.module == ci[j].stage.module || ci[i].layout == ci[j].layout) return r;
    }
    int pass_of[DeviceData::kMaxPipes];
    bool std_of[DeviceData::kMaxPipes]{};
    bool have_std = false;
    for (uint32_t i = 0; i < n; ++i) {
        pass_of[i] = i < (uint32_t)kPasses ? (int)i : -1;
        if (i < (uint32_t)kPasses) continue;
        for (uint32_t k = 0; k < (uint32_t)kPasses; ++k)
            if (ci[i].stage.module == ci[k].stage.module) {
                if (ci[i].layout != ci[k].layout) return r;
                pass_of[i] = (int)k;
            }
        if (pass_of[i] == 0) {
            if (!spec_true(ci[i].stage.pSpecializationInfo, 0)) return r;
            std_of[i] = have_std = true;
        } else if (pass_of[i] < 0) {
            pass_of[i] = 6;  // accumulate, through the device's cubic filter
        }
    }
    if (!have_std) return r;
    std::unique_lock<std::shared_mutex> l(d->mtx);
    for (uint32_t i = 0; i < n; ++i)
        if (!d->playouts.count(ci[i].layout)) return r;
    for (uint32_t i = 0; i < n; ++i) {
        d->fsr3_dsl[d->playouts[ci[i].layout]] = pass_of[i];
        d->fsr3_pipe[i] = out[i];
        d->fsr3_pass[i] = pass_of[i];
        d->fsr3_std[i] = std_of[i];
    }
    d->fsr3_n = (int)n;
    d->fsr3_known.store(true, std::memory_order_release);
    logf("Machlator's FSR 3.1 passes found (MetalFX temporal scaler, %u pipelines): FSR 4 takes their place", n);
    return r;
}

VKAPI_ATTR void VKAPI_CALL vml_DestroyPipeline(VkDevice device, VkPipeline p, const VkAllocationCallbacks* a) {
    DeviceData* d = device_of(key(device));
    if (!t_inside && p && d->fsr3_known.load(std::memory_order_acquire)) {
        for (int i = 0; i < d->fsr3_n; ++i)
            if (d->fsr3_pipe[i] == p) {
                d->fsr3_known.store(false, std::memory_order_release);
                break;
            }
    }
    d->DestroyPipeline(device, p, a);
}

VKAPI_ATTR VkResult VKAPI_CALL vml_AllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* ai,
                                                          VkDescriptorSet* out) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->AllocateDescriptorSets(device, ai, out);
    if (r != VK_SUCCESS || t_inside) return r;
    std::unique_lock<std::shared_mutex> l(d->mtx);
    if (d->fsr3_dsl.empty()) return r;
    for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) {
        auto it = d->fsr3_dsl.find(ai->pSetLayouts[i]);
        if (it != d->fsr3_dsl.end()) d->fsr3_sets[out[i]].pass = it->second;
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL vml_FreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t n,
                                                      const VkDescriptorSet* sets) {
    DeviceData* d = device_of(key(device));
    if (!t_inside) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        if (!d->fsr3_sets.empty())
            for (uint32_t i = 0; i < n; ++i) d->fsr3_sets.erase(sets[i]);
    }
    return d->FreeDescriptorSets(device, pool, n, sets);
}

VKAPI_ATTR void VKAPI_CALL vml_UpdateDescriptorSets(VkDevice device, uint32_t nw, const VkWriteDescriptorSet* w,
                                                    uint32_t nc, const VkCopyDescriptorSet* c) {
    DeviceData* d = device_of(key(device));
    if (!t_inside && nw) {
        bool any = false;
        {
            std::shared_lock<std::shared_mutex> s(d->mtx);
            if (!d->fsr3_sets.empty())
                for (uint32_t i = 0; i < nw && !any; ++i) any = d->fsr3_sets.count(w[i].dstSet) != 0;
        }
        if (any) {
            std::unique_lock<std::shared_mutex> l(d->mtx);
            for (uint32_t i = 0; i < nw; ++i) {
                auto it = d->fsr3_sets.find(w[i].dstSet);
                if (it == d->fsr3_sets.end()) continue;
                for (uint32_t k = 0; k < w[i].descriptorCount; ++k) {
                    Binding& b = it->second.b[w[i].dstBinding + w[i].dstArrayElement + k];
                    b.type = w[i].descriptorType;
                    if (w[i].pImageInfo && (b.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                                            b.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                                            b.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
                        b.view = w[i].pImageInfo[k].imageView;
                        b.layout = w[i].pImageInfo[k].imageLayout;
                    } else if (w[i].pBufferInfo && b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                        b.buffer = w[i].pBufferInfo[k].buffer;
                        b.offset = w[i].pBufferInfo[k].offset;
                        b.range = w[i].pBufferInfo[k].range;
                    }
                }
            }
        }
    }
    d->UpdateDescriptorSets(device, nw, w, nc, c);
}

VKAPI_ATTR VkResult VKAPI_CALL vml_CreateImage(VkDevice device, const VkImageCreateInfo* ci,
                                               const VkAllocationCallbacks* a, VkImage* out) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->CreateImage(device, ci, a, out);
    if (r == VK_SUCCESS && !t_inside && ci->imageType == VK_IMAGE_TYPE_2D) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->images[*out] = {ci->format, ci->extent.width, ci->extent.height, ci->arrayLayers, ci->mipLevels, ci->usage,
                           ci->samples};
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL vml_DestroyImage(VkDevice device, VkImage img, const VkAllocationCallbacks* a) {
    DeviceData* d = device_of(key(device));
    if (!t_inside && img) {
        {
            std::unique_lock<std::shared_mutex> l(d->mtx);
            d->images.erase(img);
        }
        forget_game_views(d, img);
    }
    d->DestroyImage(device, img, a);
}

VKAPI_ATTR VkResult VKAPI_CALL vml_CreateImageView(VkDevice device, const VkImageViewCreateInfo* ci,
                                                   const VkAllocationCallbacks* a, VkImageView* out) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->CreateImageView(device, ci, a, out);
    if (r == VK_SUCCESS && !t_inside) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        if (d->images.count(ci->image))
            d->views[*out] = {ci->image, ci->format, ci->subresourceRange.baseArrayLayer, ci->subresourceRange.baseMipLevel};
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL vml_DestroyImageView(VkDevice device, VkImageView v, const VkAllocationCallbacks* a) {
    DeviceData* d = device_of(key(device));
    if (!t_inside && v) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->views.erase(v);
    }
    d->DestroyImageView(device, v, a);
}

VKAPI_ATTR VkResult VKAPI_CALL vml_BindBufferMemory(VkDevice device, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->BindBufferMemory(device, b, m, off);
    if (r == VK_SUCCESS && !t_inside) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->buffers[b] = {m, off};
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL vml_BindBufferMemory2(VkDevice device, uint32_t n, const VkBindBufferMemoryInfo* bi) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->BindBufferMemory2(device, n, bi);
    if (r == VK_SUCCESS && !t_inside) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        for (uint32_t i = 0; i < n; ++i) d->buffers[bi[i].buffer] = {bi[i].memory, bi[i].memoryOffset};
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL vml_MapMemory(VkDevice device, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize size,
                                             VkMemoryMapFlags f, void** pp) {
    DeviceData* d = device_of(key(device));
    const VkResult r = d->MapMemory(device, m, off, size, f, pp);
    if (r == VK_SUCCESS && !t_inside && pp && *pp) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->mapped[m] = {static_cast<uint8_t*>(*pp), off};
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL vml_UnmapMemory(VkDevice device, VkDeviceMemory m) {
    DeviceData* d = device_of(key(device));
    if (!t_inside) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->mapped.erase(m);
    }
    d->UnmapMemory(device, m);
}

VKAPI_ATTR void VKAPI_CALL vml_FreeMemory(VkDevice device, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    DeviceData* d = device_of(key(device));
    if (!t_inside && m) {
        std::unique_lock<std::shared_mutex> l(d->mtx);
        d->mapped.erase(m);
    }
    d->FreeMemory(device, m, a);
}

VKAPI_ATTR void VKAPI_CALL vml_CmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipeline p) {
    DeviceData* d = device_of(key(cmd));
    if (!t_inside && bp == VK_PIPELINE_BIND_POINT_COMPUTE && d->fsr3_known.load(std::memory_order_acquire)) {
        Capture& c = t_cap;
        int pass = -1;
        bool std_depth = false;
        for (int i = 0; i < d->fsr3_n; ++i)
            if (d->fsr3_pipe[i] == p) pass = d->fsr3_pass[i], std_depth = d->fsr3_std[i];
        if (pass >= 0) {
            if (c.cmd != cmd) {  // another command buffer: whatever was held for the old one is gone with its frame
                c.held.clear();
                c.intercept = false;
            }
            c.cmd = cmd;
            c.pass = pass;
            c.pipe = p;
            c.std_depth = std_depth;
        } else if (c.cmd == cmd) {
            c.pass = -1;
        }
    }
    d->CmdBindPipeline(cmd, bp, p);
}

VKAPI_ATTR void VKAPI_CALL vml_CmdBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint bp, VkPipelineLayout l,
                                                     uint32_t first, uint32_t n, const VkDescriptorSet* sets,
                                                     uint32_t ndyn, const uint32_t* dyn) {
    DeviceData* d = device_of(key(cmd));
    if (!t_inside && bp == VK_PIPELINE_BIND_POINT_COMPUTE) {
        Capture& c = t_cap;
        if (c.cmd == cmd && c.pass >= 0 && first == 0 && n >= 1) {
            c.layout = l;
            c.set = sets[0];
        }
    }
    d->CmdBindDescriptorSets(cmd, bp, l, first, n, sets, ndyn, dyn);
}

VKAPI_ATTR void VKAPI_CALL vml_CmdDispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
    DeviceData* d = device_of(key(cmd));
    Capture& c = t_cap;
    if (t_inside || c.cmd != cmd || c.pass < 0 || !d->fsr3_known.load(std::memory_order_acquire)) {
        d->CmdDispatch(cmd, x, y, z);
        return;
    }
    if (c.pass == 0) {  // a new frame
        c.held.clear();
        c.intercept = false;
        std::string why;
        if (!d->provider_ready || d->disabled) {
            // nothing to do: Machlator's FSR 3.1
        } else if (!capture_inputs(d, c, why)) {
            std::lock_guard<std::mutex> l(d->ctx_mtx);
            note(d, why);
        } else {
            c.intercept = true;
        }
    }
    if (!c.intercept) {
        d->CmdDispatch(cmd, x, y, z);
        return;
    }
    if (c.pass != kRcas) {
        c.held.push_back({c.pipe, c.layout, c.set, x, y, z});
        return;
    }
    // pass 7: FSR 4 into its output, or the held passes and this one
    c.intercept = false;
    Binding out;
    bool have_out = false;
    {
        std::shared_lock<std::shared_mutex> s(d->mtx);
        auto it = d->fsr3_sets.find(c.set);
        if (it != d->fsr3_sets.end())
            for (auto& [n, b] : it->second.b)
                if (b.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) out = b, have_out = true;
    }
    if (have_out && c.held.size() == kPasses - 1 && record_fsr4(d, cmd, c, out)) {
        c.held.clear();
        return;
    }
    if (!have_out || c.held.size() != kPasses - 1) {
        std::lock_guard<std::mutex> l(d->ctx_mtx);
        note(d, "the passes were not recorded as expected");
    }
    replay(d, cmd, c);
    d->CmdDispatch(cmd, x, y, z);
}

VKAPI_ATTR void VKAPI_CALL vml_DestroyDevice(VkDevice device, const VkAllocationCallbacks* a) {
    std::shared_ptr<DeviceData> d;
    {
        std::lock_guard<std::mutex> l(g_dev_mtx);
        auto it = g_devices.find(key(device));
        if (it != g_devices.end()) d = it->second;
        if (it != g_devices.end()) g_devices.erase(it);
        if (d && g_first_device == d.get())
            g_first_device = g_devices.empty() ? nullptr : g_devices.begin()->second.get();
    }
    if (!d) return;
    {
        Inside in;
        std::lock_guard<std::mutex> l(d->ctx_mtx);
        if (d->ctx || !d->retired_ctx.empty()) {
            d->DeviceWaitIdle(device);  // (vkDestroyDevice: the game is done with the device)
            if (d->ctx) g_prov.destroy(&d->ctx, nullptr);
            for (RetiredCtx& r : d->retired_ctx) g_prov.destroy(&r.ctx, nullptr);
        }
        if (d->conv_ready || !d->retired.empty()) d->DeviceWaitIdle(device);
        for (Temp& t : d->temp) destroy_temp(d.get(), t);
        for (Retired& r : d->retired) destroy_temp(d.get(), r.t);
        {
            std::lock_guard<std::mutex> vl(d->vmtx);
            for (auto& [img, m] : d->own_views)
                for (auto& [k, v] : m) d->DestroyImageView(device, v, nullptr);
        }
        if (d->conv_pool) d->DestroyDescriptorPool(device, d->conv_pool, nullptr);
        if (d->conv_pipe) d->DestroyPipeline(device, d->conv_pipe, nullptr);
        if (d->conv_pl) d->DestroyPipelineLayout(device, d->conv_pl, nullptr);
        if (d->conv_dsl) d->DestroyDescriptorSetLayout(device, d->conv_dsl, nullptr);
        if (d->sampler) d->DestroySampler(device, d->sampler, nullptr);
        if (d->dispatches || d->fallbacks)
            logf("device closed: %llu frames with FSR 4, %llu with FSR 3.1", (unsigned long long)d->dispatches,
                 (unsigned long long)d->fallbacks);
    }
    d->DestroyDevice(device, a);
}

PFN_vkVoidFunction device_hook(const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vml_GetDeviceProcAddr(VkDevice device, const char* name);

// --------------------------------------------------------------------------------------------- device creation


// FSR 4's device requirements, switched on in the game's create info (vml_CreateDevice).
struct Requirements {
    VkDeviceCreateInfo ci{};
    std::vector<const char*> exts;
    VkPhysicalDeviceFeatures core{};
    // structures put in front of the game's chain
    VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutable_{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
    VkPhysicalDeviceDescriptorBufferFeaturesEXT descbuf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    VkPhysicalDeviceComputeShaderDerivativesFeaturesNV deriv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_NV};
    // the game's structures that were changed, and their bytes before
    struct Saved {
        void* node;
        std::vector<uint8_t> bytes;
    };
    std::vector<Saved> saved;

    template <typename T>
    T* save(const VkBaseInStructure* node) {
        T* t = reinterpret_cast<T*>(const_cast<VkBaseInStructure*>(node));
        Saved s{t, std::vector<uint8_t>(sizeof(T))};
        std::memcpy(s.bytes.data(), t, sizeof(T));
        saved.push_back(std::move(s));
        return t;
    }
    void restore() {
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) std::memcpy(it->node, it->bytes.data(), it->bytes.size());
        saved.clear();
    }

    bool apply(InstanceData* inst, VkPhysicalDevice phys, const VkDeviceCreateInfo* in) {
        auto fail = [&](const char* why) {
            restore();
            logf("FSR 4 cannot run on this device (%s): Machlator's FSR 3.1 stays", why);
            return false;
        };
        if (!inst->GetPhysicalDeviceFeatures2) return fail("no vkGetPhysicalDeviceFeatures2");
        // what the device has
        VkPhysicalDeviceComputeShaderDerivativesFeaturesNV s_deriv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_NV};
        VkPhysicalDeviceDescriptorBufferFeaturesEXT s_descbuf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT, &s_deriv};
        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT s_mut{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, &s_descbuf};
        VkPhysicalDeviceVulkan13Features s13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &s_mut};
        VkPhysicalDeviceVulkan12Features s12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &s13};
        VkPhysicalDeviceFeatures2 s2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &s12};
        inst->GetPhysicalDeviceFeatures2(phys, &s2);
        const VkPhysicalDeviceFeatures& sf = s2.features;
        if (!sf.shaderInt16 || !sf.shaderStorageImageReadWithoutFormat || !sf.shaderStorageImageWriteWithoutFormat ||
            !s12.shaderFloat16 || !s12.shaderInt8 || !s12.storageBuffer8BitAccess || !s12.runtimeDescriptorArray ||
            !s12.descriptorBindingVariableDescriptorCount || !s12.bufferDeviceAddress || !s13.synchronization2 ||
            !s13.shaderIntegerDotProduct || !s_mut.mutableDescriptorType || !s_descbuf.descriptorBuffer ||
            !s_deriv.computeDerivativeGroupLinear)
            return fail("a feature FSR 4 needs is missing");
        uint32_t n = 0;
        inst->EnumerateDeviceExtensionProperties(phys, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> props(n);
        inst->EnumerateDeviceExtensionProperties(phys, nullptr, &n, props.data());
        auto has = [&](const char* e) {
            for (auto& p : props)
                if (!strcmp(p.extensionName, e)) return true;
            return false;
        };
        static const char* kNeeded[] = {"VK_EXT_mutable_descriptor_type", "VK_EXT_descriptor_buffer",
                                        "VK_KHR_compute_shader_derivatives"};
        exts.assign(in->ppEnabledExtensionNames, in->ppEnabledExtensionNames + in->enabledExtensionCount);
        for (const char* e : kNeeded) {
            if (!has(e)) return fail(e);
            bool on = false;
            for (const char* x : exts) on |= !strcmp(x, e);
            if (!on) exts.push_back(e);
        }

        ci = *in;
        ci.enabledExtensionCount = (uint32_t)exts.size();
        ci.ppEnabledExtensionNames = exts.data();
        bool f2 = false, v12 = false, v13 = false, have_mut = false, have_descbuf = false, have_deriv = false;
        for (auto* p = static_cast<const VkBaseInStructure*>(in->pNext); p; p = p->pNext) {
            switch ((int)p->sType) {
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: {
                    auto* t = save<VkPhysicalDeviceFeatures2>(p);
                    t->features.shaderInt16 = t->features.shaderStorageImageReadWithoutFormat =
                        t->features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
                    f2 = true;
                    break;
                }
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
                    auto* t = save<VkPhysicalDeviceVulkan12Features>(p);
                    t->shaderFloat16 = t->shaderInt8 = t->storageBuffer8BitAccess = t->runtimeDescriptorArray =
                        t->descriptorBindingVariableDescriptorCount = t->bufferDeviceAddress = VK_TRUE;
                    if (t->vulkanMemoryModel && s12.vulkanMemoryModelDeviceScope) t->vulkanMemoryModelDeviceScope = VK_TRUE;
                    v12 = true;
                    break;
                }
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
                    auto* t = save<VkPhysicalDeviceVulkan13Features>(p);
                    t->synchronization2 = t->shaderIntegerDotProduct = VK_TRUE;
                    v13 = true;
                    break;
                }
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT:
                    save<VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT>(p)->mutableDescriptorType = VK_TRUE;
                    have_mut = true;
                    break;
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT:
                    save<VkPhysicalDeviceDescriptorBufferFeaturesEXT>(p)->descriptorBuffer = VK_TRUE;
                    have_descbuf = true;
                    break;
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_NV:
                    save<VkPhysicalDeviceComputeShaderDerivativesFeaturesNV>(p)->computeDerivativeGroupLinear = VK_TRUE;
                    have_deriv = true;
                    break;
                // the promoted structures that may not stand beside VkPhysicalDeviceVulkan12/13Features
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES:
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES:
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES:
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES:
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES:
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES:
                    return fail("the game chains Vulkan 1.2 / 1.3 features one by one (not handled yet)");
                default:
                    break;
            }
        }
        if (!v12 || !v13) return fail("the game does not chain VkPhysicalDeviceVulkan12Features / 13Features");
        if (!f2) {
            if (in->pEnabledFeatures) core = *in->pEnabledFeatures;
            core.shaderInt16 = core.shaderStorageImageReadWithoutFormat = core.shaderStorageImageWriteWithoutFormat = VK_TRUE;
            ci.pEnabledFeatures = &core;
        }
        const void* head = in->pNext;
        if (!have_deriv) deriv.computeDerivativeGroupLinear = VK_TRUE, deriv.pNext = const_cast<void*>(head), head = &deriv;
        if (!have_descbuf) descbuf.descriptorBuffer = VK_TRUE, descbuf.pNext = const_cast<void*>(head), head = &descbuf;
        if (!have_mut) mutable_.mutableDescriptorType = VK_TRUE, mutable_.pNext = const_cast<void*>(head), head = &mutable_;
        ci.pNext = head;
        return true;
    }
};

VkLayerDeviceCreateInfo* device_chain(const VkDeviceCreateInfo* ci, VkLayerFunction f) {
    auto* p = (VkLayerDeviceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == f))
        p = (VkLayerDeviceCreateInfo*)p->pNext;
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL vml_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                                const VkAllocationCallbacks* a, VkDevice* out) {
    VkLayerDeviceCreateInfo* link = device_chain(ci, VK_LAYER_LINK_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    std::shared_ptr<InstanceData> inst = instance_of(key(phys));
    if (!inst) return VK_ERROR_INITIALIZATION_FAILED;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst->instance, "vkCreateDevice"));

    // FSR 4's device requirements (fsr4vk provider/vulkan_device_features.hpp, INTEGRATION-CONTRACT.md) are switched on
    // in the game's own create info: the feature structures it already chains get the bits (restored after the call),
    // the ones it does not chain are put in front, and the missing extensions are added. (The provider's own
    // negotiation, ffxQuery VK_PREPARE_DEVICE, refuses structures it does not know, and Machlator chains many.)
    bool prepared = false;
    Requirements req;
    // diagnosis: VELA_MTLFX_FEATURES=0 the layer alone; =load the provider loaded, the device as the game asked
    const char* fe = getenv("VELA_MTLFX_FEATURES");
    if (fe && !strcmp(fe, "0")) logf("VELA_MTLFX_FEATURES=0: the device is created as the game asked; no FSR 4");
    else if (fe && !strcmp(fe, "load")) logf("VELA_MTLFX_FEATURES=load: provider %s, the device as the game asked; no FSR 4",
                                            load_provider() ? "loaded" : "not loaded");
    else if (provider_present()) prepared = req.apply(inst.get(), phys, ci);  // (the provider itself loads at the first frame)
    VkDeviceCreateInfo final_ci = prepared ? req.ci : *ci;
    VkLayerDeviceLink* next_link = link->u.pLayerInfo->pNext;
    link->u.pLayerInfo = next_link;
    VkResult r = create(phys, &final_ci, a, out);
    req.restore();
    if (prepared && r != VK_SUCCESS) {
        logf("the device with FSR 4's requirements was not created (%d): created as the game asked", (int)r);
        link->u.pLayerInfo = next_link;
        r = create(phys, ci, a, out);
        prepared = false;
    }
    if (r != VK_SUCCESS) return r;

    auto d = std::make_shared<DeviceData>();
    d->device = *out;
    d->phys = phys;
    d->inst = inst;
    d->gdpa = gdpa;
    d->provider_ready = prepared;
#define VML_LOAD(n) d->n = reinterpret_cast<PFN_vk##n>(gdpa(*out, "vk" #n));
    VML_DEV_FUNCS(VML_LOAD)
#undef VML_LOAD
    {
        std::lock_guard<std::mutex> l(g_dev_mtx);
        g_devices[key(*out)] = d;
        if (!g_first_device) g_first_device = d.get();
    }
    logf("layer build %d: device created%s", VML_BUILD,
         prepared ? " with the FSR 4 provider's requirements" : " (no FSR 4: Machlator's FSR 3.1)");
    return VK_SUCCESS;
}

// ------------------------------------------------------------------------------------------- instance creation

VKAPI_ATTR VkResult VKAPI_CALL vml_CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a,
                                                  VkInstance* out) {
    auto* link = (VkLayerInstanceCreateInfo*)ci->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = (VkLayerInstanceCreateInfo*)link->pNext;
    if (!link) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    const VkResult r = create(ci, a, out);
    if (r != VK_SUCCESS) return r;
    auto in = std::make_shared<InstanceData>();
    in->instance = *out;
    in->gipa = gipa;
    if (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion) in->api_version = ci->pApplicationInfo->apiVersion;
    if (in->api_version < VK_API_VERSION_1_1) in->api_version = VK_API_VERSION_1_1;
    in->DestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(*out, "vkDestroyInstance"));
    in->EnumerateDeviceExtensionProperties =
        reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gipa(*out, "vkEnumerateDeviceExtensionProperties"));
    in->GetPhysicalDeviceFeatures2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(*out, "vkGetPhysicalDeviceFeatures2"));
    if (!in->GetPhysicalDeviceFeatures2)
        in->GetPhysicalDeviceFeatures2 =
            reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(*out, "vkGetPhysicalDeviceFeatures2KHR"));
    in->GetPhysicalDeviceMemoryProperties =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(*out, "vkGetPhysicalDeviceMemoryProperties"));
    in->GetPhysicalDeviceFormatProperties =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(gipa(*out, "vkGetPhysicalDeviceFormatProperties"));
    std::lock_guard<std::mutex> l(g_inst_mtx);
    g_instances[key(*out)] = in;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL vml_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* a) {
    std::shared_ptr<InstanceData> in;
    {
        std::lock_guard<std::mutex> l(g_inst_mtx);
        auto it = g_instances.find(key(instance));
        if (it == g_instances.end()) return;
        in = it->second;
        g_instances.erase(it);
    }
    in->DestroyInstance(instance, a);
}

PFN_vkVoidFunction device_hook(const char* name) {
#define VML_HOOK(n) if (!strcmp(name, "vk" #n)) return reinterpret_cast<PFN_vkVoidFunction>(&vml_##n);
    VML_HOOK(DestroyDevice) VML_HOOK(CreatePipelineLayout) VML_HOOK(DestroyPipelineLayout)
    VML_HOOK(CreateComputePipelines) VML_HOOK(DestroyPipeline) VML_HOOK(AllocateDescriptorSets)
    VML_HOOK(FreeDescriptorSets) VML_HOOK(UpdateDescriptorSets) VML_HOOK(CreateImage) VML_HOOK(DestroyImage)
    VML_HOOK(CreateImageView) VML_HOOK(DestroyImageView) VML_HOOK(BindBufferMemory) VML_HOOK(BindBufferMemory2)
    VML_HOOK(MapMemory) VML_HOOK(UnmapMemory) VML_HOOK(FreeMemory) VML_HOOK(CmdBindPipeline)
    VML_HOOK(CmdBindDescriptorSets) VML_HOOK(CmdDispatch) VML_HOOK(GetDeviceProcAddr)
    if (!strcmp(name, "vkBindBufferMemory2KHR")) return reinterpret_cast<PFN_vkVoidFunction>(&vml_BindBufferMemory2);
#undef VML_HOOK
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vml_GetDeviceProcAddr(VkDevice device, const char* name) {
    DeviceData* d = device_of(key(device));
    if (!d) return nullptr;
    PFN_vkVoidFunction next = d->gdpa(device, name);
    if (!strcmp(name, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&vml_GetDeviceProcAddr);
    if (!next) return nullptr;  // (a function the device does not have stays absent)
    if (PFN_vkVoidFunction f = device_hook(name)) return f;
    return next;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vml_GetInstanceProcAddr(VkInstance instance, const char* name) {
    if (!strcmp(name, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(&vml_GetInstanceProcAddr);
    if (!strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(&vml_CreateInstance);
    if (!strcmp(name, "vkDestroyInstance")) return reinterpret_cast<PFN_vkVoidFunction>(&vml_DestroyInstance);
    if (!strcmp(name, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(&vml_CreateDevice);
    if (PFN_vkVoidFunction f = device_hook(name)) return f;
    if (!instance) return nullptr;
    std::shared_ptr<InstanceData> in = instance_of(key(instance));
    return in ? in->gipa(instance, name) : nullptr;
}

}  // namespace

VML_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vml_vkGetInstanceProcAddr(VkInstance instance, const char* name) {
    return vml_GetInstanceProcAddr(instance, name);
}

VML_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vml_vkGetDeviceProcAddr(VkDevice device, const char* name) {
    return vml_GetDeviceProcAddr(device, name);
}
