#pragma once
#include "config.h"
#include "nvEncodeAPI.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <vector>

namespace nvsnap {

class NvencEncoder {
public:
    static constexpr int kPoolSize = 4;

    NvencEncoder() = default;
    ~NvencEncoder();

    bool Initialize(ID3D11Device* device, UINT width, UINT height, const AppConfig& cfg, std::wstring& errMsg);
    void Shutdown();

    ID3D11Texture2D* GetSlotTexture(int slotIdx) const {
        return (slotIdx >= 0 && slotIdx < kPoolSize) ? m_pool[slotIdx].tex.Get() : nullptr;
    }

    const std::vector<uint8_t>& GetSequenceHeader() const { return m_seqHeader; }

    // Encodes one NV12 texture slot zero-copy from GPU VRAM.
    bool EncodeSlot(int slotIdx, int64_t pts100ns, std::vector<uint8_t>& outPacket, bool& outKeyFrame, std::wstring& errMsg);

    // Flushes encoder on stop.
    void Flush();

    VideoCodec GetCodec() const { return m_codec; }
    UINT GetWidth()  const { return m_width; }
    UINT GetHeight() const { return m_height; }
    int  GetFps()    const { return m_fps; }

private:
    struct InputSlot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        NV_ENC_REGISTERED_PTR                   regPtr = nullptr;
    };

    HMODULE                      m_dll     = nullptr;
    NV_ENCODE_API_FUNCTION_LIST  m_nvenc{};
    void*                        m_encoder = nullptr;
    NV_ENC_OUTPUT_PTR            m_bitstream = nullptr;

    InputSlot                    m_pool[kPoolSize]{};
    std::vector<uint8_t>         m_seqHeader;

    VideoCodec m_codec  = VideoCodec::HEVC;
    UINT       m_width  = 0;
    UINT       m_height = 0;
    int        m_fps    = 120;
    uint32_t   m_frameIdx = 0;
};

} // namespace nvsnap
