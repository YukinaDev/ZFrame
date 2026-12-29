#include "overlay_hud.h"
#include <objidl.h>
#include <gdiplus.h>
#include <cwchar>
#include <algorithm>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace nvsnap {

namespace {
constexpr UINT_PTR kTimerBadge = 1;
constexpr UINT_PTR kTimerToast = 2;
constexpr UINT     kFadeMs     = 220;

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
    case ToastKind::Recording:  return Gdiplus::Color(255, 239, 68, 68);   // red #EF4444
    case ToastKind::SavedVideo: return Gdiplus::Color(255, 96, 165, 250);  // sky #60A5FA
    case ToastKind::Error:      return Gdiplus::Color(255, 248, 113, 113); // coral #F87171
    default:                    return Gdiplus::Color(255, 74, 222, 128);  // green #4ADE80
    }
}

void PushLayeredBitmap(HWND hwnd, HDC memDc, HBITMAP hBmp, int x, int y, int w, int h, BYTE globalAlpha) {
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
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    HDC hdc = GetDC(nullptr);
    UINT dpi = hdc ? static_cast<UINT>(GetDeviceCaps(hdc, LOGPIXELSX)) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    (void)hMon;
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
    bc.lpszClassName = L"NVSnapHudBadge";
    RegisterClassExW(&bc);

    WNDCLASSEXW tc{};
    tc.cbSize = sizeof(tc);
    tc.lpfnWndProc = ToastWndProc;
    tc.hInstance = hInst;
    tc.lpszClassName = L"NVSnapHudToast";
    RegisterClassExW(&tc);

    const DWORD exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;

    m_badgeWnd = CreateWindowExW(exStyle, bc.lpszClassName, L"", WS_POPUP, 0, 0, Scale(124), Scale(34), nullptr, nullptr, hInst, nullptr);
    m_toastWnd = CreateWindowExW(exStyle, tc.lpszClassName, L"", WS_POPUP, 0, 0, Scale(310), Scale(54), nullptr, nullptr, hInst, nullptr);

    // Exclude both indicator windows from screenshots and video captures (Windows 10 2004+ / Windows 11).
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

void OverlayHud::PositionBadge() {
    if (!m_badgeWnd) return;
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int w = Scale(124);
    int x = sw - w - Scale(24);
    int y = Scale(24);
    SetWindowPos(m_badgeWnd, HWND_TOPMOST, x, y, w, Scale(34), SWP_NOACTIVATE);
}

void OverlayHud::PositionToast() {
    if (!m_toastWnd) return;
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int w = Scale(310);
    int x = sw - w - Scale(24);
    int y = m_recording ? Scale(68) : Scale(24);
    SetWindowPos(m_toastWnd, HWND_TOPMOST, x, y, w, Scale(54), SWP_NOACTIVATE);
}

void OverlayHud::SetRecording(bool recording) {
    m_recording = recording;
    if (!m_badgeWnd) return;

    if (recording) {
        m_dpi = GetPrimaryDpi();
        m_recStartMs = GetTickCount64();
        m_pulseOn = true;
        PositionBadge();
        RenderBadge();
        ShowWindow(m_badgeWnd, SW_SHOWNOACTIVATE);
        SetTimer(m_badgeWnd, kTimerBadge, 500, nullptr);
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
    m_dpi = GetPrimaryDpi();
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

    int w = Scale(124);
    int h = Scale(34);
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int xPos = sw - w - Scale(24);
    int yPos = Scale(24);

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

        // Full capsule dark translucent pill (#CC121418) + subtle 1px border (#38FFFFFF)
        Gdiplus::GraphicsPath path;
        AddRoundedRect(path, 0.5f, 0.5f, static_cast<float>(w - 1), static_cast<float>(h - 1), static_cast<float>(h) * 0.5f);
        Gdiplus::SolidBrush bg(Gdiplus::Color(204, 18, 20, 24));
        g.FillPath(&bg, &path);
        Gdiplus::Pen border(Gdiplus::Color(56, 255, 255, 255), 1.0f);
        g.DrawPath(&border, &path);

        // Pulsing red recording dot
        float dotSz = static_cast<float>(Scale(10));
        float dotX = static_cast<float>(Scale(14));
        float dotY = (static_cast<float>(h) - dotSz) * 0.5f;
        BYTE dotAlpha = m_pulseOn ? 255 : 130;
        Gdiplus::SolidBrush dotGlow(Gdiplus::Color(static_cast<BYTE>(dotAlpha / 3), 239, 68, 68));
        g.FillEllipse(&dotGlow, dotX - 2.0f, dotY - 2.0f, dotSz + 4.0f, dotSz + 4.0f);
        Gdiplus::SolidBrush dot(Gdiplus::Color(dotAlpha, 239, 68, 68));
        g.FillEllipse(&dot, dotX, dotY, dotSz, dotSz);

        // Elapsed timer text: REC 00:12
        ULONGLONG elapsedSec = (GetTickCount64() - m_recStartMs) / 1000ULL;
        unsigned long long mm = elapsedSec / 60ULL;
        unsigned long long ss = elapsedSec % 60ULL;
        wchar_t label[32]{};
        swprintf_s(label, L"REC %02llu:%02llu", mm, ss);

        Gdiplus::Font font(L"Segoe UI Semibold", static_cast<float>(Scale(13)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush textBrush(Gdiplus::Color(245, 248, 250, 252));
        Gdiplus::RectF rect(static_cast<float>(Scale(30)), 0.0f, static_cast<float>(w - Scale(38)), static_cast<float>(h));
        Gdiplus::StringFormat fmt;
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetAlignment(Gdiplus::StringAlignmentNear);
        g.DrawString(label, -1, &font, rect, &fmt, &textBrush);
    }

    PushLayeredBitmap(m_badgeWnd, memDc, hBmp, xPos, yPos, w, h, 255);

    SelectObject(memDc, old);
    DeleteObject(hBmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

void OverlayHud::RenderToast(BYTE alpha) {
    if (!m_toastWnd) return;

    int w = Scale(310);
    int h = Scale(54);
    int sw = GetSystemMetrics(SM_CXSCREEN);
    int xPos = sw - w - Scale(24);
    int yPos = m_recording ? Scale(68) : Scale(24);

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

        // Translucent dark rounded card (#D4121418) + subtle 1px border (#38FFFFFF)
        Gdiplus::GraphicsPath path;
        AddRoundedRect(path, 0.5f, 0.5f, static_cast<float>(w - 1), static_cast<float>(h - 1), static_cast<float>(Scale(8)));
        Gdiplus::SolidBrush bg(Gdiplus::Color(212, 18, 20, 24));
        g.FillPath(&bg, &path);
        Gdiplus::Pen border(Gdiplus::Color(56, 255, 255, 255), 1.0f);
        g.DrawPath(&border, &path);

        // 3px colored left accent bar
        Gdiplus::Color accentCol = AccentForToast(m_toastKind);
        Gdiplus::GraphicsPath accPath;
        float accW = static_cast<float>(Scale(3));
        float accH = static_cast<float>(h - Scale(20));
        AddRoundedRect(accPath, static_cast<float>(Scale(10)), static_cast<float>(Scale(10)), accW, accH, 1.5f);
        Gdiplus::SolidBrush accBrush(accentCol);
        g.FillPath(&accBrush, &accPath);

        Gdiplus::Font titleFont(L"Segoe UI Semibold", static_cast<float>(Scale(13)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font subFont(L"Segoe UI", static_cast<float>(Scale(11)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        Gdiplus::SolidBrush titleBrush(Gdiplus::Color(250, 248, 250, 252));
        Gdiplus::SolidBrush subBrush(Gdiplus::Color(220, 170, 180, 195));

        Gdiplus::StringFormat fmt;
        fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);

        float textX = static_cast<float>(Scale(22));
        float textW = static_cast<float>(w - Scale(34));

        Gdiplus::RectF rTitle(textX, static_cast<float>(Scale(7)), textW, static_cast<float>(Scale(21)));
        Gdiplus::RectF rSub(textX, static_cast<float>(Scale(27)), textW, static_cast<float>(Scale(19)));

        g.DrawString(m_toastTitle.c_str(), -1, &titleFont, rTitle, &fmt, &titleBrush);
        g.DrawString(m_toastSub.c_str(), -1, &subFont, rSub, &fmt, &subBrush);
    }

    PushLayeredBitmap(m_toastWnd, memDc, hBmp, xPos, yPos, w, h, alpha);

    SelectObject(memDc, old);
    DeleteObject(hBmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

LRESULT CALLBACK OverlayHud::BadgeWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == kTimerBadge && g_hud) {
        g_hud->m_pulseOn = !g_hud->m_pulseOn;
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

} // namespace nvsnap
