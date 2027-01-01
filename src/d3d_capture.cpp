#include "d3d_capture.h"
#include "window_list.h"
#include <d3d10.h>
#include <d3dcompiler.h>
#include <unknwn.h>
#include <inspectable.h>
#include <roapi.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.foundation.h>
#include <windows.graphics.capture.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <algorithm>
#include <sstream>

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

namespace WGC = ABI::Windows::Graphics::Capture;
namespace WGD = ABI::Windows::Graphics::DirectX;
namespace WGD11 = ABI::Windows::Graphics::DirectX::Direct3D11;

namespace zframe {

D3DCapture::D3DCapture() = default;

D3DCapture::~D3DCapture() {
    Shutdown();
}

void D3DCapture::CloseWgc() {
    if (m_wgcSession) {
        ComPtr<ABI::Windows::Foundation::IClosable> closable;
        if (SUCCEEDED(m_wgcSession.As(&closable)) && closable) {
            closable->Close();
        }
        m_wgcSession.Reset();
    }
    if (m_wgcPool) {
        ComPtr<ABI::Windows::Foundation::IClosable> closable;
        if (SUCCEEDED(m_wgcPool.As(&closable)) && closable) {
            closable->Close();
        }
        m_wgcPool.Reset();
    }
    m_wgcItem.Reset();
    m_wgcDevice.Reset();
    m_wgcHwnd = nullptr;
    m_wgcPoolW = 0;
    m_wgcPoolH = 0;
    m_useWgc = false;
}

void D3DCapture::Shutdown() {
    std::lock_guard<std::mutex> lock(m_frameMutex);
    CloseWgc();
    m_vpInputView.Reset();
    m_vp.Reset();
    m_vpEnum.Reset();
    m_videoContext.Reset();
    m_videoDevice.Reset();
    m_rotSrcSrv.Reset();
    m_rotSrcTex.Reset();
    m_rotCb.Reset();
    m_rotPs.Reset();
    m_rotVs.Reset();
    m_lastBgraRtv.Reset();
    m_lastBgraTex.Reset();
    m_rotSrcW = 0;
    m_rotSrcH = 0;
    m_rotSrcFmt = DXGI_FORMAT_UNKNOWN;
    m_rotation = DXGI_MODE_ROTATION_IDENTITY;
    m_dupl.Reset();
    if (m_context) {
        m_context->ClearState();
        m_context->Flush();
    }
    m_context.Reset();
    m_device.Reset();
    m_output1.Reset();
    m_adapter.Reset();
    m_hasFrame = false;
    m_width = 0;
    m_height = 0;
    m_outWidth = 0;
    m_outHeight = 0;
    m_vendorId = 0;
    m_adapterLuid = LUID{};
    m_monitor = nullptr;
}

bool D3DCapture::Initialize(bool needVideoProcessor, std::wstring& errMsg, const AppConfig* cfg, HMONITOR overrideMonitor) {
    Shutdown();
    m_needVideoProcessor = needVideoProcessor;

    bool wantWindow = (cfg && cfg->captureTarget == CaptureTargetMode::WindowProcess);
    HWND targetHwnd = nullptr;
    HMONITOR targetMon = nullptr;

    if (wantWindow) {
        targetHwnd = ResolveTargetWindow(*cfg);
        if (!targetHwnd) {
            errMsg = L"Target window or process is not running or is minimized.";
            return false;
        }
        targetMon = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTONEAREST);
    } else if (overrideMonitor) {
        targetMon = overrideMonitor;
    } else if (cfg) {
        targetMon = ResolveDisplayMonitor(*cfg);
    } else {
        targetMon = GetCursorMonitor();
    }
    if (!targetMon) {
        targetMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    }

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        errMsg = L"CreateDXGIFactory1 failed.";
        return false;
    }

    ComPtr<IDXGIAdapter1> foundAdapter;
    ComPtr<IDXGIOutput> foundOutput;
    DXGI_OUTPUT_DESC foundOutDesc{};

    for (UINT a = 0; ; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;

        DXGI_ADAPTER_DESC1 aDesc{};
        adapter->GetDesc1(&aDesc);
        if (aDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (aDesc.VendorId == 0x1414u) continue;

        for (UINT o = 0; ; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;

            DXGI_OUTPUT_DESC oDesc{};
            if (SUCCEEDED(output->GetDesc(&oDesc)) && oDesc.AttachedToDesktop) {
                if (oDesc.Monitor == targetMon) {
                    foundAdapter = adapter;
                    foundOutput = output;
                    foundOutDesc = oDesc;
                    break;
                }
                if (!foundAdapter) {
                    foundAdapter = adapter;
                    foundOutput = output;
                    foundOutDesc = oDesc;
                }
            }
        }
        if (foundOutput && foundOutDesc.Monitor == targetMon) break;
    }

    if (!foundAdapter) {
        errMsg = L"No suitable hardware display adapter found.";
        return false;
    }
    if (!wantWindow && !foundOutput) {
        errMsg = L"Primary display output not found.";
        return false;
    }

    m_adapter = foundAdapter;
    if (foundOutput) {
        foundOutput.As(&m_output1);
        m_desktopRect = foundOutDesc.DesktopCoordinates;
        m_monitor = foundOutDesc.Monitor;
        m_rotation = foundOutDesc.Rotation;
    } else {
        m_monitor = targetMon;
        m_rotation = DXGI_MODE_ROTATION_IDENTITY;
    }

    DXGI_ADAPTER_DESC1 desc{};
    m_adapter->GetDesc1(&desc);
    m_adapterName = desc.Description;
    m_vendorId = desc.VendorId;
    m_adapterLuid = desc.AdapterLuid;

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (m_needVideoProcessor) flags |= D3D11_CREATE_DEVICE_VIDEO_SUPPORT;

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL createdLevel{};

    hr = D3D11CreateDevice(
        m_adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        flags,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &m_device,
        &createdLevel,
        &m_context
    );
    if (FAILED(hr) && m_needVideoProcessor) {
        flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        hr = D3D11CreateDevice(
            m_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
            &m_device, &createdLevel, &m_context
        );
    }
    if (FAILED(hr)) {
        std::wstringstream ss;
        ss << L"D3D11CreateDevice failed (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_device.As(&mt))) {
        mt->SetMultithreadProtected(TRUE);
    }

    if (wantWindow) {
        if (!InitWgcCapture(targetHwnd, errMsg)) {
            Shutdown();
            return false;
        }
    } else {
        if (!m_output1) {
            errMsg = L"Primary display does not support IDXGIOutput1.";
            Shutdown();
            return false;
        }
        m_width = static_cast<UINT>(m_desktopRect.right - m_desktopRect.left);
        m_height = static_cast<UINT>(m_desktopRect.bottom - m_desktopRect.top);
    }

    if (cfg) {
        cfg->ResolveOutputResolution(m_width, m_height, m_outWidth, m_outHeight);
    } else {
        m_outWidth = m_width;
        m_outHeight = m_height;
    }
    m_outWidth = std::max(320u, m_outWidth) & ~1u;
    m_outHeight = std::max(240u, m_outHeight) & ~1u;

    // Persistent GPU texture storing the latest captured BGRA frame.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = m_width;
    td.Height = m_height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    hr = m_device->CreateTexture2D(&td, nullptr, &m_lastBgraTex);
    if (FAILED(hr)) {
        errMsg = L"Failed to create GPU BGRA capture texture.";
        Shutdown();
        return false;
    }

    if (!wantWindow) {
        if (!InitDuplication(errMsg)) {
            Shutdown();
            return false;
        }
    }

    if (m_needVideoProcessor) {
        if (!InitVideoProcessor(errMsg)) {
            Shutdown();
            return false;
        }
    }

    return true;
}

