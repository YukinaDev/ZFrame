#include "tray_ui.h"
#include "error_log.h"
#include "memory_trim.h"
#include "region_capture.h"
#include "screenshot.h"
#include "resource.h"
#include <commctrl.h>
#include <shlobj.h>
#include <shellapi.h>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cwchar>

namespace zframe {

namespace {
constexpr UINT     WM_TRAYICON        = WM_APP + 1;
constexpr UINT     WM_HOTKEY_CAPTURED = WM_APP + 2;
constexpr UINT     ID_TRAY_ICON       = 1001;
constexpr UINT     HOTKEY_SCREENSHOT  = 2001;
constexpr UINT     HOTKEY_REGION      = 2002;
constexpr UINT     HOTKEY_RECORD      = 2003;
constexpr UINT     HOTKEY_BOOKMARK    = 2004;
constexpr UINT_PTR IDT_IDLE_TRIM      = 5001;

enum MenuId : UINT {
    IDM_SCREENSHOT      = 3001,
    IDM_REGION_SHOT     = 3002,
    IDM_RECORD          = 3003,
    IDM_TRIM_LAST       = 3004,
    IDM_OPEN_TRIMMER    = 3005,
    IDM_OPEN_DIR        = 3006,
    IDM_SETTINGS        = 3007,
    IDM_AUTOSTART       = 3008,
    IDM_EXIT            = 3009,
    IDM_TARGET_FULL     = 3100,
    IDM_TARGET_DISP_BASE = 3110,
    IDM_TARGET_WIN_BASE = 3200
};

enum CtrlId : int {
    IDC_DIR_EDIT        = 4001,
    IDC_DIR_BROWSE      = 4002,
    IDC_CODEC_COMBO     = 4003,
    IDC_FPS_COMBO       = 4004,
    IDC_RC_COMBO        = 4005,
    IDC_CQP_EDIT        = 4006,
    IDC_BITRATE_EDIT    = 4007,
    IDC_PRESET_COMBO    = 4008,
    IDC_SYS_AUDIO       = 4009,
    IDC_MIC_ENABLE      = 4010,
    IDC_MIC_COMBO       = 4011,
    IDC_MIC_VOL         = 4012,
    IDC_SHOT_FMT        = 4013,
    IDC_SHOT_CLIP       = 4014,
    IDC_TOAST           = 4015,
    IDC_HK_SHOT_BTN     = 4016,
    IDC_HK_REGION_BTN   = 4017,
    IDC_HK_REC_BTN      = 4018,
    IDC_HK_BOOKMARK_BTN = 4019,
    IDC_AUTOSTART       = 4020,
    IDC_SAVE_BTN        = 4021,
    IDC_CANCEL_BTN      = 4022,
    IDC_RES_COMBO       = 4023,
    IDC_RES_W           = 4024,
    IDC_RES_H           = 4025,
    IDC_ENC_COMBO       = 4026,
    IDC_GPU_COMBO       = 4027,
    IDC_TARGET_MODE     = 4028,
    IDC_WINDOW_COMBO    = 4029,
    IDC_WINDOW_REFRESH  = 4030,
    IDC_SORT_FOLDER     = 4031,
    IDC_SIZE_EST        = 4032,
    IDC_AFTER_REC       = 4033,
    IDC_TARGET_LABEL    = 4034
};

TrayApp* g_app = nullptr;

int S(HWND hwnd, int px) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
    return MulDiv(px, static_cast<int>(dpi), 96);
}

const wchar_t* CodecShortName(VideoCodec c) {
    switch (c) {
    case VideoCodec::AV1:  return L"AV1";
    case VideoCodec::H264: return L"H.264";
    default:               return L"HEVC";
    }
}

bool FileExistsRegular(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD a = GetFileAttributesW(path.c_str());
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
}

UINT ModifierBitForVk(DWORD vk) {
    switch (vk) {
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
        return MOD_CONTROL;
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
        return MOD_ALT;
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
        return MOD_SHIFT;
    case VK_LWIN:
    case VK_RWIN:
        return MOD_WIN;
    default:
        return 0;
    }
}

UINT CurrentKeyboardMods() {
    UINT mods = 0;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) mods |= MOD_CONTROL;
    if ((GetAsyncKeyState(VK_MENU)    & 0x8000) != 0) mods |= MOD_ALT;
    if ((GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0) mods |= MOD_SHIFT;
    if (((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0) mods |= MOD_WIN;
    return mods;
}

std::wstring FormatModifierPreview(UINT mods) {
    if (mods == 0) return L"Press key... (Esc)";
    std::wstring preview;
    if (mods & MOD_CONTROL) preview += L"Ctrl + ";
    if (mods & MOD_ALT)     preview += L"Alt + ";
    if (mods & MOD_SHIFT)   preview += L"Shift + ";
    if (mods & MOD_WIN)     preview += L"Win + ";
    preview += L"...";
    return preview;
}

std::wstring ResolveSubfolderForMonitor(HMONITOR mon) {
    HWND fg = GetForegroundWindow();
    if (fg && (!mon || MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) == mon)) {
        return ResolveCaptureSubfolderName(fg);
    }
    POINT pt{};
    if (GetCursorPos(&pt) && (!mon || MonitorFromPoint(pt, MONITOR_DEFAULTTONULL) == mon)) {
        HWND under = WindowFromPoint(pt);
        if (under) under = GetAncestor(under, GA_ROOT);
        if (under && (!mon || MonitorFromWindow(under, MONITOR_DEFAULTTONULL) == mon)) {
            return ResolveCaptureSubfolderName(under);
        }
    }
    return L"Desktop";
}
} // namespace

TrayApp::~TrayApp() {
    EndHotkeyCapture(false);
    UnregisterHotkeys();
    if (m_recorder.IsRecording()) m_recorder.Stop();
    m_trimmer.Close();
    Shell_NotifyIconW(NIM_DELETE, &m_nid);
    if (m_iconIdle) DestroyIcon(m_iconIdle);
    if (m_iconRec) DestroyIcon(m_iconRec);
    if (m_iconBig) DestroyIcon(m_iconBig);
    m_hud.Shutdown();
    if (m_uiFont) DeleteObject(m_uiFont);
    if (m_smallFont) DeleteObject(m_smallFont);
    if (m_settings) DestroyWindow(m_settings);
    if (m_hwnd) DestroyWindow(m_hwnd);
    g_app = nullptr;
}

bool TrayApp::Initialize(HINSTANCE hInst) {
    m_hInst = hInst;
    g_app = this;
    m_cfg = AppConfig::Load();

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"ZFrameTrayClass";
    RegisterClassExW(&wc);

    WNDCLASSEXW swc{};
    swc.cbSize = sizeof(swc);
    swc.lpfnWndProc = SettingsWndProc;
    swc.hInstance = hInst;
    swc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    swc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    swc.lpszClassName = L"ZFrameSettingsClass";
    RegisterClassExW(&swc);

    m_hwnd = CreateWindowExW(0, wc.lpszClassName, L"ZFrame", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
    if (!m_hwnd) return false;

    int smCx = GetSystemMetrics(SM_CXSMICON);
    int smCy = GetSystemMetrics(SM_CYSMICON);
    int lgCx = GetSystemMetrics(SM_CXICON);
    int lgCy = GetSystemMetrics(SM_CYICON);

    m_iconIdle = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, smCx, smCy, LR_DEFAULTCOLOR));
    m_iconRec  = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_REC_ICON), IMAGE_ICON, smCx, smCy, LR_DEFAULTCOLOR));
    m_iconBig  = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, lgCx, lgCy, LR_DEFAULTCOLOR));

    ZeroMemory(&m_nid, sizeof(m_nid));
    m_nid.cbSize = sizeof(m_nid);
    m_nid.hWnd = m_hwnd;
    m_nid.uID = ID_TRAY_ICON;
    m_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    m_nid.uCallbackMessage = WM_TRAYICON;
    m_nid.hIcon = m_iconIdle;
    wcscpy_s(m_nid.szTip, L"ZFrame - Ready");
    Shell_NotifyIconW(NIM_ADD, &m_nid);

    m_hud.Initialize(hInst);
    RegisterHotkeys();
    ScheduleIdleTrim();
    return true;
}

int TrayApp::Run() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!m_settings || m_capturingSlot >= 0 || !IsDialogMessageW(m_settings, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}

void TrayApp::RegisterBookmarkHotkey() {
    if (m_hwnd) UnregisterHotKey(m_hwnd, HOTKEY_BOOKMARK);
    if (m_hwnd && m_cfg.hotkeyBookmarkVk != 0 && !AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyBookmarkVk) && m_recorder.IsRecording()) {
        RegisterHotKey(m_hwnd, HOTKEY_BOOKMARK, m_cfg.hotkeyBookmarkMods | MOD_NOREPEAT, m_cfg.hotkeyBookmarkVk);
    }
    UpdateRawMouseRegistration();
}

void TrayApp::UnregisterBookmarkHotkey() {
    if (m_hwnd) UnregisterHotKey(m_hwnd, HOTKEY_BOOKMARK);
    UpdateRawMouseRegistration();
}

