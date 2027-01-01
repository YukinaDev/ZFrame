#include "tray_ui.h"
#include "error_log.h"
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
constexpr UINT WM_TRAYICON       = WM_APP + 1;
constexpr UINT ID_TRAY_ICON      = 1001;
constexpr UINT HOTKEY_SCREENSHOT = 2001;
constexpr UINT HOTKEY_RECORD     = 2002;

enum MenuId : UINT {
    IDM_SCREENSHOT = 3001,
    IDM_RECORD     = 3002,
    IDM_OPEN_DIR   = 3003,
    IDM_SETTINGS   = 3004,
    IDM_AUTOSTART  = 3005,
    IDM_EXIT       = 3006
};

enum CtrlId : int {
    IDC_DIR_EDIT      = 4001,
    IDC_DIR_BROWSE    = 4002,
    IDC_CODEC_COMBO   = 4003,
    IDC_FPS_COMBO     = 4004,
    IDC_RC_COMBO      = 4005,
    IDC_CQP_EDIT      = 4006,
    IDC_BITRATE_EDIT  = 4007,
    IDC_PRESET_COMBO  = 4008,
    IDC_SYS_AUDIO     = 4009,
    IDC_MIC_ENABLE    = 4010,
    IDC_MIC_COMBO     = 4011,
    IDC_MIC_VOL       = 4012,
    IDC_SHOT_FMT      = 4013,
    IDC_SHOT_CLIP     = 4014,
    IDC_TOAST         = 4015,
    IDC_HK_SHOT       = 4016,
    IDC_HK_REC        = 4017,
    IDC_AUTOSTART     = 4018,
    IDC_SAVE_BTN      = 4019,
    IDC_CANCEL_BTN    = 4020,
    IDC_RES_COMBO     = 4021,
    IDC_RES_W         = 4022,
    IDC_RES_H         = 4023,
    IDC_ENC_COMBO     = 4024,
    IDC_GPU_COMBO     = 4025
};

struct HotkeyOption {
    UINT mods;
    UINT vk;
    const wchar_t* label;
};

constexpr HotkeyOption kShotHotkeys[] = {
    { MOD_ALT, VK_F1, L"Alt + F1" },
    { MOD_ALT, VK_F2, L"Alt + F2" },
    { 0, VK_SNAPSHOT, L"PrtSc" },
    { MOD_CONTROL | MOD_SHIFT, 'S', L"Ctrl + Shift + S" }
};

constexpr HotkeyOption kRecHotkeys[] = {
    { MOD_ALT, VK_F9, L"Alt + F9" },
    { MOD_ALT, VK_F10, L"Alt + F10" },
    { MOD_CONTROL | MOD_SHIFT, 'R', L"Ctrl + Shift + R" }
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
} // namespace

TrayApp::~TrayApp() {
    UnregisterHotkeys();
    if (m_recorder.IsRecording()) m_recorder.Stop();
    Shell_NotifyIconW(NIM_DELETE, &m_nid);
    if (m_iconIdle) DestroyIcon(m_iconIdle);
    if (m_iconRec) DestroyIcon(m_iconRec);
    if (m_iconBig) DestroyIcon(m_iconBig);
    m_hud.Shutdown();
    if (m_uiFont) DeleteObject(m_uiFont);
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
    return true;
}

int TrayApp::Run() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!m_settings || !IsDialogMessageW(m_settings, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}

void TrayApp::RegisterHotkeys() {
    UnregisterHotkeys();
    RegisterHotKey(m_hwnd, HOTKEY_SCREENSHOT, m_cfg.hotkeyScreenshotMods | MOD_NOREPEAT, m_cfg.hotkeyScreenshotVk);
    RegisterHotKey(m_hwnd, HOTKEY_RECORD, m_cfg.hotkeyRecordMods | MOD_NOREPEAT, m_cfg.hotkeyRecordVk);
}

void TrayApp::UnregisterHotkeys() {
    if (!m_hwnd) return;
    UnregisterHotKey(m_hwnd, HOTKEY_SCREENSHOT);
    UnregisterHotKey(m_hwnd, HOTKEY_RECORD);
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
    ScreenshotResult r = m_recorder.IsRecording()
        ? m_recorder.CaptureScreenshotDuringRecording(m_cfg)
        : TakeStandaloneScreenshot(m_cfg);

    if (r.ok) {
        if (m_cfg.showNotification) {
            const wchar_t* fmtStr = (m_cfg.screenshotFormat == ScreenshotFormat::PNG) ? L"PNG" : L"JPG";
            std::wstringstream ss;
            ss << r.width << L"x" << r.height << L"  -  " << fmtStr;
            if (m_cfg.copyToClipboard) ss << L"  -  Copied";
            m_hud.ShowToast(ToastKind::Success, L"Screenshot saved", ss.str());
        }
    } else {
        LogError(L"Screenshot", r.error, L"dir=" + m_cfg.outputDir);
        m_hud.ShowToast(ToastKind::Error, L"Screenshot failed", r.error, 3200);
    }
}

