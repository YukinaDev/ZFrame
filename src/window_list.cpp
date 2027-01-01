#include "window_list.h"
#include <dwmapi.h>
#include <algorithm>
#include <cwchar>
#include <cwctype>

namespace zframe {

namespace {
std::wstring ToLower(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

std::wstring GetProcessFullPath(DWORD pid) {
    std::wstring full;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return full;

    wchar_t path[MAX_PATH * 2]{};
    DWORD len = ARRAYSIZE(path);
    if (QueryFullProcessImageNameW(hProc, 0, path, &len) && len > 0) {
        full.assign(path, len);
    }
    CloseHandle(hProc);
    return full;
}

std::wstring GetProcessBaseName(DWORD pid) {
    std::wstring full = GetProcessFullPath(pid);
    if (full.empty()) return {};
    size_t slash = full.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
}

bool EndsWithNoCase(const std::wstring& s, const wchar_t* suffix) {
    std::wstring ls = ToLower(s);
    std::wstring lf = ToLower(suffix);
    if (ls.size() < lf.size()) return false;
    return ls.compare(ls.size() - lf.size(), lf.size(), lf) == 0;
}

bool IsGenericExeName(const std::wstring& lowerBase) {
    if (EndsWithNoCase(lowerBase, L"-win64-shipping.exe") ||
        EndsWithNoCase(lowerBase, L"-win32-shipping.exe")) {
        return true;
    }
    static constexpr const wchar_t* kGeneric[] = {
        L"client-win64-shipping.exe",
        L"shootergame.exe",
        L"game.exe",
        L"javaw.exe",
        L"java.exe",
        L"applicationframehost.exe",
        L"nw.exe",
        L"electron.exe"
    };
    for (const wchar_t* g : kGeneric) {
        if (lowerBase == g) return true;
    }
    return false;
}

bool IsJunkVersionName(const std::wstring& s) {
    std::wstring ls = ToLower(s);
    while (!ls.empty() && ls.front() == L' ') ls.erase(ls.begin());
    while (!ls.empty() && ls.back() == L' ') ls.pop_back();
    if (ls.empty()) return true;
    static constexpr const wchar_t* kJunk[] = {
        L"unrealengine",
        L"bootstrappackagedgame",
        L"unityplayer",
        L"microsoft windows operating system",
        L"game",
        L"client",
        L"application"
    };
    for (const wchar_t* j : kJunk) {
        if (ls == j) return true;
    }
    return false;
}

std::wstring QueryExeFriendlyName(const std::wstring& exePath) {
    if (exePath.empty()) return {};
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(exePath.c_str(), &dummy);
    if (sz == 0) return {};

    std::vector<BYTE> buf(sz);
    if (!GetFileVersionInfoW(exePath.c_str(), 0, sz, buf.data())) return {};

    struct LangCodePage {
        WORD lang;
        WORD codePage;
    };
    LangCodePage* trans = nullptr;
    UINT transLen = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&trans), &transLen) ||
        !trans || transLen < sizeof(LangCodePage)) {
        return {};
    }

    auto readKey = [&](const wchar_t* key) -> std::wstring {
        wchar_t subBlock[128]{};
        swprintf_s(subBlock, L"\\StringFileInfo\\%04x%04x\\%s", trans[0].lang, trans[0].codePage, key);
        LPWSTR val = nullptr;
        UINT valLen = 0;
        if (VerQueryValueW(buf.data(), subBlock, reinterpret_cast<void**>(&val), &valLen) && val && valLen > 0) {
            std::wstring out(val);
            if (!IsJunkVersionName(out)) return out;
        }
        return {};
    };

    std::wstring product = readKey(L"ProductName");
    if (!product.empty()) return product;
    return readKey(L"FileDescription");
}

struct EnumCtx {
    DWORD selfPid = 0;
    bool includeSelf = false;
    std::vector<CapturableWindowInfo> list;
};

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    if (!IsWindowVisible(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!ctx->includeSelf && pid == ctx->selfPid) return TRUE;

    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return TRUE;

    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return TRUE;
    }

    int titleLen = GetWindowTextLengthW(hwnd);
    if (titleLen <= 0) return TRUE;

    std::wstring title(static_cast<size_t>(titleLen), L'\0');
    GetWindowTextW(hwnd, title.data(), titleLen + 1);
    if (title.empty()) return TRUE;

    if (!IsIconic(hwnd)) {
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            if (rc.right - rc.left < 16 || rc.bottom - rc.top < 16) return TRUE;
        }
    }

    std::wstring procName = GetProcessBaseName(pid);
    if (procName.empty()) procName = L"pid:" + std::to_wstring(pid);

    std::wstring label = L"[" + procName + L"] " + title;
    if (label.size() > 96) {
        label = label.substr(0, 93) + L"...";
    }

    CapturableWindowInfo info;
    info.hwnd = hwnd;
    info.pid = pid;
    info.processName = std::move(procName);
    info.title = std::move(title);
    info.displayLabel = std::move(label);
    ctx->list.push_back(std::move(info));
    return TRUE;
}
struct MonitorEnumCtx {
    std::vector<DisplayMonitorInfo> list;
};