bool D3DCapture::InitDuplication(std::wstring& errMsg) {
    m_dupl.Reset();
    HRESULT hr = m_output1->DuplicateOutput(m_device.Get(), &m_dupl);
    if (FAILED(hr)) {
        std::wstringstream ss;
        ss << L"DuplicateOutput failed (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }
    DXGI_OUTDUPL_DESC dd{};
    m_dupl->GetDesc(&dd);
    if (dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        m_rotation = dd.Rotation;
    }
    if (m_rotation != DXGI_MODE_ROTATION_IDENTITY && m_rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        if (!InitRotationPipeline(errMsg)) {
            m_dupl.Reset();
            return false;
        }
    }
    return true;
}

bool D3DCapture::InitRotationPipeline(std::wstring& errMsg) {
    if (!m_device || !m_lastBgraTex) {
        errMsg = L"Rotation pipeline requires initialized device and BGRA target texture.";
        return false;
    }

    if (!m_lastBgraRtv) {
        HRESULT hr = m_device->CreateRenderTargetView(m_lastBgraTex.Get(), nullptr, &m_lastBgraRtv);
        if (FAILED(hr)) {
            std::wstringstream ss;
            ss << L"CreateRenderTargetView for rotation failed (0x" << std::hex << hr << L").";
            errMsg = ss.str();
            return false;
        }
    }

    if (!m_rotVs) {
        // Clockwise fullscreen triangle (front-facing under default D3D11 cull-back rasterizer).
        static const char* kVsSrc =
            "float4 main(uint id : SV_VertexID) : SV_Position {\n"
            "    float2 pos = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);\n"
            "    return float4(pos, 0.0, 1.0);\n"
            "}\n";
        ComPtr<ID3DBlob> vsBlob, errBlob;
        HRESULT hr = D3DCompile(kVsSrc, std::strlen(kVsSrc), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, &errBlob);
        if (FAILED(hr) || !vsBlob) {
            errMsg = L"Failed to compile rotation vertex shader.";
            return false;
        }
        hr = m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_rotVs);
        if (FAILED(hr)) {
            errMsg = L"CreateVertexShader for rotation failed.";
            return false;
        }
    }

    if (!m_rotPs) {
        static const char* kPsSrc =
            "Texture2D<float4> srcTex : register(t0);\n"
            "cbuffer Params : register(b0) { uint rotMode; uint3 pad; };\n"
            "float4 main(float4 pos : SV_Position) : SV_Target {\n"
            "    uint sw, sh;\n"
            "    srcTex.GetDimensions(sw, sh);\n"
            "    uint dx = (uint)pos.x;\n"
            "    uint dy = (uint)pos.y;\n"
            "    uint sx = dx;\n"
            "    uint sy = dy;\n"
            "    if (rotMode == 2) {\n"
            "        sx = dy;\n"
            "        sy = sh - 1 - dx;\n"
            "    } else if (rotMode == 3) {\n"
            "        sx = sw - 1 - dx;\n"
            "        sy = sh - 1 - dy;\n"
            "    } else if (rotMode == 4) {\n"
            "        sx = sw - 1 - dy;\n"
            "        sy = dx;\n"
            "    }\n"
            "    return srcTex.Load(int3(sx, sy, 0));\n"
            "}\n";
        ComPtr<ID3DBlob> psBlob, errBlob;
        HRESULT hr = D3DCompile(kPsSrc, std::strlen(kPsSrc), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &psBlob, &errBlob);
        if (FAILED(hr) || !psBlob) {
            errMsg = L"Failed to compile rotation pixel shader.";
            return false;
        }
        hr = m_device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_rotPs);
        if (FAILED(hr)) {
            errMsg = L"CreatePixelShader for rotation failed.";
            return false;
        }
    }

    UINT cbData[4] = { static_cast<UINT>(m_rotation), 0, 0, 0 };
    if (!m_rotCb) {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = sizeof(cbData);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA init{ cbData, 0, 0 };
        HRESULT hr = m_device->CreateBuffer(&bd, &init, &m_rotCb);
        if (FAILED(hr)) {
            errMsg = L"CreateBuffer for rotation params failed.";
            return false;
        }
    } else {
        m_context->UpdateSubresource(m_rotCb.Get(), 0, nullptr, cbData, 0, 0);
    }

    return true;
}

