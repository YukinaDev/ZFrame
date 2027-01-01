#pragma once
#include "config.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdint>
#include <mutex>
#include <string>

namespace zframe {

class D3DCapture {
public:
    D3DCapture() = default;
    ~D3DCapture();

    bool Initialize(bool needVideoProcessor, std::wstring& errMsg, const AppConfig* cfg = nullptr);
    void Shutdown();

    ID3D11Device*        GetDevice()       const { return m_device.Get(); }
    ID3D11DeviceContext* GetContext()      const { return m_context.Get(); }
    UINT                 GetWidth()        const { return m_width; }
    UINT                 GetHeight()       const { return m_height; }
    UINT                 GetOutputWidth()  const { return m_outWidth; }
    UINT                 GetOutputHeight() const { return m_outHeight; }
    UINT                 GetVendorId()     const { return m_vendorId; }
    LUID                 GetAdapterLuid()  const { return m_adapterLuid; }
    const std::wstring&  GetAdapterName()  const { return m_adapterName; }
    const RECT&          GetDesktopRect() const { return m_desktopRect; }

    // Attempts to acquire a new frame from DXGI Desktop Duplication within timeoutMs.
    // Returns true if a new frame was copied to m_lastBgraTex.
    // Returns false with *outWasTimeout=true if no screen update happened (caller can reuse last frame).
    // Auto-recreates duplication if DXGI_ERROR_ACCESS_LOST occurs.
    bool AcquireFrame(UINT timeoutMs, bool* outWasTimeout = nullptr, bool* outFatalError = nullptr);

    // Converts m_lastBgraTex -> targetNv12Tex entirely on GPU via D3D11 VideoProcessor (BGRA Full -> NV12 BT.709 Studio).
    bool ConvertBgraToNv12(ID3D11Texture2D* targetNv12Tex);

    // Thread-safe copy of the latest BGRA frame to a newly allocated CPU-readable staging texture.
    bool CopyLastFrameToStaging(Microsoft::WRL::ComPtr<ID3D11Texture2D>& outStaging, UINT& outW, UINT& outH);

    bool HasValidFrame() const { return m_hasFrame; }

private:
    bool InitDuplication(std::wstring& errMsg);
    bool InitVideoProcessor(std::wstring& errMsg);

    Microsoft::WRL::ComPtr<IDXGIAdapter1>          m_adapter;
    Microsoft::WRL::ComPtr<IDXGIOutput1>           m_output1;
    Microsoft::WRL::ComPtr<ID3D11Device>           m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>    m_context;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_dupl;

    Microsoft::WRL::ComPtr<ID3D11Texture2D>        m_lastBgraTex;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice>      m_videoDevice;
    Microsoft::WRL::ComPtr<ID3D11VideoContext>     m_videoContext;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> m_vpEnum;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor>   m_vp;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> m_vpInputView;

    UINT         m_width     = 0;
    UINT         m_height    = 0;
    UINT         m_outWidth  = 0;
    UINT         m_outHeight = 0;
    UINT         m_vendorId  = 0;
    LUID         m_adapterLuid{};
    RECT         m_desktopRect{};
    std::wstring m_adapterName;
    bool         m_hasFrame = false;
    bool         m_needVideoProcessor = false;
    std::mutex   m_frameMutex;
};

} // namespace zframe