BOOL CALLBACK EnumMonitorsProc(HMONITOR hMon, HDC, LPRECT, LPARAM lp) {
    auto* ctx = reinterpret_cast<MonitorEnumCtx*>(lp);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) return TRUE;

    LONG w = mi.rcMonitor.right - mi.rcMonitor.left;
    LONG h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (w <= 0 || h <= 0) return TRUE;

    DisplayMonitorInfo info;
    info.hMonitor = hMon;
    info.deviceName = mi.szDevice;
    info.bounds = mi.rcMonitor;
    info.width = static_cast<UINT>(w);
    info.height = static_cast<UINT>(h);
    info.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    ctx->list.push_back(std::move(info));
    return TRUE;
}
} // namespace

std::vector<DisplayMonitorInfo> EnumerateDisplays() {
    MonitorEnumCtx ctx;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorsProc, reinterpret_cast<LPARAM>(&ctx));

    std::sort(ctx.list.begin(), ctx.list.end(), [](const DisplayMonitorInfo& a, const DisplayMonitorInfo& b) {
        if (a.isPrimary != b.isPrimary) return a.isPrimary;
        if (a.bounds.left != b.bounds.left) return a.bounds.left < b.bounds.left;
        return a.bounds.top < b.bounds.top;
    });

    for (size_t i = 0; i < ctx.list.size(); ++i) {
        auto& d = ctx.list[i];
        std::wstring label = L"Display " + std::to_wstring(i + 1);
        if (d.isPrimary) label += L" (Primary)";
        label += L" - " + std::to_wstring(d.width) + L"x" + std::to_wstring(d.height);
        if (d.height > d.width) label += L" Portrait";
        d.displayLabel = std::move(label);
    }
    return ctx.list;
}

HMONITOR GetCursorMonitor() {
    POINT pt{};
    if (!GetCursorPos(&pt)) {
        pt.x = 0;
        pt.y = 0;
    }
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) mon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    return mon;
}

HMONITOR ResolveDisplayMonitor(const AppConfig& cfg) {
    if (cfg.captureTarget == CaptureTargetMode::SpecificDisplay && !cfg.targetDisplayName.empty()) {
        std::wstring want = ToLower(cfg.targetDisplayName);
        auto displays = EnumerateDisplays();
        for (const auto& d : displays) {
            if (ToLower(d.deviceName) == want) {
                return d.hMonitor;
            }
        }
    }
    return GetCursorMonitor();
}

std::vector<CapturableWindowInfo> EnumerateCapturableWindows(bool includeSelf) {
    EnumCtx ctx;
    ctx.selfPid = GetCurrentProcessId();
    ctx.includeSelf = includeSelf;
    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&ctx));

    std::sort(ctx.list.begin(), ctx.list.end(), [](const CapturableWindowInfo& a, const CapturableWindowInfo& b) {
        std::wstring pa = ToLower(a.processName);
        std::wstring pb = ToLower(b.processName);
        if (pa != pb) return pa < pb;
        return ToLower(a.title) < ToLower(b.title);
    });

    return ctx.list;
}

HWND ResolveTargetWindow(const AppConfig& cfg) {
    if (cfg.targetHwnd && IsWindow(cfg.targetHwnd) && IsWindowVisible(cfg.targetHwnd) && !IsIconic(cfg.targetHwnd)) {
        return cfg.targetHwnd;
    }

    if (cfg.targetProcessName.empty() && cfg.targetWindowTitle.empty()) {
        return nullptr;
    }

    std::wstring wantProc = ToLower(cfg.targetProcessName);
    std::wstring wantTitle = ToLower(cfg.targetWindowTitle);
    auto windows = EnumerateCapturableWindows(false);

    HWND procFallback = nullptr;
    for (const auto& w : windows) {
        if (IsIconic(w.hwnd)) continue;
        std::wstring p = ToLower(w.processName);
        std::wstring t = ToLower(w.title);

        bool procMatch = wantProc.empty() || (p == wantProc);
        bool titleMatch = wantTitle.empty() || (t == wantTitle);
        if (procMatch && titleMatch) {
            return w.hwnd;
        }
        if (procMatch && !wantProc.empty() && !procFallback) {
            procFallback = w.hwnd;
        }
    }

    if (procFallback) return procFallback;

    if (!wantTitle.empty()) {
        for (const auto& w : windows) {
            if (IsIconic(w.hwnd)) continue;
            if (ToLower(w.title).find(wantTitle) != std::wstring::npos) {
                return w.hwnd;
            }
        }
    }
    return nullptr;
}

