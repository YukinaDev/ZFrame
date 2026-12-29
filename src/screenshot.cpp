#include "screenshot.h"
#include <wincodec.h>
#include <vector>
#include <cwchar>

using Microsoft::WRL::ComPtr;

namespace nvsnap {

namespace {

std::wstring BuildScreenshotPath(const AppConfig& cfg) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const wchar_t* ext = (cfg.screenshotFormat == ScreenshotFormat::PNG) ? L"png" : L"jpg";
    wchar_t file[128]{};
    swprintf_s(file, L"NVSnap_%04u%02u%02u_%02u%02u%02u_%03u.%s",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, ext);
    return cfg.outputDir + L"\\" + file;
}

bool CopyBgraToClipboard(UINT w, UINT h, const uint8_t* src, UINT stride) {
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();

    const SIZE_T dibRowBytes = static_cast<SIZE_T>(w) * 4;
    const SIZE_T totalBytes = sizeof(BITMAPINFOHEADER) + dibRowBytes * h;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, totalBytes);
    if (!hMem) {
        CloseClipboard();
        return false;
    }

    uint8_t* dst = static_cast<uint8_t*>(GlobalLock(hMem));
    if (dst) {
        BITMAPINFOHEADER* bi = reinterpret_cast<BITMAPINFOHEADER*>(dst);
        ZeroMemory(bi, sizeof(*bi));
        bi->biSize = sizeof(*bi);
        bi->biWidth = static_cast<LONG>(w);
        bi->biHeight = -static_cast<LONG>(h); // top-down
        bi->biPlanes = 1;
        bi->biBitCount = 32;
        bi->biCompression = BI_RGB;

        uint8_t* pixels = dst + sizeof(*bi);
        for (UINT y = 0; y < h; ++y) {
            memcpy(pixels + y * dibRowBytes, src + static_cast<SIZE_T>(y) * stride, dibRowBytes);
        }
        GlobalUnlock(hMem);
        SetClipboardData(CF_DIB, hMem);
    } else {
        GlobalFree(hMem);
    }

    CloseClipboard();
    return true;
}

bool WriteImageWithWIC(const std::wstring& path, ScreenshotFormat fmt, UINT w, UINT h, const uint8_t* bgra, UINT stride, std::wstring& err) {
    ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)
    );
    if (FAILED(hr)) {
        err = L"Không thể khởi tạo WICImagingFactory.";
        return false;
    }

    ComPtr<IWICStream> stream;
    hr = wic->CreateStream(&stream);
    if (FAILED(hr)) {
        err = L"WIC CreateStream thất bại.";
        return false;
    }

    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        err = L"Không thể tạo file ảnh đầu ra.";
        return false;
    }

    const GUID containerGuid = (fmt == ScreenshotFormat::PNG) ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg;
    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(containerGuid, nullptr, &encoder);
    if (FAILED(hr)) {
        err = L"WIC CreateEncoder thất bại.";
        return false;
    }

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        err = L"WIC encoder Initialize thất bại.";
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr)) {
        err = L"WIC CreateNewFrame thất bại.";
        return false;
    }

    if (fmt == ScreenshotFormat::JPG && props) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT var{};
        VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = 0.95f;
        props->Write(1, &opt, &var);
    }

    hr = frame->Initialize(props.Get());
    if (FAILED(hr)) {
        err = L"WIC frame Initialize thất bại.";
        return false;
    }

    hr = frame->SetSize(w, h);
    if (FAILED(hr)) {
        err = L"WIC SetSize thất bại.";
        return false;
    }

    WICPixelFormatGUID targetFmt = (fmt == ScreenshotFormat::PNG) ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    WICPixelFormatGUID srcFmt = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&targetFmt);

    if (IsEqualGUID(targetFmt, srcFmt)) {
        hr = frame->WritePixels(h, stride, stride * h, const_cast<BYTE*>(bgra));
    } else {
        ComPtr<IWICBitmap> bmp;
        hr = wic->CreateBitmapFromMemory(w, h, srcFmt, stride, stride * h, const_cast<BYTE*>(bgra), &bmp);
        if (SUCCEEDED(hr)) {
            ComPtr<IWICFormatConverter> conv;
            hr = wic->CreateFormatConverter(&conv);
            if (SUCCEEDED(hr)) {
                hr = conv->Initialize(bmp.Get(), targetFmt, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
                if (SUCCEEDED(hr)) {
                    hr = frame->WriteSource(conv.Get(), nullptr);
                }
            }
        }
    }

    if (FAILED(hr)) {
        err = L"WIC WritePixels/WriteSource thất bại.";
        return false;
    }

    hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (FAILED(hr)) {
        err = L"WIC Commit thất bại.";
        return false;
    }

    return true;
}

