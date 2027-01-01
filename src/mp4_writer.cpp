#include "mp4_writer.h"
#include <codecapi.h>
#include <strmif.h>
#include <d3d11.h>
#include <mfobjects.h>
#include <objidl.h>
#include <sstream>
#include <cstring>
#include <algorithm>

using Microsoft::WRL::ComPtr;

namespace zframe {

namespace {
GUID CodecToMFSubtype(VideoCodec c) {
    switch (c) {
    case VideoCodec::AV1:  return MFVideoFormat_AV1;
    case VideoCodec::H264: return MFVideoFormat_H264;
    default:               return MFVideoFormat_HEVC;
    }
}

std::wstring FormatHr(const wchar_t* where, HRESULT hr) {
    if (hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) ||
        hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
        hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
        return AppConfig::FormatWritePermissionHint(L"", static_cast<DWORD>(hr & 0xFFFF));
    }
    std::wstringstream ss;
    ss << where << L" failed (0x" << std::hex << hr << L").";
    return ss.str();
}

void ApplyBestEffortCodecApi(ICodecAPI* api, const AppConfig& cfg, int fps) {
    if (!api) return;
    VARIANT v{};
    VariantInit(&v);

    // Zero B-frames for monotonic timestamps & lowest latency.
    v.vt = VT_UI4;
    v.ulVal = 0;
    api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);

    // GOP = 2 seconds.
    v.vt = VT_UI4;
    v.ulVal = static_cast<ULONG>(fps * 2);
    api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);

    // Quality vs Speed (0=fast, 100=best quality).
    v.vt = VT_UI4;
    v.ulVal = (cfg.preset == NvencPreset::P2_Fast) ? 25u :
              (cfg.preset == NvencPreset::P5_Quality) ? 75u : 50u;
    api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);

    // Low latency mode.
    v.vt = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    api->SetValue(&CODECAPI_AVLowLatencyMode, &v);

    if (cfg.rateControl == RateControl::CQP) {
        v.vt = VT_UI4;
        v.ulVal = eAVEncCommonRateControlMode_Quality;
        api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);

        // Map CQP (10..40, lower=better) to MF Quality (1..100, higher=better).
        ULONG q = static_cast<ULONG>(std::clamp(100 - (cfg.cqp - 10) * 2, 20, 95));
        v.ulVal = q;
        api->SetValue(&CODECAPI_AVEncCommonQuality, &v);
    } else {
        v.vt = VT_UI4;
        v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
        api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);

        ULONG avg = static_cast<ULONG>(cfg.bitrateMbps) * 1000000u;
        v.ulVal = avg;
        api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
        v.ulVal = avg + avg / 2;
        api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
    }
}
} // namespace

Mp4Writer::~Mp4Writer() {
    Finalize();
    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
    }
}

