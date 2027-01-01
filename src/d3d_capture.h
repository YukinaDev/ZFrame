#pragma once
#include "config.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <cstdint>
#include <mutex>
#include <string>

namespace ABI {
namespace Windows {
namespace Graphics {
namespace DirectX {
namespace Direct3D11 {
struct IDirect3DDevice;
}
}
namespace Capture {
struct IGraphicsCaptureItem;
struct IDirect3D11CaptureFramePool;
struct IGraphicsCaptureSession;
}
}
}
}

namespace zframe {

class D3DCapture {
public:
    D3DCapture();
    ~D3DCapture();

    bool Initialize(bool needVideoProcessor, std::wstring& errMsg, const AppConfig* cfg = nullptr, HMONITOR overrideMonitor = nullptr);
    void Shutdown();

    ID3D11Device*        GetDevice()       const { return m_device.Get(); }
    ID3D11DeviceContext* GetContext()      const { return m_context.Get(); }
    UINT                 GetWidth()        const { return m_width; }
    UINT                 GetHeight()       const { return m_height; }
    UINT                 GetOutputWidth()  const { return m_outWidth; }
    UINT                 GetOutputHeight() const { return m_outHeight; }
    UINT                 GetVendorId()     const { return m_vendorId; }
    LUID                 GetAdapterLuid()  const { return m_adapterLuid; }
    HMONITOR             GetMonitor()      const { return m_monitor; }
    const std::wstring&  GetAdapterName()  const { return m_adapterName; }
    const RECT&          GetDesktopRect()  const { return m_desktopRect; }
    bool                 IsWindowCapture() const { return m_useWgc; }

    // Attempts to acquire a new frame within timeoutMs (DXGI Desktop Duplication or WGC).
    bool AcquireFrame(UINT timeoutMs, bool* outWasTimeout = nullptr, bool* outFatalError = nullptr);

    // Converts m_lastBgraTex -> targetNv12Tex entirely on GPU via D3D11 VideoProcessor (BGRA Full -> NV12 BT.709 Studio).
    bool ConvertBgraToNv12(ID3D11Texture2D* targetNv12Tex);

    // Thread-safe copy of the latest BGRA frame to a newly allocated CPU-readable staging texture.
    bool CopyLastFrameToStaging(Microsoft::WRL::ComPtr<ID3D11Texture2D>& outStaging, UINT& outW, UINT& outH);

    bool HasValidFrame() const { return m_hasFrame; }

private:
    bool InitDuplication(std::wstring& errMsg);
    bool InitRotationPipeline(std::wstring& errMsg);
    bool RotateFrameToLastTex(ID3D11Texture2D* frameTex);
    bool InitWgcCapture(HWND targetHwnd, std::wstring& errMsg);
    bool AcquireWgcFrame(UINT timeoutMs, bool* outWasTimeout, bool* outFatalError);
    void ResizeWgcResources(UINT newW, UINT newH);
    void CloseWgc();
    bool InitVideoProcessor(std::wstring& errMsg);

    Microsoft::WRL::ComPtr<IDXGIAdapter1>          m_adapter;
    Microsoft::WRL::ComPtr<IDXGIOutput1>           m_output1;
    Microsoft::WRL::ComPtr<ID3D11Device>           m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext>    m_context;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_dupl;

    // Pure-COM Windows Graphics Capture (window/process recording).
    bool m_useWgc = false;
    HWND m_wgcHwnd = nullptr;
    INT32 m_wgcPoolW = 0;
    INT32 m_wgcPoolH = 0;
    Microsoft::WRL::ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> m_wgcDevice;
    Microsoft::WRL::ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>        m_wgcItem;
    Microsoft::WRL::ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool> m_wgcPool;
    Microsoft::WRL::ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession>     m_wgcSession;

    Microsoft::WRL::ComPtr<ID3D11Texture2D>        m_lastBgraTex;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_lastBgraRtv;
    Microsoft::WRL::ComPtr<ID3D11VertexShader>     m_rotVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>      m_rotPs;
    Microsoft::WRL::ComPtr<ID3D11Buffer>           m_rotCb;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>        m_rotSrcTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_rotSrcSrv;
    UINT               m_rotSrcW   = 0;
    UINT               m_rotSrcH   = 0;
    DXGI_FORMAT        m_rotSrcFmt = DXGI_FORMAT_UNKNOWN;
    DXGI_MODE_ROTATION m_rotation  = DXGI_MODE_ROTATION_IDENTITY;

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
    HMONITOR     m_monitor   = nullptr;
    RECT         m_desktopRect{};
    std::wstring m_adapterName;
    bool         m_hasFrame = false;
    bool         m_needVideoProcessor = false;
    std::mutex   m_frameMutex;
};

} // namespace zframe
