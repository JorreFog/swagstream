// SPDX-License-Identifier: MIT
#include "nvenc_encoder.h"

#include <dlfcn.h>
#include <sched.h>
#include <time.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace swag::encode {

namespace {
int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}
std::string st(NVENCSTATUS s) { return "NVENCSTATUS " + std::to_string(int(s)); }

GUID preset_guid(int p) {
    switch (p) {
    case 2: return NV_ENC_PRESET_P2_GUID;
    case 3: return NV_ENC_PRESET_P3_GUID;
    case 4: return NV_ENC_PRESET_P4_GUID;
    case 5: return NV_ENC_PRESET_P5_GUID;
    case 6: return NV_ENC_PRESET_P6_GUID;
    case 7: return NV_ENC_PRESET_P7_GUID;
    default: return NV_ENC_PRESET_P1_GUID;
    }
}
void put_leb128(std::vector<uint8_t>& o, uint32_t v) {
    do {
        uint8_t b = v & 0x7f;
        v >>= 7;
        if (v) b |= 0x80;
        o.push_back(b);
    } while (v);
}
void put_be16(std::vector<uint8_t>& o, uint32_t v) {
    o.push_back(uint8_t(v >> 8));
    o.push_back(uint8_t(v));
}
void put_be32(std::vector<uint8_t>& o, uint32_t v) {
    put_be16(o, v >> 16);
    put_be16(o, v & 0xffff);
}
// AV1 metadata OBUs (HDR_CLL + HDR_MDCV, AV1 spec 5.8.3/5.8.4). NVENC 13.1 on Linux did not emit them for
// AV1 even with outputMasteringDisplay/outputMaxCll + the pic-param pointers set (verified with an OBU dump).
std::vector<uint8_t> av1_hdr_obus(const MASTERING_DISPLAY_INFO& m, const CONTENT_LIGHT_LEVEL& c) {
    std::vector<uint8_t> out;
    auto obu = [&](const std::vector<uint8_t>& payload) {
        out.push_back(0x2A);  // obu_type 5 (METADATA), has_size_field
        put_leb128(out, uint32_t(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
    };
    std::vector<uint8_t> cll;
    put_leb128(cll, 1);  // METADATA_TYPE_HDR_CLL
    put_be16(cll, c.maxContentLightLevel);
    put_be16(cll, c.maxPicAverageLightLevel);
    cll.push_back(0x80);  // trailing bits
    obu(cll);
    std::vector<uint8_t> md;
    put_leb128(md, 2);  // METADATA_TYPE_HDR_MDCV
    for (const CHROMA_POINTS* p : {&m.r, &m.g, &m.b}) {
        put_be16(md, p->x);
        put_be16(md, p->y);
    }
    put_be16(md, m.whitePoint.x);
    put_be16(md, m.whitePoint.y);
    put_be32(md, m.maxLuma);
    put_be32(md, m.minLuma);
    md.push_back(0x80);
    obu(md);
    return out;
}
}  // namespace

std::string NvencCaps::describe() const {
    char b[320];
    snprintf(b, sizeof b,
             "nvenc api_max=%u.%u engines=%d max_ltr=%d subframe_readback=%d ref_pic_invalidation=%d 10bit=%d "
             "intra_refresh=%d custom_vbv=%d dyn_bitrate=%d max=%dx%d",
             api_version >> 4, api_version & 0xf, num_engines, max_ltr, subframe_readback, ref_pic_invalidation,
             ten_bit, intra_refresh, custom_vbv, dyn_bitrate, max_w, max_h);
    return b;
}

std::unique_ptr<NvencEncoder> NvencEncoder::create(gpu::GpuContext& g, const NvencConfig& cfg,
                                                   const std::vector<gpu::EncoderSurface>& surfaces,
                                                   std::string* err) {
    std::unique_ptr<NvencEncoder> e(new NvencEncoder(g));
    e->cfg_ = cfg;
    if (!e->init(surfaces, err)) return nullptr;
    return e;
}

bool NvencEncoder::init(const std::vector<gpu::EncoderSurface>& surfaces, std::string* err) {
    lib_ = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib_) {
        *err = std::string("dlopen libnvidia-encode.so.1: ") + dlerror();
        return false;
    }
    using GetMaxFn = NVENCSTATUS(NVENCAPI*)(uint32_t*);
    using CreateFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
    auto get_max = reinterpret_cast<GetMaxFn>(dlsym(lib_, "NvEncodeAPIGetMaxSupportedVersion"));
    auto create = reinterpret_cast<CreateFn>(dlsym(lib_, "NvEncodeAPICreateInstance"));
    if (!get_max || !create) {
        *err = "libnvidia-encode: missing entry points";
        return false;
    }
    uint32_t maxv = 0;
    get_max(&maxv);
    caps_.api_version = maxv;
    uint32_t need = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
    if (maxv < need) {
        *err = "driver NVENC API " + std::to_string(maxv >> 4) + "." + std::to_string(maxv & 15) + " < headers " +
               std::to_string(NVENCAPI_MAJOR_VERSION) + "." + std::to_string(NVENCAPI_MINOR_VERSION);
        return false;
    }
    api_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS s = create(&api_);
    if (s != NV_ENC_SUCCESS) {
        *err = "NvEncodeAPICreateInstance: " + st(s);
        return false;
    }
    gpu::GpuContext::CuScope scope(g_);
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op{};
    op.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    op.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    op.device = g_.cu_ctx;
    op.apiVersion = NVENCAPI_VERSION;
    s = api_.nvEncOpenEncodeSessionEx(&op, &enc_);
    if (s != NV_ENC_SUCCESS) {
        *err = "nvEncOpenEncodeSessionEx: " + st(s);
        enc_ = nullptr;
        return false;
    }
    codec_guid_ = cfg_.codec == VideoCodec::AV1    ? NV_ENC_CODEC_AV1_GUID
                  : cfg_.codec == VideoCodec::H264 ? NV_ENC_CODEC_H264_GUID
                                                   : NV_ENC_CODEC_HEVC_GUID;
    auto cap = [&](NV_ENC_CAPS c) {
        NV_ENC_CAPS_PARAM p{};
        p.version = NV_ENC_CAPS_PARAM_VER;
        p.capsToQuery = c;
        int v = 0;
        api_.nvEncGetEncodeCaps(enc_, codec_guid_, &p, &v);
        return v;
    };
    caps_.max_ltr = cap(NV_ENC_CAPS_NUM_MAX_LTR_FRAMES);
    caps_.subframe_readback = cap(NV_ENC_CAPS_SUPPORT_SUBFRAME_READBACK);
    caps_.ten_bit = cap(NV_ENC_CAPS_SUPPORT_10BIT_ENCODE);
    caps_.num_engines = cap(NV_ENC_CAPS_NUM_ENCODER_ENGINES);
    caps_.async = cap(NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT);
    caps_.max_w = cap(NV_ENC_CAPS_WIDTH_MAX);
    caps_.max_h = cap(NV_ENC_CAPS_HEIGHT_MAX);
    caps_.ref_pic_invalidation = cap(NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION);
    caps_.intra_refresh = cap(NV_ENC_CAPS_SUPPORT_INTRA_REFRESH);
    caps_.custom_vbv = cap(NV_ENC_CAPS_SUPPORT_CUSTOM_VBV_BUF_SIZE);
    caps_.dyn_bitrate = cap(NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE);

    if (cfg_.ten_bit && cfg_.codec == VideoCodec::H264) cfg_.ten_bit = false;
    buf_fmt_ = cfg_.ten_bit ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
    if (cfg_.subframe) cfg_.split_mode = NV_ENC_SPLIT_DISABLE_MODE;
    if (cfg_.use_ltr && caps_.max_ltr <= 0) {
        *err = "LTR requested but NV_ENC_CAPS_NUM_MAX_LTR_FRAMES = 0";
        return false;
    }
    int ltr_n = cfg_.use_ltr ? (cfg_.ltr_frames > 0 ? std::min(cfg_.ltr_frames, caps_.max_ltr) : caps_.max_ltr) : 0;
    cfg_.ltr_frames = ltr_n;

    NV_ENC_PRESET_CONFIG pc{};
    pc.version = NV_ENC_PRESET_CONFIG_VER;
    pc.presetCfg.version = NV_ENC_CONFIG_VER;
    GUID preset = preset_guid(cfg_.preset);
    s = api_.nvEncGetEncodePresetConfigEx(enc_, codec_guid_, preset, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pc);
    if (s != NV_ENC_SUCCESS) {
        *err = "nvEncGetEncodePresetConfigEx: " + st(s);
        return false;
    }
    enc_cfg_ = pc.presetCfg;
    enc_cfg_.version = NV_ENC_CONFIG_VER;
    enc_cfg_.gopLength = NVENC_INFINITE_GOPLENGTH;
    enc_cfg_.frameIntervalP = 1;
    auto& rc = enc_cfg_.rcParams;
    rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    rc.averageBitRate = cfg_.bitrate_kbps * 1000u;
    rc.maxBitRate = rc.averageBitRate;
    rc.vbvBufferSize = uint32_t(double(rc.averageBitRate) / cfg_.fps * cfg_.vbv_frames);
    rc.vbvInitialDelay = rc.vbvBufferSize;
    rc.zeroReorderDelay = 1;
    rc.enableLookahead = 0;
    rc.enableAQ = cfg_.spatial_aq ? 1 : 0;
    rc.enableTemporalAQ = 0;
    rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
    rc.lowDelayKeyFrameScale = 1;
    const NV_ENC_BIT_DEPTH depth = cfg_.ten_bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
    if (cfg_.codec == VideoCodec::HEVC) {
        auto& h = enc_cfg_.encodeCodecConfig.hevcConfig;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.repeatSPSPPS = 1;
        h.chromaFormatIDC = 1;
        h.inputBitDepth = depth;
        h.outputBitDepth = depth;
        h.sliceMode = cfg_.slices > 1 ? 3 : 0;
        h.sliceModeData = cfg_.slices > 1 ? uint32_t(cfg_.slices) : 0;
        h.maxNumRefFramesInDPB = uint32_t(cfg_.dpb_frames);
        h.enableLTR = ltr_n > 0;
        h.ltrNumFrames = uint32_t(ltr_n);
        h.ltrTrustMode = 0;
        auto& v = h.hevcVUIParameters;
        v.videoSignalTypePresentFlag = 1;
        v.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
        v.videoFullRangeFlag = 0;
        v.colourDescriptionPresentFlag = 1;
        v.chromaSampleLocationFlag = 1;
        v.chromaSampleLocationTop = 0;
        v.chromaSampleLocationBot = 0;
    } else if (cfg_.codec == VideoCodec::AV1) {
        auto& a = enc_cfg_.encodeCodecConfig.av1Config;
        a.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        a.repeatSeqHdr = 1;
        a.chromaFormatIDC = 1;
        a.inputBitDepth = depth;
        a.outputBitDepth = depth;
        a.numTileColumns = uint32_t(std::max(1, cfg_.slices));
        a.numTileRows = 1;
        a.maxNumRefFramesInDPB = uint32_t(cfg_.dpb_frames);
        a.enableLTR = ltr_n > 0;
        a.ltrNumFrames = uint32_t(ltr_n);
        a.colorRange = 0;
        a.chromaSamplePosition = 1;  // CSP_VERTICAL = left-cosited, matches our CSC
    } else {
        auto& h = enc_cfg_.encodeCodecConfig.h264Config;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.repeatSPSPPS = 1;
        h.sliceMode = cfg_.slices > 1 ? 3 : 0;
        h.sliceModeData = cfg_.slices > 1 ? uint32_t(cfg_.slices) : 0;
        h.maxNumRefFrames = uint32_t(cfg_.dpb_frames);
        h.enableLTR = ltr_n > 0;
        h.ltrNumFrames = uint32_t(ltr_n);
        h.ltrTrustMode = 0;
    }
    apply_color();

    init_ = NV_ENC_INITIALIZE_PARAMS{};
    init_.version = NV_ENC_INITIALIZE_PARAMS_VER;
    init_.encodeGUID = codec_guid_;
    init_.presetGUID = preset;
    init_.encodeWidth = init_.darWidth = init_.maxEncodeWidth = cfg_.width;
    init_.encodeHeight = init_.darHeight = init_.maxEncodeHeight = cfg_.height;
    init_.frameRateNum = cfg_.fps;
    init_.frameRateDen = 1;
    init_.enablePTD = 1;
    init_.enableEncodeAsync = 0;
    init_.reportSliceOffsets = cfg_.codec != VideoCodec::AV1 ? 1 : 0;
    init_.enableSubFrameWrite = cfg_.subframe ? 1 : 0;
    init_.splitEncodeMode = cfg_.codec == VideoCodec::H264 ? 0 : uint32_t(cfg_.split_mode);
    init_.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    init_.encodeConfig = &enc_cfg_;
    s = api_.nvEncInitializeEncoder(enc_, &init_);
    if (s != NV_ENC_SUCCESS && init_.reportSliceOffsets && !cfg_.subframe) {
        init_.reportSliceOffsets = 0;  // e.g. not combinable with split encode
        s = api_.nvEncInitializeEncoder(enc_, &init_);
    }
    if (s != NV_ENC_SUCCESS) {
        const char* last = api_.nvEncGetLastErrorString ? api_.nvEncGetLastErrorString(enc_) : "";
        *err = "nvEncInitializeEncoder: " + st(s) + " " + (last ? last : "");
        return false;
    }
    for (const auto& sf : surfaces) {
        NV_ENC_REGISTER_RESOURCE r{};
        r.version = NV_ENC_REGISTER_RESOURCE_VER;
        r.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
        r.width = sf.width;
        r.height = sf.height;
        r.pitch = sf.pitch;
        r.resourceToRegister = reinterpret_cast<void*>(sf.dptr);
        r.bufferFormat = buf_fmt_;
        r.bufferUsage = NV_ENC_INPUT_IMAGE;
        s = api_.nvEncRegisterResource(enc_, &r);
        if (s != NV_ENC_SUCCESS) {
            *err = "nvEncRegisterResource: " + st(s);
            return false;
        }
        inputs_.push_back({r.registeredResource, sf.pitch});
    }
    if (cfg_.cuda_stream_priority) {
        int least = 0, greatest = 0;
        g_.cu->cuCtxGetStreamPriorityRange(&least, &greatest);
        CUresult cr = g_.cu->cuStreamCreateWithPriority(&io_stream_, 0x1 /* CU_STREAM_NON_BLOCKING */, greatest);
        if (cr == CUDA_SUCCESS) {
            s = api_.nvEncSetIOCudaStreams(enc_, reinterpret_cast<NV_ENC_CUSTREAM_PTR>(&io_stream_),
                                           reinterpret_cast<NV_ENC_CUSTREAM_PTR>(&io_stream_));
            stream_note_ = s == NV_ENC_SUCCESS ? " io-stream-prio=" + std::to_string(greatest)
                                               : " io-stream FAILED " + st(s);
        }
    }
    NV_ENC_CREATE_BITSTREAM_BUFFER bb{};
    bb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    s = api_.nvEncCreateBitstreamBuffer(enc_, &bb);
    if (s != NV_ENC_SUCCESS) {
        *err = "nvEncCreateBitstreamBuffer: " + st(s);
        return false;
    }
    bitstream_ = bb.bitstreamBuffer;
    slice_offsets_buf_.resize(size_t((cfg_.width + 15) / 16) * ((cfg_.height + 15) / 16));
    return true;
}