bool Mp4Writer::Initialize(const std::wstring& filePath,
                           VideoCodec codec,
                           UINT width, UINT height, int fps,
                           const std::vector<uint8_t>& seqHeader,
                           bool hasAudio,
                           uint32_t sampleRate, uint32_t channels,
                           std::wstring& errMsg) {
    std::lock_guard<std::mutex> lock(m_mutex);

    if (!m_mfStarted) {
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(hr)) {
            errMsg = FormatHr(L"MFStartup", hr);
            return false;
        }
        m_mfStarted = true;
    }

    m_hasAudio = hasAudio;
    m_fragmented = false;

    auto initWithContainer = [&](const GUID& containerGuid, bool attachSeqHdr, bool setHevcProfile, std::wstring& outErr) -> HRESULT {
        m_writer.Reset();
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(&attrs, 3);
        if (FAILED(hr)) { outErr = FormatHr(L"MFCreateAttributes", hr); return hr; }
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, containerGuid);
        hr = MFCreateSinkWriterFromURL(filePath.c_str(), nullptr, attrs.Get(), &m_writer);
        if (FAILED(hr)) { outErr = FormatHr(L"MFCreateSinkWriterFromURL", hr); return hr; }

        ComPtr<IMFMediaType> vidType;
        hr = MFCreateMediaType(&vidType);
        if (FAILED(hr)) { outErr = FormatHr(L"MFCreateMediaType(video)", hr); return hr; }
        vidType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vidType->SetGUID(MF_MT_SUBTYPE, CodecToMFSubtype(codec));
        vidType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(vidType.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(vidType.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
        MFSetAttributeRatio(vidType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        MFVideoArea crop{};
        crop.OffsetX.value = 0;
        crop.OffsetY.value = 0;
        crop.Area.cx = static_cast<LONG>(width);
        crop.Area.cy = static_cast<LONG>(height);
        vidType->SetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<const UINT8*>(&crop), sizeof(crop));
        vidType->SetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<const UINT8*>(&crop), sizeof(crop));
        vidType->SetUINT32(MF_MT_AVG_BITRATE, 40000000);
        vidType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        vidType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        vidType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        vidType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

        if (codec == VideoCodec::HEVC && setHevcProfile) {
            vidType->SetUINT32(MF_MT_VIDEO_PROFILE, eAVEncH265VProfile_Main_420_8);
            vidType->SetUINT32(MF_MT_MPEG2_LEVEL, eAVEncH265VLevel5_1);
        }

        if (attachSeqHdr && !seqHeader.empty()) {
            vidType->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, seqHeader.data(), static_cast<UINT32>(seqHeader.size()));
        }

        hr = m_writer->AddStream(vidType.Get(), &m_videoStreamIdx);
        if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::AddStream(video)", hr); return hr; }

        hr = m_writer->SetInputMediaType(m_videoStreamIdx, vidType.Get(), nullptr);
        if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::SetInputMediaType(video)", hr); return hr; }

        if (m_hasAudio) {
            ComPtr<IMFMediaType> audOut;
            hr = MFCreateMediaType(&audOut);
            if (FAILED(hr)) { outErr = FormatHr(L"MFCreateMediaType(audioOut)", hr); return hr; }
            audOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            audOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            audOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
            audOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
            audOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 32000);

            hr = m_writer->AddStream(audOut.Get(), &m_audioStreamIdx);
            if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::AddStream(audio)", hr); return hr; }

            ComPtr<IMFMediaType> audIn;
            hr = MFCreateMediaType(&audIn);
            if (FAILED(hr)) { outErr = FormatHr(L"MFCreateMediaType(audioIn)", hr); return hr; }
            audIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            audIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            audIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
            audIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
            audIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, channels * 2);
            audIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sampleRate * channels * 2);

            hr = m_writer->SetInputMediaType(m_audioStreamIdx, audIn.Get(), nullptr);
            if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::SetInputMediaType(audio)", hr); return hr; }
        }

        hr = m_writer->BeginWriting();
        if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::BeginWriting", hr); return hr; }
        return S_OK;
    };

    // Try fragmented MP4 first (crash-resilient), then classic MPEG4; for HEVC also try explicit Main profile / header variants.
    HRESULT hr = initWithContainer(MFTranscodeContainerType_FMPEG4, true, (codec == VideoCodec::HEVC), errMsg);
    if (SUCCEEDED(hr)) {
        m_fragmented = true;
    } else if (codec == VideoCodec::HEVC) {
        hr = initWithContainer(MFTranscodeContainerType_MPEG4, true, true, errMsg);
        if (SUCCEEDED(hr)) {
            m_fragmented = false;
        } else {
            hr = initWithContainer(MFTranscodeContainerType_FMPEG4, false, true, errMsg);
            if (SUCCEEDED(hr)) {
                m_fragmented = true;
            } else {
                hr = initWithContainer(MFTranscodeContainerType_MPEG4, false, true, errMsg);
                if (SUCCEEDED(hr)) m_fragmented = false;
            }
        }
    } else {
        hr = initWithContainer(MFTranscodeContainerType_MPEG4, true, false, errMsg);
    }

    if (FAILED(hr)) {
        m_writer.Reset();
        if (m_mfStarted) {
            MFShutdown();
            m_mfStarted = false;
        }
        return false;
    }

    m_open = true;
    return true;
}