void TrayApp::RegisterHotkeys() {
    if (m_hwnd) {
        UnregisterHotKey(m_hwnd, HOTKEY_SCREENSHOT);
        UnregisterHotKey(m_hwnd, HOTKEY_REGION);
        UnregisterHotKey(m_hwnd, HOTKEY_RECORD);
        UnregisterHotKey(m_hwnd, HOTKEY_BOOKMARK);
    }
    if (m_cfg.hotkeyScreenshotVk != 0 && !AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyScreenshotVk)) {
        RegisterHotKey(m_hwnd, HOTKEY_SCREENSHOT, m_cfg.hotkeyScreenshotMods | MOD_NOREPEAT, m_cfg.hotkeyScreenshotVk);
    }
    if (m_cfg.hotkeyRegionVk != 0 && !AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyRegionVk)) {
        RegisterHotKey(m_hwnd, HOTKEY_REGION, m_cfg.hotkeyRegionMods | MOD_NOREPEAT, m_cfg.hotkeyRegionVk);
    }
    if (m_cfg.hotkeyRecordVk != 0 && !AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyRecordVk)) {
        RegisterHotKey(m_hwnd, HOTKEY_RECORD, m_cfg.hotkeyRecordMods | MOD_NOREPEAT, m_cfg.hotkeyRecordVk);
    }
    if (m_recorder.IsRecording() && m_cfg.hotkeyBookmarkVk != 0 && !AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyBookmarkVk)) {
        RegisterHotKey(m_hwnd, HOTKEY_BOOKMARK, m_cfg.hotkeyBookmarkMods | MOD_NOREPEAT, m_cfg.hotkeyBookmarkVk);
    }
    UpdateRawMouseRegistration();
}

void TrayApp::UnregisterHotkeys() {
    if (!m_hwnd) return;
    UnregisterHotKey(m_hwnd, HOTKEY_SCREENSHOT);
    UnregisterHotKey(m_hwnd, HOTKEY_REGION);
    UnregisterHotKey(m_hwnd, HOTKEY_RECORD);
    UnregisterHotKey(m_hwnd, HOTKEY_BOOKMARK);
    UpdateRawMouseRegistration();
}

void TrayApp::UpdateRawMouseRegistration() {
    if (!m_hwnd) return;
    bool needMouse = (m_capturingSlot < 0) && (
        AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyScreenshotVk) ||
        AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyRegionVk) ||
        AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyRecordVk) ||
        (m_recorder.IsRecording() && AppConfig::IsMouseHotkeyVk(m_cfg.hotkeyBookmarkVk))
    );
    if (needMouse == m_rawMouseActive) return;

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // Generic Desktop Controls
    rid.usUsage     = 0x02; // Mouse
    if (needMouse) {
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = m_hwnd;
    } else {
        rid.dwFlags = RIDEV_REMOVE;
        rid.hwndTarget = nullptr;
    }
    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        m_rawMouseActive = needMouse;
    }
}

void TrayApp::HandleRawMouseInput(LPARAM lp) {
    if (m_capturingSlot >= 0) return;

    RAWINPUT raw{};
    UINT sz = sizeof(raw);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &sz, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1)) {
        return;
    }
    if (raw.header.dwType != RIM_TYPEMOUSE) return;

    USHORT f = raw.data.mouse.usButtonFlags;
    if (f == 0) return; // Fast-path exit on pure mouse motion.

    UINT vk = 0;
    if (f & RI_MOUSE_MIDDLE_BUTTON_DOWN) vk = VK_MBUTTON;
    else if (f & RI_MOUSE_BUTTON_4_DOWN) vk = VK_XBUTTON1;
    else if (f & RI_MOUSE_BUTTON_5_DOWN) vk = VK_XBUTTON2;
    if (vk == 0) return;

    UINT mods = CurrentKeyboardMods();
    if (m_cfg.hotkeyScreenshotVk == vk && m_cfg.hotkeyScreenshotMods == mods) {
        DoScreenshot();
    } else if (m_cfg.hotkeyRegionVk == vk && m_cfg.hotkeyRegionMods == mods) {
        DoRegionScreenshot();
    } else if (m_cfg.hotkeyRecordVk == vk && m_cfg.hotkeyRecordMods == mods) {
        DoToggleRecord();
    } else if (m_recorder.IsRecording() && m_cfg.hotkeyBookmarkVk == vk && m_cfg.hotkeyBookmarkMods == mods) {
        DoAddBookmark();
    }
}

void TrayApp::ScheduleIdleTrim() {
    if (m_hwnd) {
        SetTimer(m_hwnd, IDT_IDLE_TRIM, 4000, nullptr);
    }
}

void TrayApp::UpdateTrayIcon() {
    bool rec = m_recorder.IsRecording();
    m_nid.hIcon = rec ? m_iconRec : m_iconIdle;
    wcscpy_s(m_nid.szTip, rec ? L"ZFrame - Recording..." : L"ZFrame - Ready");
    m_nid.uFlags = NIF_ICON | NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &m_nid);
}

void TrayApp::ToggleAutoStart() {
    bool desired = !m_cfg.startWithWindows;
    if (!AppConfig::SetStartupRegistry(desired)) {
        LogError(L"StartupRegistry", L"Failed to update Windows startup registry entry.");
        if (m_cfg.showNotification) {
            m_hud.ShowToast(ToastKind::Error, L"Startup update failed", L"Could not update registry entry.", 3200);
        }
        return;
    }
    m_cfg.startWithWindows = desired;
    if (m_cfg.showNotification) {
        m_hud.ShowToast(
            ToastKind::Success,
            m_cfg.startWithWindows ? L"Startup enabled" : L"Startup disabled",
            m_cfg.startWithWindows ? L"ZFrame will launch in the system tray" : L"Removed from Windows startup"
        );
    }
}

void TrayApp::DoScreenshot() {
    HMONITOR mon = GetCursorMonitor();
    m_hud.SetMonitor(mon);

    bool reuseRec = m_recorder.IsRecording() && !m_recorder.IsWindowCapture() &&
                    (m_recorder.GetCaptureMonitor() == mon);
    std::wstring sub = m_cfg.sortByAppFolder ? ResolveSubfolderForMonitor(mon) : L"";
    AppConfig shotCfg = m_cfg;
    shotCfg.outputDir = m_cfg.ResolveSaveDirectory(sub);

    ScreenshotResult r = reuseRec
        ? m_recorder.CaptureScreenshotDuringRecording(shotCfg)
        : TakeStandaloneScreenshot(shotCfg, L"", mon);

    if (r.ok) {
        if (m_cfg.showNotification) {
            const wchar_t* fmtStr = (m_cfg.screenshotFormat == ScreenshotFormat::PNG) ? L"PNG" : L"JPG";
            std::wstringstream ss;
            ss << r.width << L"x" << r.height << L"  -  " << fmtStr;
            if (!sub.empty()) ss << L"  -  " << sub;
            else if (m_cfg.copyToClipboard) ss << L"  -  Copied";
            m_hud.ShowToast(ToastKind::Success, L"Screenshot saved", ss.str());
        }
    } else {
        LogError(L"Screenshot", r.error, L"dir=" + shotCfg.outputDir);
        m_hud.ShowToast(ToastKind::Error, L"Screenshot failed", r.error, 3200);
    }
    ScheduleIdleTrim();
}

void TrayApp::DoRegionScreenshot() {
    if (m_regionBusy) return;
    HMONITOR mon = GetCursorMonitor();
    m_hud.SetMonitor(mon);

    std::wstring sub = m_cfg.sortByAppFolder ? ResolveSubfolderForMonitor(mon) : L"";
    AppConfig regCfg = m_cfg;
    regCfg.outputDir = m_cfg.ResolveSaveDirectory(sub);

    m_regionBusy = true;
    RegionCaptureResult r = RunRegionCapture(m_hInst, regCfg, mon);
    m_regionBusy = false;

    if (!r.cancelled) {
        if (r.ok) {
            if (m_cfg.showNotification) {
                std::wstringstream ss;
                ss << r.width << L"x" << r.height;
                if (r.copiedOnly) {
                    ss << L"  -  Copied to clipboard";
                    m_hud.ShowToast(ToastKind::Success, L"Region copied", ss.str());
                } else {
                    const wchar_t* fmtStr = (m_cfg.screenshotFormat == ScreenshotFormat::PNG) ? L"PNG" : L"JPG";
                    ss << L"  -  " << fmtStr;
                    if (!sub.empty()) ss << L"  -  " << sub;
                    else if (m_cfg.copyToClipboard) ss << L"  -  Copied";
                    m_hud.ShowToast(ToastKind::Success, L"Region saved", ss.str());
                }
            }
        } else {
            LogError(L"RegionScreenshot", r.error, L"dir=" + regCfg.outputDir);
            m_hud.ShowToast(ToastKind::Error, L"Region capture failed", r.error, 3200);
        }
    }
    ScheduleIdleTrim();
}

