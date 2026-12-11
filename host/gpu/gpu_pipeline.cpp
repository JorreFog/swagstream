// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>

#include "swag/gpu/gpu.h"

namespace swag::gpu {

namespace {
const uint32_t kCscSpv[] = {
#include "csc.spv.inc"
};
const uint32_t kPattern8Spv[] = {
#include "pattern8.spv.inc"
};
const uint32_t kPattern10Spv[] = {
#include "pattern10.spv.inc"
};

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

#define VKB(expr)                                                                          \
    do {                                                                                   \
        VkResult _r = (expr);                                                              \
        if (_r != VK_SUCCESS) {                                                            \
            if (err) *err = std::string(#expr) + " failed: VkResult " + std::to_string(_r); \
            return false;                                                                  \
        }                                                                                  \
    } while (0)
#define VKN(expr)                                                                          \
    do {                                                                                   \
        VkResult _r = (expr);                                                              \
        if (_r != VK_SUCCESS) {                                                            \
            if (err) *err = std::string(#expr) + " failed: VkResult " + std::to_string(_r); \
            return nullptr;                                                                \
        }                                                                                  \
    } while (0)

constexpr uint64_t kModLinear = 0;

bool make_compute_pipeline(GpuContext& g, const uint32_t* spv, size_t bytes,
                           const std::vector<VkDescriptorSetLayoutBinding>& bindings, uint32_t push_bytes,
                           VkDescriptorSetLayout& dsl, VkPipelineLayout& layout, VkPipeline& pipe, std::string* err) {
    VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dci.bindingCount = uint32_t(bindings.size());
    dci.pBindings = bindings.data();
    VKB(vkCreateDescriptorSetLayout(g.device, &dci, nullptr, &dsl));
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
    VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    lci.setLayoutCount = 1;
    lci.pSetLayouts = &dsl;
    lci.pushConstantRangeCount = 1;
    lci.pPushConstantRanges = &pr;
    VKB(vkCreatePipelineLayout(g.device, &lci, nullptr, &layout));
    VkShaderModule m = g.load_shader(spv, bytes);
    if (!m) {
        *err = "shader module";
        return false;
    }
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pci.stage.module = m;
    pci.stage.pName = "main";
    pci.layout = layout;
    VkResult r = vkCreateComputePipelines(g.device, VK_NULL_HANDLE, 1, &pci, nullptr, &pipe);
    vkDestroyShaderModule(g.device, m, nullptr);
    VKB(r);
    return true;
}

bool make_cmd(GpuContext& g, VkCommandPool& pool, VkCommandBuffer& cmd, VkFence& fence, std::string* err) {
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g.queue_family;
    VKB(vkCreateCommandPool(g.device, &pci, nullptr, &pool));
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VKB(vkAllocateCommandBuffers(g.device, &ai, &cmd));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VKB(vkCreateFence(g.device, &fci, nullptr, &fence));
    return true;
}
}  // namespace

// ---------------------------------------------------------------- FrameImporter

FrameImporter::~FrameImporter() {
    vkDeviceWaitIdle(g_.device);
    for (auto& im : lru_) destroy(im);
}

void FrameImporter::destroy(ImportedImage& im) {
    if (im.view) vkDestroyImageView(g_.device, im.view, nullptr);
    if (im.image) vkDestroyImage(g_.device, im.image, nullptr);
    if (im.memory) vkFreeMemory(g_.device, im.memory, nullptr);
    if (im.dmabuf_fd >= 0) close(im.dmabuf_fd);
    im = ImportedImage{};
}

ImportedImage* FrameImporter::get(const capture::FrameDesc& f, std::string* err) {
    for (auto it = lru_.begin(); it != lru_.end(); ++it) {
        bool same = it->fb_id == f.fb_id && it->width == f.width && it->height == f.height &&
                    it->fourcc == f.fourcc && it->modifier == f.modifier &&
                    (f.buffer_key == 0 || it->buffer_key == f.buffer_key);
        if (same) {
            hits++;
            it->uses++;
            lru_.splice(lru_.begin(), lru_, it);
            return &lru_.front();
        }
    }
    misses++;
    int64_t t0 = now_ns();
    if (!f.fds || f.fds->count < 1) {
        *err = "frame not cached and no dma-buf fds";
        return nullptr;
    }
    if (f.fds->count != 1) {
        *err = "multi-fd (disjoint) framebuffers not supported";
        return nullptr;
    }
    bool lin = false;
    VkFormat vf = vk_format_for_fourcc(f.fourcc, &lin);
    if (vf == VK_FORMAT_UNDEFINED) {
        *err = "unsupported fb format " + fourcc_str(f.fourcc);
        return nullptr;
    }
    int src_fd = f.fds->fds[0];
    ImportedImage im;
    im.fb_id = f.fb_id;
    im.buffer_key = f.buffer_key;
    im.width = f.width;
    im.height = f.height;
    im.fourcc = f.fourcc;
    im.modifier = f.modifier;
    im.linear_fp16 = lin;

    VkSubresourceLayout planes[4]{};
    for (uint32_t i = 0; i < f.num_planes; i++) {
        planes[i].offset = f.offsets[i];
        planes[i].rowPitch = f.pitches[i];
    }
    VkImageDrmFormatModifierExplicitCreateInfoEXT mod{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    mod.drmFormatModifier = f.modifier == capture::kModifierInvalid ? kModLinear : f.modifier;
    mod.drmFormatModifierPlaneCount = f.num_planes;
    mod.pPlaneLayouts = planes;
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &mod};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ext};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = vf;
    ici.extent = {f.width, f.height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(g_.device, &ici, nullptr, &im.image);
    if (r != VK_SUCCESS) {
        *err = "vkCreateImage(dma-buf " + fourcc_str(f.fourcc) + " mod " + std::to_string(f.modifier) +
               ") = " + std::to_string(r);
        return nullptr;
    }
    VkMemoryFdPropertiesKHR fdp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    g_.vkGetMemoryFdPropertiesKHR(g_.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, src_fd, &fdp);
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_.device, im.image, &req);
    uint32_t bits = req.memoryTypeBits & (fdp.memoryTypeBits ? fdp.memoryTypeBits : ~0u);
    int mt = g_.find_memory_type(bits, 0);
    if (mt < 0) {
        destroy(im);
        *err = "no memory type for dma-buf import";
        return nullptr;
    }
    int import_fd = fcntl(src_fd, F_DUPFD_CLOEXEC, 0);
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.image = im.image;
    VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &ded};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    imp.fd = import_fd;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = uint32_t(mt);
    r = vkAllocateMemory(g_.device, &mai, nullptr, &im.memory);
    if (r != VK_SUCCESS) {
        close(import_fd);
        destroy(im);
        *err = "vkAllocateMemory(import dma-buf) = " + std::to_string(r);
        return nullptr;
    }
    r = vkBindImageMemory(g_.device, im.image, im.memory, 0);
    if (r != VK_SUCCESS) {
        destroy(im);
        *err = "vkBindImageMemory = " + std::to_string(r);
        return nullptr;
    }
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = im.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = vf;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r = vkCreateImageView(g_.device, &vci, nullptr, &im.view);
    if (r != VK_SUCCESS) {
        destroy(im);
        *err = "vkCreateImageView = " + std::to_string(r);
        return nullptr;
    }
    im.dmabuf_fd = fcntl(src_fd, F_DUPFD_CLOEXEC, 0);
    im.uses = 1;
    lru_.push_front(im);
    while (lru_.size() > capacity_) {
        vkQueueWaitIdle(g_.queue);
        destroy(lru_.back());
        lru_.pop_back();
    }
    last_import_ns = now_ns() - t0;
    return &lru_.front();
}

// ---------------------------------------------------------------- CscPass

float pq_encode(float nits) {
    const double m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    double y = std::max(0.0, double(nits) / 10000.0);
    double p = std::pow(y, m1);
    return float(std::pow((c1 + c2 * p) / (1.0 + c3 * p), m2));
}

struct CscPush {
    float src_w, src_h;
    uint32_t dst_w, dst_h;
    uint32_t pitch, chroma_offset, flags;
    float kr, kb;
    float src_max_pq, dst_max_pq, dst_min_pq, scrgb_nits;
    uint32_t n_ovl;
    float sdr_white, sdr_knee;
    float ovl_dst[2][4];
    float ovl_src[2][4];
};
static_assert(sizeof(CscPush) == 128, "CscPush must match csc.comp's push_constant block (128 bytes max)");

std::unique_ptr<CscPass> CscPass::create(GpuContext& g, uint32_t width, uint32_t height, YuvFormat fmt,
                                         int num_surfaces, std::string* err) {
    if (width % 4 || height % 2) {
        *err = "encode size must have width % 4 == 0 and height % 2 == 0";
        return nullptr;
    }
    std::unique_ptr<CscPass> c(new CscPass(g));
    c->fmt_ = fmt;
    c->width_ = width;
    c->height_ = height;
    std::vector<VkDescriptorSetLayoutBinding> b = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    if (!make_compute_pipeline(g, kCscSpv, sizeof kCscSpv, b, sizeof(CscPush), c->dsl_, c->layout_, c->pipeline_, err))
        return nullptr;
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKN(vkCreateSampler(g.device, &sci, nullptr, &c->sampler_));
    VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = ps;
    VKN(vkCreateDescriptorPool(g.device, &dpi, nullptr, &c->pool_));
    c->sets_.resize(1);
    VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsa.descriptorPool = c->pool_;
    dsa.descriptorSetCount = 1;
    dsa.pSetLayouts = &c->dsl_;
    VKN(vkAllocateDescriptorSets(g.device, &dsa, c->sets_.data()));
    if (!make_cmd(g, c->cmd_pool_, c->cmd_, c->fence_, err)) return nullptr;
    VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpi.queryCount = 2;
    VKN(vkCreateQueryPool(g.device, &qpi, nullptr, &c->queries_));
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VKN(vkCreateSemaphore(g.device, &semi, nullptr, &c->acquire_sem_));

    const uint32_t bpp = fmt == YuvFormat::P010 ? 2 : 1;
    for (int i = 0; i < num_surfaces; i++) {
        EncoderSurface s;
        s.width = width;
        s.height = height;
        s.format = fmt;
        s.pitch = (width * bpp + 255) & ~255u;
        s.chroma_offset = uint64_t(s.pitch) * height;
        s.size = s.chroma_offset + uint64_t(s.pitch) * (height / 2);
        VkExternalMemoryBufferCreateInfo ebi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        ebi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ebi};
        bci.size = s.size;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VKN(vkCreateBuffer(g.device, &bci, nullptr, &s.buffer));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(g.device, s.buffer, &req);
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.buffer = s.buffer;
        VkExportMemoryAllocateInfo exi{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded};
        exi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exi};
        mai.allocationSize = req.size;
        int mt = g.find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt < 0) {
            *err = "no device-local memory";
            return nullptr;
        }
        mai.memoryTypeIndex = uint32_t(mt);
        VKN(vkAllocateMemory(g.device, &mai, nullptr, &s.memory));
        VKN(vkBindBufferMemory(g.device, s.buffer, s.memory, 0));
        VkMemoryGetFdInfoKHR gfi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gfi.memory = s.memory;
        gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        VKN(g.vkGetMemoryFdKHR(g.device, &gfi, &fd));
        GpuContext::CuScope scope(g);
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd{};
        hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
        hd.handle.fd = fd;  // CUDA owns the fd on success
        hd.size = req.size;
        hd.flags = 1;  // CUDA_EXTERNAL_MEMORY_DEDICATED
        CUresult cr = g.cu->cuImportExternalMemory(&s.ext_mem, &hd);
        if (cr != CUDA_SUCCESS) {
            close(fd);
            *err = "cuImportExternalMemory: " + cu_err(cr);
            return nullptr;
        }
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
        bd.offset = 0;
        bd.size = s.size;
        cr = g.cu->cuExternalMemoryGetMappedBuffer(&s.dptr, s.ext_mem, &bd);
        if (cr != CUDA_SUCCESS) {
            *err = "cuExternalMemoryGetMappedBuffer: " + cu_err(cr);
            return nullptr;
        }
        c->surfaces_.push_back(s);
    }
    return c;
}

