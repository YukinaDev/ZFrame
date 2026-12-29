#include "mp4_writer.h"
#include <codecapi.h>
#include <sstream>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace nvsnap {

namespace {
GUID CodecToMFSubtype(VideoCodec c) {
    switch (c) {
    case VideoCodec::AV1:  return MFVideoFormat_AV1;
    case VideoCodec::H264: return MFVideoFormat_H264;
    default:               return MFVideoFormat_HEVC;
    }
}

std::wstring FormatHr(const wchar_t* where, HRESULT hr) {
    std::wstringstream ss;
    ss << where << L" thất bại (0x" << std::hex << hr << L").";
    return ss.str();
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
    if (!m_open || !m_writer) return true;
    HRESULT hr = m_writer->Finalize();
    m_writer.Reset();
    m_open = false;
    return SUCCEEDED(hr);
}

} // namespace nvsnap