void TrayApp::DoAddBookmark() {
    double sec = 0.0;
    size_t count = 0;
    if (!m_recorder.AddBookmark(sec, count)) return;
    if (m_cfg.showNotification) {
        int totalTenths = static_cast<int>(sec * 10.0 + 0.5);
        int tenths = totalTenths % 10;
        int totalSec = totalTenths / 10;
        wchar_t buf[64]{};
        swprintf_s(buf, L"At %02d:%02d.%d", totalSec / 60, totalSec % 60, tenths);
        m_hud.ShowToast(ToastKind::Success, L"Bookmark #" + std::to_wstring(count), buf, 1400);
    }
}

void TrayApp::DoTrimLastRecording() {
    if (m_lastVideoPath.empty() || !FileExistsRegular(m_lastVideoPath)) {
        m_lastVideoPath.clear();
        m_lastBookmarks.clear();
        if (m_cfg.showNotification) {
            m_hud.ShowToast(ToastKind::Error, L"Recording not found", L"Last recording was moved or deleted.", 2800);
        }
        return;
    }
    m_trimmer.Open(m_hInst, m_iconBig, m_iconIdle, m_lastVideoPath, m_lastBookmarks);
}

void TrayApp::DoOpenClipTrimmer() {
    IFileOpenDialog* dlg = nullptr;
    std::wstring chosen;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        COMDLG_FILTERSPEC filt[] = { { L"MP4 Video (*.mp4)", L"*.mp4" } };
        dlg->SetFileTypes(1, filt);
        if (SUCCEEDED(dlg->Show(nullptr))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    chosen = path;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dlg->Release();
    }
    if (!chosen.empty()) {
        std::vector<double> marks = (chosen == m_lastVideoPath) ? m_lastBookmarks : std::vector<double>{};
        m_trimmer.Open(m_hInst, m_iconBig, m_iconIdle, chosen, marks);
    }
}

void TrayApp::DoToggleRecord() {
    if (m_recorder.IsRecording()) {
        UnregisterBookmarkHotkey();
        HMONITOR recMon = m_recorder.GetCaptureMonitor();
        RecordStats st = m_recorder.Stop();
        m_lastVideoPath = st.filePath;
        m_lastBookmarks = st.bookmarks;
        UpdateTrayIcon();
        m_hud.SetRecording(false);
        if (recMon) m_hud.SetMonitor(recMon);
        if (m_cfg.showNotification) {
            if (!st.workerError.empty()) {
                m_hud.ShowToast(ToastKind::Error, L"Recording finished with error", st.workerError, 3200);
            } else {
                unsigned long long totalSec = static_cast<unsigned long long>(st.durationSec);
                wchar_t timeBuf[32]{};
                swprintf_s(timeBuf, L"%02llu:%02llu", totalSec / 60ULL, totalSec % 60ULL);
                std::wstringstream ss;
                ss << timeBuf << L"  -  " << std::fixed << std::setprecision(1) << st.avgFps
                   << L" FPS  -  " << CodecShortName(st.actualCodec);
                if (!st.bookmarks.empty()) ss << L"  -  " << st.bookmarks.size() << L" mark(s)";
                m_hud.ShowToast(ToastKind::SavedVideo, L"Recording saved", ss.str(), 2400);
            }
        }

        bool openTrimmer = (m_cfg.afterRecording == AfterRecordingAction::AlwaysOpenTrimmer) ||
                           (m_cfg.afterRecording == AfterRecordingAction::OpenTrimmerIfBookmarked && !st.bookmarks.empty());
        if (openTrimmer && FileExistsRegular(m_lastVideoPath)) {
            m_trimmer.Open(m_hInst, m_iconBig, m_iconIdle, m_lastVideoPath, m_lastBookmarks);
        }
        ScheduleIdleTrim();
    } else {
        std::wstring err;
        if (m_recorder.Start(m_cfg, err)) {
            RegisterBookmarkHotkey();
            UpdateTrayIcon();
            m_hud.SetMonitor(m_recorder.GetCaptureMonitor());
            m_hud.SetRecording(true);
            if (m_cfg.showNotification) {
                std::wstringstream ss;
                ss << CodecShortName(m_recorder.GetActiveCodec()) << L"  -  ";
                if (m_cfg.captureTarget == CaptureTargetMode::WindowProcess && !m_cfg.targetProcessName.empty()) {
                    ss << m_cfg.targetProcessName;
                } else {
                    ss << m_recorder.GetOutputWidth() << L"x" << m_recorder.GetOutputHeight();
                }
                ss << L"  -  " << m_cfg.fps << L" FPS  -  " << m_recorder.GetActiveEncoderName();
                std::wstring sub = m_recorder.GetActiveSubfolder();
                if (!sub.empty()) ss << L"  -  " << sub;
                m_hud.ShowToast(ToastKind::Recording, L"Recording started", ss.str(), 1800);
            }
        } else {
            HMONITOR failMon = ResolveDisplayMonitor(m_cfg);
            m_hud.SetMonitor(failMon);
            UINT dispW = static_cast<UINT>(GetSystemMetrics(SM_CXSCREEN));
            UINT dispH = static_cast<UINT>(GetSystemMetrics(SM_CYSCREEN));
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (failMon && GetMonitorInfoW(failMon, &mi)) {
                dispW = static_cast<UINT>(mi.rcMonitor.right - mi.rcMonitor.left);
                dispH = static_cast<UINT>(mi.rcMonitor.bottom - mi.rcMonitor.top);
            }
            UINT outW = 0, outH = 0;
            m_cfg.ResolveOutputResolution(dispW, dispH, outW, outH);
            const wchar_t* targetName = (m_cfg.captureTarget == CaptureTargetMode::WindowProcess)
                ? m_cfg.targetProcessName.c_str()
                : (m_cfg.captureTarget == CaptureTargetMode::SpecificDisplay ? m_cfg.targetDisplayName.c_str() : L"ActiveDisplay");
            std::wstringstream ctx;
            ctx << L"gpu=" << (m_cfg.gpuAdapterId.empty() ? L"Auto" : m_cfg.gpuAdapterId)
                << L" target=" << targetName
                << L" backend=" << static_cast<int>(m_cfg.encoderBackend)
                << L" codec=" << CodecShortName(m_cfg.codec)
                << L" fps=" << m_cfg.fps
                << L" res=" << outW << L"x" << outH;
            LogError(L"RecordStart", err, ctx.str());
            m_hud.ShowToast(ToastKind::Error, L"Failed to start recording", err, 3200);
            ScheduleIdleTrim();
        }
    }
}

