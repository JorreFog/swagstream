// SPDX-License-Identifier: MIT
// Direct NVENC SDK session on a CUDA context (libnvidia-encode.so.1 loaded at runtime), input surfaces =
// CUDA device pointers exported from Vulkan by the CSC pass.
#pragma once

#include <ffnvcodec/nvEncodeAPI.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "swag/gpu/gpu.h"
#include "swag/video_pipeline.h"

namespace swag::encode {

struct NvencCaps {
    int max_ltr = 0, subframe_readback = 0, ten_bit = 0, num_engines = 0, async = 0, max_w = 0, max_h = 0;
    int ref_pic_invalidation = 0, intra_refresh = 0, custom_vbv = 0, dyn_bitrate = 0;
    uint32_t api_version = 0;  // max supported by the driver (major<<4|minor)
    std::string describe() const;
};

// Colour signalling (VUI / AV1 colour config + HDR metadata SEI/OBU on key frames).
struct ColorInfo {
    bool hdr = false;  // BT.2020 + PQ/HLG; else BT.709 SDR
    uint8_t transfer = 1;  // VUI transfer: 1 BT.709, 16 PQ, 18 HLG
    bool has_mastering = false;
    uint16_t primaries[3][2] = {};  // R,G,B in 0.00002 units
    uint16_t white[2] = {};
    uint32_t max_lum_cd = 0;   // cd/m2
    uint32_t min_lum_1e4 = 0;  // 0.0001 cd/m2
    uint16_t max_cll = 0, max_fall = 0;
};

struct NvencConfig {
    VideoCodec codec = VideoCodec::HEVC;
    uint32_t width = 1920, height = 1080, fps = 120;
    bool ten_bit = true;
    uint32_t bitrate_kbps = 80000;
    float vbv_frames = 1.0f;
    int preset = 1;
    int split_mode = 2;
    int slices = 4;
    bool subframe = false;
    bool spatial_aq = false;
    bool cuda_stream_priority = true;  // run NVENC's CUDA-side work on a greatest-priority CUDA stream
    bool use_ltr = false;   // LTR per-picture mode (AckedOnly policy / explicit ref selection)
    int ltr_frames = 0;     // 0 = max supported
    int dpb_frames = 6;     // maxNumRefFramesInDPB (reference window for invalidation)
    ColorInfo color;
};

struct EncodeRequest {
    int surface = 0;
    uint64_t frame_id = 0;   // also used as NVENC inputTimeStamp (RFI key)
    bool force_idr = false;
    // LTR control (only if use_ltr): mark this frame into slot `ltr_mark_slot` (-1 = don't mark),
    // and predict only from slots in `ltr_use_bitmap` (0 = encoder default).
    int ltr_mark_slot = -1;
    uint32_t ltr_use_bitmap = 0;
};

struct EncodeResult {
    bool keyframe = false;
    uint32_t num_slices = 0;
    std::vector<uint32_t> slice_offsets;  // byte offsets of slices within `bitstream` (if reported)
    std::vector<uint8_t> bitstream;
    int64_t encode_call_ns = 0;  // nvEncEncodePicture duration
    int64_t lock_wait_ns = 0;    // nvEncLockBitstream wait
    uint32_t avg_qp = 0;
    uint32_t ltr_used_bitmap = 0;
};

// Called for each newly available chunk when subframe readback is on: (data, size, slice_first, slice_end, done)
using SubframeSink = std::function<void(const uint8_t*, size_t, uint32_t, uint32_t, bool)>;

class NvencEncoder {
public:
    static std::unique_ptr<NvencEncoder> create(gpu::GpuContext& g, const NvencConfig& cfg,
                                                const std::vector<gpu::EncoderSurface>& surfaces, std::string* err);
    ~NvencEncoder();
    bool encode(const EncodeRequest& req, EncodeResult& out, const SubframeSink& sink, std::string* err);
    // Reference picture invalidation: frames with these ids (inputTimeStamp) are not used as references.
    bool invalidate(uint64_t frame_id, std::string* err);
    bool set_bitrate(uint32_t kbps, std::string* err);
    // New colour config (VUI + HDR metadata) via nvEncReconfigureEncoder with reset + forced IDR.
    bool set_color(const ColorInfo& c, std::string* err);
    const NvencCaps& caps() const { return caps_; }
    const NvencConfig& config() const { return cfg_; }
    std::string describe() const;

private:
    NvencEncoder(gpu::GpuContext& g) : g_(g) {}
    bool init(const std::vector<gpu::EncoderSurface>& surfaces, std::string* err);
    gpu::GpuContext& g_;
    NvencConfig cfg_;
    NvencCaps caps_;
    NV_ENCODE_API_FUNCTION_LIST api_{};
    void* lib_ = nullptr;
    void* enc_ = nullptr;
    GUID codec_guid_{};
    NV_ENC_INITIALIZE_PARAMS init_{};
    NV_ENC_CONFIG enc_cfg_{};
    struct Input {
        NV_ENC_REGISTERED_PTR reg = nullptr;
        uint32_t pitch = 0;
    };
    std::vector<Input> inputs_;
    NV_ENC_OUTPUT_PTR bitstream_ = nullptr;
    NV_ENC_BUFFER_FORMAT buf_fmt_ = NV_ENC_BUFFER_FORMAT_NV12;
    std::vector<uint32_t> slice_offsets_buf_;
    CUstream io_stream_ = nullptr;
    std::string stream_note_;
    void apply_color();
    MASTERING_DISPLAY_INFO mastering_{};
    CONTENT_LIGHT_LEVEL cll_{};
};

}  // namespace swag::encode
