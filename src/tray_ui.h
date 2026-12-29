#pragma once
#include "config.h"
#include "recorder.h"
#include "overlay_hud.h"
#include <windows.h>
#include <shellapi.h>
#include <vector>

namespace nvsnap {

class TrayApp {
public:
    TrayApp() = default;
    ~TrayApp();

    bool Initialize(HINSTANCE hInst);
    int  Run();

private:
    static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void RegisterHotkeys();
    void UnregisterHotkeys();
    void UpdateTrayIcon();
    void ShowBalloon(const wchar_t* title, const wchar_t* text, DWORD iconFlag = NIIF_INFO);
    void ShowContextMenu();
    void ShowSettingsWindow();
    void UpdateResolutionControls();
    void SaveSettingsFromUI();
    void DoScreenshot();
    void DoToggleRecord();
    void OpenOutputFolder();

    HICON CreateAppIcon(bool recording);

    HINSTANCE m_hInst     = nullptr;
    HWND      m_hwnd      = nullptr;
    HWND      m_settings  = nullptr;
    HICON     m_iconIdle  = nullptr;
    HICON     m_iconRec   = nullptr;
    HFONT     m_uiFont    = nullptr;
    NOTIFYICONDATAW m_nid{};

    AppConfig m_cfg;
    Recorder  m_recorder;
    OverlayHud m_hud;
    std::vector<AudioDeviceInfo> m_mics;
};

} // namespace nvsnap