bool Mp4Writer::InitializeHardwareEncode(const std::wstring& filePath,
                                         ID3D11Device* d3dDevice,
                                         VideoCodec codec,
                                         UINT width, UINT height, int fps,
                                         const AppConfig& cfg,
                                         bool hasAudio,
                                         uint32_t sampleRate, uint32_t channels,
                                         std::wstring& errMsg) {
    std::lock_guard<std::mutex> lock(m_mutex);

    if (!d3dDevice) {
        errMsg = L"Invalid D3D11 device for hardware encoding.";
        return false;
    }

    if (!m_mfStarted) {
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(hr)) {
            errMsg = FormatHr(L"MFStartup", hr);
            return false;
        }
        m_mfStarted = true;
    }

    m_hasAudio = hasAudio;
    m_fragmented = false;
    m_activeMftName.clear();
    m_dxgiManager.Reset();
    m_resetToken = 0;

    HRESULT dmHr = MFCreateDXGIDeviceManager(&m_resetToken, &m_dxgiManager);
    if (FAILED(dmHr)) {
        errMsg = FormatHr(L"MFCreateDXGIDeviceManager", dmHr);
        return false;
    }
    dmHr = m_dxgiManager->ResetDevice(d3dDevice, m_resetToken);
    if (FAILED(dmHr)) {
        errMsg = FormatHr(L"IMFDXGIDeviceManager::ResetDevice", dmHr);
        m_dxgiManager.Reset();
        return false;
    }

    auto initHw = [&](const GUID& containerGuid, bool useD3dManager, std::wstring& outErr) -> HRESULT {
        m_activeMftName.clear();
        m_writer.Reset();
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(&attrs, 4);
        if (FAILED(hr)) { outErr = FormatHr(L"MFCreateAttributes", hr); return hr; }
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, containerGuid);
        if (useD3dManager && m_dxgiManager) {
            attrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, m_dxgiManager.Get());
        }

        hr = MFCreateSinkWriterFromURL(filePath.c_str(), nullptr, attrs.Get(), &m_writer);
        if (FAILED(hr)) { outErr = FormatHr(L"MFCreateSinkWriterFromURL", hr); return hr; }

        ComPtr<IMFMediaType> vidOut;
        hr = MFCreateMediaType(&vidOut);
        if (FAILED(hr)) { outErr = FormatHr(L"MFCreateMediaType(videoOut)", hr); return hr; }
        vidOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vidOut->SetGUID(MF_MT_SUBTYPE, CodecToMFSubtype(codec));
        vidOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(vidOut.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(vidOut.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
        MFSetAttributeRatio(vidOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

        MFVideoArea crop{};
        crop.Area.cx = static_cast<LONG>(width);
        crop.Area.cy = static_cast<LONG>(height);
        vidOut->SetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<const UINT8*>(&crop), sizeof(crop));
        vidOut->SetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<const UINT8*>(&crop), sizeof(crop));

        UINT32 avgBitrate = (cfg.rateControl == RateControl::VBR)
            ? static_cast<UINT32>(cfg.bitrateMbps) * 1000000u
            : 40000000u;
        vidOut->SetUINT32(MF_MT_AVG_BITRATE, avgBitrate);
        vidOut->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        vidOut->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        vidOut->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        vidOut->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

        if (codec == VideoCodec::HEVC) {
            vidOut->SetUINT32(MF_MT_VIDEO_PROFILE, eAVEncH265VProfile_Main_420_8);
        } else if (codec == VideoCodec::H264) {
            vidOut->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        }

        hr = m_writer->AddStream(vidOut.Get(), &m_videoStreamIdx);
        if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::AddStream(videoOut)", hr); return hr; }

        ComPtr<IMFMediaType> vidIn;
        hr = MFCreateMediaType(&vidIn);
        if (FAILED(hr)) { outErr = FormatHr(L"MFCreateMediaType(videoIn)", hr); return hr; }
        vidIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        vidIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        vidIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(vidIn.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(vidIn.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
        MFSetAttributeRatio(vidIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        vidIn->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        vidIn->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        vidIn->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        vidIn->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

        hr = m_writer->SetInputMediaType(m_videoStreamIdx, vidIn.Get(), nullptr);
        if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::SetInputMediaType(NV12)", hr); return hr; }

        ComPtr<IMFTransform> mft;
        HRESULT mftHr = m_writer->GetServiceForStream(m_videoStreamIdx, GUID_NULL, IID_PPV_ARGS(&mft));
        if (SUCCEEDED(mftHr) && mft) {
            std::wstring friendlyName, vendorIdStr, hwUrl;
            UINT32 d3d11Aware = 0;
            CLSID mftClsid = GUID_NULL;

            ComPtr<IMFAttributes> mftAttrs;
            if (SUCCEEDED(mft->GetAttributes(&mftAttrs)) && mftAttrs) {
                auto getAllocStr = [&](const GUID& key, std::wstring& dst) {
                    LPWSTR s = nullptr;
                    UINT32 len = 0;
                    if (SUCCEEDED(mftAttrs->GetAllocatedString(key, &s, &len)) && s) {
                        dst = s;
                        CoTaskMemFree(s);
                    }
                };
                getAllocStr(MFT_FRIENDLY_NAME_Attribute, friendlyName);
                getAllocStr(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, vendorIdStr);
                getAllocStr(MFT_ENUM_HARDWARE_URL_Attribute, hwUrl);
                mftAttrs->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware);
                mftAttrs->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &mftClsid);
            }

            if (IsEqualGUID(mftClsid, GUID_NULL)) {
                ComPtr<IPersist> persist;
                if (SUCCEEDED(mft.As(&persist)) && persist) {
                    persist->GetClassID(&mftClsid);
                }
            }

            if (friendlyName.empty() && !IsEqualGUID(mftClsid, GUID_NULL)) {
                IMFActivate** acts = nullptr;
                UINT32 cnt = 0;
                if (SUCCEEDED(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                                       nullptr, nullptr, nullptr, &acts, &cnt)) && acts) {
                    for (UINT32 i = 0; i < cnt; ++i) {
                        CLSID c = GUID_NULL;
                        if (SUCCEEDED(acts[i]->GetGUID(MFT_TRANSFORM_CLSID_Attribute, &c)) && IsEqualGUID(c, mftClsid)) {
                            LPWSTR s = nullptr;
                            UINT32 len = 0;
                            if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &s, &len)) && s) {
                                friendlyName = s;
                                CoTaskMemFree(s);
                            }
                            if (vendorIdStr.empty() && SUCCEEDED(acts[i]->GetAllocatedString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, &s, &len)) && s) {
                                vendorIdStr = s;
                                CoTaskMemFree(s);
                            }
                        }
                        acts[i]->Release();
                    }
                    CoTaskMemFree(acts);
                }
            }

            std::wstringstream info;
            if (!friendlyName.empty()) {
                info << friendlyName;
            } else if (!hwUrl.empty()) {
                info << hwUrl;
            } else if (!IsEqualGUID(mftClsid, GUID_NULL)) {
                wchar_t gbuf[64]{};
                StringFromGUID2(mftClsid, gbuf, 64);
                info << gbuf;
            } else {
                info << L"UnknownMFT";
            }
            if (friendlyName.empty() && !vendorIdStr.empty()) {
                info << L" vendor=" << vendorIdStr;
            }
            info << L" (D3D11=" << d3d11Aware << L")";
            m_activeMftName = info.str();
        } else {
            std::wstringstream info;
            info << L"GetServiceForStream=0x" << std::hex << mftHr;
            m_activeMftName = info.str();
        }

        ComPtr<ICodecAPI> codecApi;
        if (SUCCEEDED(m_writer->GetServiceForStream(m_videoStreamIdx, GUID_NULL, IID_PPV_ARGS(&codecApi)))) {
            ApplyBestEffortCodecApi(codecApi.Get(), cfg, fps);
        }

        if (m_hasAudio) {
            ComPtr<IMFMediaType> audOut;
            hr = MFCreateMediaType(&audOut);
            if (FAILED(hr)) { outErr = FormatHr(L"MFCreateMediaType(audioOut)", hr); return hr; }
            audOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            audOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            audOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
            audOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
            audOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 32000);

            hr = m_writer->AddStream(audOut.Get(), &m_audioStreamIdx);
            if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::AddStream(audio)", hr); return hr; }

            ComPtr<IMFMediaType> audIn;
            hr = MFCreateMediaType(&audIn);
            if (FAILED(hr)) { outErr = FormatHr(L"MFCreateMediaType(audioIn)", hr); return hr; }
            audIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            audIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            audIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            audIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampleRate);
            audIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
            audIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, channels * 2);
            audIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, sampleRate * channels * 2);

            hr = m_writer->SetInputMediaType(m_audioStreamIdx, audIn.Get(), nullptr);
            if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::SetInputMediaType(audio)", hr); return hr; }
        }

        hr = m_writer->BeginWriting();
        if (FAILED(hr)) { outErr = FormatHr(L"SinkWriter::BeginWriting(HW)", hr); return hr; }
        return S_OK;
    };

    HRESULT hr = initHw(MFTranscodeContainerType_FMPEG4, true, errMsg);
    if (SUCCEEDED(hr)) {
        m_fragmented = true;
    } else {
        hr = initHw(MFTranscodeContainerType_MPEG4, true, errMsg);
        if (SUCCEEDED(hr)) {
            m_fragmented = false;
        }
    }

    if (FAILED(hr)) {
        m_writer.Reset();
        m_dxgiManager.Reset();
        if (m_mfStarted) {
            MFShutdown();
            m_mfStarted = false;
        }
        return false;
    }

    m_open = true;
    return true;
}