void TrayApp::DoToggleRecord() {
    if (m_recorder.IsRecording()) {
        RecordStats st = m_recorder.Stop();
        UpdateTrayIcon();
        m_hud.SetRecording(false);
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
                m_hud.ShowToast(ToastKind::SavedVideo, L"Recording saved", ss.str(), 2400);
            }
        }
    } else {
        std::wstring err;
        if (m_recorder.Start(m_cfg, err)) {
            UpdateTrayIcon();
            m_hud.SetRecording(true);
            if (m_cfg.showNotification) {
                UINT outW = 0, outH = 0;
                m_cfg.ResolveOutputResolution(
                    static_cast<UINT>(GetSystemMetrics(SM_CXSCREEN)),
                    static_cast<UINT>(GetSystemMetrics(SM_CYSCREEN)),
                    outW, outH
                );
                std::wstringstream ss;
                ss << CodecShortName(m_recorder.GetActiveCodec()) << L"  -  "
                   << outW << L"x" << outH << L"  -  " << m_cfg.fps << L" FPS  -  "
                   << m_recorder.GetActiveEncoderName();
                m_hud.ShowToast(ToastKind::Recording, L"Recording started", ss.str(), 1800);
            }
        } else {
            UINT outW = 0, outH = 0;
            m_cfg.ResolveOutputResolution(
                static_cast<UINT>(GetSystemMetrics(SM_CXSCREEN)),
                static_cast<UINT>(GetSystemMetrics(SM_CYSCREEN)),
                outW, outH
            );
            std::wstringstream ctx;
            ctx << L"gpu=" << (m_cfg.gpuAdapterId.empty() ? L"Auto" : m_cfg.gpuAdapterId)
                << L" backend=" << static_cast<int>(m_cfg.encoderBackend)
                << L" codec=" << CodecShortName(m_cfg.codec)
                << L" fps=" << m_cfg.fps
                << L" res=" << outW << L"x" << outH;
            LogError(L"RecordStart", err, ctx.str());
            m_hud.ShowToast(ToastKind::Error, L"Failed to start recording", err, 3200);
        }
    }
}

