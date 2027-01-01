#include "screenshot.h"
#include "window_list.h"
#include <wincodec.h>
#include <cstring>
#include <vector>
#include <cwchar>

using Microsoft::WRL::ComPtr;

namespace zframe {

namespace {

std::wstring BuildScreenshotPath(const AppConfig& cfg) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    const wchar_t* ext = (cfg.screenshotFormat == ScreenshotFormat::PNG) ? L"png" : L"jpg";
    wchar_t file[128]{};
    swprintf_s(file, L"ZFrame_%04u%02u%02u_%02u%02u%02u_%03u.%s",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, ext);
    return AppConfig::JoinPath(cfg.outputDir, file);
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
        bi->biHeight = -static_cast<LONG>(h);
        bi->biPlanes = 1;
        bi->biBitCount = 32;
        bi->biCompression = BI_RGB;

        uint8_t* pixels = dst + sizeof(*bi);
        for (UINT y = 0; y < h; ++y) {
            std::memcpy(pixels + y * dibRowBytes, src + static_cast<SIZE_T>(y) * stride, dibRowBytes);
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
        err = L"Failed to initialize WICImagingFactory.";
        return false;
    }

    ComPtr<IWICStream> stream;
    hr = wic->CreateStream(&stream);
    if (FAILED(hr)) {
        err = L"WIC CreateStream failed.";
        return false;
    }

    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        if (hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) ||
            hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
            hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
            err = L"Cannot write image file. Check folder permissions or allow ZFrame.exe in Windows Defender Controlled Folder Access.";
        } else {
            err = L"Failed to create output image file.";
        }
        return false;
    }

    const GUID containerGuid = (fmt == ScreenshotFormat::PNG) ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg;
    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(containerGuid, nullptr, &encoder);
    if (FAILED(hr)) {
        err = L"WIC CreateEncoder failed.";
        return false;
    }

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        err = L"WIC encoder Initialize failed.";
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr)) {
        err = L"WIC CreateNewFrame failed.";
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
        err = L"WIC frame Initialize failed.";
        return false;
    }

    hr = frame->SetSize(w, h);
    if (FAILED(hr)) {
        err = L"WIC SetSize failed.";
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
        err = L"WIC WritePixels/WriteSource failed.";
        return false;
    }

    hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (FAILED(hr)) {
        err = L"WIC Commit failed.";
        return false;
    }

    return true;
}

void CopyOpaqueBgra(const uint8_t* src, UINT srcStride, UINT w, UINT h, std::vector<uint8_t>& outBgra) {
    UINT dstStride = w * 4;
    outBgra.resize(static_cast<size_t>(dstStride) * h);
    for (UINT y = 0; y < h; ++y) {
        const uint8_t* s = src + static_cast<size_t>(y) * srcStride;
        uint8_t* d = outBgra.data() + static_cast<size_t>(y) * dstStride;
        for (UINT x = 0; x < w; ++x) {
            d[x * 4 + 0] = s[x * 4 + 0];
            d[x * 4 + 1] = s[x * 4 + 1];
            d[x * 4 + 2] = s[x * 4 + 2];
            d[x * 4 + 3] = 255;
        }
    }
}

bool CaptureBitBltBgra(std::vector<uint8_t>& outBgra, UINT& outW, UINT& outH, std::wstring& err, HMONITOR targetMonitor) {
    HMONITOR mon = targetMonitor ? targetMonitor : GetCursorMonitor();
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    int srcX = 0, srcY = 0;
    int w = GetSystemMetrics(SM_CXSCREEN);
    int h = GetSystemMetrics(SM_CYSCREEN);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        srcX = mi.rcMonitor.left;
        srcY = mi.rcMonitor.top;
        w = mi.rcMonitor.right - mi.rcMonitor.left;
        h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    }
    if (w <= 0 || h <= 0) {
        err = L"Invalid display size.";
        return false;
    }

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
        err = L"BitBlt fallback failed to create DIBSection.";
        return false;
    }

    HGDIOBJ old = SelectObject(hdcMem, hBmp);
    BitBlt(hdcMem, 0, 0, w, h, hdcScreen, srcX, srcY, SRCCOPY | CAPTUREBLT);
    SelectObject(hdcMem, old);

    outW = static_cast<UINT>(w);
    outH = static_cast<UINT>(h);
    CopyOpaqueBgra(static_cast<const uint8_t*>(bits), outW * 4, outW, outH, outBgra);

    DeleteObject(hBmp);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcScreen);
    return true;
}