bool Mp4Writer::WriteVideoSample(const uint8_t* data, size_t size, int64_t pts100ns, int64_t duration100ns, bool isKeyFrame) {
    if (!data || size == 0) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_open || !m_writer) return false;

    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(size), &buf);
    if (FAILED(hr)) return false;

    BYTE* dst = nullptr;
    hr = buf->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr)) return false;
    memcpy(dst, data, size);
    buf->Unlock();
    buf->SetCurrentLength(static_cast<DWORD>(size));

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts100ns);
    sample->SetSampleDuration(duration100ns);
    if (isKeyFrame) {
        sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    }

    return SUCCEEDED(m_writer->WriteSample(m_videoStreamIdx, sample.Get()));
}

bool Mp4Writer::WriteVideoTexture(ID3D11Texture2D* nv12Tex, int64_t pts100ns, int64_t duration100ns) {
    if (!nv12Tex) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_open || !m_writer) return false;

    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12Tex, 0, FALSE, &buf);
    if (FAILED(hr) || !buf) return false;

    // Required by Intel QuickSync and AMD AMF hardware MFTs so buffer length matches the 2D NV12 plane layout.
    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(buf.As(&buf2d))) {
        DWORD len = 0;
        if (SUCCEEDED(buf2d->GetContiguousLength(&len)) && len > 0) {
            buf->SetCurrentLength(len);
        }
    }

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr) || !sample) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts100ns);
    sample->SetSampleDuration(duration100ns);

    return SUCCEEDED(m_writer->WriteSample(m_videoStreamIdx, sample.Get()));
}

