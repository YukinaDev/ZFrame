#include "config.h"
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwchar>

namespace zframe {

namespace {
constexpr const wchar_t* kSection = L"ZFrame";
constexpr const wchar_t* kRunKey  = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const wchar_t* kRunVal  = L"ZFrame";
constexpr const wchar_t* kLegacyRunVal = L"NVSnap";

std::wstring ReadStr(const std::wstring& ini, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[1024]{};
    GetPrivateProfileStringW(kSection, key, def, buf, 1024, ini.c_str());
    return buf;
}

int ReadInt(const std::wstring& ini, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(kSection, key, def, ini.c_str()));
}

void WriteStr(const std::wstring& ini, const wchar_t* key, const std::wstring& val) {
    WritePrivateProfileStringW(kSection, key, val.c_str(), ini.c_str());
}

void WriteInt(const std::wstring& ini, const wchar_t* key, int val) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"%d", val);
    WritePrivateProfileStringW(kSection, key, buf, ini.c_str());
}
} // namespace

std::wstring AppConfig::GetExeDir() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    PathRemoveFileSpecW(path);
    return path;
}

std::wstring AppConfig::GetIniPath() {
    return GetExeDir() + L"\\settings.ini";
}

std::wstring AppConfig::GetDefaultOutputDir() {
    PWSTR videos = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos)) && videos) {
        dir = std::wstring(videos) + L"\\ZFrame";
        CoTaskMemFree(videos);
    } else {
        dir = GetExeDir() + L"\\Captures";
    }
    return dir;
}

std::wstring AppConfig::NormalizeDirectoryPath(std::wstring path) {
    // Trim leading/trailing whitespace and quotes.
    auto isTrim = [](wchar_t ch) {
        return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'"';
    };
    while (!path.empty() && isTrim(path.front())) path.erase(path.begin());
    while (!path.empty() && isTrim(path.back())) path.pop_back();
    if (path.empty()) return path;

    // Normalize forward slashes to backslashes.
    std::replace(path.begin(), path.end(), L'/', L'\\');

    // Collapse repeated backslashes while preserving leading UNC "\\".
    bool isUnc = (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\');
    std::wstring collapsed;
    collapsed.reserve(path.size());
    bool prevSlash = false;
    for (size_t i = 0; i < path.size(); ++i) {
        wchar_t ch = path[i];
        if (ch == L'\\') {
            if (isUnc && i < 2) {
                collapsed.push_back(ch);
            } else if (!prevSlash) {
                collapsed.push_back(ch);
            }
            prevSlash = true;
        } else {
            collapsed.push_back(ch);
            prevSlash = false;
        }
    }
    path = std::move(collapsed);

    // Handle bare drive letter like "C:" -> "C:\".
    if (path.size() == 2 && path[1] == L':') {
        path.push_back(L'\\');
    }

    wchar_t fullBuf[MAX_PATH * 2]{};
    DWORD n = GetFullPathNameW(path.c_str(), ARRAYSIZE(fullBuf), fullBuf, nullptr);
    if (n > 0 && n < ARRAYSIZE(fullBuf)) {
        path.assign(fullBuf, n);
    }

    // Strip trailing backslash unless it is a drive root like "C:\".
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    if (path.size() == 2 && path[1] == L':') {
        path.push_back(L'\\');
    }
    return path;
}

std::wstring AppConfig::JoinPath(const std::wstring& dir, const std::wstring& file) {
    std::wstring norm = NormalizeDirectoryPath(dir);
    if (norm.empty()) return file;
    if (norm.back() == L'\\') return norm + file;
    return norm + L"\\" + file;
}

std::wstring AppConfig::ResolveSaveDirectory(const std::wstring& subfolder) const {
    if (!sortByAppFolder || subfolder.empty()) {
        return NormalizeDirectoryPath(outputDir);
    }
    return JoinPath(outputDir, subfolder);
}

std::wstring AppConfig::FormatWritePermissionHint(const std::wstring& rawDir, DWORD code) {
    std::wstring dir = NormalizeDirectoryPath(rawDir);
    if (dir.size() == 3 && dir[1] == L':' && dir[2] == L'\\' && code == ERROR_ACCESS_DENIED) {
        return L"Access denied for this folder. Windows blocks writing directly to " + dir +
               L" root without Administrator privileges. Please choose a subfolder (e.g. C:\\Captures\\ZFrame) or another drive.";
    }
    if (code == ERROR_ACCESS_DENIED || code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
        return L"Cannot write to this folder (error " + std::to_wstring(code) +
               L"). This is commonly caused by Windows Defender Controlled Folder Access (Ransomware Protection) "
               L"blocking ZFrame.exe from protected folders (Videos, Pictures, Documents, Desktop), or restricted folder permissions.\n\n"
               L"Fix: Allow ZFrame.exe in Windows Security -> Virus & threat protection -> Ransomware protection -> "
               L"Allow an app through Controlled folder access, or choose another folder (e.g. D:\\Videos\\ZFrame).";
    }
    wchar_t buf[160]{};
    swprintf_s(buf, L"Output folder is not writable (error %lu).", code);
    return buf;
}

bool AppConfig::EnsureDirectoryExists(const std::wstring& rawPath) {
    std::wstring path = NormalizeDirectoryPath(rawPath);
    if (path.empty()) return false;

    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return true;
    }

    int res = SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
    return (res == ERROR_SUCCESS || res == ERROR_ALREADY_EXISTS || res == ERROR_FILE_EXISTS);
}