void TrayApp::OpenOutputFolder() {
    AppConfig::EnsureDirectoryExists(m_cfg.outputDir);
    std::wstring dir = AppConfig::NormalizeDirectoryPath(m_cfg.outputDir);
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void TrayApp::ShowContextMenu() {
    m_cfg.startWithWindows = AppConfig::GetStartupRegistry();
    m_menuDisplays = EnumerateDisplays();
    m_menuWindows = EnumerateCapturableWindows(false);

    HMENU menu = CreatePopupMenu();
    std::wstring hkShot   = AppConfig::FormatHotkey(m_cfg.hotkeyScreenshotMods, m_cfg.hotkeyScreenshotVk);
    std::wstring hkRegion = AppConfig::FormatHotkey(m_cfg.hotkeyRegionMods, m_cfg.hotkeyRegionVk);
    std::wstring hkRec    = AppConfig::FormatHotkey(m_cfg.hotkeyRecordMods, m_cfg.hotkeyRecordVk);

    std::wstring shotLabel   = L"Take Screenshot\t" + hkShot;
    std::wstring regionLabel = L"Capture Region\t" + hkRegion;
    std::wstring recLabel    = (m_recorder.IsRecording() ? L"Stop Recording\t" : L"Start Recording\t") + hkRec;

    AppendMenuW(menu, MF_STRING, IDM_SCREENSHOT, shotLabel.c_str());
    AppendMenuW(menu, MF_STRING, IDM_REGION_SHOT, regionLabel.c_str());
    AppendMenuW(menu, MF_STRING, IDM_RECORD, recLabel.c_str());

    HMENU targetMenu = CreatePopupMenu();
    AppendMenuW(targetMenu, MF_STRING | (m_cfg.captureTarget == CaptureTargetMode::FullScreen ? MF_CHECKED : 0),
                IDM_TARGET_FULL, L"Active Display (Follow Cursor)");
    size_t dispLimit = std::min<size_t>(m_menuDisplays.size(), 16);
    for (size_t i = 0; i < dispLimit; ++i) {
        const auto& d = m_menuDisplays[i];
        bool checked = (m_cfg.captureTarget == CaptureTargetMode::SpecificDisplay) &&
                       (m_cfg.targetDisplayName == d.deviceName);
        AppendMenuW(targetMenu, MF_STRING | (checked ? MF_CHECKED : 0),
                    IDM_TARGET_DISP_BASE + static_cast<UINT>(i), d.displayLabel.c_str());
    }
    if (!m_menuWindows.empty()) {
        AppendMenuW(targetMenu, MF_SEPARATOR, 0, nullptr);
        size_t limit = std::min<size_t>(m_menuWindows.size(), 25);
        for (size_t i = 0; i < limit; ++i) {
            const auto& w = m_menuWindows[i];
            bool checked = (m_cfg.captureTarget == CaptureTargetMode::WindowProcess) &&
                           ((m_cfg.targetHwnd && m_cfg.targetHwnd == w.hwnd) ||
                            (!m_cfg.targetHwnd && !m_cfg.targetProcessName.empty() && m_cfg.targetProcessName == w.processName &&
                             (m_cfg.targetWindowTitle.empty() || m_cfg.targetWindowTitle == w.title)));
            AppendMenuW(targetMenu, MF_STRING | (checked ? MF_CHECKED : 0),
                        IDM_TARGET_WIN_BASE + static_cast<UINT>(i), w.displayLabel.c_str());
        }
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(targetMenu), L"Record Target");

    bool lastExists = FileExistsRegular(m_lastVideoPath);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (lastExists ? MF_ENABLED : MF_GRAYED), IDM_TRIM_LAST, L"Trim Last Recording...");
    AppendMenuW(menu, MF_STRING, IDM_OPEN_TRIMMER, L"Open Clip Trimmer...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_DIR, L"Open Captures Folder");
    AppendMenuW(menu, MF_STRING, IDM_SETTINGS, L"Settings...");
    AppendMenuW(menu, MF_STRING | (m_cfg.startWithWindows ? MF_CHECKED : 0), IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(m_hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, m_hwnd, nullptr);
    PostMessageW(m_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void TrayApp::CloseSettingsWindow() {
    EndHotkeyCapture(true);
    if (m_settings) {
        DestroyWindow(m_settings);
        m_settings = nullptr;
    }
    m_gpus.clear(); m_gpus.shrink_to_fit();
    m_mics.clear(); m_mics.shrink_to_fit();
    m_windows.clear(); m_windows.shrink_to_fit();
    m_displays.clear(); m_displays.shrink_to_fit();
    ScheduleIdleTrim();
}

void TrayApp::PopulateDisplayCombo() {
    if (!m_settings) return;
    HWND cb = GetDlgItem(m_settings, IDC_WINDOW_COMBO);
    if (!cb) return;

    m_displays = EnumerateDisplays();
    SendMessageW(cb, CB_RESETCONTENT, 0, 0);

    int sel = -1;
    for (size_t i = 0; i < m_displays.size(); ++i) {
        SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m_displays[i].displayLabel.c_str()));
        if (sel < 0 && !m_cfg.targetDisplayName.empty() && m_displays[i].deviceName == m_cfg.targetDisplayName) {
            sel = static_cast<int>(i);
        }
    }
    if (sel < 0 && !m_displays.empty()) sel = 0;
    if (sel >= 0) SendMessageW(cb, CB_SETCURSEL, sel, 0);
}

void TrayApp::PopulateWindowCombo() {
    if (!m_settings) return;
    HWND cbWin = GetDlgItem(m_settings, IDC_WINDOW_COMBO);
    if (!cbWin) return;

    m_windows = EnumerateCapturableWindows(false);
    SendMessageW(cbWin, CB_RESETCONTENT, 0, 0);

    int sel = -1;
    for (size_t i = 0; i < m_windows.size(); ++i) {
        SendMessageW(cbWin, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m_windows[i].displayLabel.c_str()));
        if (sel < 0) {
            if (m_cfg.targetHwnd && m_windows[i].hwnd == m_cfg.targetHwnd) {
                sel = static_cast<int>(i);
            } else if (!m_cfg.targetProcessName.empty() && m_windows[i].processName == m_cfg.targetProcessName &&
                       (m_cfg.targetWindowTitle.empty() || m_windows[i].title == m_cfg.targetWindowTitle)) {
                sel = static_cast<int>(i);
            }
        }
    }
    if (sel < 0 && !m_windows.empty()) sel = 0;
    if (sel >= 0) SendMessageW(cbWin, CB_SETCURSEL, sel, 0);
}

void TrayApp::UpdateTargetControls() {
    if (!m_settings) return;
    int sel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_TARGET_MODE, CB_GETCURSEL, 0, 0));
    bool isWin = (sel == static_cast<int>(CaptureTargetMode::WindowProcess));
    bool isDisp = (sel == static_cast<int>(CaptureTargetMode::SpecificDisplay));
    SetDlgItemTextW(m_settings, IDC_TARGET_LABEL, isDisp ? L"Display:" : L"Window:");
    if (isWin) PopulateWindowCombo();
    else if (isDisp) PopulateDisplayCombo();
    else SendDlgItemMessageW(m_settings, IDC_WINDOW_COMBO, CB_RESETCONTENT, 0, 0);
    EnableWindow(GetDlgItem(m_settings, IDC_WINDOW_COMBO), (isWin || isDisp) ? TRUE : FALSE);
    EnableWindow(GetDlgItem(m_settings, IDC_WINDOW_REFRESH), (isWin || isDisp) ? TRUE : FALSE);
}

void TrayApp::GetPreviewDisplaySize(UINT& outW, UINT& outH) const {
    outW = static_cast<UINT>(GetSystemMetrics(SM_CXSCREEN));
    outH = static_cast<UINT>(GetSystemMetrics(SM_CYSCREEN));
    if (!m_settings) return;
    int tSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_TARGET_MODE, CB_GETCURSEL, 0, 0));
    if (tSel == static_cast<int>(CaptureTargetMode::SpecificDisplay)) {
        int dSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_WINDOW_COMBO, CB_GETCURSEL, 0, 0));
        if (dSel >= 0 && dSel < static_cast<int>(m_displays.size())) {
            outW = m_displays[dSel].width;
            outH = m_displays[dSel].height;
        }
    }
}

void TrayApp::UpdateResolutionControls() {
    if (!m_settings) return;
    int sel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_RES_COMBO, CB_GETCURSEL, 0, 0));
    auto mode = static_cast<ResolutionMode>(std::clamp(sel, 0, 5));
    bool isCustom = (mode == ResolutionMode::Custom);

    UINT dispW = 0, dispH = 0;
    GetPreviewDisplaySize(dispW, dispH);
    if (!isCustom) {
        AppConfig tmp = m_cfg;
        tmp.resolutionMode = mode;
        UINT rw = 0, rh = 0;
        tmp.ResolveOutputResolution(dispW, dispH, rw, rh);
        SetDlgItemInt(m_settings, IDC_RES_W, rw, FALSE);
        SetDlgItemInt(m_settings, IDC_RES_H, rh, FALSE);
    } else {
        SetDlgItemInt(m_settings, IDC_RES_W, static_cast<UINT>(m_cfg.customWidth), FALSE);
        SetDlgItemInt(m_settings, IDC_RES_H, static_cast<UINT>(m_cfg.customHeight), FALSE);
    }
    EnableWindow(GetDlgItem(m_settings, IDC_RES_W), isCustom ? TRUE : FALSE);
    EnableWindow(GetDlgItem(m_settings, IDC_RES_H), isCustom ? TRUE : FALSE);
}

void TrayApp::UpdateRateControlControls() {
    if (!m_settings) return;
    int rcSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_RC_COMBO, CB_GETCURSEL, 0, 0));
    bool isCqp = (rcSel == static_cast<int>(RateControl::CQP));
    EnableWindow(GetDlgItem(m_settings, IDC_CQP_EDIT), isCqp ? TRUE : FALSE);
    EnableWindow(GetDlgItem(m_settings, IDC_BITRATE_EDIT), isCqp ? FALSE : TRUE);
}

void TrayApp::UpdateSizeEstimate() {
    if (!m_settings || m_initSettings) return;
    AppConfig tmp = m_cfg;
    tmp.codec = static_cast<VideoCodec>(std::clamp(
        static_cast<int>(SendDlgItemMessageW(m_settings, IDC_CODEC_COMBO, CB_GETCURSEL, 0, 0)), 0, 2));
    int fpsSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_FPS_COMBO, CB_GETCURSEL, 0, 0));
    tmp.fps = (fpsSel == 0) ? 120 : (fpsSel == 1 ? 60 : 30);
    tmp.resolutionMode = static_cast<ResolutionMode>(std::clamp(
        static_cast<int>(SendDlgItemMessageW(m_settings, IDC_RES_COMBO, CB_GETCURSEL, 0, 0)), 0, 5));
    if (tmp.resolutionMode == ResolutionMode::Custom) {
        int cw = static_cast<int>(GetDlgItemInt(m_settings, IDC_RES_W, nullptr, FALSE));
        int ch = static_cast<int>(GetDlgItemInt(m_settings, IDC_RES_H, nullptr, FALSE));
        if (cw >= 320) tmp.customWidth = cw;
        if (ch >= 240) tmp.customHeight = ch;
    }
    tmp.rateControl = static_cast<RateControl>(std::clamp(
        static_cast<int>(SendDlgItemMessageW(m_settings, IDC_RC_COMBO, CB_GETCURSEL, 0, 0)), 0, 1));
    int cqp = static_cast<int>(GetDlgItemInt(m_settings, IDC_CQP_EDIT, nullptr, FALSE));
    if (cqp >= 10 && cqp <= 40) tmp.cqp = cqp;
    int mbps = static_cast<int>(GetDlgItemInt(m_settings, IDC_BITRATE_EDIT, nullptr, FALSE));
    if (mbps >= 5 && mbps <= 200) tmp.bitrateMbps = mbps;
    tmp.preset = static_cast<NvencPreset>(std::clamp(
        static_cast<int>(SendDlgItemMessageW(m_settings, IDC_PRESET_COMBO, CB_GETCURSEL, 0, 0)), 0, 2));
    tmp.captureSystemAudio = (SendDlgItemMessageW(m_settings, IDC_SYS_AUDIO, BM_GETCHECK, 0, 0) == BST_CHECKED);
    tmp.captureMic = (SendDlgItemMessageW(m_settings, IDC_MIC_ENABLE, BM_GETCHECK, 0, 0) == BST_CHECKED);

    UINT dispW = 0, dispH = 0;
    GetPreviewDisplaySize(dispW, dispH);
    SetDlgItemTextW(m_settings, IDC_SIZE_EST, tmp.EstimateSizeText(dispW, dispH).c_str());
}

