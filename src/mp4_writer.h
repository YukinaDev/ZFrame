#pragma once
#include "config.h"
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace zframe {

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

    // Universal GPU hardware encoding path (Intel QuickSync, AMD AMF, or NVIDIA MF Hardware MFT).
    // Accepts zero-copy ID3D11Texture2D (DXGI_FORMAT_NV12) frames directly on GPU VRAM.
    bool InitializeHardwareEncode(const std::wstring& filePath,
                                  ID3D11Device* d3dDevice,
                                  VideoCodec codec,
                                  UINT width, UINT height, int fps,
                                  const AppConfig& cfg,
                                  bool hasAudio,
                                  uint32_t sampleRate, uint32_t channels,
                                  std::wstring& errMsg);

    bool WriteVideoSample(const uint8_t* data, size_t size, int64_t pts100ns, int64_t duration100ns, bool isKeyFrame);
    bool WriteVideoTexture(ID3D11Texture2D* nv12Tex, int64_t pts100ns, int64_t duration100ns);
    bool WriteAudioSample(const int16_t* pcm, size_t frameCount, int64_t pts100ns, uint32_t sampleRate, uint32_t channels);

    bool Finalize();
    bool IsOpen() const { return m_open; }
    bool IsFragmented() const { return m_fragmented; }
    std::wstring GetActiveMftName() const { return m_activeMftName; }

private:
    Microsoft::WRL::ComPtr<IMFSinkWriter>        m_writer;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> m_dxgiManager;
    UINT        m_resetToken     = 0;
    DWORD       m_videoStreamIdx = 0;
    DWORD       m_audioStreamIdx = 0;
    bool        m_hasAudio       = false;
    bool        m_mfStarted      = false;
    bool        m_open           = false;
    bool        m_fragmented     = false;
    std::wstring m_activeMftName;
    std::mutex  m_mutex;
};

} // namespace zframe