bool ExtractFromCapture(D3DCapture& cap, std::vector<uint8_t>& outBgra, UINT& outW, UINT& outH, std::wstring& err) {
    ComPtr<ID3D11Texture2D> staging;
    if (!cap.CopyLastFrameToStaging(staging, outW, outH)) {
        err = L"No captured frame available.";
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(cap.GetContext()->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        err = L"Failed to map staging texture.";
        return false;
    }
    CopyOpaqueBgra(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, outW, outH, outBgra);
    cap.GetContext()->Unmap(staging.Get(), 0);
    return true;
}

} // namespace

bool CaptureDesktopBgra(D3DCapture* activeCapture, std::vector<uint8_t>& outBgra, UINT& outW, UINT& outH, std::wstring& err, HMONITOR targetMonitor) {
    HMONITOR mon = targetMonitor ? targetMonitor : GetCursorMonitor();
    if (activeCapture && !activeCapture->IsWindowCapture() && activeCapture->HasValidFrame() &&
        activeCapture->GetMonitor() == mon) {
        if (ExtractFromCapture(*activeCapture, outBgra, outW, outH, err)) {
            return true;
        }
    }

    D3DCapture cap;
    std::wstring dxErr;
    if (cap.Initialize(false, dxErr, nullptr, mon)) {
        for (int attempt = 0; attempt < 5; ++attempt) {
            bool timeout = false, fatal = false;
            if (cap.AcquireFrame(200, &timeout, &fatal) && cap.HasValidFrame()) {
                if (ExtractFromCapture(cap, outBgra, outW, outH, err)) {
                    return true;
                }
                break;
            }
            if (fatal) break;
        }
    }

    return CaptureBitBltBgra(outBgra, outW, outH, err, mon);
}

ScreenshotResult SaveBgraBufferPublic(const AppConfig& cfg, const std::wstring& customPath,
                                      UINT w, UINT h, const uint8_t* data, UINT stride,
                                      bool forceClipboardOnly) {
    ScreenshotResult res;
    res.width = w;
    res.height = h;

    std::vector<uint8_t> opaque;
    const uint8_t* writePtr = data;
    UINT writeStride = stride;
    if (forceClipboardOnly || cfg.screenshotFormat == ScreenshotFormat::PNG) {
        CopyOpaqueBgra(data, stride, w, h, opaque);
        writePtr = opaque.data();
        writeStride = w * 4;
    }

    if (forceClipboardOnly) {
        if (!CopyBgraToClipboard(w, h, writePtr, writeStride)) {
            res.error = L"Failed to copy image to clipboard.";
            return res;
        }
        res.ok = true;
        return res;
    }

    if (!customPath.empty()) {
        size_t slash = customPath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            std::wstring dir = customPath.substr(0, slash);
            if (!AppConfig::EnsureDirectoryForCapture(dir, res.error)) {
                return res;
            }
        }
        res.filePath = customPath;
    } else {
        if (!AppConfig::EnsureDirectoryForCapture(cfg.outputDir, res.error)) {
            return res;
        }
        res.filePath = BuildScreenshotPath(cfg);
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

ScreenshotResult SaveScreenshotFromCapture(D3DCapture& capture, const AppConfig& cfg, const std::wstring& customPath) {
    ScreenshotResult res;
    std::vector<uint8_t> bgra;
    UINT w = 0, h = 0;
    if (!ExtractFromCapture(capture, bgra, w, h, res.error)) {
        return res;
    }
    return SaveBgraBufferPublic(cfg, customPath, w, h, bgra.data(), w * 4, false);
}

ScreenshotResult TakeStandaloneScreenshot(const AppConfig& cfg, const std::wstring& customPath, HMONITOR targetMonitor) {
    ScreenshotResult res;
    std::vector<uint8_t> bgra;
    UINT w = 0, h = 0;
    if (!CaptureDesktopBgra(nullptr, bgra, w, h, res.error, targetMonitor)) {
        return res;
    }
    return SaveBgraBufferPublic(cfg, customPath, w, h, bgra.data(), w * 4, false);
}

} // namespace zframe
