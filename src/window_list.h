#pragma once
#include "config.h"
#include <windows.h>
#include <string>
#include <vector>

namespace zframe {

struct CapturableWindowInfo {
    HWND         hwnd = nullptr;
    DWORD        pid  = 0;
    std::wstring processName;
    std::wstring title;
    std::wstring displayLabel;
};

struct DisplayMonitorInfo {
    HMONITOR     hMonitor = nullptr;
    std::wstring deviceName;   // e.g. "\\\\.\\DISPLAY1"
    RECT         bounds{};     // virtual-desktop coordinates (can be negative!)
    UINT         width  = 0;
    UINT         height = 0;
    bool         isPrimary = false;
    std::wstring displayLabel; // e.g. "Display 1 (Primary) - 2560x1440"
};

std::vector<DisplayMonitorInfo> EnumerateDisplays();
HMONITOR GetCursorMonitor();
HMONITOR ResolveDisplayMonitor(const AppConfig& cfg);

std::vector<CapturableWindowInfo> EnumerateCapturableWindows(bool includeSelf = false);
HWND ResolveTargetWindow(const AppConfig& cfg);
std::wstring SanitizeFolderName(std::wstring name);
std::wstring ResolveCaptureSubfolderName(HWND targetHwnd = nullptr);

} // namespace zframe
