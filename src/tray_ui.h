#pragma once
#include "clip_trimmer.h"
#include "config.h"
#include "gpu_selector.h"
#include "recorder.h"
#include "overlay_hud.h"
#include "window_list.h"
#include <windows.h>
#include <shellapi.h>
#include <vector>

namespace zframe {

class TrayApp {
public:
    TrayApp() = default;
    ~TrayApp();

    bool Initialize(HINSTANCE hInst);
    int  Run();

private:
    static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK HotkeyHookProc(int nCode, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK MouseHotkeyHookProc(int nCode, WPARAM wp, LPARAM lp);

    void RegisterHotkeys();
    void UnregisterHotkeys();
    void RegisterBookmarkHotkey();
    void UnregisterBookmarkHotkey();
    void UpdateRawMouseRegistration();
    void HandleRawMouseInput(LPARAM lp);
    void UpdateTrayIcon();
    void ShowContextMenu();
    void ShowSettingsWindow();
    void CloseSettingsWindow();
    void PopulateWindowCombo();
    void PopulateDisplayCombo();
    void UpdateTargetControls();
    void UpdateResolutionControls();
    void UpdateRateControlControls();
    void UpdateSizeEstimate();
    void GetPreviewDisplaySize(UINT& outW, UINT& outH) const;
    void BeginHotkeyCapture(int slot);
    void EndHotkeyCapture(bool restoreHotkeys);
    void ApplyCapturedHotkey(int slot, UINT mods, UINT vk);
    void UpdateHotkeyButtonLabels();
    void SaveSettingsFromUI();
    void ToggleAutoStart();
    void DoScreenshot();
    void DoRegionScreenshot();
    void DoToggleRecord();
    void DoAddBookmark();
    void DoTrimLastRecording();
    void DoOpenClipTrimmer();
    void OpenOutputFolder();
    void ScheduleIdleTrim();

    HINSTANCE m_hInst      = nullptr;
    HWND      m_hwnd       = nullptr;
    HWND      m_settings   = nullptr;
    HICON     m_iconIdle   = nullptr;
    HICON     m_iconRec    = nullptr;
    HICON     m_iconBig    = nullptr;
    HFONT     m_uiFont     = nullptr;
    HFONT     m_smallFont  = nullptr;
    NOTIFYICONDATAW m_nid{};

    // Press-to-bind hotkey capture state (LL hooks installed ONLY while listening).
    int   m_capturingSlot = -1; // -1=none, 0=shot, 1=region, 2=record, 3=bookmark
    HHOOK m_kbHook        = nullptr;
    HHOOK m_mouseHook     = nullptr;
    bool  m_rawMouseActive = false;
    UINT  m_heldMods      = 0;
    UINT  m_pendingShotMods = MOD_ALT, m_pendingShotVk = VK_F1;
    UINT  m_pendingRegMods  = MOD_ALT, m_pendingRegVk  = VK_F2;
    UINT  m_pendingRecMods  = MOD_ALT, m_pendingRecVk  = VK_F9;
    UINT  m_pendingBmMods   = MOD_ALT, m_pendingBmVk   = VK_F8;
    bool  m_initSettings    = false;

    AppConfig         m_cfg;
    Recorder          m_recorder;
    OverlayHud        m_hud;
    ClipTrimmerWindow m_trimmer;
    bool              m_regionBusy = false;
    std::wstring      m_lastVideoPath;
    std::vector<double> m_lastBookmarks;
    std::vector<AudioDeviceInfo>      m_mics;
    std::vector<GpuAdapterInfo>       m_gpus;
    std::vector<CapturableWindowInfo> m_windows;
    std::vector<CapturableWindowInfo> m_menuWindows;
    std::vector<DisplayMonitorInfo>   m_displays;
    std::vector<DisplayMonitorInfo>   m_menuDisplays;
};

} // namespace zframe
