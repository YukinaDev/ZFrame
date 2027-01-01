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

std::vector<CapturableWindowInfo> EnumerateCapturableWindows(bool includeSelf = false);
HWND ResolveTargetWindow(const AppConfig& cfg);
std::wstring SanitizeFolderName(std::wstring name);
std::wstring ResolveCaptureSubfolderName(HWND targetHwnd = nullptr);

} // namespace zframe
