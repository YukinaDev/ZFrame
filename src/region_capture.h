#pragma once
#include "config.h"
#include "screenshot.h"
#include <windows.h>
#include <cstdint>
#include <vector>

namespace zframe {

enum class AnnotTool : int {
    Select      = 0,
    Pen         = 1,
    Highlighter = 2,
    Rect        = 3,
    Arrow       = 4,
    Mosaic      = 5
};

struct AnnotItem {
    AnnotTool tool = AnnotTool::Pen;
    uint32_t  argb = 0xFFEF4444u; // A<<24 | R<<16 | G<<8 | B
    float     thickness = 3.0f;
    std::vector<POINT> pts;       // In cropped region coordinates (or screen coords in overlay, normalized before render)
    RECT      rect{};             // Used by Rect, Arrow (left,top -> right,bottom), Mosaic
};

struct RegionCaptureResult {
    bool         ok = false;
    bool         cancelled = false;
    bool         copiedOnly = false;
    UINT         width = 0;
    UINT         height = 0;
    std::wstring filePath;
    std::wstring error;
};

// Pure helper: crops cropRect from fullBgra and renders Mosaic + vector annotations into outBgra (opaque BGRA).
void RenderAnnotatedRegion(const uint8_t* fullBgra, UINT fullW, UINT fullH,
                           RECT cropRect, const std::vector<AnnotItem>& items,
                           std::vector<uint8_t>& outBgra, UINT& outW, UINT& outH);

// Launches the modal fullscreen region snipping + annotation overlay on the given monitor (or cursor monitor if null).
RegionCaptureResult RunRegionCapture(HINSTANCE hInst, const AppConfig& cfg, HMONITOR targetMonitor = nullptr);

} // namespace zframe