void TrayApp::UpdateHotkeyButtonLabels() {
    if (!m_settings) return;
    auto setLabel = [&](int id, int slot, UINT mods, UINT vk) {
        std::wstring txt = (m_capturingSlot == slot)
            ? L"Press key... (Esc)"
            : AppConfig::FormatHotkey(mods, vk);
        SetDlgItemTextW(m_settings, id, txt.c_str());
    };
    setLabel(IDC_HK_SHOT_BTN,     0, m_pendingShotMods, m_pendingShotVk);
    setLabel(IDC_HK_REGION_BTN,   1, m_pendingRegMods,  m_pendingRegVk);
    setLabel(IDC_HK_REC_BTN,      2, m_pendingRecMods,  m_pendingRecVk);
    setLabel(IDC_HK_BOOKMARK_BTN, 3, m_pendingBmMods,   m_pendingBmVk);
}

void TrayApp::BeginHotkeyCapture(int slot) {
    if (m_capturingSlot == slot) {
        EndHotkeyCapture(true);
        return;
    }
    EndHotkeyCapture(false);
    UnregisterHotkeys();
    m_capturingSlot = slot;
    m_heldMods = 0;
    UpdateRawMouseRegistration();
    UpdateHotkeyButtonLabels();
    m_kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, HotkeyHookProc, m_hInst, 0);
    m_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHotkeyHookProc, m_hInst, 0);
}

void TrayApp::EndHotkeyCapture(bool restoreHotkeys) {
    if (m_kbHook) {
        UnhookWindowsHookEx(m_kbHook);
        m_kbHook = nullptr;
    }
    if (m_mouseHook) {
        UnhookWindowsHookEx(m_mouseHook);
        m_mouseHook = nullptr;
    }
    m_capturingSlot = -1;
    m_heldMods = 0;
    UpdateHotkeyButtonLabels();
    if (restoreHotkeys && m_hwnd) {
        RegisterHotkeys();
    }
}

void TrayApp::ApplyCapturedHotkey(int slot, UINT mods, UINT vk) {
    if (vk != 0) {
        if (slot != 0 && m_pendingShotVk == vk && m_pendingShotMods == mods) { m_pendingShotMods = 0; m_pendingShotVk = 0; }
        if (slot != 1 && m_pendingRegVk  == vk && m_pendingRegMods  == mods) { m_pendingRegMods  = 0; m_pendingRegVk  = 0; }
        if (slot != 2 && m_pendingRecVk  == vk && m_pendingRecMods  == mods) { m_pendingRecMods  = 0; m_pendingRecVk  = 0; }
        if (slot != 3 && m_pendingBmVk   == vk && m_pendingBmMods   == mods) { m_pendingBmMods   = 0; m_pendingBmVk   = 0; }
    }

    if (slot == 0) { m_pendingShotMods = mods; m_pendingShotVk = vk; }
    else if (slot == 1) { m_pendingRegMods = mods; m_pendingRegVk = vk; }
    else if (slot == 2) { m_pendingRecMods = mods; m_pendingRecVk = vk; }
    else if (slot == 3) { m_pendingBmMods  = mods; m_pendingBmVk  = vk; }
}

