// SPDX-License-Identifier: MIT
#include <string.h>
#include <unistd.h>

#include <cstring>
#include <stdexcept>

#include "swag/gpu/gpu.h"

namespace swag::gpu {

#define VKR(expr)                                                                          \
    do {                                                                                   \
        VkResult _r = (expr);                                                              \
        if (_r != VK_SUCCESS) {                                                            \
            if (err) *err = std::string(#expr) + " failed: VkResult " + std::to_string(_r); \
            return nullptr;                                                                \
        }                                                                                  \
    } while (0)

std::string fourcc_str(uint32_t f) {
    char s[5] = {char(f & 0xff), char((f >> 8) & 0xff), char((f >> 16) & 0xff), char((f >> 24) & 0xff), 0};
    return s;
}

static constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) |
           (uint32_t(uint8_t(d)) << 24);
}

VkFormat vk_format_for_fourcc(uint32_t f, bool* linear_fp16) {
    if (linear_fp16) *linear_fp16 = false;
    switch (f) {
    case fourcc('A', 'R', '2', '4'):
    case fourcc('X', 'R', '2', '4'): return VK_FORMAT_B8G8R8A8_UNORM;
    case fourcc('A', 'B', '2', '4'):
    case fourcc('X', 'B', '2', '4'): return VK_FORMAT_R8G8B8A8_UNORM;
    case fourcc('A', 'R', '3', '0'):
    case fourcc('X', 'R', '3', '0'): return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case fourcc('A', 'B', '3', '0'):
    case fourcc('X', 'B', '3', '0'): return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case fourcc('A', 'B', '4', 'H'):
    case fourcc('X', 'B', '4', 'H'):
        if (linear_fp16) *linear_fp16 = true;
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

GpuContext::CuScope::CuScope(const GpuContext& g) : g(g) { g.cu->cuCtxPushCurrent(g.cu_ctx); }
GpuContext::CuScope::~CuScope() {
    CUcontext c;
    g.cu->cuCtxPopCurrent(&c);
}

std::unique_ptr<GpuContext> GpuContext::create(std::string* err, bool high_priority) {
    std::unique_ptr<GpuContext> g(new GpuContext());
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "swagstream";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VKR(vkCreateInstance(&ici, nullptr, &g->instance));

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g->instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(g->instance, &n, devs.data());
    for (auto d : devs) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        if (p.vendorID == 0x10de) {
            g->phys = d;
            g->device_name = p.deviceName;
            g->timestamp_period_ns = p.limits.timestampPeriod;
            break;
        }
    }
    if (!g->phys) {
        if (err) *err = "no NVIDIA Vulkan device";
        return nullptr;
    }
    VkPhysicalDeviceIDProperties idp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &idp};
    vkGetPhysicalDeviceProperties2(g->phys, &p2);
    memcpy(g->uuid, idp.deviceUUID, VK_UUID_SIZE);

    // Queue family policy (measured, docs/results/host-capture-encode.md §5): with REALTIME global priority
    // (needs CAP_SYS_NICE) the graphics family wins under a GPU-bound game (CSC wait 1.66 -> 0.70 ms); REALTIME
    // on the async-compute family did not help. Without it, async compute at default priority.
    // SWAG_VK_QUEUE=async|graphics forces a family (A/B testing).
    vkGetPhysicalDeviceQueueFamilyProperties(g->phys, &n, nullptr);
    std::vector<VkQueueFamilyProperties> qf(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g->phys, &n, qf.data());
    int fam_async = -1, fam_gfx = -1;
    for (uint32_t i = 0; i < n; i++) {
        bool comp = qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT, gfx = qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT;
        if (comp && !gfx && fam_async < 0) fam_async = int(i);
        if (comp && gfx && fam_gfx < 0) fam_gfx = int(i);
    }
    if (fam_async < 0) fam_async = fam_gfx;
    if (fam_gfx < 0) fam_gfx = fam_async;
    const char* qenv = getenv("SWAG_VK_QUEUE");
    std::string qmode = qenv ? qenv : "async";  // "auto" = graphics family when REALTIME is granted
    auto pick = [&](bool realtime) {
        int f = qmode == "graphics" ? fam_gfx : qmode == "async" ? fam_async : (realtime ? fam_gfx : fam_async);
        g->queue_family = uint32_t(f);
        g->async_compute = f != fam_gfx;
    };
    pick(false);

    std::vector<const char*> exts = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,     VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    };
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g->phys, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> have(ne);
    vkEnumerateDeviceExtensionProperties(g->phys, nullptr, &ne, have.data());
    auto has = [&](const char* e) {
        for (auto& h : have)
            if (!strcmp(h.extensionName, e)) return true;
        return false;
    };
    bool gp = high_priority && has(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
    if (gp) exts.push_back(VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);

    float prio = 1.0f;
    VkDeviceQueueGlobalPriorityCreateInfoKHR gpi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR};
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g->queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.timelineSemaphore = VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(exts.size());
    dci.ppEnabledExtensionNames = exts.data();

    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    // SWAG_VK_PRIORITY=realtime|high|default caps the level tried first (A/B testing).
    const char* want_prio = getenv("SWAG_VK_PRIORITY");
    // Default is NO global priority: at 19:35:09 on 2026-12-11 the GPU hit Xid 51 (BAD_TSG on runlist 0) +
    // Xid 154 (reset required) seconds after a REALTIME channel on the graphics family started next to mpv and
    // other GPU clients. Until that is understood, realtime/high are opt-in only.
    std::string want = want_prio ? want_prio : "default";
    if (gp && want != "default") {
        // REALTIME needs CAP_SYS_NICE on most drivers; fall back step by step.
        const std::pair<VkQueueGlobalPriorityKHR, const char*> levels[] = {
            {VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR, "realtime"},
            {VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR, "high"},
        };
        std::string tried;
        for (auto& [lvl, name] : levels) {
            if (want == "high" && lvl == VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR) continue;
            gpi.globalPriority = lvl;
            qci.pNext = &gpi;
            pick(lvl == VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR);
            qci.queueFamilyIndex = g->queue_family;
            r = vkCreateDevice(g->phys, &dci, nullptr, &g->device);
            if (r == VK_SUCCESS) {
                g->queue_priority = name + tried;
                break;
            }
            tried += std::string(" (") + name + " refused: VkResult " + std::to_string(r) + ")";
        }
        if (r != VK_SUCCESS) g->queue_priority_note = tried;
        if (r != VK_SUCCESS) {
            exts.pop_back();
            dci.enabledExtensionCount = uint32_t(exts.size());
        }
    }
    if (gp && want == "default") {
        exts.pop_back();
        dci.enabledExtensionCount = uint32_t(exts.size());
    }
    if (r != VK_SUCCESS) {
        qci.pNext = nullptr;
        pick(false);
        qci.queueFamilyIndex = g->queue_family;
        VKR(vkCreateDevice(g->phys, &dci, nullptr, &g->device));
        g->queue_priority = "default" + g->queue_priority_note;
    }
    vkGetDeviceQueue(g->device, g->queue_family, 0, &g->queue);