bool AppConfig::EnsureDirectoryForCapture(const std::wstring& rawPath, std::wstring& errReason) {
    errReason.clear();
    std::wstring dir = NormalizeDirectoryPath(rawPath);
    if (dir.empty()) {
        errReason = L"Output folder path is empty.";
        return false;
    }

    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        int mk = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        if (mk != ERROR_SUCCESS && mk != ERROR_ALREADY_EXISTS && mk != ERROR_FILE_EXISTS) {
            errReason = FormatWritePermissionHint(dir, static_cast<DWORD>(mk));
            return false;
        }
    } else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        errReason = L"The specified output path is a file, not a folder.";
        return false;
    }
    return true;
}

bool AppConfig::TestDirectoryWritable(const std::wstring& rawPath, std::wstring& errReason) {
    if (!EnsureDirectoryForCapture(rawPath, errReason)) {
        return false;
    }
    std::wstring dir = NormalizeDirectoryPath(rawPath);
    std::wstring probe = JoinPath(dir, L".zframe_write_test.tmp");
    HANDLE hFile = CreateFileW(
        probe.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
        nullptr
    );
    if (hFile == INVALID_HANDLE_VALUE) {
        errReason = FormatWritePermissionHint(dir, GetLastError());
        return false;
    }
    CloseHandle(hFile);
    return true;
}

std::wstring AppConfig::FormatHotkey(UINT mods, UINT vk) {
    if (vk == 0) return L"None";

    std::wstring out;
    if (mods & MOD_CONTROL) out += L"Ctrl + ";
    if (mods & MOD_ALT)     out += L"Alt + ";
    if (mods & MOD_SHIFT)   out += L"Shift + ";
    if (mods & MOD_WIN)     out += L"Win + ";

    if (vk >= VK_F1 && vk <= VK_F24) {
        out += L"F" + std::to_wstring(vk - VK_F1 + 1);
    } else if (vk == VK_MBUTTON) {
        out += L"Mouse Mid";
    } else if (vk == VK_XBUTTON1) {
        out += L"Mouse 4";
    } else if (vk == VK_XBUTTON2) {
        out += L"Mouse 5";
    } else if (vk == VK_SNAPSHOT) {
        out += L"PrtSc";
    } else if (vk == VK_PAUSE) {
        out += L"Pause";
    } else if (vk == VK_INSERT) {
        out += L"Insert";
    } else if (vk == VK_DELETE) {
        out += L"Delete";
    } else if (vk == VK_HOME) {
        out += L"Home";
    } else if (vk == VK_END) {
        out += L"End";
    } else if (vk == VK_PRIOR) {
        out += L"PgUp";
    } else if (vk == VK_NEXT) {
        out += L"PgDn";
    } else if (vk == VK_SCROLL) {
        out += L"ScrollLk";
    } else if (vk == VK_CAPITAL) {
        out += L"CapsLk";
    } else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        out += L"Num " + std::to_wstring(vk - VK_NUMPAD0);
    } else if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) {
        out.push_back(static_cast<wchar_t>(vk));
    } else {
        UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        LONG lparam = static_cast<LONG>(sc << 16);
        if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
            vk == VK_DIVIDE || vk == VK_NUMLOCK) {
            lparam |= (1 << 24);
        }
        wchar_t name[64]{};
        if (sc && GetKeyNameTextW(lparam, name, 64) > 0) {
            out += name;
        } else {
            wchar_t hex[16]{};
            swprintf_s(hex, L"VK_%02X", vk);
            out += hex;
        }
    }
    return out;
}