LRESULT CALLBACK TrayApp::HotkeyHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && g_app && g_app->m_capturingSlot >= 0) {
        auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
        int btnId = (g_app->m_capturingSlot == 0) ? IDC_HK_SHOT_BTN :
                    (g_app->m_capturingSlot == 1) ? IDC_HK_REGION_BTN :
                    (g_app->m_capturingSlot == 2) ? IDC_HK_REC_BTN : IDC_HK_BOOKMARK_BTN;

        if (wp == WM_KEYUP || wp == WM_SYSKEYUP) {
            if (UINT bit = ModifierBitForVk(kb->vkCode)) {
                g_app->m_heldMods &= ~bit;
                if (g_app->m_settings) {
                    SetDlgItemTextW(g_app->m_settings, btnId, FormatModifierPreview(g_app->m_heldMods).c_str());
                }
            }
            return CallNextHookEx(nullptr, nCode, wp, lp);
        }

        if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) {
            if (UINT bit = ModifierBitForVk(kb->vkCode)) {
                g_app->m_heldMods |= bit;
                if (g_app->m_settings) {
                    SetDlgItemTextW(g_app->m_settings, btnId, FormatModifierPreview(g_app->m_heldMods).c_str());
                }
                return 1;
            }

            DWORD vk = kb->vkCode;
            UINT mods = g_app->m_heldMods | CurrentKeyboardMods() | ((kb->flags & LLKHF_ALTDOWN) ? MOD_ALT : 0u);
            LPARAM packed = static_cast<LPARAM>((mods & 0xFFFFu) | ((vk & 0xFFFFu) << 16));
            PostMessageW(g_app->m_hwnd, WM_HOTKEY_CAPTURED, static_cast<WPARAM>(g_app->m_capturingSlot), packed);
            return 1;
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

LRESULT CALLBACK TrayApp::MouseHotkeyHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && g_app && g_app->m_capturingSlot >= 0) {
        auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lp);
        UINT vk = 0;
        if (wp == WM_MBUTTONDOWN) {
            vk = VK_MBUTTON;
        } else if (wp == WM_XBUTTONDOWN) {
            WORD xBtn = HIWORD(ms->mouseData);
            if (xBtn == XBUTTON1) vk = VK_XBUTTON1;
            else if (xBtn == XBUTTON2) vk = VK_XBUTTON2;
        }
        if (vk != 0) {
            UINT mods = g_app->m_heldMods | CurrentKeyboardMods();
            LPARAM packed = static_cast<LPARAM>((mods & 0xFFFFu) | ((vk & 0xFFFFu) << 16));
            PostMessageW(g_app->m_hwnd, WM_HOTKEY_CAPTURED, static_cast<WPARAM>(g_app->m_capturingSlot), packed);
            return 1;
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void TrayApp::ShowSettingsWindow() {
    if (m_settings) {
        SetForegroundWindow(m_settings);
        return;
    }

    m_cfg.startWithWindows = AppConfig::GetStartupRegistry();
    m_mics = AudioMixer::EnumerateMicDevices();
    m_gpus = EnumerateGpuAdapters();
    GpuAdapterInfo autoGpu = ResolveEncodeGpu(L"", m_gpus);

    m_pendingShotMods = m_cfg.hotkeyScreenshotMods;
    m_pendingShotVk   = m_cfg.hotkeyScreenshotVk;
    m_pendingRegMods  = m_cfg.hotkeyRegionMods;
    m_pendingRegVk    = m_cfg.hotkeyRegionVk;
    m_pendingRecMods  = m_cfg.hotkeyRecordMods;
    m_pendingRecVk    = m_cfg.hotkeyRecordVk;
    m_pendingBmMods   = m_cfg.hotkeyBookmarkMods;
    m_pendingBmVk     = m_cfg.hotkeyBookmarkVk;

    m_initSettings = true;
    const int W = 508, H = 774;
    m_settings = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"ZFrameSettingsClass",
        L"ZFrame Settings",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, W, H,
        nullptr, nullptr, m_hInst, nullptr
    );
    if (!m_settings) {
        m_initSettings = false;
        return;
    }

    if (m_iconBig)  SendMessageW(m_settings, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(m_iconBig));
    if (m_iconIdle) SendMessageW(m_settings, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(m_iconIdle));

    UINT dpi = GetDpiForWindow(m_settings);
    if (m_uiFont) DeleteObject(m_uiFont);
    if (m_smallFont) DeleteObject(m_smallFont);
    m_uiFont = CreateFontW(-MulDiv(13, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    m_smallFont = CreateFontW(-MulDiv(11, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    auto make = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id, HFONT font = nullptr) -> HWND {
        HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                 S(m_settings, x), S(m_settings, y), S(m_settings, w), S(m_settings, h),
                                 m_settings, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : m_uiFont), TRUE);
        return c;
    };

    // Output directory
    make(L"STATIC", L"Output Folder:", 0, 16, 17, 108, 20, -1);
    make(L"EDIT", m_cfg.outputDir.c_str(), WS_BORDER | ES_AUTOHSCROLL, 128, 14, 282, 24, IDC_DIR_EDIT);
    make(L"BUTTON", L"Browse...", BS_PUSHBUTTON, 418, 14, 68, 24, IDC_DIR_BROWSE);

    // Record Target & Window / Display selector
    make(L"STATIC", L"Capture Target:", 0, 16, 51, 108, 20, -1);
    HWND cbTarget = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 48, 358, 120, IDC_TARGET_MODE);
    SendMessageW(cbTarget, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Active Display (Follow Cursor)"));
    SendMessageW(cbTarget, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Specific Window / Process (WGC)"));
    SendMessageW(cbTarget, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Specific Display"));
    SendMessageW(cbTarget, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.captureTarget), 0);

    make(L"STATIC", L"Window:", 0, 16, 85, 108, 20, IDC_TARGET_LABEL);
    make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 82, 282, 220, IDC_WINDOW_COMBO);
    make(L"BUTTON", L"Refresh", BS_PUSHBUTTON, 418, 82, 68, 24, IDC_WINDOW_REFRESH);
    UpdateTargetControls();

    // GPU selector
    make(L"STATIC", L"GPU:", 0, 16, 119, 108, 20, -1);
    HWND cbGpu = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 116, 358, 160, IDC_GPU_COMBO);
    std::wstring autoLabel = autoGpu.name.empty() ? L"Auto (Recommended)" : (L"Auto (" + autoGpu.name + L")");
    SendMessageW(cbGpu, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(autoLabel.c_str()));
    int gpuSel = 0;
    for (size_t i = 0; i < m_gpus.size(); ++i) {
        SendMessageW(cbGpu, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m_gpus[i].displayLabel.c_str()));
        if (!m_cfg.gpuAdapterId.empty() && m_gpus[i].id == m_cfg.gpuAdapterId) {
            gpuSel = static_cast<int>(i + 1);
        }
    }
    SendMessageW(cbGpu, CB_SETCURSEL, gpuSel, 0);

    // Hardware Encoder backend
    make(L"STATIC", L"Encoder:", 0, 16, 153, 108, 20, -1);
    HWND cbEnc = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 150, 358, 120, IDC_ENC_COMBO);
    SendMessageW(cbEnc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Auto (NVIDIA NVENC / Intel QSV / AMD AMF)"));
    SendMessageW(cbEnc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"NVIDIA NVENC (Direct Zero-Copy)"));
    SendMessageW(cbEnc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Universal GPU (Intel / AMD / Media Foundation)"));
    SendMessageW(cbEnc, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.encoderBackend), 0);

    // Codec & FPS
    make(L"STATIC", L"Codec:", 0, 16, 187, 108, 20, -1);
    HWND cbCodec = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 184, 226, 120, IDC_CODEC_COMBO);
    SendMessageW(cbCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"HEVC (H.265) - Recommended"));
    SendMessageW(cbCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"AV1 (RTX 40/50 / Arc / RX 7000+)"));
    SendMessageW(cbCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"H.264 (Best Compatibility)"));
    SendMessageW(cbCodec, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.codec), 0);

    make(L"STATIC", L"FPS:", 0, 364, 187, 32, 20, -1);
    HWND cbFps = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 400, 184, 86, 100, IDC_FPS_COMBO);
    SendMessageW(cbFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"120"));
    SendMessageW(cbFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60"));
    SendMessageW(cbFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"30"));
    SendMessageW(cbFps, CB_SETCURSEL, m_cfg.fps == 120 ? 0 : (m_cfg.fps == 60 ? 1 : 2), 0);

    // Resolution
    make(L"STATIC", L"Resolution:", 0, 16, 221, 108, 20, -1);
    HWND cbRes = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 218, 226, 160, IDC_RES_COMBO);
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Native Display / Window"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"3840 x 2160 (4K)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"2560 x 1440 (1440p)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1920 x 1080 (1080p)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1280 x 720 (720p)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Custom"));
    SendMessageW(cbRes, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.resolutionMode), 0);

    make(L"EDIT", std::to_wstring(m_cfg.customWidth).c_str(), WS_BORDER | ES_NUMBER, 364, 218, 52, 24, IDC_RES_W);
    make(L"STATIC", L"x", SS_CENTER, 418, 221, 14, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.customHeight).c_str(), WS_BORDER | ES_NUMBER, 434, 218, 52, 24, IDC_RES_H);
    UpdateResolutionControls();

    // Rate Control
    make(L"STATIC", L"Rate Control:", 0, 16, 255, 108, 20, -1);
    HWND cbRc = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 252, 86, 80, IDC_RC_COMBO);
    SendMessageW(cbRc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"CQP"));
    SendMessageW(cbRc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"VBR"));
    SendMessageW(cbRc, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.rateControl), 0);

    make(L"STATIC", L"CQP:", 0, 228, 255, 36, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.cqp).c_str(), WS_BORDER | ES_NUMBER, 268, 252, 48, 24, IDC_CQP_EDIT);

    make(L"STATIC", L"Mbps:", 0, 332, 255, 44, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.bitrateMbps).c_str(), WS_BORDER | ES_NUMBER, 380, 252, 56, 24, IDC_BITRATE_EDIT);
    UpdateRateControlControls();

    // Preset
    make(L"STATIC", L"Preset:", 0, 16, 289, 108, 20, -1);
    HWND cbPreset = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 286, 244, 100, IDC_PRESET_COMBO);
    SendMessageW(cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"P2 - Fast"));
    SendMessageW(cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"P4 - Balanced (Recommended)"));
    SendMessageW(cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"P5 - High Quality"));
    SendMessageW(cbPreset, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.preset), 0);

    // Live estimated output file size
    make(L"STATIC", L"", 0, 16, 317, 470, 18, IDC_SIZE_EST, m_smallFont);

    // Audio
    HWND chkSys = make(L"BUTTON", L"Capture System / Game Audio (WASAPI Loopback)", BS_AUTOCHECKBOX, 16, 344, 420, 22, IDC_SYS_AUDIO);
    SendMessageW(chkSys, BM_SETCHECK, m_cfg.captureSystemAudio ? BST_CHECKED : BST_UNCHECKED, 0);

    HWND chkMic = make(L"BUTTON", L"Capture Microphone", BS_AUTOCHECKBOX, 16, 372, 210, 22, IDC_MIC_ENABLE);
    SendMessageW(chkMic, BM_SETCHECK, m_cfg.captureMic ? BST_CHECKED : BST_UNCHECKED, 0);

    make(L"STATIC", L"Mic Volume (%):", 0, 284, 374, 120, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.micVolumePct).c_str(), WS_BORDER | ES_NUMBER, 414, 371, 72, 24, IDC_MIC_VOL);

    make(L"STATIC", L"Microphone:", 0, 16, 407, 108, 20, -1);
    HWND cbMic = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 404, 358, 160, IDC_MIC_COMBO);
    SendMessageW(cbMic, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Windows Default"));
    int micSel = 0;
    for (size_t i = 0; i < m_mics.size(); ++i) {
        SendMessageW(cbMic, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m_mics[i].friendlyName.c_str()));
        if (!m_cfg.micDeviceId.empty() && m_mics[i].id == m_cfg.micDeviceId) {
            micSel = static_cast<int>(i + 1);
        }
    }
    SendMessageW(cbMic, CB_SETCURSEL, micSel, 0);

    // Screenshot options
    make(L"STATIC", L"Image Format:", 0, 16, 443, 108, 20, -1);
    HWND cbFmt = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 440, 144, 80, IDC_SHOT_FMT);
    SendMessageW(cbFmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"PNG (Lossless)"));
    SendMessageW(cbFmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"JPEG (95%)"));
    SendMessageW(cbFmt, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.screenshotFormat), 0);

    HWND chkClip = make(L"BUTTON", L"Copy to Clipboard", BS_AUTOCHECKBOX, 292, 442, 180, 22, IDC_SHOT_CLIP);
    SendMessageW(chkClip, BM_SETCHECK, m_cfg.copyToClipboard ? BST_CHECKED : BST_UNCHECKED, 0);

    // After Recording action
    make(L"STATIC", L"After Recording:", 0, 16, 477, 108, 20, -1);
    HWND cbAfter = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 474, 358, 120, IDC_AFTER_REC);
    SendMessageW(cbAfter, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Do nothing (open from Tray)"));
    SendMessageW(cbAfter, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Open Clip Trimmer if Bookmarked"));
    SendMessageW(cbAfter, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Always open Clip Trimmer"));
    SendMessageW(cbAfter, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.afterRecording), 0);

    // 2x2 Press-to-bind hotkeys
    make(L"STATIC", L"Hotkeys (click to bind key or Mouse 4/5/Mid — Backspace clears, Esc cancels):", 0, 16, 510, 470, 18, -1, m_smallFont);
    make(L"STATIC", L"Full Screenshot", 0, 16, 530, 228, 16, -1, m_smallFont);
    make(L"STATIC", L"Region Screenshot", 0, 258, 530, 228, 16, -1, m_smallFont);
    make(L"BUTTON", L"", BS_PUSHBUTTON, 16, 548, 228, 26, IDC_HK_SHOT_BTN);
    make(L"BUTTON", L"", BS_PUSHBUTTON, 258, 548, 228, 26, IDC_HK_REGION_BTN);

    make(L"STATIC", L"Start / Stop Record", 0, 16, 582, 228, 16, -1, m_smallFont);
    make(L"STATIC", L"Add Bookmark (only while recording)", 0, 258, 582, 228, 16, -1, m_smallFont);
    make(L"BUTTON", L"", BS_PUSHBUTTON, 16, 600, 228, 26, IDC_HK_REC_BTN);
    make(L"BUTTON", L"", BS_PUSHBUTTON, 258, 600, 228, 26, IDC_HK_BOOKMARK_BTN);
    UpdateHotkeyButtonLabels();

    // Misc
    HWND chkSort = make(L"BUTTON", L"Sort captures into app / game subfolders (Desktop, Game Name)", BS_AUTOCHECKBOX, 16, 638, 460, 22, IDC_SORT_FOLDER);
    SendMessageW(chkSort, BM_SETCHECK, m_cfg.sortByAppFolder ? BST_CHECKED : BST_UNCHECKED, 0);

    HWND chkToast = make(L"BUTTON", L"Show floating notifications (excluded from capture)", BS_AUTOCHECKBOX, 16, 666, 390, 22, IDC_TOAST);
    SendMessageW(chkToast, BM_SETCHECK, m_cfg.showNotification ? BST_CHECKED : BST_UNCHECKED, 0);

    HWND chkAuto = make(L"BUTTON", L"Start with Windows (minimized to system tray)", BS_AUTOCHECKBOX, 16, 694, 390, 22, IDC_AUTOSTART);
    SendMessageW(chkAuto, BM_SETCHECK, m_cfg.startWithWindows ? BST_CHECKED : BST_UNCHECKED, 0);

    make(L"BUTTON", L"Save", BS_DEFPUSHBUTTON, 284, 728, 96, 30, IDC_SAVE_BTN);
    make(L"BUTTON", L"Close", BS_PUSHBUTTON, 390, 728, 96, 30, IDC_CANCEL_BTN);

    m_initSettings = false;
    UpdateSizeEstimate();

    RECT wr{ 0, 0, S(m_settings, W), S(m_settings, H) };
    AdjustWindowRectEx(&wr, GetWindowLongW(m_settings, GWL_STYLE), FALSE, GetWindowLongW(m_settings, GWL_EXSTYLE));
    int rw = wr.right - wr.left, rh = wr.bottom - wr.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - rw) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - rh) / 2;
    SetWindowPos(m_settings, HWND_TOP, sx, sy, rw, rh, SWP_SHOWWINDOW);
}