NvencEncoder::~NvencEncoder() {
    if (!enc_) return;
    gpu::GpuContext::CuScope scope(g_);
    if (bitstream_) api_.nvEncDestroyBitstreamBuffer(enc_, bitstream_);
    if (io_stream_) g_.cu->cuStreamDestroy(io_stream_);
    for (auto& in : inputs_) api_.nvEncUnregisterResource(enc_, in.reg);
    api_.nvEncDestroyEncoder(enc_);
}

bool NvencEncoder::encode(const EncodeRequest& req, EncodeResult& out, const SubframeSink& sink, std::string* err) {
    gpu::GpuContext::CuScope scope(g_);
    NV_ENC_MAP_INPUT_RESOURCE m{};
    m.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    m.registeredResource = inputs_[req.surface].reg;
    NVENCSTATUS s = api_.nvEncMapInputResource(enc_, &m);
    if (s != NV_ENC_SUCCESS) {
        *err = "nvEncMapInputResource: " + st(s);
        return false;
    }
    NV_ENC_PIC_PARAMS p{};
    p.version = NV_ENC_PIC_PARAMS_VER;
    p.inputWidth = cfg_.width;
    p.inputHeight = cfg_.height;
    p.inputPitch = inputs_[req.surface].pitch;
    p.inputBuffer = m.mappedResource;
    p.outputBitstream = bitstream_;
    p.bufferFmt = m.mappedBufferFmt;
    p.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    p.inputTimeStamp = req.frame_id;
    p.frameIdx = uint32_t(req.frame_id);
    if (req.force_idr) p.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    if (req.force_idr && cfg_.color.hdr && cfg_.color.has_mastering) {
        if (cfg_.codec == VideoCodec::HEVC) {
            p.codecPicParams.hevcPicParams.pMasteringDisplay = &mastering_;
            p.codecPicParams.hevcPicParams.pMaxCll = &cll_;
        } else if (cfg_.codec == VideoCodec::AV1) {
            p.codecPicParams.av1PicParams.pMasteringDisplay = &mastering_;
            p.codecPicParams.av1PicParams.pMaxCll = &cll_;
        }
    }
    if (cfg_.use_ltr) {
        auto set_ltr = [&](auto& cp) {
            if (req.ltr_mark_slot >= 0) {
                cp.ltrMarkFrame = 1;
                cp.ltrMarkFrameIdx = uint32_t(req.ltr_mark_slot);
            }
            if (req.ltr_use_bitmap) {
                cp.ltrUseFrames = 1;
                cp.ltrUseFrameBitmap = req.ltr_use_bitmap;
            }
        };
        if (cfg_.codec == VideoCodec::HEVC)
            set_ltr(p.codecPicParams.hevcPicParams);
        else if (cfg_.codec == VideoCodec::AV1)
            set_ltr(p.codecPicParams.av1PicParams);
        else
            set_ltr(p.codecPicParams.h264PicParams);
    }
    int64_t t0 = now_ns();
    s = api_.nvEncEncodePicture(enc_, &p);
    int64_t t1 = now_ns();
    out.encode_call_ns = t1 - t0;
    if (s != NV_ENC_SUCCESS) {
        api_.nvEncUnmapInputResource(enc_, m.mappedResource);
        const char* last = api_.nvEncGetLastErrorString ? api_.nvEncGetLastErrorString(enc_) : "";
        *err = "nvEncEncodePicture: " + st(s) + " " + (last ? last : "");
        return false;
    }
    NV_ENC_LOCK_BITSTREAM l{};
    l.version = NV_ENC_LOCK_BITSTREAM_VER;
    l.outputBitstream = bitstream_;
    if (init_.reportSliceOffsets) l.sliceOffsets = slice_offsets_buf_.data();
    out.bitstream.clear();
    out.slice_offsets.clear();
    if (cfg_.subframe) {
        // Poll for slices as they complete.
        size_t sent = 0;
        uint32_t slices_sent = 0;
        for (;;) {
            l.doNotWait = 1;
            s = api_.nvEncLockBitstream(enc_, &l);
            if (s == NV_ENC_ERR_LOCK_BUSY || s == NV_ENC_ERR_ENCODER_BUSY) {
                sched_yield();
                continue;
            }
            if (s != NV_ENC_SUCCESS) break;
            size_t have = l.bitstreamSizeInBytes;
            const uint8_t* ptr = static_cast<const uint8_t*>(l.bitstreamBufferPtr);
            // hwEncodeStatus: 2 = frame complete (observed/documented as "encode complete"); numSlices = done so far
            bool done = l.hwEncodeStatus == 2 || (cfg_.slices > 0 && l.numSlices >= uint32_t(cfg_.slices));
            if (have > sent) {
                if (sink) sink(ptr + sent, have - sent, slices_sent, l.numSlices, done);
                out.bitstream.insert(out.bitstream.end(), ptr + sent, ptr + have);
                sent = have;
                slices_sent = l.numSlices;
            }
            if (done) break;
            api_.nvEncUnlockBitstream(enc_, bitstream_);
            sched_yield();
        }
    } else {
        l.doNotWait = 0;
        s = api_.nvEncLockBitstream(enc_, &l);
    }
    int64_t t2 = now_ns();
    out.lock_wait_ns = t2 - t1;
    if (s != NV_ENC_SUCCESS) {
        api_.nvEncUnmapInputResource(enc_, m.mappedResource);
        *err = "nvEncLockBitstream: " + st(s);
        return false;
    }
    if (!cfg_.subframe) {
        const uint8_t* ptr = static_cast<const uint8_t*>(l.bitstreamBufferPtr);
        out.bitstream.assign(ptr, ptr + l.bitstreamSizeInBytes);
    }
    out.num_slices = l.numSlices;
    if (cfg_.codec == VideoCodec::AV1 && req.force_idr && cfg_.color.hdr && cfg_.color.has_mastering &&
        !cfg_.subframe) {
        // Insert after the temporal delimiter + sequence header OBUs, before the frame.
        size_t pos = 0;
        auto& bs = out.bitstream;
        while (pos < bs.size()) {
            uint8_t h = bs[pos];
            int type = (h >> 3) & 15;
            if (type != 1 && type != 2) break;
            size_t q = pos + 1 + ((h >> 2) & 1);
            uint32_t sz = 0;
            int shift = 0;
            while (q < bs.size()) {
                uint8_t b = bs[q++];
                sz |= uint32_t(b & 0x7f) << shift;
                shift += 7;
                if (!(b & 0x80)) break;
            }
            pos = q + sz;
        }
        auto md = av1_hdr_obus(mastering_, cll_);
        bs.insert(bs.begin() + long(std::min(pos, bs.size())), md.begin(), md.end());
    }
    if (init_.reportSliceOffsets)
        out.slice_offsets.assign(slice_offsets_buf_.begin(), slice_offsets_buf_.begin() + std::min<size_t>(l.numSlices, slice_offsets_buf_.size()));
    out.keyframe = l.pictureType == NV_ENC_PIC_TYPE_IDR || l.pictureType == NV_ENC_PIC_TYPE_I;
    out.avg_qp = l.frameAvgQP;
    out.ltr_used_bitmap = l.ltrFrameBitmap;
    api_.nvEncUnlockBitstream(enc_, bitstream_);
    api_.nvEncUnmapInputResource(enc_, m.mappedResource);
    return true;
}

