#include "nvenc_encoder.h"
#include <sstream>
#include <cstring>

namespace nvsnap {

namespace {
using PFN_NvEncodeAPICreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

GUID GetCodecGuid(VideoCodec c) {
    switch (c) {
    case VideoCodec::AV1:  return NV_ENC_CODEC_AV1_GUID;
    case VideoCodec::H264: return NV_ENC_CODEC_H264_GUID;
    default:               return NV_ENC_CODEC_HEVC_GUID;
    }
}

GUID GetPresetGuid(NvencPreset p) {
    switch (p) {
    case NvencPreset::P2_Fast:    return NV_ENC_PRESET_P2_GUID;
    case NvencPreset::P5_Quality: return NV_ENC_PRESET_P5_GUID;
    default:                      return NV_ENC_PRESET_P4_GUID;
    }
}

std::wstring FormatNvencErr(const wchar_t* where, NVENCSTATUS st) {
    std::wstringstream ss;
    ss << where << L" thất bại (NVENCSTATUS=" << static_cast<int>(st) << L").";
    return ss.str();
}
} // namespace

NvencEncoder::~NvencEncoder() {
    Shutdown();
}

void NvencEncoder::Shutdown() {
    if (m_encoder && m_nvenc.nvEncUnregisterResource) {
        for (int i = 0; i < kPoolSize; ++i) {
            if (m_pool[i].regPtr) {
                m_nvenc.nvEncUnregisterResource(m_encoder, m_pool[i].regPtr);
                m_pool[i].regPtr = nullptr;
            }
            m_pool[i].tex.Reset();
        }
    } else {
        for (int i = 0; i < kPoolSize; ++i) {
            m_pool[i].tex.Reset();
            m_pool[i].regPtr = nullptr;
        }
    }

    if (m_encoder && m_bitstream && m_nvenc.nvEncDestroyBitstreamBuffer) {
        m_nvenc.nvEncDestroyBitstreamBuffer(m_encoder, m_bitstream);
        m_bitstream = nullptr;
    }

    if (m_encoder && m_nvenc.nvEncDestroyEncoder) {
        m_nvenc.nvEncDestroyEncoder(m_encoder);
        m_encoder = nullptr;
    }

    if (m_dll) {
        FreeLibrary(m_dll);
        m_dll = nullptr;
    }

    ZeroMemory(&m_nvenc, sizeof(m_nvenc));
    m_seqHeader.clear();
    m_frameIdx = 0;
}

bool NvencEncoder::Initialize(ID3D11Device* device, UINT width, UINT height, const AppConfig& cfg, std::wstring& errMsg) {
    Shutdown();

    if (!device || width == 0 || height == 0) {
        errMsg = L"Thiết bị D3D11 hoặc độ phân giải không hợp lệ.";
        return false;
    }

    m_codec  = cfg.codec;
    m_width  = width;
    m_height = height;
    m_fps    = cfg.fps;

    m_dll = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!m_dll) {
        errMsg = L"Không tìm thấy nvEncodeAPI64.dll. Hãy kiểm tra driver NVIDIA.";
        return false;
    }

    auto createFn = reinterpret_cast<PFN_NvEncodeAPICreateInstance>(
        GetProcAddress(m_dll, "NvEncodeAPICreateInstance")
    );
    if (!createFn) {
        errMsg = L"Không tìm thấy NvEncodeAPICreateInstance.";
        return false;
    }