void TrayApp::SaveSettingsFromUI() {
    if (!m_settings) return;
    EndHotkeyCapture(false);

    wchar_t buf[1024]{};
    GetDlgItemTextW(m_settings, IDC_DIR_EDIT, buf, 1024);
    std::wstring normDir = AppConfig::NormalizeDirectoryPath(buf);
    std::wstring dirErr;
    if (!AppConfig::TestDirectoryWritable(normDir, dirErr)) {
        LogError(L"OutputDir", dirErr, normDir);
        MessageBoxW(m_settings, dirErr.c_str(), L"ZFrame - Output Folder", MB_ICONWARNING | MB_OK);
        SetDlgItemTextW(m_settings, IDC_DIR_EDIT, normDir.c_str());
        SetFocus(GetDlgItem(m_settings, IDC_DIR_EDIT));
        RegisterHotkeys();
        return;
    }
    m_cfg.outputDir = normDir;

    int targetSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_TARGET_MODE, CB_GETCURSEL, 0, 0));
    m_cfg.captureTarget = static_cast<CaptureTargetMode>(std::clamp(targetSel, 0, 2));
    if (m_cfg.captureTarget == CaptureTargetMode::WindowProcess) {
        int winSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_WINDOW_COMBO, CB_GETCURSEL, 0, 0));
        if (winSel >= 0 && winSel < static_cast<int>(m_windows.size())) {
            m_cfg.targetHwnd = m_windows[winSel].hwnd;
            m_cfg.targetProcessName = m_windows[winSel].processName;
            m_cfg.targetWindowTitle = m_windows[winSel].title;
        }
    } else if (m_cfg.captureTarget == CaptureTargetMode::SpecificDisplay) {
        m_cfg.targetHwnd = nullptr;
        int dSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_WINDOW_COMBO, CB_GETCURSEL, 0, 0));
        if (dSel >= 0 && dSel < static_cast<int>(m_displays.size())) {
            m_cfg.targetDisplayName = m_displays[dSel].deviceName;
        }
    } else {
        m_cfg.targetHwnd = nullptr;
    }

    int gpuSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_GPU_COMBO, CB_GETCURSEL, 0, 0));
    if (gpuSel <= 0 || gpuSel - 1 >= static_cast<int>(m_gpus.size())) {
        m_cfg.gpuAdapterId.clear();
    } else {
        m_cfg.gpuAdapterId = m_gpus[gpuSel - 1].id;
    }

    m_cfg.encoderBackend = static_cast<EncoderBackend>(std::clamp(
        static_cast<int>(SendDlgItemMessageW(m_settings, IDC_ENC_COMBO, CB_GETCURSEL, 0, 0)), 0, 2));
    m_cfg.codec = static_cast<VideoCodec>(SendDlgItemMessageW(m_settings, IDC_CODEC_COMBO, CB_GETCURSEL, 0, 0));
    int fpsSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_FPS_COMBO, CB_GETCURSEL, 0, 0));
    m_cfg.fps = (fpsSel == 0) ? 120 : (fpsSel == 1 ? 60 : 30);

    int resSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_RES_COMBO, CB_GETCURSEL, 0, 0));
    m_cfg.resolutionMode = static_cast<ResolutionMode>(std::clamp(resSel, 0, 5));
    if (m_cfg.resolutionMode == ResolutionMode::Custom) {
        int cw = static_cast<int>(GetDlgItemInt(m_settings, IDC_RES_W, nullptr, FALSE));
        int ch = static_cast<int>(GetDlgItemInt(m_settings, IDC_RES_H, nullptr, FALSE));
        m_cfg.customWidth  = static_cast<int>(std::clamp(cw, 320, 7680) & ~1);
        m_cfg.customHeight = static_cast<int>(std::clamp(ch, 240, 4320) & ~1);
    }

    m_cfg.rateControl = static_cast<RateControl>(SendDlgItemMessageW(m_settings, IDC_RC_COMBO, CB_GETCURSEL, 0, 0));
    m_cfg.cqp = std::clamp(static_cast<int>(GetDlgItemInt(m_settings, IDC_CQP_EDIT, nullptr, FALSE)), 10, 40);
    m_cfg.bitrateMbps = std::clamp(static_cast<int>(GetDlgItemInt(m_settings, IDC_BITRATE_EDIT, nullptr, FALSE)), 5, 200);
    m_cfg.preset = static_cast<NvencPreset>(SendDlgItemMessageW(m_settings, IDC_PRESET_COMBO, CB_GETCURSEL, 0, 0));

    m_cfg.captureSystemAudio = (SendDlgItemMessageW(m_settings, IDC_SYS_AUDIO, BM_GETCHECK, 0, 0) == BST_CHECKED);
    m_cfg.captureMic = (SendDlgItemMessageW(m_settings, IDC_MIC_ENABLE, BM_GETCHECK, 0, 0) == BST_CHECKED);
    m_cfg.micVolumePct = std::clamp(static_cast<int>(GetDlgItemInt(m_settings, IDC_MIC_VOL, nullptr, FALSE)), 0, 200);

    int micSel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_MIC_COMBO, CB_GETCURSEL, 0, 0));
    if (micSel <= 0 || micSel - 1 >= static_cast<int>(m_mics.size())) {
        m_cfg.micDeviceId.clear();
    } else {
        m_cfg.micDeviceId = m_mics[micSel - 1].id;
    }

    m_cfg.screenshotFormat = static_cast<ScreenshotFormat>(SendDlgItemMessageW(m_settings, IDC_SHOT_FMT, CB_GETCURSEL, 0, 0));
    m_cfg.copyToClipboard = (SendDlgItemMessageW(m_settings, IDC_SHOT_CLIP, BM_GETCHECK, 0, 0) == BST_CHECKED);
    m_cfg.afterRecording = static_cast<AfterRecordingAction>(std::clamp(
        static_cast<int>(SendDlgItemMessageW(m_settings, IDC_AFTER_REC, CB_GETCURSEL, 0, 0)), 0, 2));
    m_cfg.sortByAppFolder = (SendDlgItemMessageW(m_settings, IDC_SORT_FOLDER, BM_GETCHECK, 0, 0) == BST_CHECKED);
    m_cfg.showNotification = (SendDlgItemMessageW(m_settings, IDC_TOAST, BM_GETCHECK, 0, 0) == BST_CHECKED);
    m_cfg.startWithWindows = (SendDlgItemMessageW(m_settings, IDC_AUTOSTART, BM_GETCHECK, 0, 0) == BST_CHECKED);

    m_cfg.hotkeyScreenshotMods = m_pendingShotMods;
    m_cfg.hotkeyScreenshotVk   = m_pendingShotVk;
    m_cfg.hotkeyRegionMods     = m_pendingRegMods;
    m_cfg.hotkeyRegionVk       = m_pendingRegVk;
    m_cfg.hotkeyRecordMods     = m_pendingRecMods;
    m_cfg.hotkeyRecordVk       = m_pendingRecVk;
    m_cfg.hotkeyBookmarkMods   = m_pendingBmMods;
    m_cfg.hotkeyBookmarkVk     = m_pendingBmVk;

    m_cfg.Save();
    CloseSettingsWindow();
    m_hud.ShowToast(ToastKind::Success, L"Settings saved", L"Changes take effect immediately.");
}