bool NvencEncoder::invalidate(uint64_t frame_id, std::string* err) {
    gpu::GpuContext::CuScope scope(g_);
    NVENCSTATUS s = api_.nvEncInvalidateRefFrames(enc_, frame_id);
    if (s != NV_ENC_SUCCESS) {
        *err = "nvEncInvalidateRefFrames: " + st(s);
        return false;
    }
    return true;
}

void NvencEncoder::apply_color() {
    const bool hdr = cfg_.color.hdr;
    if (!hdr) cfg_.color.transfer = 1;
    const bool md = hdr && cfg_.color.has_mastering;
    if (md) {
        // HEVC SEI: chromaticities in 0.00002 (same as the HDMI infoframe), luminance in 0.0001 cd/m2.
        // AV1 metadata: chromaticities 0.16 fixed point, max luminance 24.8, min 18.14.
        const auto& c = cfg_.color;
        auto chroma = [&](uint16_t v) -> uint16_t {
            return cfg_.codec == VideoCodec::AV1 ? uint16_t(std::min(65535.0, v * 0.00002 * 65536.0 + 0.5)) : v;
        };
        mastering_.r = {chroma(c.primaries[0][0]), chroma(c.primaries[0][1])};
        mastering_.g = {chroma(c.primaries[1][0]), chroma(c.primaries[1][1])};
        mastering_.b = {chroma(c.primaries[2][0]), chroma(c.primaries[2][1])};
        mastering_.whitePoint = {chroma(c.white[0]), chroma(c.white[1])};
        if (cfg_.codec == VideoCodec::AV1) {
            mastering_.maxLuma = c.max_lum_cd << 8;
            mastering_.minLuma = uint32_t(double(c.min_lum_1e4) / 10000.0 * 16384.0 + 0.5);
        } else {
            mastering_.maxLuma = c.max_lum_cd * 10000u;
            mastering_.minLuma = c.min_lum_1e4;
        }
        cll_.maxContentLightLevel = c.max_cll;
        cll_.maxPicAverageLightLevel = c.max_fall;
    }
    const auto prim = hdr ? NV_ENC_VUI_COLOR_PRIMARIES_BT2020 : NV_ENC_VUI_COLOR_PRIMARIES_BT709;
    const auto trc = NV_ENC_VUI_TRANSFER_CHARACTERISTIC(cfg_.color.transfer);
    const auto mat = hdr ? NV_ENC_VUI_MATRIX_COEFFS_BT2020_NCL : NV_ENC_VUI_MATRIX_COEFFS_BT709;
    if (cfg_.codec == VideoCodec::HEVC) {
        auto& h = enc_cfg_.encodeCodecConfig.hevcConfig;
        auto& v = h.hevcVUIParameters;
        v.colourPrimaries = prim;
        v.transferCharacteristics = trc;
        v.colourMatrix = mat;
        h.outputMasteringDisplay = md;
        h.outputMaxCll = md;
    } else if (cfg_.codec == VideoCodec::AV1) {
        auto& a = enc_cfg_.encodeCodecConfig.av1Config;
        a.colorPrimaries = prim;
        a.transferCharacteristics = trc;
        a.matrixCoefficients = mat;
        a.outputMasteringDisplay = md;
        a.outputMaxCll = md;
    }
}