CscPass::~CscPass() {
    vkDeviceWaitIdle(g_.device);
    {
        GpuContext::CuScope scope(g_);
        for (auto& s : surfaces_) {
            if (s.dptr) g_.cu->cuMemFree(s.dptr);
            if (s.ext_mem) g_.cu->cuDestroyExternalMemory(s.ext_mem);
        }
    }
    for (auto& s : surfaces_) {
        vkDestroyBuffer(g_.device, s.buffer, nullptr);
        vkFreeMemory(g_.device, s.memory, nullptr);
    }
    vkDestroySemaphore(g_.device, acquire_sem_, nullptr);
    vkDestroyQueryPool(g_.device, queries_, nullptr);
    vkDestroyFence(g_.device, fence_, nullptr);
    vkDestroyCommandPool(g_.device, cmd_pool_, nullptr);
    vkDestroyDescriptorPool(g_.device, pool_, nullptr);
    vkDestroySampler(g_.device, sampler_, nullptr);
    vkDestroyPipeline(g_.device, pipeline_, nullptr);
    vkDestroyPipelineLayout(g_.device, layout_, nullptr);
    vkDestroyDescriptorSetLayout(g_.device, dsl_, nullptr);
}

bool CscPass::convert(ImportedImage& src, int si, const CscOptions& opt, CscTiming* t, std::string* err) {
    return convert(src, nullptr, 0, si, opt, t, err);
}