bool AppConfig::SetStartupRegistry(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
        return false;

    bool ok = false;
    if (enable) {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exePath) + L"\" --tray";
        DWORD bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
        ok = (RegSetValueExW(hKey, kRunVal, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()), bytes) == ERROR_SUCCESS);
    } else {
        LONG r = RegDeleteValueW(hKey, kRunVal);
        ok = (r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND);
    }
    // Remove any legacy NVSnap startup entry so duplicates never remain.
    RegDeleteValueW(hKey, kLegacyRunVal);
    RegCloseKey(hKey);
    return ok;
}

bool AppConfig::GetStartupRegistry() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, size = 0;
    bool exists = (RegQueryValueExW(hKey, kRunVal, nullptr, &type, nullptr, &size) == ERROR_SUCCESS);
    RegCloseKey(hKey);
    return exists;
}

void AppConfig::ResolveOutputResolution(UINT srcW, UINT srcH, UINT& outW, UINT& outH) const {
    UINT w = srcW;
    UINT h = srcH;
    bool isPreset = false;
    switch (resolutionMode) {
    case ResolutionMode::UHD_4K:    w = 3840; h = 2160; isPreset = true; break;
    case ResolutionMode::QHD_1440p: w = 2560; h = 1440; isPreset = true; break;
    case ResolutionMode::FHD_1080p: w = 1920; h = 1080; isPreset = true; break;
    case ResolutionMode::HD_720p:   w = 1280; h = 720;  isPreset = true; break;
    case ResolutionMode::Custom:
        w = static_cast<UINT>(std::clamp(customWidth, 320, 7680));
        h = static_cast<UINT>(std::clamp(customHeight, 240, 4320));
        break;
    case ResolutionMode::Native:
    default:
        break;
    }
    if (isPreset && srcH > srcW) {
        std::swap(w, h);
    }
    w = std::clamp(w, 320u, 7680u) & ~1u;
    h = std::clamp(h, 240u, 4320u) & ~1u;
    outW = w;
    outH = h;
}

std::wstring AppConfig::EstimateSizeText(UINT dispW, UINT dispH) const {
    UINT outW = dispW, outH = dispH;
    ResolveOutputResolution(dispW, dispH, outW, outH);
    const double audioMbps = (captureSystemAudio || captureMic) ? 0.256 : 0.0;

    auto fmtRate = [](double mbPerMin) -> std::wstring {
        wchar_t buf[64]{};
        if (mbPerMin >= 1024.0) {
            swprintf_s(buf, L"%.2f GB", mbPerMin / 1024.0);
        } else {
            swprintf_s(buf, L"%.0f MB", mbPerMin);
        }
        return buf;
    };

    // Empirical CQP 20 baseline at 1920x1080 @ 60 FPS for mixed gameplay content.
    double baseMbps = 17.5; // HEVC
    const wchar_t* codecName = L"HEVC";
    if (codec == VideoCodec::AV1) {
        baseMbps = 13.0;
        codecName = L"AV1";
    } else if (codec == VideoCodec::H264) {
        baseMbps = 25.0;
        codecName = L"H.264";
    }

    double resScale = (static_cast<double>(outW) * static_cast<double>(outH)) / (1920.0 * 1080.0);
    double fpsScale = std::pow(static_cast<double>(fps) / 60.0, 0.75);
    double presetScale = (preset == NvencPreset::P2_Fast) ? 1.08 :
                         (preset == NvencPreset::P5_Quality) ? 0.94 : 1.00;
    double refMbps = baseMbps * resScale * fpsScale * presetScale;

    if (rateControl == RateControl::VBR) {
        double vbr = static_cast<double>(std::clamp(bitrateMbps, 5, 200));
        double totalMbps = vbr + audioMbps;
        double mbPerMin = totalMbps * 60.0 / 8.0;
        double gbPerHr = mbPerMin * 60.0 / 1024.0;

        double ratio = vbr / std::max(1.0, refMbps);
        const wchar_t* qualityLabel = (ratio < 0.65) ? L"Low" :
                                      (ratio < 1.15) ? L"Balanced" :
                                      (ratio < 1.75) ? L"High" : L"Very High";

        wchar_t buf[220]{};
        swprintf_s(buf, L"Est. size: ~%s/min (~%.1f GB/hr) [VBR - %s for %s %up%d]",
                   fmtRate(mbPerMin).c_str(), gbPerHr, qualityLabel, codecName, outH, fps);
        return buf;
    }

    double qpScale = std::pow(2.0, (20.0 - static_cast<double>(std::clamp(cqp, 10, 40))) / 6.0);
    double midMbps = refMbps * qpScale;

    double lowMbMin = (midMbps * 0.55 + audioMbps) * 60.0 / 8.0;
    double highMbMin = (midMbps * 1.35 + audioMbps) * 60.0 / 8.0;
    double lowGbHr = lowMbMin * 60.0 / 1024.0;
    double highGbHr = highMbMin * 60.0 / 1024.0;

    wchar_t buf[200]{};
    swprintf_s(buf, L"Est. size: ~%s - %s/min (~%.1f - %.1f GB/hr) [CQP]",
               fmtRate(lowMbMin).c_str(), fmtRate(highMbMin).c_str(), lowGbHr, highGbHr);
    return buf;
}