void TrayApp::OpenOutputFolder() {
    AppConfig::EnsureDirectoryExists(m_cfg.outputDir);
    ShellExecuteW(nullptr, L"open", m_cfg.outputDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void TrayApp::ShowContextMenu() {
    m_cfg.startWithWindows = AppConfig::GetStartupRegistry();

    HMENU menu = CreatePopupMenu();
    std::wstring hkShot = AppConfig::FormatHotkey(m_cfg.hotkeyScreenshotMods, m_cfg.hotkeyScreenshotVk);
    std::wstring hkRec  = AppConfig::FormatHotkey(m_cfg.hotkeyRecordMods, m_cfg.hotkeyRecordVk);

    std::wstring shotLabel = L"Take Screenshot\t" + hkShot;
    std::wstring recLabel  = (m_recorder.IsRecording() ? L"Stop Recording\t" : L"Start Recording\t") + hkRec;

    AppendMenuW(menu, MF_STRING, IDM_SCREENSHOT, shotLabel.c_str());
    AppendMenuW(menu, MF_STRING, IDM_RECORD, recLabel.c_str());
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

void TrayApp::ShowSettingsWindow() {
    if (m_settings) {
        SetForegroundWindow(m_settings);
        return;
    }

    m_cfg.startWithWindows = AppConfig::GetStartupRegistry();
    m_mics = AudioMixer::EnumerateMicDevices();
    m_gpus = EnumerateGpuAdapters();
    GpuAdapterInfo autoGpu = ResolveEncodeGpu(L"", m_gpus);

    const int W = 496, H = 578;
    m_settings = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"ZFrameSettingsClass",
        L"ZFrame Settings",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, W, H,
        nullptr, nullptr, m_hInst, nullptr
    );
    if (!m_settings) return;

    if (m_iconBig)  SendMessageW(m_settings, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(m_iconBig));
    if (m_iconIdle) SendMessageW(m_settings, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(m_iconIdle));

    UINT dpi = GetDpiForWindow(m_settings);
    if (m_uiFont) DeleteObject(m_uiFont);
    m_uiFont = CreateFontW(-MulDiv(13, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    auto make = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id) -> HWND {
        HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                 S(m_settings, x), S(m_settings, y), S(m_settings, w), S(m_settings, h),
                                 m_settings, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), m_hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(m_uiFont), TRUE);
        return c;
    };

    // Output directory
    make(L"STATIC", L"Output Folder:", 0, 16, 16, 110, 20, -1);
    make(L"EDIT", m_cfg.outputDir.c_str(), WS_BORDER | ES_AUTOHSCROLL, 128, 13, 272, 24, IDC_DIR_EDIT);
    make(L"BUTTON", L"Browse...", BS_PUSHBUTTON, 408, 13, 64, 24, IDC_DIR_BROWSE);

    // GPU selector (Auto priority or explicit adapter)
    make(L"STATIC", L"GPU:", 0, 16, 52, 110, 20, -1);
    HWND cbGpu = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 48, 344, 160, IDC_GPU_COMBO);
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
    make(L"STATIC", L"Encoder:", 0, 16, 88, 110, 20, -1);
    HWND cbEnc = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 84, 344, 120, IDC_ENC_COMBO);
    SendMessageW(cbEnc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Auto (NVIDIA NVENC / Intel QSV / AMD AMF)"));
    SendMessageW(cbEnc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"NVIDIA NVENC (Direct Zero-Copy)"));
    SendMessageW(cbEnc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Universal GPU (Intel / AMD / Media Foundation)"));
    SendMessageW(cbEnc, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.encoderBackend), 0);

    // Codec & FPS
    make(L"STATIC", L"Codec:", 0, 16, 124, 110, 20, -1);
    HWND cbCodec = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 120, 212, 120, IDC_CODEC_COMBO);
    SendMessageW(cbCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"HEVC (H.265) - Recommended"));
    SendMessageW(cbCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"AV1 (RTX 40/50 / Arc / RX 7000+)"));
    SendMessageW(cbCodec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"H.264 (Best Compatibility)"));
    SendMessageW(cbCodec, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.codec), 0);

    make(L"STATIC", L"FPS:", 0, 350, 124, 34, 20, -1);
    HWND cbFps = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 386, 120, 86, 100, IDC_FPS_COMBO);
    SendMessageW(cbFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"120"));
    SendMessageW(cbFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60"));
    SendMessageW(cbFps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"30"));
    SendMessageW(cbFps, CB_SETCURSEL, m_cfg.fps == 120 ? 0 : (m_cfg.fps == 60 ? 1 : 2), 0);

    // Output resolution (GPU-scaled)
    make(L"STATIC", L"Resolution:", 0, 16, 160, 110, 20, -1);
    HWND cbRes = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 156, 212, 160, IDC_RES_COMBO);
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Native Display"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"3840 x 2160 (4K)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"2560 x 1440 (1440p)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1920 x 1080 (1080p)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1280 x 720 (720p)"));
    SendMessageW(cbRes, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Custom"));
    SendMessageW(cbRes, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.resolutionMode), 0);

    make(L"EDIT", std::to_wstring(m_cfg.customWidth).c_str(), WS_BORDER | ES_NUMBER, 350, 156, 52, 24, IDC_RES_W);
    make(L"STATIC", L"x", SS_CENTER, 404, 160, 14, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.customHeight).c_str(), WS_BORDER | ES_NUMBER, 420, 156, 52, 24, IDC_RES_H);
    UpdateResolutionControls();

    // Rate Control & Preset
    make(L"STATIC", L"Rate Control:", 0, 16, 196, 110, 20, -1);
    HWND cbRc = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 192, 86, 80, IDC_RC_COMBO);
    SendMessageW(cbRc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"CQP"));
    SendMessageW(cbRc, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"VBR"));
    SendMessageW(cbRc, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.rateControl), 0);

    make(L"STATIC", L"CQP:", 0, 224, 196, 36, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.cqp).c_str(), WS_BORDER | ES_NUMBER, 260, 192, 44, 24, IDC_CQP_EDIT);

    make(L"STATIC", L"Mbps:", 0, 316, 196, 42, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.bitrateMbps).c_str(), WS_BORDER | ES_NUMBER, 360, 192, 52, 24, IDC_BITRATE_EDIT);

    make(L"STATIC", L"Preset:", 0, 16, 232, 110, 20, -1);
    HWND cbPreset = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 228, 240, 100, IDC_PRESET_COMBO);
    SendMessageW(cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"P2 - Fast"));
    SendMessageW(cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"P4 - Balanced (Recommended)"));
    SendMessageW(cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"P5 - High Quality"));
    SendMessageW(cbPreset, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.preset), 0);

    // Audio
    HWND chkSys = make(L"BUTTON", L"Capture System / Game Audio (WASAPI Loopback)", BS_AUTOCHECKBOX, 16, 270, 420, 22, IDC_SYS_AUDIO);
    SendMessageW(chkSys, BM_SETCHECK, m_cfg.captureSystemAudio ? BST_CHECKED : BST_UNCHECKED, 0);

    HWND chkMic = make(L"BUTTON", L"Capture Microphone", BS_AUTOCHECKBOX, 16, 298, 210, 22, IDC_MIC_ENABLE);
    SendMessageW(chkMic, BM_SETCHECK, m_cfg.captureMic ? BST_CHECKED : BST_UNCHECKED, 0);

    make(L"STATIC", L"Mic Volume (%):", 0, 270, 300, 120, 20, -1);
    make(L"EDIT", std::to_wstring(m_cfg.micVolumePct).c_str(), WS_BORDER | ES_NUMBER, 400, 297, 72, 24, IDC_MIC_VOL);

    make(L"STATIC", L"Microphone:", 0, 16, 332, 110, 20, -1);
    HWND cbMic = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 128, 328, 344, 160, IDC_MIC_COMBO);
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
    make(L"STATIC", L"Image Format:", 0, 16, 372, 110, 20, -1);
    HWND cbFmt = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 368, 140, 80, IDC_SHOT_FMT);
    SendMessageW(cbFmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"PNG (Lossless)"));
    SendMessageW(cbFmt, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"JPEG (95%)"));
    SendMessageW(cbFmt, CB_SETCURSEL, static_cast<WPARAM>(m_cfg.screenshotFormat), 0);

    HWND chkClip = make(L"BUTTON", L"Copy to Clipboard", BS_AUTOCHECKBOX, 282, 370, 180, 22, IDC_SHOT_CLIP);
    SendMessageW(chkClip, BM_SETCHECK, m_cfg.copyToClipboard ? BST_CHECKED : BST_UNCHECKED, 0);

    // Hotkeys
    make(L"STATIC", L"Screenshot Key:", 0, 16, 410, 110, 20, -1);
    HWND cbHkShot = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 128, 406, 124, 100, IDC_HK_SHOT);
    int shotIdx = 0;
    for (int i = 0; i < ARRAYSIZE(kShotHotkeys); ++i) {
        SendMessageW(cbHkShot, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kShotHotkeys[i].label));
        if (kShotHotkeys[i].mods == m_cfg.hotkeyScreenshotMods && kShotHotkeys[i].vk == m_cfg.hotkeyScreenshotVk) shotIdx = i;
    }
    SendMessageW(cbHkShot, CB_SETCURSEL, shotIdx, 0);

    make(L"STATIC", L"Record Key:", 0, 264, 410, 80, 20, -1);
    HWND cbHkRec = make(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 348, 406, 124, 100, IDC_HK_REC);
    int recIdx = 0;
    for (int i = 0; i < ARRAYSIZE(kRecHotkeys); ++i) {
        SendMessageW(cbHkRec, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kRecHotkeys[i].label));
        if (kRecHotkeys[i].mods == m_cfg.hotkeyRecordMods && kRecHotkeys[i].vk == m_cfg.hotkeyRecordVk) recIdx = i;
    }
    SendMessageW(cbHkRec, CB_SETCURSEL, recIdx, 0);

    // Misc
    HWND chkToast = make(L"BUTTON", L"Show floating notifications (excluded from capture)", BS_AUTOCHECKBOX, 16, 444, 360, 22, IDC_TOAST);
    SendMessageW(chkToast, BM_SETCHECK, m_cfg.showNotification ? BST_CHECKED : BST_UNCHECKED, 0);

    HWND chkAuto = make(L"BUTTON", L"Start with Windows (minimized to system tray)", BS_AUTOCHECKBOX, 16, 472, 360, 22, IDC_AUTOSTART);
    SendMessageW(chkAuto, BM_SETCHECK, m_cfg.startWithWindows ? BST_CHECKED : BST_UNCHECKED, 0);

    make(L"BUTTON", L"Save", BS_DEFPUSHBUTTON, 270, 504, 98, 30, IDC_SAVE_BTN);
    make(L"BUTTON", L"Close", BS_PUSHBUTTON, 376, 504, 96, 30, IDC_CANCEL_BTN);

    RECT wr{ 0, 0, S(m_settings, W), S(m_settings, H) };
    AdjustWindowRectEx(&wr, GetWindowLongW(m_settings, GWL_STYLE), FALSE, GetWindowLongW(m_settings, GWL_EXSTYLE));
    int rw = wr.right - wr.left, rh = wr.bottom - wr.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - rw) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - rh) / 2;
    SetWindowPos(m_settings, HWND_TOP, sx, sy, rw, rh, SWP_SHOWWINDOW);
}