bool NvencEncoder::set_color(const ColorInfo& c, std::string* err) {
    gpu::GpuContext::CuScope scope(g_);
    cfg_.color = c;
    apply_color();
    NV_ENC_RECONFIGURE_PARAMS rp{};
    rp.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    rp.reInitEncodeParams = init_;
    rp.reInitEncodeParams.encodeConfig = &enc_cfg_;
    rp.resetEncoder = 1;
    rp.forceIDR = 1;
    NVENCSTATUS s = api_.nvEncReconfigureEncoder(enc_, &rp);
    if (s != NV_ENC_SUCCESS) {
        *err = "nvEncReconfigureEncoder (colour): " + st(s);
        return false;
    }
    return true;
}

bool NvencEncoder::set_bitrate(uint32_t kbps, std::string* err) {
    gpu::GpuContext::CuScope scope(g_);
    auto& rc = enc_cfg_.rcParams;
    rc.averageBitRate = kbps * 1000u;
    rc.maxBitRate = rc.averageBitRate;
    rc.vbvBufferSize = uint32_t(double(rc.averageBitRate) / cfg_.fps * cfg_.vbv_frames);
    rc.vbvInitialDelay = rc.vbvBufferSize;
    NV_ENC_RECONFIGURE_PARAMS rp{};
    rp.version = NV_ENC_RECONFIGURE_PARAMS_VER;
    rp.reInitEncodeParams = init_;
    rp.reInitEncodeParams.encodeConfig = &enc_cfg_;
    rp.resetEncoder = 0;
    rp.forceIDR = 0;
    NVENCSTATUS s = api_.nvEncReconfigureEncoder(enc_, &rp);
    if (s != NV_ENC_SUCCESS) {
        *err = "nvEncReconfigureEncoder: " + st(s);
        return false;
    }
    cfg_.bitrate_kbps = kbps;
    return true;
}

std::string NvencEncoder::describe() const {
    char b[320];
    snprintf(b, sizeof b, "%s %s %s P%d ULL CBR %u kbps vbv=%.2f frames split=%d slices=%d subframe=%d ltr=%d dpb=%d",
             cfg_.codec == VideoCodec::AV1 ? "AV1" : cfg_.codec == VideoCodec::H264 ? "H264" : "HEVC",
             cfg_.ten_bit ? "10-bit" : "8-bit",
             cfg_.color.hdr ? (cfg_.color.transfer == 18 ? "BT2020-HLG" : "BT2020-PQ") : "BT709", cfg_.preset, cfg_.bitrate_kbps, cfg_.vbv_frames, int(init_.splitEncodeMode),
             cfg_.slices, cfg_.subframe ? 1 : 0, cfg_.ltr_frames, cfg_.dpb_frames);
    return b + stream_note_;
}

}  // namespace swag::encode
