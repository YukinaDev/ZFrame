#pragma once
#include "config.h"
#include "gpu_selector.h"
#include "recorder.h"
#include "overlay_hud.h"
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

    void RegisterHotkeys();
    void UnregisterHotkeys();
    void UpdateTrayIcon();
    void ShowContextMenu();
    void ShowSettingsWindow();
    void UpdateResolutionControls();
    void SaveSettingsFromUI();
    void ToggleAutoStart();
    void DoScreenshot();
    void DoToggleRecord();
    void OpenOutputFolder();

    HINSTANCE m_hInst      = nullptr;
    HWND      m_hwnd       = nullptr;
    HWND      m_settings   = nullptr;
    HICON     m_iconIdle   = nullptr;
    HICON     m_iconRec    = nullptr;
    HICON     m_iconBig    = nullptr;
    HFONT     m_uiFont     = nullptr;
    NOTIFYICONDATAW m_nid{};

    AppConfig  m_cfg;
    Recorder   m_recorder;
    OverlayHud m_hud;
    std::vector<AudioDeviceInfo> m_mics;
    std::vector<GpuAdapterInfo>  m_gpus;
};

} // namespace zframe
