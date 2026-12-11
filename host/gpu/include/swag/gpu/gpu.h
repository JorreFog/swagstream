// SPDX-License-Identifier: MIT
// GPU stage: Vulkan device + CUDA context on the same NVIDIA GPU, dma-buf import cache, one compute pass
// RGB -> NV12/P010 straight into CUDA-visible buffers that NVENC registers as its input surfaces, and the
// synthetic test-pattern source (renders into exportable dma-bufs so it exercises the same import path).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <vector>

#include "swag/capture/frame_desc.h"
#include "swag/gpu/cuda_api.h"

namespace swag::gpu {

enum class YuvFormat { NV12, P010 };

class GpuContext {
public:
    static std::unique_ptr<GpuContext> create(std::string* err, bool high_priority = true);
    ~GpuContext();

    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    bool async_compute = false;     // compute-only family in use
    std::string queue_priority;     // "realtime"/"high"/"default" (+ why higher levels were refused)
    std::string queue_priority_note;
    float timestamp_period_ns = 1.0f;
    uint8_t uuid[VK_UUID_SIZE] = {};
    std::string device_name;

    const CudaApi* cu = nullptr;
    CUdevice cu_dev = 0;
    CUcontext cu_ctx = nullptr;

    PFN_vkGetMemoryFdKHR vkGetMemoryFdKHR = nullptr;
    PFN_vkGetMemoryFdPropertiesKHR vkGetMemoryFdPropertiesKHR = nullptr;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT vkGetImageDrmFormatModifierPropertiesEXT = nullptr;
    PFN_vkGetSemaphoreFdKHR vkGetSemaphoreFdKHR = nullptr;
    PFN_vkImportSemaphoreFdKHR vkImportSemaphoreFdKHR = nullptr;

    int find_memory_type(uint32_t bits, VkMemoryPropertyFlags props) const;
    VkShaderModule load_shader(const uint32_t* code, size_t bytes) const;

