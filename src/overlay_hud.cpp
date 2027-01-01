#include "overlay_hud.h"
#include "window_list.h"
#include <objidl.h>
#include <gdiplus.h>
#include <cmath>
#include <algorithm>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace zframe {

namespace {
constexpr UINT_PTR kTimerBadge = 1;
constexpr UINT_PTR kTimerToast = 2;
constexpr UINT     kFadeMs     = 220;
constexpr double   kTwoPi      = 6.283185307179586;

OverlayHud* g_hud = nullptr;

void AddRoundedRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

Gdiplus::Color AccentForToast(ToastKind kind) {
    switch (kind) {
    case ToastKind::Recording:  return Gdiplus::Color(255, 239, 68, 68);
    case ToastKind::SavedVideo: return Gdiplus::Color(255, 96, 165, 250);
    case ToastKind::Error:      return Gdiplus::Color(255, 248, 113, 113);
    default:                    return Gdiplus::Color(255, 16, 185, 129);
    }
}

void PushLayeredBitmap(HWND hwnd, HDC memDc, int x, int y, int w, int h, BYTE globalAlpha) {
    POINT ptSrc{ 0, 0 };
    POINT ptDst{ x, y };
    SIZE  sz{ w, h };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = globalAlpha;
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(hwnd, nullptr, &ptDst, &sz, memDc, &ptSrc, 0, &bf, ULW_ALPHA);
}

UINT GetPrimaryDpi() {
    HDC hdc = GetDC(nullptr);
    UINT dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    return (dpi >= 96) ? dpi : 96;
}
} // namespace

OverlayHud::~OverlayHud() {
    Shutdown();
}

int OverlayHud::Scale(int px) const {
    return MulDiv(px, static_cast<int>(m_dpi), 96);
}

bool OverlayHud::Initialize(HINSTANCE hInst) {
    Shutdown();
    m_hInst = hInst;
    g_hud = this;
    m_dpi = GetPrimaryDpi();

    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&m_gdiplusTok, &input, nullptr) != Gdiplus::Ok) {
        m_gdiplusTok = 0;
        return false;
    }

    WNDCLASSEXW bc{};
    bc.cbSize = sizeof(bc);
    bc.lpfnWndProc = BadgeWndProc;
    bc.hInstance = hInst;
    bc.lpszClassName = L"ZFrameHudDot";
    RegisterClassExW(&bc);

    WNDCLASSEXW tc{};
    tc.cbSize = sizeof(tc);
    tc.lpfnWndProc = ToastWndProc;
    tc.hInstance = hInst;
    tc.lpszClassName = L"ZFrameHudToast";
    RegisterClassExW(&tc);

    const DWORD exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;

    m_badgeWnd = CreateWindowExW(exStyle, bc.lpszClassName, L"", WS_POPUP, 0, 0, Scale(18), Scale(18), nullptr, nullptr, hInst, nullptr);
    m_toastWnd = CreateWindowExW(exStyle, tc.lpszClassName, L"", WS_POPUP, 0, 0, Scale(296), Scale(48), nullptr, nullptr, hInst, nullptr);

    // Exclude both indicator windows from screenshots and recordings.
    if (m_badgeWnd) SetWindowDisplayAffinity(m_badgeWnd, WDA_EXCLUDEFROMCAPTURE);
    if (m_toastWnd) SetWindowDisplayAffinity(m_toastWnd, WDA_EXCLUDEFROMCAPTURE);

    return (m_badgeWnd != nullptr && m_toastWnd != nullptr);
}

void OverlayHud::Shutdown() {
    if (m_badgeWnd) {
        KillTimer(m_badgeWnd, kTimerBadge);
        DestroyWindow(m_badgeWnd);
        m_badgeWnd = nullptr;
    }
    if (m_toastWnd) {
        KillTimer(m_toastWnd, kTimerToast);
        DestroyWindow(m_toastWnd);
        m_toastWnd = nullptr;
    }
    if (m_gdiplusTok) {
        Gdiplus::GdiplusShutdown(m_gdiplusTok);
        m_gdiplusTok = 0;
    }
    m_recording = false;
    m_toastVisible = false;
    if (g_hud == this) g_hud = nullptr;
}

void OverlayHud::SetMonitor(HMONITOR mon) {
    m_toastMonitor = mon;
    if (!m_recording) {
        m_badgeMonitor = mon;
    }
}