bool D3DCapture::RotateFrameToLastTex(ID3D11Texture2D* frameTex) {
    if (!frameTex || !m_context || !m_lastBgraRtv || !m_rotVs || !m_rotPs || !m_rotCb) {
        return false;
    }

    D3D11_TEXTURE2D_DESC fDesc{};
    frameTex->GetDesc(&fDesc);
    if (fDesc.Width == 0 || fDesc.Height == 0) return false;

    if (!m_rotSrcTex || !m_rotSrcSrv || m_rotSrcW != fDesc.Width || m_rotSrcH != fDesc.Height || m_rotSrcFmt != fDesc.Format) {
        m_rotSrcSrv.Reset();
        m_rotSrcTex.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = fDesc.Width;
        td.Height = fDesc.Height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fDesc.Format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_rotSrcTex))) {
            return false;
        }
        if (FAILED(m_device->CreateShaderResourceView(m_rotSrcTex.Get(), nullptr, &m_rotSrcSrv))) {
            m_rotSrcTex.Reset();
            return false;
        }
        m_rotSrcW = fDesc.Width;
        m_rotSrcH = fDesc.Height;
        m_rotSrcFmt = fDesc.Format;
    }

    m_context->CopyResource(m_rotSrcTex.Get(), frameTex);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(m_width);
    vp.Height = static_cast<float>(m_height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    ID3D11RenderTargetView* rtv = m_lastBgraRtv.Get();
    ID3D11ShaderResourceView* srv = m_rotSrcSrv.Get();
    ID3D11Buffer* cb = m_rotCb.Get();

    m_context->OMSetRenderTargets(1, &rtv, nullptr);
    m_context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    m_context->OMSetDepthStencilState(nullptr, 0);
    m_context->RSSetViewports(1, &vp);
    m_context->RSSetState(nullptr);
    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_context->VSSetShader(m_rotVs.Get(), nullptr, 0);
    m_context->PSSetShader(m_rotPs.Get(), nullptr, 0);
    m_context->PSSetConstantBuffers(0, 1, &cb);
    m_context->PSSetShaderResources(0, 1, &srv);
    m_context->Draw(3, 0);

    // Unbind SRV and RTV immediately so VideoProcessorBlt can safely read m_lastBgraTex.
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ID3D11RenderTargetView* nullRtv = nullptr;
    m_context->PSSetShaderResources(0, 1, &nullSrv);
    m_context->OMSetRenderTargets(1, &nullRtv, nullptr);
    return true;
}