LRESULT CALLBACK TrayApp::MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_app) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_INPUT:
        g_app->HandleRawMouseInput(lp);
        return 0;

    case WM_HOTKEY:
        if (wp == HOTKEY_SCREENSHOT) g_app->DoScreenshot();
        else if (wp == HOTKEY_REGION) g_app->DoRegionScreenshot();
        else if (wp == HOTKEY_RECORD) g_app->DoToggleRecord();
        else if (wp == HOTKEY_BOOKMARK) g_app->DoAddBookmark();
        return 0;

    case WM_HOTKEY_CAPTURED: {
        int slot = static_cast<int>(wp);
        UINT mods = static_cast<UINT>(lp & 0xFFFFu);
        UINT vk   = static_cast<UINT>((lp >> 16) & 0xFFFFu);
        if (vk == VK_ESCAPE && mods == 0) {
            g_app->EndHotkeyCapture(true);
        } else if (vk == VK_BACK && mods == 0) {
            g_app->ApplyCapturedHotkey(slot, 0, 0);
            g_app->EndHotkeyCapture(true);
        } else {
            g_app->ApplyCapturedHotkey(slot, mods, vk);
            g_app->EndHotkeyCapture(true);
        }
        return 0;
    }

    case WM_TIMER:
        if (wp == IDT_IDLE_TRIM) {
            KillTimer(hwnd, IDT_IDLE_TRIM);
            if (!g_app->m_recorder.IsRecording() && !g_app->m_settings && !g_app->m_regionBusy && !g_app->m_trimmer.IsOpen()) {
                TrimIdleMemory();
            }
            return 0;
        }
        break;

    case WM_TRAYICON:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
            g_app->ShowContextMenu();
        } else if (LOWORD(lp) == WM_LBUTTONDBLCLK) {
            g_app->ShowSettingsWindow();
        }
        return 0;

    case WM_COMMAND: {
        UINT id = LOWORD(wp);
        if (id == IDM_SCREENSHOT) {
            g_app->DoScreenshot();
        } else if (id == IDM_REGION_SHOT) {
            g_app->DoRegionScreenshot();
        } else if (id == IDM_RECORD) {
            g_app->DoToggleRecord();
        } else if (id == IDM_TRIM_LAST) {
            g_app->DoTrimLastRecording();
        } else if (id == IDM_OPEN_TRIMMER) {
            g_app->DoOpenClipTrimmer();
        } else if (id == IDM_OPEN_DIR) {
            g_app->OpenOutputFolder();
        } else if (id == IDM_SETTINGS) {
            g_app->ShowSettingsWindow();
        } else if (id == IDM_AUTOSTART) {
            g_app->ToggleAutoStart();
        } else if (id == IDM_EXIT) {
            PostQuitMessage(0);
        } else if (id == IDM_TARGET_FULL) {
            g_app->m_cfg.captureTarget = CaptureTargetMode::FullScreen;
            g_app->m_cfg.targetHwnd = nullptr;
            if (g_app->m_cfg.showNotification) {
                g_app->m_hud.SetMonitor(GetCursorMonitor());
                g_app->m_hud.ShowToast(ToastKind::Success, L"Record target changed", L"Active Display (Follow Cursor)");
            }
        } else if (id >= IDM_TARGET_DISP_BASE && id < IDM_TARGET_WIN_BASE) {
            size_t idx = id - IDM_TARGET_DISP_BASE;
            if (idx < g_app->m_menuDisplays.size()) {
                const auto& d = g_app->m_menuDisplays[idx];
                g_app->m_cfg.captureTarget = CaptureTargetMode::SpecificDisplay;
                g_app->m_cfg.targetDisplayName = d.deviceName;
                g_app->m_cfg.targetHwnd = nullptr;
                if (g_app->m_cfg.showNotification) {
                    g_app->m_hud.SetMonitor(d.hMonitor);
                    g_app->m_hud.ShowToast(ToastKind::Success, L"Record target changed", d.displayLabel);
                }
            }
        } else if (id >= IDM_TARGET_WIN_BASE && id < IDM_TARGET_WIN_BASE + 100) {
            size_t idx = id - IDM_TARGET_WIN_BASE;
            if (idx < g_app->m_menuWindows.size()) {
                const auto& w = g_app->m_menuWindows[idx];
                g_app->m_cfg.captureTarget = CaptureTargetMode::WindowProcess;
                g_app->m_cfg.targetHwnd = w.hwnd;
                g_app->m_cfg.targetProcessName = w.processName;
                g_app->m_cfg.targetWindowTitle = w.title;
                if (g_app->m_cfg.showNotification) {
                    g_app->m_hud.ShowToast(ToastKind::Success, L"Record target changed", w.displayLabel);
                }
            }
        }
        return 0;
    }

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK TrayApp::SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_app) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_COMMAND: {
        int id = LOWORD(wp);
        int code = HIWORD(wp);
        switch (id) {
        case IDC_DIR_BROWSE: {
            IFileOpenDialog* dlg = nullptr;
            if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
                DWORD opts = 0;
                dlg->GetOptions(&opts);
                dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
                if (SUCCEEDED(dlg->Show(hwnd))) {
                    IShellItem* item = nullptr;
                    if (SUCCEEDED(dlg->GetResult(&item))) {
                        PWSTR path = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                            SetDlgItemTextW(hwnd, IDC_DIR_EDIT, AppConfig::NormalizeDirectoryPath(path).c_str());
                            CoTaskMemFree(path);
                        }
                        item->Release();
                    }
                }
                dlg->Release();
            }
            return 0;
        }
        case IDC_TARGET_MODE:
            if (code == CBN_SELCHANGE) {
                g_app->UpdateTargetControls();
                g_app->UpdateResolutionControls();
                g_app->UpdateSizeEstimate();
            }
            return 0;
        case IDC_WINDOW_COMBO:
            if (code == CBN_SELCHANGE) {
                g_app->UpdateResolutionControls();
                g_app->UpdateSizeEstimate();
            }
            return 0;
        case IDC_WINDOW_REFRESH:
            g_app->UpdateTargetControls();
            g_app->UpdateResolutionControls();
            g_app->UpdateSizeEstimate();
            return 0;
        case IDC_RES_COMBO:
            if (code == CBN_SELCHANGE) {
                g_app->UpdateResolutionControls();
                g_app->UpdateSizeEstimate();
            }
            return 0;
        case IDC_RC_COMBO:
            if (code == CBN_SELCHANGE) {
                g_app->UpdateRateControlControls();
                g_app->UpdateSizeEstimate();
            }
            return 0;
        case IDC_CODEC_COMBO:
        case IDC_FPS_COMBO:
        case IDC_PRESET_COMBO:
            if (code == CBN_SELCHANGE) g_app->UpdateSizeEstimate();
            return 0;
        case IDC_RES_W:
        case IDC_RES_H:
        case IDC_CQP_EDIT:
        case IDC_BITRATE_EDIT:
            if (code == EN_CHANGE) g_app->UpdateSizeEstimate();
            return 0;
        case IDC_SYS_AUDIO:
        case IDC_MIC_ENABLE:
            if (code == BN_CLICKED) g_app->UpdateSizeEstimate();
            return 0;
        case IDC_HK_SHOT_BTN:     g_app->BeginHotkeyCapture(0); return 0;
        case IDC_HK_REGION_BTN:   g_app->BeginHotkeyCapture(1); return 0;
        case IDC_HK_REC_BTN:      g_app->BeginHotkeyCapture(2); return 0;
        case IDC_HK_BOOKMARK_BTN: g_app->BeginHotkeyCapture(3); return 0;
        case IDC_SAVE_BTN:        g_app->SaveSettingsFromUI(); return 0;
        case IDC_CANCEL_BTN:      g_app->CloseSettingsWindow(); return 0;
        }
        break;
    }

    case WM_CLOSE:
        g_app->CloseSettingsWindow();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace zframe