    m_nvenc.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NVENCSTATUS st = createFn(&m_nvenc);
    if (st != NV_ENC_SUCCESS) {
        errMsg = FormatNvencErr(L"NvEncodeAPICreateInstance", st);
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sessionParams{};
    sessionParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sessionParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    sessionParams.device = device;
    sessionParams.apiVersion = NVENCAPI_VERSION;

    st = m_nvenc.nvEncOpenEncodeSessionEx(&sessionParams, &m_encoder);
    if (st != NV_ENC_SUCCESS) {
        errMsg = FormatNvencErr(L"nvEncOpenEncodeSessionEx", st);
        return false;
    }

    const GUID codecGuid  = GetCodecGuid(m_codec);
    const GUID presetGuid = GetPresetGuid(cfg.preset);

    // Get preset config template from driver.
    NV_ENC_PRESET_CONFIG presetCfg{};
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;

    st = m_nvenc.nvEncGetEncodePresetConfigEx(
        m_encoder, codecGuid, presetGuid, NV_ENC_TUNING_INFO_HIGH_QUALITY, &presetCfg
    );
    if (st != NV_ENC_SUCCESS) {
        errMsg = FormatNvencErr(L"nvEncGetEncodePresetConfigEx", st);
        return false;
    }

    NV_ENC_CONFIG encCfg = presetCfg.presetCfg;
    encCfg.version = NV_ENC_CONFIG_VER;
    encCfg.gopLength = static_cast<uint32_t>(m_fps * 2);
    encCfg.frameIntervalP = 1; // No B-frames: PTS == DTS monotonically increasing, lowest latency & overhead.
    encCfg.profileGUID = (m_codec == VideoCodec::H264) ? NV_ENC_H264_PROFILE_HIGH_GUID :
                         (m_codec == VideoCodec::HEVC) ? NV_ENC_HEVC_PROFILE_MAIN_GUID :
                                                         NV_ENC_AV1_PROFILE_MAIN_GUID;

    // Rate control configuration.
    if (cfg.rateControl == RateControl::CQP) {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
        uint32_t qp = static_cast<uint32_t>(cfg.cqp);
        encCfg.rcParams.constQP.qpIntra  = (qp > 1) ? (qp - 1) : qp;
        encCfg.rcParams.constQP.qpInterP = qp;
        encCfg.rcParams.constQP.qpInterB = qp + 2;
    } else {
        encCfg.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
        encCfg.rcParams.averageBitRate = static_cast<uint32_t>(cfg.bitrateMbps) * 1000000u;
        encCfg.rcParams.maxBitRate = static_cast<uint32_t>(cfg.bitrateMbps) * 1500000u;
        encCfg.rcParams.enableAQ = 1;
        encCfg.rcParams.aqStrength = 8;
        encCfg.rcParams.vbvBufferSize = encCfg.rcParams.averageBitRate / 2;
        encCfg.rcParams.vbvInitialDelay = encCfg.rcParams.vbvBufferSize / 2;
    }

    // Codec-specific headers + BT.709 color metadata.
    if (m_codec == VideoCodec::HEVC) {
        auto& h = encCfg.encodeCodecConfig.hevcConfig;
        h.idrPeriod = encCfg.gopLength;
        h.chromaFormatIDC = 1; // 4:2:0
        h.repeatSPSPPS = 1;
        h.inputBitDepth = NV_ENC_BIT_DEPTH_8;
        h.outputBitDepth = NV_ENC_BIT_DEPTH_8;
        h.hevcVUIParameters.videoSignalTypePresentFlag = 1;
        h.hevcVUIParameters.videoFullRangeFlag = 0; // Studio range
        h.hevcVUIParameters.colourDescriptionPresentFlag = 1;
        h.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        h.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        h.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    } else if (m_codec == VideoCodec::H264) {
        auto& h = encCfg.encodeCodecConfig.h264Config;
        h.idrPeriod = encCfg.gopLength;
        h.chromaFormatIDC = 1;
        h.repeatSPSPPS = 1;
        h.h264VUIParameters.videoSignalTypePresentFlag = 1;
        h.h264VUIParameters.videoFullRangeFlag = 0;
        h.h264VUIParameters.colourDescriptionPresentFlag = 1;
        h.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        h.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        h.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    } else if (m_codec == VideoCodec::AV1) {
        auto& a = encCfg.encodeCodecConfig.av1Config;
        a.idrPeriod = encCfg.gopLength;
        a.chromaFormatIDC = 1;
        a.repeatSeqHdr = 1;
        a.inputBitDepth = NV_ENC_BIT_DEPTH_8;
        a.outputBitDepth = NV_ENC_BIT_DEPTH_8;
        a.colorRange = 0; // Studio range
        a.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        a.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        a.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    }

    NV_ENC_INITIALIZE_PARAMS initParams{};
    initParams.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams.encodeGUID = codecGuid;
    initParams.presetGUID = presetGuid;
    initParams.encodeWidth = m_width;
    initParams.encodeHeight = m_height;
    initParams.darWidth = m_width;
    initParams.darHeight = m_height;
    initParams.frameRateNum = static_cast<uint32_t>(m_fps);
    initParams.frameRateDen = 1;
    initParams.enablePTD = 1;
    initParams.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
    initParams.encodeConfig = &encCfg;

    st = m_nvenc.nvEncInitializeEncoder(m_encoder, &initParams);
    if (st != NV_ENC_SUCCESS) {
        errMsg = FormatNvencErr(L"nvEncInitializeEncoder", st);
        return false;
    }

    // Create output bitstream buffer.
    NV_ENC_CREATE_BITSTREAM_BUFFER bsParams{};
    bsParams.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = m_nvenc.nvEncCreateBitstreamBuffer(m_encoder, &bsParams);
    if (st != NV_ENC_SUCCESS) {
        errMsg = FormatNvencErr(L"nvEncCreateBitstreamBuffer", st);
        return false;
    }
    m_bitstream = bsParams.bitstreamBuffer;

    // Pre-allocate and register GPU NV12 texture pool for zero-copy encode.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = m_width;
    td.Height = m_height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    for (int i = 0; i < kPoolSize; ++i) {
        HRESULT hr = device->CreateTexture2D(&td, nullptr, &m_pool[i].tex);
        if (FAILED(hr)) {
            errMsg = L"Không thể tạo NV12 texture pool trên GPU.";
            return false;
        }

        NV_ENC_REGISTER_RESOURCE reg{};
        reg.version = NV_ENC_REGISTER_RESOURCE_VER;
        reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        reg.width = m_width;
        reg.height = m_height;
        reg.pitch = 0;
        reg.resourceToRegister = m_pool[i].tex.Get();
        reg.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
        reg.bufferUsage = NV_ENC_INPUT_IMAGE;

        st = m_nvenc.nvEncRegisterResource(m_encoder, &reg);
        if (st != NV_ENC_SUCCESS) {
            errMsg = FormatNvencErr(L"nvEncRegisterResource", st);
            return false;
        }
        m_pool[i].regPtr = reg.registeredResource;
    }

    // Fetch sequence header (SPS/PPS/VPS or AV1 sequence header OBU) for MP4 muxer.
    uint8_t spsBuf[1024]{};
    uint32_t spsSize = 0;
    NV_ENC_SEQUENCE_PARAM_PAYLOAD sp{};
    sp.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
    sp.inBufferSize = sizeof(spsBuf);
    sp.spsppsBuffer = spsBuf;
    sp.outSPSPPSPayloadSize = &spsSize;

    st = m_nvenc.nvEncGetSequenceParams(m_encoder, &sp);
    if (st == NV_ENC_SUCCESS && spsSize > 0) {
        m_seqHeader.assign(spsBuf, spsBuf + spsSize);
    }

    m_frameIdx = 0;
    return true;
}

bool NvencEncoder::EncodeSlot(int slotIdx, int64_t pts100ns, std::vector<uint8_t>& outPacket, bool& outKeyFrame, std::wstring& errMsg) {
    outPacket.clear();
    outKeyFrame = false;

    if (!m_encoder || slotIdx < 0 || slotIdx >= kPoolSize || !m_pool[slotIdx].regPtr) {
        errMsg = L"NVENC slot không hợp lệ.";
        return false;
    }

    NV_ENC_MAP_INPUT_RESOURCE map{};
    map.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = m_pool[slotIdx].regPtr;

    NVENCSTATUS st = m_nvenc.nvEncMapInputResource(m_encoder, &map);
    if (st != NV_ENC_SUCCESS) {
        errMsg = FormatNvencErr(L"nvEncMapInputResource", st);
        return false;
    }

    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth = m_width;
    pic.inputHeight = m_height;
    pic.inputPitch = 0;
    pic.inputBuffer = map.mappedResource;
    pic.outputBitstream = m_bitstream;
    pic.bufferFmt = map.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp = static_cast<uint64_t>(pts100ns);
    pic.frameIdx = m_frameIdx++;

    st = m_nvenc.nvEncEncodePicture(m_encoder, &pic);
    if (st != NV_ENC_SUCCESS && st != NV_ENC_ERR_NEED_MORE_INPUT) {
        m_nvenc.nvEncUnmapInputResource(m_encoder, map.mappedResource);
        errMsg = FormatNvencErr(L"nvEncEncodePicture", st);
        return false;
    }

    if (st == NV_ENC_SUCCESS) {
        NV_ENC_LOCK_BITSTREAM lock{};
        lock.version = NV_ENC_LOCK_BITSTREAM_VER;
        lock.outputBitstream = m_bitstream;
        lock.doNotWait = 0;

        st = m_nvenc.nvEncLockBitstream(m_encoder, &lock);
        if (st == NV_ENC_SUCCESS) {
            const uint8_t* ptr = static_cast<const uint8_t*>(lock.bitstreamBufferPtr);
            outPacket.assign(ptr, ptr + lock.bitstreamSizeInBytes);
            outKeyFrame = (lock.pictureType == NV_ENC_PIC_TYPE_IDR || lock.pictureType == NV_ENC_PIC_TYPE_I);
            m_nvenc.nvEncUnlockBitstream(m_encoder, m_bitstream);
        } else {
            m_nvenc.nvEncUnmapInputResource(m_encoder, map.mappedResource);
            errMsg = FormatNvencErr(L"nvEncLockBitstream", st);
            return false;
        }
    }

    m_nvenc.nvEncUnmapInputResource(m_encoder, map.mappedResource);
    return true;
}

void NvencEncoder::Flush() {
    if (!m_encoder) return;
    NV_ENC_PIC_PARAMS pic{};
    pic.version = NV_ENC_PIC_PARAMS_VER;
    pic.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
    m_nvenc.nvEncEncodePicture(m_encoder, &pic);
}

} // namespace nvsnap