#define LOADFN(name) g->name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(g->device, #name))
    LOADFN(vkGetMemoryFdKHR);
    LOADFN(vkGetMemoryFdPropertiesKHR);
    LOADFN(vkGetImageDrmFormatModifierPropertiesEXT);
    LOADFN(vkGetSemaphoreFdKHR);
    LOADFN(vkImportSemaphoreFdKHR);
#undef LOADFN

    // CUDA on the same GPU (match UUID).
    std::string cerr;
    g->cu = cuda_api(&cerr);
    if (!g->cu) {
        if (err) *err = cerr;
        return nullptr;
    }
    int ncu = 0;
    g->cu->cuDeviceGetCount(&ncu);
    bool found = false;
    for (int i = 0; i < ncu && !found; i++) {
        CUdevice d;
        CUuuid u;
        if (g->cu->cuDeviceGet(&d, i) == CUDA_SUCCESS && g->cu->cuDeviceGetUuid(&u, d) == CUDA_SUCCESS &&
            memcmp(u.bytes, g->uuid, 16) == 0) {
            g->cu_dev = d;
            found = true;
        }
    }
    if (!found) {
        if (err) *err = "no CUDA device matches the Vulkan device UUID";
        return nullptr;
    }
    CUresult cr = g->cu->cuCtxCreate(&g->cu_ctx, 0, g->cu_dev);
    if (cr != CUDA_SUCCESS) {
        if (err) *err = "cuCtxCreate: " + cu_err(cr);
        return nullptr;
    }
    CUcontext dummy;
    g->cu->cuCtxPopCurrent(&dummy);
    return g;
}

GpuContext::~GpuContext() {
    if (cu_ctx) cu->cuCtxDestroy(cu_ctx);
    if (device) vkDestroyDevice(device, nullptr);
    if (instance) vkDestroyInstance(instance, nullptr);
}

int GpuContext::find_memory_type(uint32_t bits, VkMemoryPropertyFlags props) const {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return int(i);
    return -1;
}

VkShaderModule GpuContext::load_shader(const uint32_t* code, size_t bytes) const {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(device, &ci, nullptr, &m);
    return m;
}

}  // namespace swag::gpu