AppConfig AppConfig::Load() {
    AppConfig cfg;
    cfg.outputDir = GetDefaultOutputDir();
    cfg.startWithWindows = GetStartupRegistry();

    std::wstring ini = GetIniPath();
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // No settings.ini yet — use defaults without writing anything to disk.
        return cfg;
    }

    cfg.outputDir = NormalizeDirectoryPath(ReadStr(ini, L"OutputDir", cfg.outputDir.c_str()));
    int ct = ReadInt(ini, L"CaptureTarget", static_cast<int>(cfg.captureTarget));
    cfg.captureTarget = static_cast<CaptureTargetMode>(std::clamp(ct, 0, 2));
    cfg.targetDisplayName = ReadStr(ini, L"TargetDisplay", L"");
    cfg.targetProcessName = ReadStr(ini, L"TargetProcess", L"");
    cfg.targetWindowTitle = ReadStr(ini, L"TargetWindowTitle", L"");
    int eb = ReadInt(ini, L"EncoderBackend", static_cast<int>(cfg.encoderBackend));
    cfg.encoderBackend = static_cast<EncoderBackend>(std::clamp(eb, 0, 2));
    cfg.gpuAdapterId = ReadStr(ini, L"GpuAdapter", L"");
    int c = ReadInt(ini, L"Codec", static_cast<int>(cfg.codec));
    cfg.codec = static_cast<VideoCodec>(std::clamp(c, 0, 2));

    cfg.fps = ReadInt(ini, L"FPS", cfg.fps);
    if (cfg.fps != 30 && cfg.fps != 60 && cfg.fps != 120) cfg.fps = 120;

    cfg.resolutionMode = static_cast<ResolutionMode>(std::clamp(ReadInt(ini, L"ResolutionMode", 0), 0, 5));
    cfg.customWidth    = static_cast<int>(std::clamp(ReadInt(ini, L"CustomWidth", 1920), 320, 7680) & ~1);
    cfg.customHeight   = static_cast<int>(std::clamp(ReadInt(ini, L"CustomHeight", 1080), 240, 4320) & ~1);

    cfg.rateControl = static_cast<RateControl>(std::clamp(ReadInt(ini, L"RateControl", 0), 0, 1));
    cfg.cqp         = std::clamp(ReadInt(ini, L"CQP", 20), 10, 40);
    cfg.bitrateMbps = std::clamp(ReadInt(ini, L"BitrateMbps", 40), 5, 200);
    cfg.preset      = static_cast<NvencPreset>(std::clamp(ReadInt(ini, L"Preset", 1), 0, 2));

    cfg.captureSystemAudio = ReadInt(ini, L"CaptureSystemAudio", 1) != 0;
    cfg.captureMic         = ReadInt(ini, L"CaptureMic", 1) != 0;
    cfg.micDeviceId        = ReadStr(ini, L"MicDeviceId", L"");
    cfg.micVolumePct       = std::clamp(ReadInt(ini, L"MicVolumePct", 100), 0, 200);

    cfg.screenshotFormat = static_cast<ScreenshotFormat>(std::clamp(ReadInt(ini, L"ScreenshotFormat", 0), 0, 1));
    cfg.copyToClipboard  = ReadInt(ini, L"CopyToClipboard", 1) != 0;
    cfg.showNotification = ReadInt(ini, L"ShowNotification", 1) != 0;
    cfg.sortByAppFolder  = ReadInt(ini, L"SortByAppFolder", 1) != 0;

    cfg.hotkeyScreenshotMods = static_cast<UINT>(ReadInt(ini, L"HotkeyScreenshotMods", static_cast<int>(MOD_ALT)));
    cfg.hotkeyScreenshotVk   = static_cast<UINT>(ReadInt(ini, L"HotkeyScreenshotVk", static_cast<int>(VK_F1)));
    cfg.hotkeyRegionMods     = static_cast<UINT>(ReadInt(ini, L"HotkeyRegionMods", static_cast<int>(MOD_ALT)));
    cfg.hotkeyRegionVk       = static_cast<UINT>(ReadInt(ini, L"HotkeyRegionVk", static_cast<int>(VK_F2)));
    cfg.hotkeyRecordMods     = static_cast<UINT>(ReadInt(ini, L"HotkeyRecordMods", static_cast<int>(MOD_ALT)));
    cfg.hotkeyRecordVk       = static_cast<UINT>(ReadInt(ini, L"HotkeyRecordVk", static_cast<int>(VK_F9)));
    cfg.hotkeyBookmarkMods   = static_cast<UINT>(ReadInt(ini, L"HotkeyBookmarkMods", static_cast<int>(MOD_ALT)));
    cfg.hotkeyBookmarkVk     = static_cast<UINT>(ReadInt(ini, L"HotkeyBookmarkVk", static_cast<int>(VK_F8)));
    int ar = ReadInt(ini, L"AfterRecording", static_cast<int>(cfg.afterRecording));
    cfg.afterRecording       = static_cast<AfterRecordingAction>(std::clamp(ar, 0, 2));

    return cfg;
}