std::wstring SanitizeFolderName(std::wstring name) {
    std::wstring cleaned;
    cleaned.reserve(name.size());
    bool prevSpace = false;

    for (wchar_t ch : name) {
        // Strip trademark/copyright symbols.
        if (ch == L'\u00AE' || ch == L'\u2122' || ch == L'\u00A9') continue;

        bool forbidden = (ch < 0x20) ||
                         ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
                         ch == L'?'  || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|';
        if (forbidden || ch == L' ' || ch == L'\t') {
            if (!prevSpace && !cleaned.empty()) {
                cleaned.push_back(L' ');
                prevSpace = true;
            }
        } else {
            cleaned.push_back(ch);
            prevSpace = false;
        }
    }

    while (!cleaned.empty() && (cleaned.back() == L' ' || cleaned.back() == L'.')) {
        cleaned.pop_back();
    }

    if (cleaned.size() > 60) {
        cleaned.resize(60);
        while (!cleaned.empty() && (cleaned.back() == L' ' || cleaned.back() == L'.')) {
            cleaned.pop_back();
        }
    }

    if (cleaned.empty()) return L"Desktop";

    std::wstring upper = cleaned;
    for (auto& ch : upper) ch = static_cast<wchar_t>(std::towupper(ch));
    static constexpr const wchar_t* kReserved[] = {
        L"CON", L"PRN", L"AUX", L"NUL",
        L"COM1", L"COM2", L"COM3", L"COM4", L"COM5", L"COM6", L"COM7", L"COM8", L"COM9",
        L"LPT1", L"LPT2", L"LPT3", L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9"
    };
    for (const wchar_t* r : kReserved) {
        if (upper == r) return L"Desktop";
    }

    return cleaned;
}

std::wstring ResolveCaptureSubfolderName(HWND targetHwnd) {
    if (!targetHwnd) {
        targetHwnd = GetForegroundWindow();
    }
    if (!targetHwnd || !IsWindow(targetHwnd)) {
        return L"Desktop";
    }

    wchar_t clsName[128]{};
    if (GetClassNameW(targetHwnd, clsName, ARRAYSIZE(clsName)) > 0) {
        std::wstring cls = ToLower(clsName);
        if (cls == L"progman" || cls == L"workerw" ||
            cls == L"shell_traywnd" || cls == L"shell_secondarytraywnd" ||
            cls == L"notifyiconoverflowwindow" || cls == L"toplevelwindowforoverflowxamlisland") {
            return L"Desktop";
        }
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(targetHwnd, &pid);
    std::wstring fullPath = GetProcessFullPath(pid);
    std::wstring procBase = fullPath;
    size_t slash = procBase.find_last_of(L"\\/");
    if (slash != std::wstring::npos) procBase = procBase.substr(slash + 1);
    std::wstring lowerBase = ToLower(procBase);

    static constexpr const wchar_t* kShellProcs[] = {
        L"explorer.exe",
        L"shellexperiencehost.exe",
        L"searchhost.exe",
        L"searchapp.exe",
        L"startmenuexperiencehost.exe",
        L"lockapp.exe",
        L"textinputhost.exe"
    };
    for (const wchar_t* sp : kShellProcs) {
        if (lowerBase == sp) return L"Desktop";
    }

    std::wstring windowTitle;
    int tLen = GetWindowTextLengthW(targetHwnd);
    if (tLen > 0) {
        windowTitle.resize(static_cast<size_t>(tLen));
        GetWindowTextW(targetHwnd, windowTitle.data(), tLen + 1);
    }

    std::wstring chosen;
    if (IsGenericExeName(lowerBase)) {
        if (!windowTitle.empty()) chosen = windowTitle;
    } else {
        chosen = QueryExeFriendlyName(fullPath);
        if (chosen.empty() && !windowTitle.empty()) chosen = windowTitle;
    }

    if (chosen.empty()) {
        chosen = procBase;
        size_t dot = chosen.find_last_of(L'.');
        if (dot != std::wstring::npos) chosen = chosen.substr(0, dot);
    }

    return SanitizeFolderName(chosen);
}

} // namespace zframe