bool CscPass::convert(ImportedImage& src, const CscOverlay* ovl, int n_ovl, int si, const CscOptions& opt,
                      CscTiming* t, std::string* err) {
    n_ovl = std::min(n_ovl, 2);
    CscTiming tm;
    int64_t t0 = now_ns();
    EncoderSurface& s = surfaces_[si];

    // Implicit sync: wait for the producer's write fence, if the dma-buf still has one.
    bool wait_sem = false;
    if (opt.wait_implicit_fence && src.dmabuf_fd >= 0) {
        dma_buf_export_sync_file es{};
        es.flags = DMA_BUF_SYNC_READ;
        es.fd = -1;
        if (ioctl(src.dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &es) == 0 && es.fd >= 0) {
            pollfd pfd{es.fd, POLLIN, 0};
            if (poll(&pfd, 1, 0) == 0) {
                tm.fence_pending = true;
                VkImportSemaphoreFdInfoKHR isi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
                isi.semaphore = acquire_sem_;
                isi.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
                isi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
                isi.fd = es.fd;
                if (g_.vkImportSemaphoreFdKHR(g_.device, &isi) == VK_SUCCESS)
                    wait_sem = true;  // Vulkan owns the fd now
                else
                    close(es.fd);
            } else {
                close(es.fd);
            }
        }
    }

    VkDescriptorImageInfo ii{sampler_, src.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorBufferInfo bi{s.buffer, 0, s.size};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    w[0].dstSet = sets_[0];
    w[0].dstBinding = 0;
    w[0].descriptorCount = 1;
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w[0].pImageInfo = &ii;
    w[1].dstSet = sets_[0];
    w[1].dstBinding = 1;
    w[1].descriptorCount = 1;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[1].pBufferInfo = &bi;
    vkUpdateDescriptorSets(g_.device, 2, w, 0, nullptr);
    // Overlay slots: unused ones get the primary bound (never sampled, n_ovl says how many are live).
    VkDescriptorImageInfo oi[2];
    for (int i = 0; i < 2; i++)
        oi[i] = {sampler_, i < n_ovl ? ovl[i].image->view : src.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wo{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wo.dstSet = sets_[0];
    wo.dstBinding = 2;
    wo.descriptorCount = 2;
    wo.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wo.pImageInfo = oi;
    vkUpdateDescriptorSets(g_.device, 1, &wo, 0, nullptr);

    VKB(vkResetCommandBuffer(cmd_, 0));
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKB(vkBeginCommandBuffer(cmd_, &cbi));
    vkCmdResetQueryPool(cmd_, queries_, 0, 2);
    vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries_, 0);
    VkImageMemoryBarrier acq{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    acq.srcAccessMask = 0;
    acq.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    acq.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    acq.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    acq.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    acq.dstQueueFamilyIndex = g_.queue_family;
    acq.image = src.image;
    acq.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier acqs[3] = {acq, acq, acq};
    for (int i = 0; i < n_ovl; i++) acqs[1 + i].image = ovl[i].image->image;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, uint32_t(1 + n_ovl), acqs);
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, sets_.data(), 0, nullptr);
    CscPush pc{};
    pc.src_w = float(src.width);
    pc.src_h = float(src.height);
    pc.dst_w = width_;
    pc.dst_h = height_;
    pc.pitch = s.pitch;
    pc.chroma_offset = uint32_t(s.chroma_offset);
    pc.flags = (fmt_ == YuvFormat::P010 ? 1u : 0u) | (src.linear_fp16 ? 2u : 0u) | (opt.full_range ? 4u : 0u);
    pc.kr = opt.kr;
    pc.kb = opt.kb;
    if (opt.hdr_pq && src.linear_fp16) pc.flags |= 8u;
    const float gain = opt.hdr_pq && opt.hdr_gain > 0 ? opt.hdr_gain : 1.0f;
    if (gain != 1.0f) {
        pc.flags |= 128u;
        pc.sdr_white = gain;  // bit7 reuses the HDR->SDR field as the HDR gain
    }
    if (opt.hdr_pq && opt.tone_map && opt.dst_max_nits > 0 && opt.dst_max_nits < opt.src_max_nits * gain) {
        pc.flags |= 16u;
        pc.src_max_pq = pq_encode(opt.src_max_nits * gain);
        pc.dst_max_pq = pq_encode(opt.dst_max_nits);
        pc.dst_min_pq = pq_encode(opt.dst_min_nits);
    }
    pc.scrgb_nits = opt.scrgb_nits;
    if (opt.hdr_pq) pc.flags |= 32u;
    if (opt.hdr_to_sdr) {
        pc.flags = (pc.flags & ~(8u | 16u | 32u)) | 64u;
        pc.sdr_white = std::max(opt.sdr_white_nits, 1.0f);
        pc.sdr_knee = opt.sdr_knee;
        pc.src_max_pq = std::max(opt.src_max_nits, 1.0f) / pc.sdr_white;  // shader: highlight range in SDR-white units
        if (opt.sdr_pq_relative && !src.linear_fp16) {
            pc.flags |= 256u;
            pc.src_max_pq = pq_encode(std::max(opt.src_max_nits, 1.0f)) / pq_encode(pc.sdr_white);
        }
    }
    pc.n_ovl = uint32_t(n_ovl);
    for (int i = 0; i < n_ovl; i++) {
        const CscOverlay& o = ovl[i];
        pc.ovl_dst[i][0] = o.dst_x;
        pc.ovl_dst[i][1] = o.dst_y;
        pc.ovl_dst[i][2] = o.dst_w;
        pc.ovl_dst[i][3] = o.dst_h;
        float iw = float(o.image->width), ih = float(o.image->height);
        pc.ovl_src[i][0] = o.src_x / iw;
        pc.ovl_src[i][1] = o.src_y / ih;
        pc.ovl_src[i][2] = o.src_w / iw;
        pc.ovl_src[i][3] = o.src_h / ih;
    }
    vkCmdPushConstants(cmd_, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd_, (width_ / 4 + 7) / 8, (height_ / 2 + 7) / 8, 1);
    VkImageMemoryBarrier rel = acq;
    rel.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    rel.dstAccessMask = 0;
    rel.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    rel.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    rel.srcQueueFamilyIndex = g_.queue_family;
    rel.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    VkBufferMemoryBarrier brel{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    brel.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    brel.dstAccessMask = 0;
    brel.srcQueueFamilyIndex = g_.queue_family;
    brel.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    brel.buffer = s.buffer;
    brel.offset = 0;
    brel.size = VK_WHOLE_SIZE;
    VkImageMemoryBarrier rels[3] = {rel, rel, rel};
    for (int i = 0; i < n_ovl; i++) rels[1 + i].image = ovl[i].image->image;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                         1, &brel, uint32_t(1 + n_ovl), rels);
    vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries_, 1);
    VKB(vkEndCommandBuffer(cmd_));

    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkSubmitInfo si_{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si_.commandBufferCount = 1;
    si_.pCommandBuffers = &cmd_;
    if (wait_sem) {
        si_.waitSemaphoreCount = 1;
        si_.pWaitSemaphores = &acquire_sem_;
        si_.pWaitDstStageMask = &ws;
    }
    VKB(vkQueueSubmit(g_.queue, 1, &si_, fence_));
    int64_t t1 = now_ns();
    VKB(vkWaitForFences(g_.device, 1, &fence_, VK_TRUE, 1000000000ull));
    int64_t t2 = now_ns();
    vkResetFences(g_.device, 1, &fence_);
    uint64_t ts[2] = {0, 0};
    if (vkGetQueryPoolResults(g_.device, queries_, 0, 2, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) ==
        VK_SUCCESS)
        tm.gpu_ms = double(ts[1] - ts[0]) * g_.timestamp_period_ns / 1e6;
    tm.cpu_submit_ns = t1 - t0;
    tm.cpu_wait_ns = t2 - t1;
    src.uses++;
    for (int i = 0; i < n_ovl; i++) ovl[i].image->uses++;
    if (t) *t = tm;
    return true;
}

bool CscPass::read_back(int si, std::vector<uint8_t>& out, std::string* err) {
    const EncoderSurface& s = surfaces_[si];
    out.resize(s.size);
    GpuContext::CuScope scope(g_);
    CUresult r = g_.cu->cuMemcpyDtoH(out.data(), s.dptr, s.size);
    if (r != CUDA_SUCCESS) {
        *err = "cuMemcpyDtoH: " + cu_err(r);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- TestPattern

struct PatternPush {
    uint32_t w, h, frame, flags;
    float noise;
};

std::unique_ptr<TestPattern> TestPattern::create(GpuContext& g, uint32_t width, uint32_t height, bool ten_bit,
                                                 int ring_size, std::string* err) {
    std::unique_ptr<TestPattern> p(new TestPattern(g));
    p->width_ = width;
    p->height_ = height;
    p->ten_bit_ = ten_bit;
    const VkFormat slot_fmt = ten_bit ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_B8G8R8A8_UNORM;
    const VkFormat scratch_fmt = ten_bit ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    p->fourcc_ = ten_bit ? ('A' | ('B' << 8) | ('3' << 16) | (uint32_t('0') << 24))
                         : ('A' | ('R' << 8) | ('2' << 16) | (uint32_t('4') << 24));

    std::vector<VkDescriptorSetLayoutBinding> b = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    const uint32_t* spv = ten_bit ? kPattern10Spv : kPattern8Spv;
    size_t spv_bytes = ten_bit ? sizeof kPattern10Spv : sizeof kPattern8Spv;
    if (!make_compute_pipeline(g, spv, spv_bytes, b, sizeof(PatternPush), p->dsl_, p->layout_, p->pipeline_, err))
        return nullptr;
    if (!make_cmd(g, p->cmd_pool_, p->cmd_, p->fence_, err)) return nullptr;

    // Scratch storage image (optimal tiling).
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = scratch_fmt;
    ici.extent = {width, height, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKN(vkCreateImage(g.device, &ici, nullptr, &p->scratch_));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g.device, p->scratch_, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = uint32_t(g.find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));
    VKN(vkAllocateMemory(g.device, &mai, nullptr, &p->scratch_mem_));
    VKN(vkBindImageMemory(g.device, p->scratch_, p->scratch_mem_, 0));
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = p->scratch_;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = scratch_fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VKN(vkCreateImageView(g.device, &vci, nullptr, &p->scratch_view_));

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    VKN(vkCreateDescriptorPool(g.device, &dpi, nullptr, &p->pool_));
    VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsa.descriptorPool = p->pool_;
    dsa.descriptorSetCount = 1;
    dsa.pSetLayouts = &p->dsl_;
    VKN(vkAllocateDescriptorSets(g.device, &dsa, &p->set_));
    VkDescriptorImageInfo dii{VK_NULL_HANDLE, p->scratch_view_, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wd{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wd.dstSet = p->set_;
    wd.descriptorCount = 1;
    wd.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wd.pImageInfo = &dii;
    vkUpdateDescriptorSets(g.device, 1, &wd, 0, nullptr);

    // Candidate modifiers for an exportable, sampleable, transfer-dst single-plane image.
    VkDrmFormatModifierPropertiesListEXT ml{VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 fp{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ml};
    vkGetPhysicalDeviceFormatProperties2(g.phys, slot_fmt, &fp);
    std::vector<VkDrmFormatModifierPropertiesEXT> mods(ml.drmFormatModifierCount);
    ml.pDrmFormatModifierProperties = mods.data();
    vkGetPhysicalDeviceFormatProperties2(g.phys, slot_fmt, &fp);
    std::vector<uint64_t> cands;
    for (auto& m : mods) {
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((m.drmFormatModifierTilingFeatures & need) != need || m.drmFormatModifierPlaneCount != 1) continue;
        if (m.drmFormatModifier == kModLinear) continue;  // want what KWin uses on NVIDIA: block-linear
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT};
        mi.drmFormatModifier = m.drmFormatModifier;
        VkPhysicalDeviceExternalImageFormatInfo ei{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, &mi};
        ei.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkPhysicalDeviceImageFormatInfo2 ifi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &ei};
        ifi.format = slot_fmt;
        ifi.type = VK_IMAGE_TYPE_2D;
        ifi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        ifi.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        VkExternalImageFormatProperties eip{VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
        VkImageFormatProperties2 ifp{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, &eip};
        if (vkGetPhysicalDeviceImageFormatProperties2(g.phys, &ifi, &ifp) != VK_SUCCESS) continue;
        if (!(eip.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) continue;
        cands.push_back(m.drmFormatModifier);
    }
    if (cands.empty()) {
        *err = "no exportable block-linear modifier for the test pattern format";
        return nullptr;
    }

    for (int i = 0; i < ring_size; i++) {
        Slot s;
        VkImageDrmFormatModifierListCreateInfoEXT lci{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        lci.drmFormatModifierCount = uint32_t(cands.size());
        lci.pDrmFormatModifiers = cands.data();
        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &lci};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo sci = ici;
        sci.pNext = &emi;
        sci.format = slot_fmt;
        sci.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        sci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        VKN(vkCreateImage(g.device, &sci, nullptr, &s.image));
        vkGetImageMemoryRequirements(g.device, s.image, &req);
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = s.image;
        VkExportMemoryAllocateInfo exi{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded};
        exi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryAllocateInfo smai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exi};
        smai.allocationSize = req.size;
        smai.memoryTypeIndex = uint32_t(g.find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));
        VKN(vkAllocateMemory(g.device, &smai, nullptr, &s.memory));
        VKN(vkBindImageMemory(g.device, s.image, s.memory, 0));
        VkMemoryGetFdInfoKHR gfi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gfi.memory = s.memory;
        gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VKN(g.vkGetMemoryFdKHR(g.device, &gfi, &s.fd));
        VkImageDrmFormatModifierPropertiesEXT mp{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
        VKN(g.vkGetImageDrmFormatModifierPropertiesEXT(g.device, s.image, &mp));
        p->modifier_ = mp.drmFormatModifier;
        VkImageSubresource sub{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        VkSubresourceLayout lay;
        vkGetImageSubresourceLayout(g.device, s.image, &sub, &lay);
        s.pitch = uint32_t(lay.rowPitch);
        s.offset = uint32_t(lay.offset);
        struct stat st;
        fstat(s.fd, &st);
        s.ino = st.st_ino;
        p->slots_.push_back(s);
    }
    return p;
}

TestPattern::~TestPattern() {
    vkDeviceWaitIdle(g_.device);
    if (cursor_.fd >= 0) close(cursor_.fd);
    if (cursor_.image) vkDestroyImage(g_.device, cursor_.image, nullptr);
    if (cursor_.memory) vkFreeMemory(g_.device, cursor_.memory, nullptr);
    for (auto& s : slots_) {
        if (s.fd >= 0) close(s.fd);
        vkDestroyImage(g_.device, s.image, nullptr);
        vkFreeMemory(g_.device, s.memory, nullptr);
    }
    vkDestroyImageView(g_.device, scratch_view_, nullptr);
    vkDestroyImage(g_.device, scratch_, nullptr);
    vkFreeMemory(g_.device, scratch_mem_, nullptr);
    vkDestroyFence(g_.device, fence_, nullptr);
    vkDestroyCommandPool(g_.device, cmd_pool_, nullptr);
    vkDestroyDescriptorPool(g_.device, pool_, nullptr);
    vkDestroyPipeline(g_.device, pipeline_, nullptr);
    vkDestroyPipelineLayout(g_.device, layout_, nullptr);
    vkDestroyDescriptorSetLayout(g_.device, dsl_, nullptr);
}

bool TestPattern::render(uint64_t n, bool marker, float noise, capture::FrameDesc& out, std::string* err) {
    Slot& s = slots_[next_];
    size_t idx = next_;
    next_ = (next_ + 1) % slots_.size();
    VKB(vkResetCommandBuffer(cmd_, 0));
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKB(vkBeginCommandBuffer(cmd_, &cbi));
    VkImageMemoryBarrier b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b0.srcAccessMask = 0;
    b0.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b0.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b0.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b0.srcQueueFamilyIndex = b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b0.image = scratch_;
    b0.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b1 = b0;
    b1.image = s.image;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkImageMemoryBarrier pre[2] = {b0, b1};
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 2, pre);
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &set_, 0, nullptr);
    PatternPush pc{width_, height_, uint32_t(n), (marker ? 1u : 0u) | (ten_bit_ ? 0u : 2u) | (noise > 0 ? 8u : 0u) |
                       (hdr_ && ten_bit_ ? 16u : 0u),
                   noise};
    vkCmdPushConstants(cmd_, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd_, (width_ + 15) / 16, (height_ + 15) / 16, 1);
    VkImageMemoryBarrier b2 = b0;
    b2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b2.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b2.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b2.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b2);
    VkImageCopy cp{};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {width_, height_, 1};
    vkCmdCopyImage(cmd_, scratch_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &cp);
    VkImageMemoryBarrier b3 = b1;
    b3.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b3.dstAccessMask = 0;
    b3.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b3.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b3.srcQueueFamilyIndex = g_.queue_family;
    b3.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b3);
    VKB(vkEndCommandBuffer(cmd_));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    VKB(vkQueueSubmit(g_.queue, 1, &si, fence_));
    VKB(vkWaitForFences(g_.device, 1, &fence_, VK_TRUE, 1000000000ull));
    vkResetFences(g_.device, 1, &fence_);

    out = capture::FrameDesc{};
    out.fb_id = uint32_t(1000 + idx);
    out.buffer_key = s.ino;
    out.width = width_;
    out.height = height_;
    out.fourcc = fourcc_;
    out.modifier = modifier_;
    out.num_planes = 1;
    out.pitches[0] = s.pitch;
    out.offsets[0] = s.offset;
    out.fd_index[0] = 0;
    auto fds = std::make_shared<capture::DmabufFds>();
    fds->fds[0] = fcntl(s.fd, F_DUPFD_CLOEXEC, 0);
    fds->count = 1;
    out.fds = std::move(fds);
    out.frame_number = n;
    return true;
}

}  // namespace swag::gpu

namespace swag::gpu {

// 64x64 premultiplied ARGB8888 test cursor, contract with tools/cursor_check.py:
//   rows/cols [0,32): opaque white; [32,64) x [0,32): 50% red (premultiplied 0.5,0,0,0.5);
//   everything else fully transparent.
static uint32_t cursor_texel(uint32_t x, uint32_t y) {
    if (y < 32 && x < 32) return 0xffffffffu;      // A R G B = ff ff ff ff
    if (y < 32 && x >= 32) return 0x80800000u;     // A=0x80, R=0x80 (premultiplied)
    return 0;
}

bool TestPattern::cursor(capture::FrameDesc& out, std::string* err) {
    const uint32_t W = 64, H = 64;
    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;  // DRM 'AR24' = little-endian B,G,R,A bytes
    if (!cursor_.image) {
        uint64_t mod = kModLinear;
        VkImageDrmFormatModifierListCreateInfoEXT lci{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        lci.drmFormatModifierCount = 1;
        lci.pDrmFormatModifiers = &mod;
        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &lci};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &emi};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {W, H, 1};
        ici.mipLevels = ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VKB(vkCreateImage(g_.device, &ici, nullptr, &cursor_.image));
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(g_.device, cursor_.image, &req);
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = cursor_.image;
        VkExportMemoryAllocateInfo exi{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded};
        exi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exi};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = uint32_t(g_.find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));
        VKB(vkAllocateMemory(g_.device, &mai, nullptr, &cursor_.memory));
        VKB(vkBindImageMemory(g_.device, cursor_.image, cursor_.memory, 0));
        VkMemoryGetFdInfoKHR gfi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gfi.memory = cursor_.memory;
        gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VKB(g_.vkGetMemoryFdKHR(g_.device, &gfi, &cursor_.fd));
        VkImageSubresource sub{VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        VkSubresourceLayout lay;
        vkGetImageSubresourceLayout(g_.device, cursor_.image, &sub, &lay);
        cursor_.pitch = uint32_t(lay.rowPitch);
        cursor_.offset = uint32_t(lay.offset);
        struct stat st;
        fstat(cursor_.fd, &st);
        cursor_.ino = st.st_ino;

        // Upload through a host-visible staging buffer.
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = W * H * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VkBuffer sb;
        VKB(vkCreateBuffer(g_.device, &bci, nullptr, &sb));
        VkMemoryRequirements breq;
        vkGetBufferMemoryRequirements(g_.device, sb, &breq);
        VkMemoryAllocateInfo bmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        bmai.allocationSize = breq.size;
        bmai.memoryTypeIndex = uint32_t(g_.find_memory_type(
            breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        VkDeviceMemory sm;
        VKB(vkAllocateMemory(g_.device, &bmai, nullptr, &sm));
        VKB(vkBindBufferMemory(g_.device, sb, sm, 0));
        void* map = nullptr;
        VKB(vkMapMemory(g_.device, sm, 0, VK_WHOLE_SIZE, 0, &map));
        auto* px = static_cast<uint32_t*>(map);
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) px[y * W + x] = cursor_texel(x, y);
        vkUnmapMemory(g_.device, sm);
        VKB(vkResetCommandBuffer(cmd_, 0));
        VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VKB(vkBeginCommandBuffer(cmd_, &cbi));
        VkImageMemoryBarrier b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b0.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b0.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b0.srcQueueFamilyIndex = b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b0.image = cursor_.image;
        b0.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b0);
        VkBufferImageCopy cp{};
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.imageExtent = {W, H, 1};
        vkCmdCopyBufferToImage(cmd_, sb, cursor_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        VkImageMemoryBarrier b1 = b0;
        b1.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.dstAccessMask = 0;
        b1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b1.srcQueueFamilyIndex = g_.queue_family;
        b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &b1);
        VKB(vkEndCommandBuffer(cmd_));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd_;
        VKB(vkQueueSubmit(g_.queue, 1, &si, fence_));
        VKB(vkWaitForFences(g_.device, 1, &fence_, VK_TRUE, 1000000000ull));
        vkResetFences(g_.device, 1, &fence_);
        vkDestroyBuffer(g_.device, sb, nullptr);
        vkFreeMemory(g_.device, sm, nullptr);
    }
    out = capture::FrameDesc{};
    out.fb_id = 999;
    out.buffer_key = cursor_.ino;
    out.width = W;
    out.height = H;
    out.fourcc = 'A' | ('R' << 8) | ('2' << 16) | (uint32_t('4') << 24);
    out.modifier = kModLinear;
    out.num_planes = 1;
    out.pitches[0] = cursor_.pitch;
    out.offsets[0] = cursor_.offset;
    out.fd_index[0] = 0;
    auto fds = std::make_shared<capture::DmabufFds>();
    fds->fds[0] = fcntl(cursor_.fd, F_DUPFD_CLOEXEC, 0);
    fds->count = 1;
    out.fds = std::move(fds);
    return true;
}

}  // namespace swag::gpu