bool AppConfig::Save() const {
    std::wstring ini = GetIniPath();
    WriteStr(ini, L"OutputDir", NormalizeDirectoryPath(outputDir));
    WriteInt(ini, L"CaptureTarget", static_cast<int>(captureTarget));
    WriteStr(ini, L"TargetDisplay", targetDisplayName);
    WriteStr(ini, L"TargetProcess", targetProcessName);
    WriteStr(ini, L"TargetWindowTitle", targetWindowTitle);
    WriteInt(ini, L"EncoderBackend", static_cast<int>(encoderBackend));
    WriteStr(ini, L"GpuAdapter", gpuAdapterId);
    WriteInt(ini, L"Codec", static_cast<int>(codec));
    WriteInt(ini, L"FPS", fps);
    WriteInt(ini, L"ResolutionMode", static_cast<int>(resolutionMode));
    WriteInt(ini, L"CustomWidth", customWidth);
    WriteInt(ini, L"CustomHeight", customHeight);
    WriteInt(ini, L"RateControl", static_cast<int>(rateControl));
    WriteInt(ini, L"CQP", cqp);
    WriteInt(ini, L"BitrateMbps", bitrateMbps);
    WriteInt(ini, L"Preset", static_cast<int>(preset));

    WriteInt(ini, L"CaptureSystemAudio", captureSystemAudio ? 1 : 0);
    WriteInt(ini, L"CaptureMic", captureMic ? 1 : 0);
    WriteStr(ini, L"MicDeviceId", micDeviceId);
    WriteInt(ini, L"MicVolumePct", micVolumePct);

    WriteInt(ini, L"ScreenshotFormat", static_cast<int>(screenshotFormat));
    WriteInt(ini, L"CopyToClipboard", copyToClipboard ? 1 : 0);
    WriteInt(ini, L"ShowNotification", showNotification ? 1 : 0);
    WriteInt(ini, L"SortByAppFolder", sortByAppFolder ? 1 : 0);

    WriteInt(ini, L"HotkeyScreenshotMods", static_cast<int>(hotkeyScreenshotMods));
    WriteInt(ini, L"HotkeyScreenshotVk", static_cast<int>(hotkeyScreenshotVk));
    WriteInt(ini, L"HotkeyRegionMods", static_cast<int>(hotkeyRegionMods));
    WriteInt(ini, L"HotkeyRegionVk", static_cast<int>(hotkeyRegionVk));
    WriteInt(ini, L"HotkeyRecordMods", static_cast<int>(hotkeyRecordMods));
    WriteInt(ini, L"HotkeyRecordVk", static_cast<int>(hotkeyRecordVk));
    WriteInt(ini, L"HotkeyBookmarkMods", static_cast<int>(hotkeyBookmarkMods));
    WriteInt(ini, L"HotkeyBookmarkVk", static_cast<int>(hotkeyBookmarkVk));
    WriteInt(ini, L"AfterRecording", static_cast<int>(afterRecording));

    SetStartupRegistry(startWithWindows);
    return true;
}

} // namespace zframe