void OverlayHud::GetMonitorRect(HMONITOR mon, RECT& outRect) const {
    HMONITOR target = mon ? mon : GetCursorMonitor();
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (target && GetMonitorInfoW(target, &mi)) {
        outRect = mi.rcMonitor;
        return;
    }
    outRect = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
}

UINT OverlayHud::RefreshDpiForWindow(HWND hwnd, const RECT& monRect) {
    if (hwnd) {
        SetWindowPos(hwnd, HWND_TOPMOST, monRect.left, monRect.top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
        UINT wDpi = GetDpiForWindow(hwnd);
        if (wDpi >= 96) {
            m_dpi = wDpi;
            return m_dpi;
        }
    }
    m_dpi = GetPrimaryDpi();
    return m_dpi;
}

void OverlayHud::PositionBadge() {
    if (!m_badgeWnd) return;
    RECT mr{};
    GetMonitorRect(m_badgeMonitor, mr);
    RefreshDpiForWindow(m_badgeWnd, mr);
    int s = Scale(18);
    int x = mr.right - s - Scale(18);
    int y = mr.top + Scale(18);
    SetWindowPos(m_badgeWnd, HWND_TOPMOST, x, y, s, s, SWP_NOACTIVATE);
}

void OverlayHud::PositionToast() {
    if (!m_toastWnd) return;
    RECT mr{};
    GetMonitorRect(m_toastMonitor, mr);
    RefreshDpiForWindow(m_toastWnd, mr);
    int w = Scale(296);
    int h = Scale(48);
    int x = mr.right - w - Scale(18);
    int y = mr.top + Scale(44);
    SetWindowPos(m_toastWnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
}

void OverlayHud::SetRecording(bool recording) {
    m_recording = recording;
    if (!m_badgeWnd) return;

    if (recording) {
        m_badgeMonitor = m_toastMonitor ? m_toastMonitor : GetCursorMonitor();
        m_recStartMs = GetTickCount64();
        PositionBadge();
        RenderBadge();
        ShowWindow(m_badgeWnd, SW_SHOWNOACTIVATE);
        SetTimer(m_badgeWnd, kTimerBadge, 60, nullptr);
    } else {
        KillTimer(m_badgeWnd, kTimerBadge);
        ShowWindow(m_badgeWnd, SW_HIDE);
    }

    if (m_toastVisible) {
        PositionToast();
        RenderToast(255);
    }
}

void OverlayHud::ShowToast(ToastKind kind, const std::wstring& title, const std::wstring& subtitle, UINT durationMs) {
    if (!m_toastWnd) return;
    m_toastKind = kind;
    m_toastTitle = title;
    m_toastSub = subtitle;
    m_toastDurMs = durationMs;
    m_toastStartMs = GetTickCount64();
    m_toastVisible = true;

    PositionToast();
    RenderToast(255);
    ShowWindow(m_toastWnd, SW_SHOWNOACTIVATE);
    SetTimer(m_toastWnd, kTimerToast, 33, nullptr);
}

void OverlayHud::RenderBadge() {
    if (!m_badgeWnd) return;

    RECT mr{};
    GetMonitorRect(m_badgeMonitor, mr);
    UINT d = GetDpiForWindow(m_badgeWnd);
    if (d >= 96) m_dpi = d;

    int s = Scale(18);
    int xPos = mr.right - s - Scale(18);
    int yPos = mr.top + Scale(18);

    // Smooth 1.4s sine breathing pulse between alpha 105 and 255.
    double elapsedSec = static_cast<double>(GetTickCount64() - m_recStartMs) / 1000.0;
    double wave = 0.5 + 0.5 * std::cos(elapsedSec * kTwoPi / 1.4);
    BYTE dotAlpha = static_cast<BYTE>(105.0 + 150.0 * wave);

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = s;
    bi.bmiHeader.biHeight = -s;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hBmp = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(memDc, hBmp);

    if (bits) {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        float cx = static_cast<float>(s) * 0.5f;
        float cy = static_cast<float>(s) * 0.5f;

        // Soft outer glow halo
        float haloR = static_cast<float>(Scale(8));
        Gdiplus::SolidBrush halo(Gdiplus::Color(static_cast<BYTE>(dotAlpha / 4), 239, 68, 68));
        g.FillEllipse(&halo, cx - haloR, cy - haloR, haloR * 2.0f, haloR * 2.0f);

        // Subtle dark contrast ring so the red dot stays legible over bright skies or UI
        float ringR = static_cast<float>(Scale(6));
        Gdiplus::SolidBrush ring(Gdiplus::Color(static_cast<BYTE>(dotAlpha / 2), 0, 0, 0));
        g.FillEllipse(&ring, cx - ringR, cy - ringR, ringR * 2.0f, ringR * 2.0f);

        // Core pulsing crimson dot (~10px)
        float coreR = static_cast<float>(Scale(5));
        Gdiplus::SolidBrush dot(Gdiplus::Color(dotAlpha, 239, 68, 68));
        g.FillEllipse(&dot, cx - coreR, cy - coreR, coreR * 2.0f, coreR * 2.0f);
    }

    PushLayeredBitmap(m_badgeWnd, memDc, xPos, yPos, s, s, 255);

    SelectObject(memDc, old);
    DeleteObject(hBmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

void OverlayHud::RenderToast(BYTE alpha) {
    if (!m_toastWnd) return;

    RECT mr{};
    GetMonitorRect(m_toastMonitor, mr);
    UINT d = GetDpiForWindow(m_toastWnd);
    if (d >= 96) m_dpi = d;

    int w = Scale(296);
    int h = Scale(48);
    int xPos = mr.right - w - Scale(18);
    int yPos = mr.top + Scale(44);

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hBmp = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(memDc, hBmp);

    if (bits) {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        Gdiplus::GraphicsPath path;
        AddRoundedRect(path, 0.5f, 0.5f, static_cast<float>(w - 1), static_cast<float>(h - 1), static_cast<float>(Scale(7)));
        Gdiplus::SolidBrush bg(Gdiplus::Color(196, 16, 19, 24));
        g.FillPath(&bg, &path);
        Gdiplus::Pen border(Gdiplus::Color(48, 255, 255, 255), 1.0f);
        g.DrawPath(&border, &path);

        // 3px colored left accent bar
        Gdiplus::GraphicsPath accPath;
        float accW = static_cast<float>(Scale(3));
        float accH = static_cast<float>(h - Scale(18));
        AddRoundedRect(accPath, static_cast<float>(Scale(9)), static_cast<float>(Scale(9)), accW, accH, 1.5f);
        Gdiplus::SolidBrush accBrush(AccentForToast(m_toastKind));
        g.FillPath(&accBrush, &accPath);

        Gdiplus::Font titleFont(L"Segoe UI Semibold", static_cast<float>(Scale(12)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font subFont(L"Segoe UI", static_cast<float>(Scale(11)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        Gdiplus::SolidBrush titleBrush(Gdiplus::Color(245, 248, 250, 252));
        Gdiplus::SolidBrush subBrush(Gdiplus::Color(210, 168, 178, 194));

        Gdiplus::StringFormat fmt;
        fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        float textX = static_cast<float>(Scale(20));
        float textW = static_cast<float>(w - Scale(30));

        Gdiplus::RectF rTitle(textX, static_cast<float>(Scale(6)), textW, static_cast<float>(Scale(19)));
        Gdiplus::RectF rSub(textX, static_cast<float>(Scale(24)), textW, static_cast<float>(Scale(17)));

        g.DrawString(m_toastTitle.c_str(), -1, &titleFont, rTitle, &fmt, &titleBrush);
        g.DrawString(m_toastSub.c_str(), -1, &subFont, rSub, &fmt, &subBrush);
    }

    PushLayeredBitmap(m_toastWnd, memDc, xPos, yPos, w, h, alpha);

    SelectObject(memDc, old);
    DeleteObject(hBmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

LRESULT CALLBACK OverlayHud::BadgeWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == kTimerBadge && g_hud) {
        g_hud->RenderBadge();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK OverlayHud::ToastWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == kTimerToast && g_hud) {
        ULONGLONG elapsed = GetTickCount64() - g_hud->m_toastStartMs;
        if (elapsed >= g_hud->m_toastDurMs + kFadeMs) {
            KillTimer(hwnd, kTimerToast);
            ShowWindow(hwnd, SW_HIDE);
            g_hud->m_toastVisible = false;
        } else if (elapsed > g_hud->m_toastDurMs) {
            float t = static_cast<float>(elapsed - g_hud->m_toastDurMs) / static_cast<float>(kFadeMs);
            BYTE alpha = static_cast<BYTE>(std::clamp((1.0f - t) * 255.0f, 0.0f, 255.0f));
            g_hud->RenderToast(alpha);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace zframe