bool Mp4Writer::WriteAudioSample(const int16_t* pcm, size_t frameCount, int64_t pts100ns, uint32_t sampleRate, uint32_t channels) {
    if (!pcm || frameCount == 0 || !m_hasAudio) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_open || !m_writer) return false;

    DWORD bytes = static_cast<DWORD>(frameCount * channels * sizeof(int16_t));
    ComPtr<IMFMediaBuffer> buf;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buf);
    if (FAILED(hr)) return false;

    BYTE* dst = nullptr;
    hr = buf->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr)) return false;
    memcpy(dst, pcm, bytes);
    buf->Unlock();
    buf->SetCurrentLength(bytes);

    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) return false;
    sample->AddBuffer(buf.Get());
    sample->SetSampleTime(pts100ns);
    int64_t dur = (static_cast<int64_t>(frameCount) * 10000000LL) / static_cast<int64_t>(sampleRate);
    sample->SetSampleDuration(dur);

    return SUCCEEDED(m_writer->WriteSample(m_audioStreamIdx, sample.Get()));
}

bool Mp4Writer::Finalize() {
    std::lock_guard<std::mutex> lock(m_mutex);
    bool ok = true;
    if (m_open && m_writer) {
        HRESULT hr = m_writer->Finalize();
        ok = SUCCEEDED(hr);
        m_writer.Reset();
        m_dxgiManager.Reset();
        m_open = false;
    }
    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
    }
    return ok;
}

} // namespace zframe