    // Push/pop the CUDA context on the calling thread.
    struct CuScope {
        const GpuContext& g;
        explicit CuScope(const GpuContext& g);
        ~CuScope();
    };

private:
    GpuContext() = default;
};

// DRM fourcc -> VkFormat (+ whether the content is linear-light FP16).
VkFormat vk_format_for_fourcc(uint32_t fourcc, bool* linear_fp16);
std::string fourcc_str(uint32_t fourcc);

struct ImportedImage {
    uint32_t fb_id = 0;
    uint64_t buffer_key = 0;
    uint32_t width = 0, height = 0, fourcc = 0;
    uint64_t modifier = 0;
    bool linear_fp16 = false;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    int dmabuf_fd = -1;  // our dup, for DMA_BUF_IOCTL_EXPORT_SYNC_FILE
    uint64_t uses = 0;
};

// Imports dma-buf fbs into VkImages once per (fb id, buffer identity) and keeps an LRU cache.
class FrameImporter {
public:
    FrameImporter(GpuContext& g, size_t capacity = 8) : g_(g), capacity_(capacity) {}
    ~FrameImporter();
    // Returns the cached or newly imported image; nullptr + err on failure.
    ImportedImage* get(const capture::FrameDesc& f, std::string* err);
    uint64_t hits = 0, misses = 0;
    int64_t last_import_ns = 0;  // cost of the last miss

private:
    void destroy(ImportedImage& im);
    GpuContext& g_;
    size_t capacity_;
    std::list<ImportedImage> lru_;  // front = most recent
};

// A YUV 4:2:0 surface in Vulkan memory exported to CUDA (NVENC input, NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR).
struct EncoderSurface {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    CUexternalMemory ext_mem = nullptr;
    CUdeviceptr dptr = 0;
    uint32_t width = 0, height = 0, pitch = 0;  // pitch in bytes, luma and chroma
    uint64_t chroma_offset = 0;
    uint64_t size = 0;
    YuvFormat format = YuvFormat::NV12;
};

struct CscTiming {
    int64_t cpu_submit_ns = 0;  // record + submit
    int64_t cpu_wait_ns = 0;    // submit -> fence signalled (CPU view)
    double gpu_ms = 0;          // timestamp query delta of the compute pass
    int64_t sync_wait_ns = 0;   // time spent waiting for the dma-buf's implicit fence (0 if none)
    bool fence_pending = false; // the source dma-buf still had an unsignalled write fence at submit
};

struct CscOptions {
    bool full_range = false;
    float kr = 0.2126f, kb = 0.0722f;  // BT.709
    bool wait_implicit_fence = true;   // import the dma-buf's write fence as a wait semaphore
    // HDR (BT.2020 PQ out; set kr/kb to BT.2020nc). PQ input (AB30 from KWin HDR) passes through; FP16 input is
    // treated as scRGB (BT.709 primaries, 1.0 = scrgb_nits) and encoded to BT.2020 PQ.
    bool hdr_pq = false;
    bool tone_map = false;       // BT.2390 EETF from [0, src_max_nits] to [dst_min_nits, dst_max_nits]
    float src_max_nits = 10000;  // content max (mastering max luminance), 10000 when unknown
    float dst_max_nits = 0;      // client display peak (0 = no tone mapping)
    float dst_min_nits = 0;
    float scrgb_nits = 80;
    float hdr_gain = 1.0f;       // HDR PQ out: linear-light gain before tone-mapping (client SDR-white anchor)
    // HDR source -> SDR stream (BT.709, gamma 2.2): PQ BT.2020 (or scRGB FP16) input, sdr_white_nits -> 1.0,
    // BT.2020 -> BT.709 with luminance-preserving desaturation, highlights clipped keeping the hue (or rolled off
    // from sdr_knee * sdr_white up to src_max_nits when sdr_knee < 1). Ignores hdr_pq/tone_map.
    bool hdr_to_sdr = false;
    bool sdr_pq_relative = false;  // inverse KWin's SDR-in-PQ (code = value x PQ(white)) instead of nits + gamma 2.2
    float sdr_white_nits = 203;
    float sdr_knee = 1.0f;
};

// SMPTE ST 2084 inverse EOTF: nits -> PQ code value in [0,1].
float pq_encode(float nits);

// A cursor/overlay plane to composite over the primary: rects in source (crtc) pixels / overlay fb pixels.
struct CscOverlay {
    ImportedImage* image = nullptr;
    float dst_x = 0, dst_y = 0, dst_w = 0, dst_h = 0;
    float src_x = 0, src_y = 0, src_w = 0, src_h = 0;
};

class CscPass {
public:
    static std::unique_ptr<CscPass> create(GpuContext& g, uint32_t width, uint32_t height, YuvFormat fmt,
                                           int num_surfaces, std::string* err);
    ~CscPass();
    const EncoderSurface& surface(int i) const { return surfaces_[i]; }
    int num_surfaces() const { return int(surfaces_.size()); }
    // Convert src into surface i and wait until the GPU is done (CPU fence wait).
    bool convert(ImportedImage& src, int surface_index, const CscOptions& opt, CscTiming* timing, std::string* err);
    // Same, compositing up to 2 overlays (premultiplied ARGB, e.g. the hardware cursor plane) in z order.
    bool convert(ImportedImage& src, const CscOverlay* overlays, int n_overlays, int surface_index,
                 const CscOptions& opt, CscTiming* timing, std::string* err);
    // Copy a surface back to host memory (tests/bench verification).
    bool read_back(int surface_index, std::vector<uint8_t>& out, std::string* err);

private:
    explicit CscPass(GpuContext& g) : g_(g) {}
    GpuContext& g_;
    std::vector<EncoderSurface> surfaces_;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkCommandPool cmd_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkQueryPool queries_ = VK_NULL_HANDLE;
    VkSemaphore acquire_sem_ = VK_NULL_HANDLE;  // binary, imported from the dma-buf's sync_file
    std::vector<VkDescriptorSet> sets_;
    YuvFormat fmt_ = YuvFormat::NV12;
    uint32_t width_ = 0, height_ = 0;
};

// Moving test pattern rendered into a ring of exportable dma-buf images (like a compositor swapchain).
// Frame counter + marker layout: see shaders/pattern.comp header comment.
class TestPattern {
public:
    static std::unique_ptr<TestPattern> create(GpuContext& g, uint32_t width, uint32_t height, bool ten_bit,
                                               int ring_size, std::string* err);
    ~TestPattern();
    // Render frame `n` into the next ring slot and return it as a dma-buf FrameDesc (fds dup'd each call).
    bool render(uint64_t n, bool marker, float noise, capture::FrameDesc& out, std::string* err);
    uint64_t modifier() const { return modifier_; }
    void set_hdr(bool on) { hdr_ = on; }  // PQ test layout (10-bit only), see shaders/pattern.comp
    // A 64x64 premultiplied ARGB8888 linear dma-buf "cursor" (layout in gpu_pipeline.cpp, cursor_texel()).
    bool cursor(capture::FrameDesc& out, std::string* err);

private:
    explicit TestPattern(GpuContext& g) : g_(g) {}
    struct Slot {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        int fd = -1;
        uint32_t pitch = 0, offset = 0;
        uint64_t ino = 0;
    };
    GpuContext& g_;
    bool hdr_ = false;
    std::vector<Slot> slots_;
    Slot cursor_;
    VkImage scratch_ = VK_NULL_HANDLE;
    VkDeviceMemory scratch_mem_ = VK_NULL_HANDLE;
    VkImageView scratch_view_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSet set_ = VK_NULL_HANDLE;
    VkCommandPool cmd_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    uint32_t width_ = 0, height_ = 0, fourcc_ = 0;
    bool ten_bit_ = false;
    uint64_t modifier_ = 0;
    size_t next_ = 0;
};

}  // namespace swag::gpu
