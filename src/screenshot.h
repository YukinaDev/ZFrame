#pragma once
#include "config.h"
#include "d3d_capture.h"
#include <string>

namespace zframe {

struct ScreenshotResult {
    bool         ok = false;
    std::wstring filePath;
    UINT         width  = 0;
    UINT         height = 0;
    std::wstring error;
};

// Saves a single native-resolution screenshot using an active D3DCapture (zero extra DXGI duplication).
ScreenshotResult SaveScreenshotFromCapture(D3DCapture& capture, const AppConfig& cfg, const std::wstring& customPath = L"");

// Standalone screenshot (uses short-lived D3DCapture with clean BitBlt fallback if desktop has no damage update).
ScreenshotResult TakeStandaloneScreenshot(const AppConfig& cfg, const std::wstring& customPath = L"");

} // namespace zframe
