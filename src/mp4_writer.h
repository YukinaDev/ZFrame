#pragma once
#include "config.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace nvsnap {

class Mp4Writer {
public:
    Mp4Writer() = default;
    ~Mp4Writer();

    bool Initialize(const std::wstring& filePath,
                    VideoCodec codec,
                    UINT width, UINT height, int fps,
                    const std::vector<uint8_t>& seqHeader,
                    bool hasAudio,
                    uint32_t sampleRate, uint32_t channels,
                    std::wstring& errMsg);

    bool WriteVideoSample(const uint8_t* data, size_t size, int64_t pts100ns, int64_t duration100ns, bool isKeyFrame);
    bool WriteAudioSample(const int16_t* pcm, size_t frameCount, int64_t pts100ns, uint32_t sampleRate, uint32_t channels);

    bool Finalize();
    bool IsOpen() const { return m_open; }
    bool IsFragmented() const { return m_fragmented; }

private:
    Microsoft::WRL::ComPtr<IMFSinkWriter> m_writer;
    DWORD       m_videoStreamIdx = 0;
    DWORD       m_audioStreamIdx = 0;
    bool        m_hasAudio       = false;
    bool        m_mfStarted      = false;
    bool        m_open           = false;
    bool        m_fragmented     = false;
    std::mutex  m_mutex;
};

} // namespace nvsnap