void TrayApp::UpdateResolutionControls() {
    if (!m_settings) return;
    int sel = static_cast<int>(SendDlgItemMessageW(m_settings, IDC_RES_COMBO, CB_GETCURSEL, 0, 0));
    auto mode = static_cast<ResolutionMode>(std::clamp(sel, 0, 5));
    bool isCustom = (mode == ResolutionMode::Custom);

    UINT dispW = static_cast<UINT>(GetSystemMetrics(SM_CXSCREEN));
    UINT dispH = static_cast<UINT>(GetSystemMetrics(SM_CYSCREEN));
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

void TrayApp::SaveSettingsFromUI() {
    if (!m_settings) return;

    wchar_t buf[1024]{};
    GetDlgItemTextW(m_settings, IDC_DIR_EDIT, buf, 1024);
    m_cfg.outputDir = buf;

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
    m_cfg.showNotification = (SendDlgItemMessageW(m_settings, IDC_TOAST, BM_GETCHECK, 0, 0) == BST_CHECKED);
    m_cfg.startWithWindows = (SendDlgItemMessageW(m_settings, IDC_AUTOSTART, BM_GETCHECK, 0, 0) == BST_CHECKED);

    int hkShot = std::clamp(static_cast<int>(SendDlgItemMessageW(m_settings, IDC_HK_SHOT, CB_GETCURSEL, 0, 0)), 0, static_cast<int>(ARRAYSIZE(kShotHotkeys) - 1));
    int hkRec  = std::clamp(static_cast<int>(SendDlgItemMessageW(m_settings, IDC_HK_REC, CB_GETCURSEL, 0, 0)), 0, static_cast<int>(ARRAYSIZE(kRecHotkeys) - 1));
    m_cfg.hotkeyScreenshotMods = kShotHotkeys[hkShot].mods;
    m_cfg.hotkeyScreenshotVk   = kShotHotkeys[hkShot].vk;
    m_cfg.hotkeyRecordMods     = kRecHotkeys[hkRec].mods;
    m_cfg.hotkeyRecordVk       = kRecHotkeys[hkRec].vk;

    m_cfg.Save();
    RegisterHotkeys();
    DestroyWindow(m_settings);
    m_settings = nullptr;
    m_hud.ShowToast(ToastKind::Success, L"Settings saved", L"Changes take effect immediately.");
}

LRESULT CALLBACK TrayApp::MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_app) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_HOTKEY:
        if (wp == HOTKEY_SCREENSHOT) g_app->DoScreenshot();
        else if (wp == HOTKEY_RECORD) g_app->DoToggleRecord();
        return 0;

    case WM_TRAYICON:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
            g_app->ShowContextMenu();
        } else if (LOWORD(lp) == WM_LBUTTONDBLCLK) {
            g_app->ShowSettingsWindow();
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_SCREENSHOT: g_app->DoScreenshot(); break;
        case IDM_RECORD:     g_app->DoToggleRecord(); break;
        case IDM_OPEN_DIR:   g_app->OpenOutputFolder(); break;
        case IDM_SETTINGS:   g_app->ShowSettingsWindow(); break;
        case IDM_AUTOSTART:  g_app->ToggleAutoStart(); break;
        case IDM_EXIT:       PostQuitMessage(0); break;
        }
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK TrayApp::SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_app) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_COMMAND:
        switch (LOWORD(wp)) {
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
                            SetDlgItemTextW(hwnd, IDC_DIR_EDIT, path);
                            CoTaskMemFree(path);
                        }
                        item->Release();
                    }
                }
                dlg->Release();
            }
            return 0;
        }
        case IDC_RES_COMBO:
            if (HIWORD(wp) == CBN_SELCHANGE) {
                g_app->UpdateResolutionControls();
            }
            return 0;
        case IDC_SAVE_BTN:
            g_app->SaveSettingsFromUI();
            return 0;
        case IDC_CANCEL_BTN:
            DestroyWindow(hwnd);
            g_app->m_settings = nullptr;
            return 0;
        }
        break;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        g_app->m_settings = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace zframe