bool D3DCapture::InitWgcCapture(HWND targetHwnd, std::wstring& errMsg) {
    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = m_device.As(&dxgiDevice);
    if (FAILED(hr)) {
        errMsg = L"Failed to query IDXGIDevice for WGC.";
        return false;
    }

    ComPtr<IInspectable> inspectableDev;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), &inspectableDev);
    if (FAILED(hr) || !inspectableDev) {
        std::wstringstream ss;
        ss << L"CreateDirect3D11DeviceFromDXGIDevice failed (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }
    hr = inspectableDev.As(&m_wgcDevice);
    if (FAILED(hr) || !m_wgcDevice) {
        errMsg = L"Failed to obtain IDirect3DDevice for WGC.";
        return false;
    }

    ComPtr<IGraphicsCaptureItemInterop> itemInterop;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem).Get(),
        IID_PPV_ARGS(&itemInterop)
    );
    if (FAILED(hr) || !itemInterop) {
        std::wstringstream ss;
        ss << L"Windows Graphics Capture is not available (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }

    hr = itemInterop->CreateForWindow(targetHwnd, IID_PPV_ARGS(&m_wgcItem));
    if (FAILED(hr) || !m_wgcItem) {
        std::wstringstream ss;
        ss << L"CreateForWindow failed (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }

    ABI::Windows::Graphics::SizeInt32 itemSize{};
    if (FAILED(m_wgcItem->get_Size(&itemSize)) || itemSize.Width <= 0 || itemSize.Height <= 0) {
        RECT wr{};
        if (GetWindowRect(targetHwnd, &wr)) {
            itemSize.Width = std::max(2L, wr.right - wr.left);
            itemSize.Height = std::max(2L, wr.bottom - wr.top);
        } else {
            itemSize.Width = 640;
            itemSize.Height = 360;
        }
    }

    m_width = static_cast<UINT>(std::max(2, itemSize.Width));
    m_height = static_cast<UINT>(std::max(2, itemSize.Height));
    m_wgcPoolW = itemSize.Width;
    m_wgcPoolH = itemSize.Height;
    m_wgcHwnd = targetHwnd;

    ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> poolStatics2;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool).Get(),
        IID_PPV_ARGS(&poolStatics2)
    );
    if (FAILED(hr) || !poolStatics2) {
        std::wstringstream ss;
        ss << L"Direct3D11CaptureFramePoolStatics2 unavailable (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }

    hr = poolStatics2->CreateFreeThreaded(
        m_wgcDevice.Get(),
        WGD::DirectXPixelFormat_B8G8R8A8UIntNormalized,
        2,
        itemSize,
        &m_wgcPool
    );
    if (FAILED(hr) || !m_wgcPool) {
        std::wstringstream ss;
        ss << L"WGC CreateFreeThreaded failed (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }

    hr = m_wgcPool->CreateCaptureSession(m_wgcItem.Get(), &m_wgcSession);
    if (FAILED(hr) || !m_wgcSession) {
        std::wstringstream ss;
        ss << L"WGC CreateCaptureSession failed (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }

    ComPtr<WGC::IGraphicsCaptureSession2> sess2;
    if (SUCCEEDED(m_wgcSession.As(&sess2)) && sess2) {
        sess2->put_IsCursorCaptureEnabled(TRUE);
    }
    ComPtr<WGC::IGraphicsCaptureSession3> sess3;
    if (SUCCEEDED(m_wgcSession.As(&sess3)) && sess3) {
        sess3->put_IsBorderRequired(FALSE);
    }

    hr = m_wgcSession->StartCapture();
    if (FAILED(hr)) {
        std::wstringstream ss;
        ss << L"WGC StartCapture failed (0x" << std::hex << hr << L").";
        errMsg = ss.str();
        return false;
    }

    m_useWgc = true;
    return true;
}

void D3DCapture::ResizeWgcResources(UINT newW, UINT newH) {
    newW = std::max(2u, newW);
    newH = std::max(2u, newH);
    if (newW == m_width && newH == m_height) return;

    m_width = newW;
    m_height = newH;
    m_wgcPoolW = static_cast<INT32>(newW);
    m_wgcPoolH = static_cast<INT32>(newH);

    if (m_wgcPool && m_wgcDevice) {
        ABI::Windows::Graphics::SizeInt32 sz{ m_wgcPoolW, m_wgcPoolH };
        m_wgcPool->Recreate(m_wgcDevice.Get(), WGD::DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, sz);
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = m_width;
    td.Height = m_height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> newTex;
    if (SUCCEEDED(m_device->CreateTexture2D(&td, nullptr, &newTex))) {
        m_lastBgraTex = newTex;
        if (m_needVideoProcessor && m_videoDevice && m_videoContext && m_vpEnum && m_vp) {
            m_vpInputView.Reset();
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            m_videoDevice->CreateVideoProcessorInputView(m_lastBgraTex.Get(), m_vpEnum.Get(), &ivd, &m_vpInputView);

            RECT srcRect{ 0, 0, static_cast<LONG>(m_width), static_cast<LONG>(m_height) };
            m_videoContext->VideoProcessorSetStreamSourceRect(m_vp.Get(), 0, TRUE, &srcRect);
        }
    }
}

bool D3DCapture::AcquireWgcFrame(UINT timeoutMs, bool* outWasTimeout, bool* outFatalError) {
    if (!m_wgcPool || !m_wgcHwnd || !IsWindow(m_wgcHwnd)) {
        if (outFatalError) *outFatalError = true;
        return false;
    }

    ULONGLONG deadline = GetTickCount64() + timeoutMs;
    ComPtr<WGC::IDirect3D11CaptureFrame> frame;

    for (;;) {
        HRESULT hr = m_wgcPool->TryGetNextFrame(&frame);
        if (SUCCEEDED(hr) && frame) break;
        if (timeoutMs == 0 || GetTickCount64() >= deadline) {
            if (outWasTimeout) *outWasTimeout = true;
            return false;
        }
        Sleep(2);
    }

    bool copied = false;
    ABI::Windows::Graphics::SizeInt32 contentSize{};
    bool gotSize = SUCCEEDED(frame->get_ContentSize(&contentSize)) && contentSize.Width > 0 && contentSize.Height > 0;

    ComPtr<WGD11::IDirect3DSurface> surface;
    if (SUCCEEDED(frame->get_Surface(&surface)) && surface) {
        ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
        if (SUCCEEDED(surface.As(&access)) && access) {
            ComPtr<ID3D11Texture2D> frameTex;
            if (SUCCEEDED(access->GetInterface(IID_PPV_ARGS(&frameTex))) && frameTex) {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                if (gotSize && (contentSize.Width != m_wgcPoolW || contentSize.Height != m_wgcPoolH)) {
                    ResizeWgcResources(static_cast<UINT>(contentSize.Width), static_cast<UINT>(contentSize.Height));
                }

                D3D11_TEXTURE2D_DESC srcDesc{};
                frameTex->GetDesc(&srcDesc);
                UINT copyW = std::min(srcDesc.Width, m_width);
                UINT copyH = std::min(srcDesc.Height, m_height);
                if (copyW > 0 && copyH > 0 && m_lastBgraTex) {
                    D3D11_BOX box{ 0, 0, 0, copyW, copyH, 1 };
                    m_context->CopySubresourceRegion(m_lastBgraTex.Get(), 0, 0, 0, 0, frameTex.Get(), 0, &box);
                    m_hasFrame = true;
                    copied = true;
                }
            }
        }
    }

    ComPtr<ABI::Windows::Foundation::IClosable> closable;
    if (SUCCEEDED(frame.As(&closable)) && closable) {
        closable->Close();
    }
    return copied;
}

bool D3DCapture::InitVideoProcessor(std::wstring& errMsg) {
    HRESULT hr = m_device.As(&m_videoDevice);
    if (FAILED(hr)) {
        errMsg = L"GPU does not support ID3D11VideoDevice.";
        return false;
    }
    hr = m_context.As(&m_videoContext);
    if (FAILED(hr)) {
        errMsg = L"GPU does not support ID3D11VideoContext.";
        return false;
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate.Numerator = 120;
    cd.InputFrameRate.Denominator = 1;
    cd.InputWidth = m_width;
    cd.InputHeight = m_height;
    cd.OutputFrameRate.Numerator = 120;
    cd.OutputFrameRate.Denominator = 1;
    cd.OutputWidth = m_outWidth;
    cd.OutputHeight = m_outHeight;
    cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    hr = m_videoDevice->CreateVideoProcessorEnumerator(&cd, &m_vpEnum);
    if (FAILED(hr)) {
        errMsg = L"CreateVideoProcessorEnumerator failed.";
        return false;
    }

    hr = m_videoDevice->CreateVideoProcessor(m_vpEnum.Get(), 0, &m_vp);
    if (FAILED(hr)) {
        errMsg = L"CreateVideoProcessor failed.";
        return false;
    }

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCS{};
    inCS.Usage = 0;
    inCS.RGB_Range = 0;
    inCS.YCbCr_Matrix = 1;
    inCS.YCbCr_xvYCC = 0;
    inCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    m_videoContext->VideoProcessorSetStreamColorSpace(m_vp.Get(), 0, &inCS);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCS{};
    outCS.Usage = 0;
    outCS.RGB_Range = 0;
    outCS.YCbCr_Matrix = 1;
    outCS.YCbCr_xvYCC = 0;
    outCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    m_videoContext->VideoProcessorSetOutputColorSpace(m_vp.Get(), &outCS);

    m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_vp.Get(), 0, FALSE);

    RECT srcRect{ 0, 0, static_cast<LONG>(m_width), static_cast<LONG>(m_height) };
    RECT dstRect{ 0, 0, static_cast<LONG>(m_outWidth), static_cast<LONG>(m_outHeight) };
    m_videoContext->VideoProcessorSetStreamSourceRect(m_vp.Get(), 0, TRUE, &srcRect);
    m_videoContext->VideoProcessorSetStreamDestRect(m_vp.Get(), 0, TRUE, &dstRect);
    m_videoContext->VideoProcessorSetOutputTargetRect(m_vp.Get(), TRUE, &dstRect);

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.FourCC = 0;
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivd.Texture2D.MipSlice = 0;
    ivd.Texture2D.ArraySlice = 0;

    hr = m_videoDevice->CreateVideoProcessorInputView(
        m_lastBgraTex.Get(), m_vpEnum.Get(), &ivd, &m_vpInputView
    );
    if (FAILED(hr)) {
        errMsg = L"CreateVideoProcessorInputView failed.";
        return false;
    }
    return true;
}

bool D3DCapture::AcquireFrame(UINT timeoutMs, bool* outWasTimeout, bool* outFatalError) {
    if (outWasTimeout) *outWasTimeout = false;
    if (outFatalError) *outFatalError = false;

    if (m_useWgc) {
        return AcquireWgcFrame(timeoutMs, outWasTimeout, outFatalError);
    }

    if (!m_dupl) {
        std::wstring ignored;
        if (!InitDuplication(ignored)) {
            if (outFatalError) *outFatalError = true;
            return false;
        }
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = m_dupl->AcquireNextFrame(timeoutMs, &info, &res);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (outWasTimeout) *outWasTimeout = true;
        return false;
    }

    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_SESSION_DISCONNECTED) {
        std::wstring ignored;
        InitDuplication(ignored);
        return false;
    }

    if (FAILED(hr)) {
        if (outFatalError) *outFatalError = true;
        return false;
    }

    bool copied = false;
    if (info.LastPresentTime.QuadPart != 0 || !m_hasFrame) {
        if (info.LastPresentTime.QuadPart != 0) {
            ComPtr<ID3D11Texture2D> frameTex;
            if (SUCCEEDED(res.As(&frameTex))) {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                bool needRotate = (m_rotation != DXGI_MODE_ROTATION_IDENTITY && m_rotation != DXGI_MODE_ROTATION_UNSPECIFIED);
                if (needRotate) {
                    if (RotateFrameToLastTex(frameTex.Get())) {
                        m_hasFrame = true;
                        copied = true;
                    }
                } else {
                    D3D11_TEXTURE2D_DESC fDesc{};
                    frameTex->GetDesc(&fDesc);
                    if (fDesc.Width == m_width && fDesc.Height == m_height) {
                        m_context->CopyResource(m_lastBgraTex.Get(), frameTex.Get());
                        m_hasFrame = true;
                        copied = true;
                    }
                }
            }
        } else if (outWasTimeout) {
            *outWasTimeout = true;
        }
    }

    m_dupl->ReleaseFrame();
    return copied;
}

bool D3DCapture::ConvertBgraToNv12(ID3D11Texture2D* targetNv12Tex) {
    if (!m_vp || !m_vpInputView || !targetNv12Tex || !m_hasFrame) return false;

    std::lock_guard<std::mutex> lock(m_frameMutex);

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovd.Texture2D.MipSlice = 0;

    ComPtr<ID3D11VideoProcessorOutputView> outView;
    HRESULT hr = m_videoDevice->CreateVideoProcessorOutputView(
        targetNv12Tex, m_vpEnum.Get(), &ovd, &outView
    );
    if (FAILED(hr)) return false;

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = m_vpInputView.Get();

    hr = m_videoContext->VideoProcessorBlt(m_vp.Get(), outView.Get(), 0, 1, &stream);
    return SUCCEEDED(hr);
}

bool D3DCapture::CopyLastFrameToStaging(ComPtr<ID3D11Texture2D>& outStaging, UINT& outW, UINT& outH) {
    std::lock_guard<std::mutex> lock(m_frameMutex);
    if (!m_hasFrame || !m_lastBgraTex) return false;

    D3D11_TEXTURE2D_DESC td{};
    m_lastBgraTex->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;

    HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &outStaging);
    if (FAILED(hr)) return false;

    m_context->CopyResource(outStaging.Get(), m_lastBgraTex.Get());
    outW = td.Width;
    outH = td.Height;
    return true;
}

} // namespace zframe
