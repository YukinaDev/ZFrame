#pragma once
#include "config.h"
#include "d3d_capture.h"
#include <cstdint>
#include <string>
#include <vector>

namespace zframe {

struct ScreenshotResult {
    bool         ok = false;
    std::wstring filePath;
    UINT         width  = 0;
    UINT         height = 0;
    std::wstring error;
};

// Captures the specified display (or active cursor display if null; reuses activeCapture when matching) into opaque BGRA.
bool CaptureDesktopBgra(D3DCapture* activeCapture, std::vector<uint8_t>& outBgra, UINT& outW, UINT& outH, std::wstring& err, HMONITOR targetMonitor = nullptr);

// Saves a BGRA buffer via WIC (PNG/JPEG) and/or copies CF_DIB to clipboard.
ScreenshotResult SaveBgraBufferPublic(const AppConfig& cfg, const std::wstring& customPath,
                                      UINT w, UINT h, const uint8_t* data, UINT stride,
                                      bool forceClipboardOnly = false);

// Saves a single native-resolution screenshot using an active D3DCapture (zero extra DXGI duplication).
ScreenshotResult SaveScreenshotFromCapture(D3DCapture& capture, const AppConfig& cfg, const std::wstring& customPath = L"");

// Standalone screenshot (uses short-lived D3DCapture with clean BitBlt fallback if desktop has no damage update).
ScreenshotResult TakeStandaloneScreenshot(const AppConfig& cfg, const std::wstring& customPath = L"", HMONITOR targetMonitor = nullptr);

} // namespace zframe