ScreenshotResult SaveBgraBuffer(const AppConfig& cfg, const std::wstring& customPath, UINT w, UINT h, const uint8_t* data, UINT stride) {
    ScreenshotResult res;
    res.width = w;
    res.height = h;
    res.filePath = customPath.empty() ? BuildScreenshotPath(cfg) : customPath;

    if (!customPath.empty()) {
        size_t slash = customPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            AppConfig::EnsureDirectoryExists(customPath.substr(0, slash));
        }
    } else {
        AppConfig::EnsureDirectoryExists(cfg.outputDir);
    }

    // Ensure opaque alpha channel (some DXGI desktop frames leave alpha=0 in BGRA).
    std::vector<uint8_t> opaque;
    const uint8_t* writePtr = data;
    UINT writeStride = stride;
    if (cfg.screenshotFormat == ScreenshotFormat::PNG) {
        writeStride = w * 4;
        opaque.resize(static_cast<size_t>(writeStride) * h);
        for (UINT y = 0; y < h; ++y) {
            const uint8_t* s = data + static_cast<size_t>(y) * stride;
            uint8_t* d = opaque.data() + static_cast<size_t>(y) * writeStride;
            for (UINT x = 0; x < w; ++x) {
                d[x * 4 + 0] = s[x * 4 + 0];
                d[x * 4 + 1] = s[x * 4 + 1];
                d[x * 4 + 2] = s[x * 4 + 2];
                d[x * 4 + 3] = 255;
            }
        }
        writePtr = opaque.data();
    }

    if (!WriteImageWithWIC(res.filePath, cfg.screenshotFormat, w, h, writePtr, writeStride, res.error)) {
        return res;
    }

    if (cfg.copyToClipboard && customPath.empty()) {
        CopyBgraToClipboard(w, h, writePtr, writeStride);
    }

    res.ok = true;
    return res;
}

ScreenshotResult FallbackBitBltScreenshot(const AppConfig& cfg, const std::wstring& customPath) {
    ScreenshotResult res;
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXSCREEN);
    int h = GetSystemMetrics(SM_CYSCREEN);
    x = 0; y = 0; // primary monitor

    HDC hdcScreen = GetDC(nullptr);
    HDC hdcMem = CreateCompatibleDC(hdcScreen);

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hBmp = CreateDIBSection(hdcScreen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hBmp || !bits) {
        if (hBmp) DeleteObject(hBmp);
        DeleteDC(hdcMem);
        ReleaseDC(nullptr, hdcScreen);
        res.error = L"BitBlt fallback không thể tạo DIBSection.";
        return res;
    }

    HGDIOBJ old = SelectObject(hdcMem, hBmp);
    BitBlt(hdcMem, 0, 0, w, h, hdcScreen, x, y, SRCCOPY | CAPTUREBLT);
    SelectObject(hdcMem, old);

    res = SaveBgraBuffer(cfg, customPath, static_cast<UINT>(w), static_cast<UINT>(h),
        static_cast<const uint8_t*>(bits), static_cast<UINT>(w * 4));

    DeleteObject(hBmp);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcScreen);
    return res;
}

} // namespace

ScreenshotResult SaveScreenshotFromCapture(D3DCapture& capture, const AppConfig& cfg, const std::wstring& customPath) {
    ScreenshotResult res;
    ComPtr<ID3D11Texture2D> staging;
    UINT w = 0, h = 0;
    if (!capture.CopyLastFrameToStaging(staging, w, h)) {
        res.error = L"Chưa có khung hình nào để chụp.";
        return res;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = capture.GetContext()->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        res.error = L"Map staging texture thất bại.";
        return res;
    }

    res = SaveBgraBuffer(cfg, customPath, w, h, static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch);
    capture.GetContext()->Unmap(staging.Get(), 0);
    return res;
}

ScreenshotResult TakeStandaloneScreenshot(const AppConfig& cfg, const std::wstring& customPath) {
    D3DCapture cap;
    std::wstring err;
    if (cap.Initialize(false, err)) {
        // Wait briefly for a real presented DXGI frame (LastPresentTime != 0).
        for (int attempt = 0; attempt < 5; ++attempt) {
            bool timeout = false, fatal = false;
            if (cap.AcquireFrame(200, &timeout, &fatal) && cap.HasValidFrame()) {
                return SaveScreenshotFromCapture(cap, cfg, customPath);
            }
            if (fatal) break;
        }
    }
    return FallbackBitBltScreenshot(cfg, customPath);
}

} // namespace nvsnap
