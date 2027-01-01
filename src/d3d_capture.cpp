#include "d3d_capture.h"
#include <d3d10.h>
#include <sstream>

using Microsoft::WRL::ComPtr;

namespace zframe {

D3DCapture::~D3DCapture() {
    Shutdown();
}

void D3DCapture::Shutdown() {
    std::lock_guard<std::mutex> lock(m_frameMutex);
    m_vpInputView.Reset();
    m_vp.Reset();
    m_vpEnum.Reset();
    m_videoContext.Reset();
    m_videoDevice.Reset();
    m_lastBgraTex.Reset();
    m_dupl.Reset();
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
}

bool D3DCapture::Initialize(bool needVideoProcessor, std::wstring& errMsg, const AppConfig* cfg) {
    Shutdown();
    m_needVideoProcessor = needVideoProcessor;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        errMsg = L"CreateDXGIFactory1 failed.";
        return false;
    }

    // Bind specifically to the DXGI adapter owning the primary monitor (RTX GPU on dual-GPU systems).
    HMONITOR hPrimary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    ComPtr<IDXGIAdapter1> foundAdapter;
    ComPtr<IDXGIOutput> foundOutput;
    DXGI_OUTPUT_DESC foundOutDesc{};

    for (UINT a = 0; ; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;

        DXGI_ADAPTER_DESC1 aDesc{};
        adapter->GetDesc1(&aDesc);
        if (aDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        for (UINT o = 0; ; ++o) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;

            DXGI_OUTPUT_DESC oDesc{};
            if (SUCCEEDED(output->GetDesc(&oDesc)) && oDesc.AttachedToDesktop) {
                if (oDesc.Monitor == hPrimary) {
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
        if (foundOutput && foundOutDesc.Monitor == hPrimary) break;
    }

    if (!foundAdapter || !foundOutput) {
        errMsg = L"Primary display output not found.";
        return false;
    }

    m_adapter = foundAdapter;
    hr = foundOutput.As(&m_output1);
    if (FAILED(hr)) {
        errMsg = L"Primary display does not support IDXGIOutput1.";
        return false;
    }

    DXGI_ADAPTER_DESC1 desc{};
    m_adapter->GetDesc1(&desc);
    m_adapterName = desc.Description;
    m_vendorId = desc.VendorId;
    m_adapterLuid = desc.AdapterLuid;
    m_desktopRect = foundOutDesc.DesktopCoordinates;
    m_width = static_cast<UINT>(m_desktopRect.right - m_desktopRect.left);
    m_height = static_cast<UINT>(m_desktopRect.bottom - m_desktopRect.top);
    if (cfg) {
        cfg->ResolveOutputResolution(m_width, m_height, m_outWidth, m_outHeight);
    } else {
        m_outWidth = m_width;
        m_outHeight = m_height;
    }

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
        // Retry without VIDEO_SUPPORT flag just in case driver rejects it.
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
        return false;
    }

    if (!InitDuplication(errMsg)) {
        return false;
    }

    if (m_needVideoProcessor) {
        if (!InitVideoProcessor(errMsg)) {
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
    return true;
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

    // Input: BGRA full-range BT.709 / sRGB
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCS{};
    inCS.Usage = 0;         // Playback
    inCS.RGB_Range = 0;     // 0..255 Full range
    inCS.YCbCr_Matrix = 1;  // BT.709
    inCS.YCbCr_xvYCC = 0;
    inCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    m_videoContext->VideoProcessorSetStreamColorSpace(m_vp.Get(), 0, &inCS);

    // Output: NV12 studio-range BT.709
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCS{};
    outCS.Usage = 0;
    outCS.RGB_Range = 0;
    outCS.YCbCr_Matrix = 1; // BT.709
    outCS.YCbCr_xvYCC = 0;
    outCS.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    m_videoContext->VideoProcessorSetOutputColorSpace(m_vp.Get(), &outCS);

    // Disable automatic processing filters so colors stay exact & overhead stays zero.
    m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_vp.Get(), 0, FALSE);

    // Explicit source/destination/target rects enable single-pass GPU BGRA->NV12 conversion + scaling.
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
    // Ignore pointer-only updates on the very first acquisition when no desktop image has been presented yet.
    if (info.LastPresentTime.QuadPart != 0 || !m_hasFrame) {
        if (info.LastPresentTime.QuadPart != 0) {
            ComPtr<ID3D11Texture2D> frameTex;
            if (SUCCEEDED(res.As(&frameTex))) {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                m_context->CopyResource(m_lastBgraTex.Get(), frameTex.Get());
                m_hasFrame = true;
                copied = true;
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
