#include "config.h"
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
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

bool AppConfig::EnsureDirectoryExists(const std::wstring& path) {
    if (path.empty()) return false;
    int res = SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
    return (res == ERROR_SUCCESS || res == ERROR_ALREADY_EXISTS || res == ERROR_FILE_EXISTS);
}

std::wstring AppConfig::FormatHotkey(UINT mods, UINT vk) {
    std::wstring out;
    if (mods & MOD_CONTROL) out += L"Ctrl+";
    if (mods & MOD_ALT)     out += L"Alt+";
    if (mods & MOD_SHIFT)   out += L"Shift+";
    if (mods & MOD_WIN)     out += L"Win+";

    if (vk >= VK_F1 && vk <= VK_F24) {
        out += L"F" + std::to_wstring(vk - VK_F1 + 1);
    } else if (vk == VK_SNAPSHOT) {
        out += L"PrtSc";
    } else if (vk >= '0' && vk <= '9') {
        out.push_back(static_cast<wchar_t>(vk));
    } else if (vk >= 'A' && vk <= 'Z') {
        out.push_back(static_cast<wchar_t>(vk));
    } else {
        UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        wchar_t name[64]{};
        if (sc && GetKeyNameTextW(static_cast<LONG>(sc << 16), name, 64) > 0) {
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
    switch (resolutionMode) {
    case ResolutionMode::UHD_4K:    w = 3840; h = 2160; break;
    case ResolutionMode::QHD_1440p: w = 2560; h = 1440; break;
    case ResolutionMode::FHD_1080p: w = 1920; h = 1080; break;
    case ResolutionMode::HD_720p:   w = 1280; h = 720;  break;
    case ResolutionMode::Custom:
        w = static_cast<UINT>(std::clamp(customWidth, 320, 7680));
        h = static_cast<UINT>(std::clamp(customHeight, 240, 4320));
        break;
    case ResolutionMode::Native:
    default:
        break;
    }
    w = std::clamp(w, 320u, 7680u) & ~1u;
    h = std::clamp(h, 240u, 4320u) & ~1u;
    outW = w;
    outH = h;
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

    cfg.outputDir = ReadStr(ini, L"OutputDir", cfg.outputDir.c_str());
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

    cfg.hotkeyScreenshotMods = static_cast<UINT>(ReadInt(ini, L"HotkeyScreenshotMods", static_cast<int>(MOD_ALT)));
    cfg.hotkeyScreenshotVk   = static_cast<UINT>(ReadInt(ini, L"HotkeyScreenshotVk", static_cast<int>(VK_F1)));
    cfg.hotkeyRecordMods     = static_cast<UINT>(ReadInt(ini, L"HotkeyRecordMods", static_cast<int>(MOD_ALT)));
    cfg.hotkeyRecordVk       = static_cast<UINT>(ReadInt(ini, L"HotkeyRecordVk", static_cast<int>(VK_F9)));

    return cfg;
}

bool AppConfig::Save() const {
    std::wstring ini = GetIniPath();
    WriteStr(ini, L"OutputDir", outputDir);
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

    WriteInt(ini, L"HotkeyScreenshotMods", static_cast<int>(hotkeyScreenshotMods));
    WriteInt(ini, L"HotkeyScreenshotVk", static_cast<int>(hotkeyScreenshotVk));
    WriteInt(ini, L"HotkeyRecordMods", static_cast<int>(hotkeyRecordMods));
    WriteInt(ini, L"HotkeyRecordVk", static_cast<int>(hotkeyRecordVk));

    SetStartupRegistry(startWithWindows);
    return true;
}

} // namespace zframe
