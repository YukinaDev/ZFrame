#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

namespace zframe {

enum class ToastKind : int {
    Success = 0,
    Recording,
    SavedVideo,
    Error
};

class OverlayHud {
public:
    OverlayHud() = default;
    ~OverlayHud();

    bool Initialize(HINSTANCE hInst);
    void Shutdown();

    void SetMonitor(HMONITOR mon);
    void SetRecording(bool recording);
    void ShowToast(ToastKind kind, const std::wstring& title, const std::wstring& subtitle, UINT durationMs = 2000);

private:
    static LRESULT CALLBACK BadgeWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK ToastWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    void GetMonitorRect(HMONITOR mon, RECT& outRect) const;
    UINT RefreshDpiForWindow(HWND hwnd, const RECT& monRect);
    void RenderBadge();
    void RenderToast(BYTE alpha);
    void PositionBadge();
    void PositionToast();
    int  Scale(int px) const;

    HINSTANCE m_hInst      = nullptr;
    HWND      m_badgeWnd   = nullptr;
    HWND      m_toastWnd   = nullptr;
    ULONG_PTR m_gdiplusTok = 0;

    HMONITOR  m_toastMonitor = nullptr;
    HMONITOR  m_badgeMonitor = nullptr;
    bool      m_recording  = false;
    ULONGLONG m_recStartMs = 0;

    ToastKind    m_toastKind  = ToastKind::Success;
    std::wstring m_toastTitle;
    std::wstring m_toastSub;
    ULONGLONG    m_toastStartMs = 0;
    UINT         m_toastDurMs   = 2000;
    bool         m_toastVisible = false;
    UINT         m_dpi          = 96;
};

} // namespace zframe
