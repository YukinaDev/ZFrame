#include "region_capture.h"
#include "memory_trim.h"
#include "window_list.h"
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <cmath>
#include <cstring>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace zframe {

namespace {

constexpr uint32_t kPalette[] = {
    0xFFEF4444u, // Red
    0xFFFACC15u, // Yellow
    0xFF38BDF8u, // Cyan
    0xFF22C55Eu, // Green
    0xFFF8FAFCu  // White
};

void AddRoundedRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

RECT NormalizeRect(int x0, int y0, int x1, int y1) {
    RECT r{};
    r.left = std::min(x0, x1);
    r.top = std::min(y0, y1);
    r.right = std::max(x0, x1);
    r.bottom = std::max(y0, y1);
    return r;
}

void ApplyMosaicBlock(uint8_t* bgra, UINT w, UINT h, RECT area, int blockSize = 10) {
    int x0 = std::clamp(static_cast<int>(area.left), 0, static_cast<int>(w));
    int y0 = std::clamp(static_cast<int>(area.top), 0, static_cast<int>(h));
    int x1 = std::clamp(static_cast<int>(area.right), 0, static_cast<int>(w));
    int y1 = std::clamp(static_cast<int>(area.bottom), 0, static_cast<int>(h));
    if (x1 <= x0 || y1 <= y0 || blockSize < 2) return;

    UINT stride = w * 4;
    for (int by = y0; by < y1; by += blockSize) {
        int ey = std::min(by + blockSize, y1);
        for (int bx = x0; bx < x1; bx += blockSize) {
            int ex = std::min(bx + blockSize, x1);
            uint64_t sb = 0, sg = 0, sr = 0, cnt = 0;
            for (int y = by; y < ey; ++y) {
                uint8_t* row = bgra + static_cast<size_t>(y) * stride;
                for (int x = bx; x < ex; ++x) {
                    sb += row[x * 4 + 0];
                    sg += row[x * 4 + 1];
                    sr += row[x * 4 + 2];
                    ++cnt;
                }
            }
            if (cnt == 0) continue;
            uint8_t ab = static_cast<uint8_t>(sb / cnt);
            uint8_t ag = static_cast<uint8_t>(sg / cnt);
            uint8_t ar = static_cast<uint8_t>(sr / cnt);
            for (int y = by; y < ey; ++y) {
                uint8_t* row = bgra + static_cast<size_t>(y) * stride;
                for (int x = bx; x < ex; ++x) {
                    row[x * 4 + 0] = ab;
                    row[x * 4 + 1] = ag;
                    row[x * 4 + 2] = ar;
                    row[x * 4 + 3] = 255;
                }
            }
        }
    }
}

void DrawArrowItem(Gdiplus::Graphics& g, const AnnotItem& item) {
    float x0 = static_cast<float>(item.rect.left);
    float y0 = static_cast<float>(item.rect.top);
    float x1 = static_cast<float>(item.rect.right);
    float y1 = static_cast<float>(item.rect.bottom);
    float dx = x1 - x0;
    float dy = y1 - y0;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len < 2.0f) return;

    float ux = dx / len;
    float uy = dy / len;
    float headLen = std::clamp(item.thickness * 4.5f, 12.0f, std::min(28.0f, len * 0.65f));
    float headHalf = headLen * 0.55f;

    Gdiplus::Color col(static_cast<Gdiplus::ARGB>(item.argb));
    Gdiplus::Pen pen(col, item.thickness);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapFlat);
    g.DrawLine(&pen, x0, y0, x1 - ux * (headLen * 0.65f), y1 - uy * (headLen * 0.65f));

    Gdiplus::PointF tri[3]{
        { x1, y1 },
        { x1 - ux * headLen - uy * headHalf, y1 - uy * headLen + ux * headHalf },
        { x1 - ux * headLen + uy * headHalf, y1 - uy * headLen - ux * headHalf }
    };
    Gdiplus::SolidBrush br(col);
    g.FillPolygon(&br, tri, 3);
}

void DrawVectorItem(Gdiplus::Graphics& g, const AnnotItem& item) {
    if (item.tool == AnnotTool::Mosaic) return;

    if (item.tool == AnnotTool::Arrow) {
        DrawArrowItem(g, item);
        return;
    }

    if (item.tool == AnnotTool::Rect) {
        RECT nr = NormalizeRect(item.rect.left, item.rect.top, item.rect.right, item.rect.bottom);
        if (nr.right - nr.left < 1 || nr.bottom - nr.top < 1) return;
        Gdiplus::Color col(static_cast<Gdiplus::ARGB>(item.argb));
        Gdiplus::Pen pen(col, item.thickness);
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        g.DrawRectangle(&pen,
                        static_cast<float>(nr.left),
                        static_cast<float>(nr.top),
                        static_cast<float>(nr.right - nr.left),
                        static_cast<float>(nr.bottom - nr.top));
        return;
    }

    if (item.pts.size() < 2) return;

    Gdiplus::Color col = (item.tool == AnnotTool::Highlighter)
        ? Gdiplus::Color(110,
                         static_cast<BYTE>((item.argb >> 16) & 0xFF),
                         static_cast<BYTE>((item.argb >> 8) & 0xFF),
                         static_cast<BYTE>(item.argb & 0xFF))
        : Gdiplus::Color(static_cast<Gdiplus::ARGB>(item.argb));

    float w = (item.tool == AnnotTool::Highlighter) ? 18.0f : item.thickness;
    Gdiplus::Pen pen(col, w);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    pen.SetLineJoin(Gdiplus::LineJoinRound);

    std::vector<Gdiplus::PointF> gf;
    gf.reserve(item.pts.size());
    for (const auto& pt : item.pts) {
        gf.emplace_back(static_cast<float>(pt.x), static_cast<float>(pt.y));
    }
    g.DrawLines(&pen, gf.data(), static_cast<INT>(gf.size()));
}

void DrawAnnotationsOnBitmap(Gdiplus::Graphics& g, uint8_t* bgra, UINT w, UINT h, const std::vector<AnnotItem>& items) {
    // 1. Apply Mosaic pixelation first so vector strokes sit cleanly on top.
    for (const auto& it : items) {
        if (it.tool == AnnotTool::Mosaic) {
            RECT nr = NormalizeRect(it.rect.left, it.rect.top, it.rect.right, it.rect.bottom);
            ApplyMosaicBlock(bgra, w, h, nr, 10);
        }
    }
    // 2. Draw anti-aliased vector strokes.
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    for (const auto& it : items) {
        if (it.tool != AnnotTool::Mosaic) {
            DrawVectorItem(g, it);
        }
    }
}

enum BtnId : int {
    BTN_PEN = 1,
    BTN_HILITE,
    BTN_RECT,
    BTN_ARROW,
    BTN_MOSAIC,
    BTN_COLOR0,
    BTN_COLOR1,
    BTN_COLOR2,
    BTN_COLOR3,
    BTN_COLOR4,
    BTN_UNDO,
    BTN_COPY,
    BTN_SAVE,
    BTN_CANCEL
};

struct ToolbarButton {
    int id;
    RECT rc;
};

class RegionOverlay {
public:
    AppConfig cfg;
    RegionCaptureResult result;

    std::vector<uint8_t> baseBgra;
    UINT screenW = 0;
    UINT screenH = 0;
    UINT dpi = 96;

    HWND hwnd = nullptr;
    HDC memDc = nullptr;
    HBITMAP canvasBmp = nullptr;
    void* canvasBits = nullptr;
    HGDIOBJ oldBmp = nullptr;

    bool hasSelection = false;
    bool selecting = false;
    bool drawing = false;
    POINT dragStart{};
    RECT selRect{};

    AnnotTool activeTool = AnnotTool::Pen;
    int colorIdx = 0;
    std::vector<AnnotItem> items;
    AnnotItem currentItem;
    std::vector<ToolbarButton> buttons;
    RECT toolbarRect{};
    int hoverBtnId = 0;
    bool done = false;

    int S(int px) const { return MulDiv(px, static_cast<int>(dpi), 96); }

    void ComputeToolbar() {
        buttons.clear();
        if (!hasSelection || selecting) {
            toolbarRect = RECT{};
            return;
        }

        int btnH = S(28);
        int pad = S(6);
        int gap = S(4);
        int curX = 0;

        auto addW = [&](int id, int w) {
            ToolbarButton b{};
            b.id = id;
            b.rc = RECT{ curX, pad, curX + w, pad + btnH };
            buttons.push_back(b);
            curX += w + gap;
        };

        // Tool buttons
        addW(BTN_PEN,    S(40));
        addW(BTN_HILITE, S(54));
        addW(BTN_RECT,   S(38));
        addW(BTN_ARROW,  S(48));
        addW(BTN_MOSAIC, S(46));
        curX += S(6);

        // Color swatches
        for (int i = 0; i < 5; ++i) {
            addW(BTN_COLOR0 + i, S(20));
        }
        curX += S(6);

        // Action buttons
        addW(BTN_UNDO,   S(44));
        addW(BTN_COPY,   S(46));
        addW(BTN_SAVE,   S(46));
        addW(BTN_CANCEL, S(28));

        int totalW = curX - gap + pad;
        int totalH = btnH + pad * 2;

        int tx = selRect.right - totalW;
        if (tx < S(8)) tx = selRect.left;
        if (tx + totalW > static_cast<int>(screenW) - S(8)) {
            tx = static_cast<int>(screenW) - totalW - S(8);
        }
        if (tx < S(8)) tx = S(8);

        int ty = selRect.bottom + S(8);
        if (ty + totalH > static_cast<int>(screenH) - S(8)) {
            ty = selRect.top - totalH - S(8);
        }
        if (ty < S(8)) ty = S(8);

        toolbarRect = RECT{ tx, ty, tx + totalW, ty + totalH };
        for (auto& b : buttons) {
            OffsetRect(&b.rc, tx + pad, ty);
        }
    }

    int HitTestToolbar(POINT pt) const {
        if (!hasSelection || selecting) return 0;
        for (const auto& b : buttons) {
            if (PtInRect(&b.rc, pt)) return b.id;
        }
        return 0;
    }

    void Render() {
        if (!canvasBits || !memDc) return;

        // 1. Copy base frozen screen image directly into DIBSection.
        std::memcpy(canvasBits, baseBgra.data(), static_cast<size_t>(screenW) * screenH * 4);

        // 2. Apply Mosaic items directly on the canvas buffer (base + preview).
        if (!items.empty()) {
            for (const auto& it : items) {
                if (it.tool == AnnotTool::Mosaic) {
                    ApplyMosaicBlock(static_cast<uint8_t*>(canvasBits), screenW, screenH,
                                     NormalizeRect(it.rect.left, it.rect.top, it.rect.right, it.rect.bottom), 10);
                }
            }
        }
        if (drawing && currentItem.tool == AnnotTool::Mosaic) {
            ApplyMosaicBlock(static_cast<uint8_t*>(canvasBits), screenW, screenH,
                             NormalizeRect(currentItem.rect.left, currentItem.rect.top, currentItem.rect.right, currentItem.rect.bottom), 10);
        }

        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        // 3. Draw committed and active vector annotations clipped to selRect.
        if (hasSelection) {
            Gdiplus::Rect clipR(selRect.left, selRect.top,
                                selRect.right - selRect.left, selRect.bottom - selRect.top);
            g.SetClip(clipR);
            for (const auto& it : items) {
                if (it.tool != AnnotTool::Mosaic) DrawVectorItem(g, it);
            }
            if (drawing && currentItem.tool != AnnotTool::Mosaic) {
                DrawVectorItem(g, currentItem);
            }
            g.ResetClip();
        }

        // 4. Draw dark scrim outside the selection rectangle.
        Gdiplus::SolidBrush scrim(Gdiplus::Color(125, 8, 11, 16));
        if (!hasSelection) {
            g.FillRectangle(&scrim, 0, 0, static_cast<INT>(screenW), static_cast<INT>(screenH));
        } else {
            int l = selRect.left, t = selRect.top, r = selRect.right, b = selRect.bottom;
            g.FillRectangle(&scrim, 0, 0, static_cast<INT>(screenW), t);
            g.FillRectangle(&scrim, 0, b, static_cast<INT>(screenW), static_cast<INT>(screenH) - b);
            g.FillRectangle(&scrim, 0, t, l, b - t);
            g.FillRectangle(&scrim, r, t, static_cast<INT>(screenW) - r, b - t);

            // Selection border
            Gdiplus::Pen border(Gdiplus::Color(255, 56, 189, 248), 2.0f);
            g.DrawRectangle(&border, l, t, r - l, b - t);

            // Dimension pill
            int rw = r - l, rh = b - t;
            std::wstring dimTxt = std::to_wstring(rw) + L" x " + std::to_wstring(rh);
            Gdiplus::Font dimFont(L"Segoe UI Semibold", static_cast<float>(S(11)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::RectF box{};
            g.MeasureString(dimTxt.c_str(), -1, &dimFont, Gdiplus::PointF(0, 0), &box);
            int pw = static_cast<int>(box.Width) + S(12);
            int ph = S(22);
            int px = l;
            int py = (t - ph - S(6) >= 0) ? (t - ph - S(6)) : (t + S(6));
            Gdiplus::GraphicsPath dPath;
            AddRoundedRectPath(dPath, static_cast<float>(px), static_cast<float>(py), static_cast<float>(pw), static_cast<float>(ph), static_cast<float>(S(5)));
            Gdiplus::SolidBrush dBg(Gdiplus::Color(220, 15, 20, 28));
            g.FillPath(&dBg, &dPath);
            Gdiplus::SolidBrush dFg(Gdiplus::Color(255, 241, 245, 249));
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            g.DrawString(dimTxt.c_str(), -1, &dimFont,
                         Gdiplus::RectF(static_cast<float>(px), static_cast<float>(py), static_cast<float>(pw), static_cast<float>(ph)),
                         &sf, &dFg);
        }

        // 5. Top-center hint pill before selection is finalized.
        if (!hasSelection || selecting) {
            const wchar_t* hint = L"Drag to select region  |  Esc / Right-click to cancel";
            Gdiplus::Font hf(L"Segoe UI Semibold", static_cast<float>(S(12)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            int hw = S(330), hh = S(30);
            int hx = (static_cast<int>(screenW) - hw) / 2;
            int hy = S(20);
            Gdiplus::GraphicsPath hp;
            AddRoundedRectPath(hp, static_cast<float>(hx), static_cast<float>(hy), static_cast<float>(hw), static_cast<float>(hh), static_cast<float>(S(7)));
            Gdiplus::SolidBrush hBg(Gdiplus::Color(220, 15, 20, 28));
            Gdiplus::Pen hBorder(Gdiplus::Color(70, 255, 255, 255), 1.0f);
            g.FillPath(&hBg, &hp);
            g.DrawPath(&hBorder, &hp);
            Gdiplus::SolidBrush hFg(Gdiplus::Color(245, 241, 245, 249));
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
            g.DrawString(hint, -1, &hf,
                         Gdiplus::RectF(static_cast<float>(hx), static_cast<float>(hy), static_cast<float>(hw), static_cast<float>(hh)),
                         &sf, &hFg);
        }

        // 6. Floating annotation toolbar.
        if (hasSelection && !selecting && !buttons.empty()) {
            Gdiplus::GraphicsPath tbPath;
            AddRoundedRectPath(tbPath,
                               static_cast<float>(toolbarRect.left),
                               static_cast<float>(toolbarRect.top),
                               static_cast<float>(toolbarRect.right - toolbarRect.left),
                               static_cast<float>(toolbarRect.bottom - toolbarRect.top),
                               static_cast<float>(S(8)));
            Gdiplus::SolidBrush tbBg(Gdiplus::Color(238, 18, 22, 30));
            Gdiplus::Pen tbBorder(Gdiplus::Color(80, 148, 163, 184), 1.0f);
            g.FillPath(&tbBg, &tbPath);
            g.DrawPath(&tbBorder, &tbPath);

            Gdiplus::Font bf(L"Segoe UI Semibold", static_cast<float>(S(11)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            Gdiplus::StringFormat sf;
            sf.SetAlignment(Gdiplus::StringAlignmentCenter);
            sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);

            for (const auto& b : buttons) {
                Gdiplus::RectF rf(static_cast<float>(b.rc.left), static_cast<float>(b.rc.top),
                                  static_cast<float>(b.rc.right - b.rc.left), static_cast<float>(b.rc.bottom - b.rc.top));

                if (b.id >= BTN_COLOR0 && b.id <= BTN_COLOR4) {
                    int idx = b.id - BTN_COLOR0;
                    float cx = rf.X + rf.Width * 0.5f;
                    float cy = rf.Y + rf.Height * 0.5f;
                    float rad = static_cast<float>(S(7));
                    if (idx == colorIdx) {
                        Gdiplus::Pen ring(Gdiplus::Color(255, 255, 255, 255), 2.0f);
                        g.DrawEllipse(&ring, cx - rad - 2.0f, cy - rad - 2.0f, (rad + 2.0f) * 2.0f, (rad + 2.0f) * 2.0f);
                    }
                    Gdiplus::SolidBrush sw(Gdiplus::Color(static_cast<Gdiplus::ARGB>(kPalette[idx])));
                    g.FillEllipse(&sw, cx - rad, cy - rad, rad * 2.0f, rad * 2.0f);
                    continue;
                }

                bool active = (b.id == BTN_PEN && activeTool == AnnotTool::Pen) ||
                              (b.id == BTN_HILITE && activeTool == AnnotTool::Highlighter) ||
                              (b.id == BTN_RECT && activeTool == AnnotTool::Rect) ||
                              (b.id == BTN_ARROW && activeTool == AnnotTool::Arrow) ||
                              (b.id == BTN_MOSAIC && activeTool == AnnotTool::Mosaic);
                bool hover = (b.id == hoverBtnId);

                Gdiplus::Color bgCol = Gdiplus::Color(0, 0, 0, 0);
                if (b.id == BTN_SAVE) bgCol = hover ? Gdiplus::Color(255, 14, 165, 233) : Gdiplus::Color(220, 2, 132, 199);
                else if (active)      bgCol = Gdiplus::Color(210, 56, 189, 248);
                else if (hover)       bgCol = Gdiplus::Color(110, 71, 85, 105);

                if (bgCol.GetA() > 0) {
                    Gdiplus::GraphicsPath bp;
                    AddRoundedRectPath(bp, rf.X, rf.Y, rf.Width, rf.Height, static_cast<float>(S(5)));
                    Gdiplus::SolidBrush bb(bgCol);
                    g.FillPath(&bb, &bp);
                }

                const wchar_t* label = L"";
                switch (b.id) {
                case BTN_PEN:    label = L"Pen";   break;
                case BTN_HILITE: label = L"Marker";break;
                case BTN_RECT:   label = L"Box";   break;
                case BTN_ARROW:  label = L"Arrow"; break;
                case BTN_MOSAIC: label = L"Blur";  break;
                case BTN_UNDO:   label = L"Undo";  break;
                case BTN_COPY:   label = L"Copy";  break;
                case BTN_SAVE:   label = L"Save";  break;
                case BTN_CANCEL: label = L"X";     break;
                }
                Gdiplus::Color fgCol = (active && b.id != BTN_SAVE)
                    ? Gdiplus::Color(255, 15, 23, 42)
                    : Gdiplus::Color(255, 241, 245, 249);
                if (b.id == BTN_CANCEL && hover) fgCol = Gdiplus::Color(255, 248, 113, 113);
                Gdiplus::SolidBrush fb(fgCol);
                g.DrawString(label, -1, &bf, rf, &sf, &fb);
            }
        }
    }

    void Blit(HDC targetDc) {
        if (!memDc || !targetDc) return;
        BitBlt(targetDc, 0, 0, static_cast<int>(screenW), static_cast<int>(screenH), memDc, 0, 0, SRCCOPY);
    }

    void Repaint() {
        Render();
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }

    void Finalize(bool copyOnly, bool cancelled) {
        if (cancelled || !hasSelection) {
            result.cancelled = true;
            done = true;
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return;
        }

        std::vector<uint8_t> outBgra;
        UINT ow = 0, oh = 0;
        RenderAnnotatedRegion(baseBgra.data(), screenW, screenH, selRect, items, outBgra, ow, oh);
        if (ow == 0 || oh == 0) {
            result.cancelled = true;
            done = true;
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            return;
        }

        ScreenshotResult sr = SaveBgraBufferPublic(cfg, L"", ow, oh, outBgra.data(), ow * 4, copyOnly);
        result.ok = sr.ok;
        result.copiedOnly = copyOnly;
        result.width = sr.width;
        result.height = sr.height;
        result.filePath = sr.filePath;
        result.error = sr.error;
        done = true;
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }

    void HandleToolbarClick(int id) {
        switch (id) {
        case BTN_PEN:    activeTool = AnnotTool::Pen; break;
        case BTN_HILITE: activeTool = AnnotTool::Highlighter; break;
        case BTN_RECT:   activeTool = AnnotTool::Rect; break;
        case BTN_ARROW:  activeTool = AnnotTool::Arrow; break;
        case BTN_MOSAIC: activeTool = AnnotTool::Mosaic; break;
        case BTN_COLOR0: case BTN_COLOR1: case BTN_COLOR2: case BTN_COLOR3: case BTN_COLOR4:
            colorIdx = id - BTN_COLOR0;
            break;
        case BTN_UNDO:
            if (!items.empty()) items.pop_back();
            break;
        case BTN_COPY:   Finalize(true, false); return;
        case BTN_SAVE:   Finalize(false, false); return;
        case BTN_CANCEL: Finalize(false, true); return;
        }
        Repaint();
    }
};

RegionOverlay* g_overlay = nullptr;

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_overlay) return DefWindowProcW(hwnd, msg, wp, lp);
    auto* o = g_overlay;

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        o->Blit(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_SETCURSOR:
        SetCursor(LoadCursor(nullptr, (o->hoverBtnId != 0) ? IDC_HAND : IDC_CROSS));
        return TRUE;

    case WM_LBUTTONDOWN: {
        POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
        int hit = o->HitTestToolbar(pt);
        if (hit != 0) {
            o->HandleToolbarClick(hit);
            return 0;
        }

        if (!o->hasSelection) {
            o->selecting = true;
            o->dragStart = pt;
            o->selRect = RECT{ pt.x, pt.y, pt.x, pt.y };
            SetCapture(hwnd);
            o->Repaint();
            return 0;
        }

        if (PtInRect(&o->selRect, pt)) {
            o->drawing = true;
            o->currentItem = AnnotItem{};
            o->currentItem.tool = o->activeTool;
            o->currentItem.argb = kPalette[o->colorIdx];
            o->currentItem.thickness = 3.0f;
            o->currentItem.rect = RECT{ pt.x, pt.y, pt.x, pt.y };
            o->currentItem.pts.push_back(pt);
            SetCapture(hwnd);
            o->Repaint();
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
        if (o->selecting) {
            o->hasSelection = true;
            o->selRect = NormalizeRect(o->dragStart.x, o->dragStart.y, pt.x, pt.y);
            o->Repaint();
            return 0;
        }
        if (o->drawing) {
            pt.x = std::clamp(pt.x, o->selRect.left, o->selRect.right);
            pt.y = std::clamp(pt.y, o->selRect.top, o->selRect.bottom);
            o->currentItem.rect.right = pt.x;
            o->currentItem.rect.bottom = pt.y;
            if (o->currentItem.tool == AnnotTool::Pen || o->currentItem.tool == AnnotTool::Highlighter) {
                o->currentItem.pts.push_back(pt);
            }
            o->Repaint();
            return 0;
        }

        int newHover = o->HitTestToolbar(pt);
        if (newHover != o->hoverBtnId) {
            o->hoverBtnId = newHover;
            o->Repaint();
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (o->selecting) {
            o->selecting = false;
            ReleaseCapture();
            int rw = o->selRect.right - o->selRect.left;
            int rh = o->selRect.bottom - o->selRect.top;
            if (rw < 4 || rh < 4) {
                o->hasSelection = false;
            } else {
                o->hasSelection = true;
                o->ComputeToolbar();
            }
            o->Repaint();
            return 0;
        }
        if (o->drawing) {
            o->drawing = false;
            ReleaseCapture();
            o->items.push_back(std::move(o->currentItem));
            o->currentItem = AnnotItem{};
            o->Repaint();
            return 0;
        }
        return 0;
    }

    case WM_RBUTTONUP:
        o->Finalize(false, true);
        return 0;

    case WM_KEYDOWN: {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (wp == VK_ESCAPE) {
            o->Finalize(false, true);
        } else if (wp == VK_RETURN) {
            o->Finalize(false, false);
        } else if (ctrl && wp == 'Z') {
            if (!o->items.empty()) {
                o->items.pop_back();
                o->Repaint();
            }
        } else if (ctrl && wp == 'C') {
            o->Finalize(true, false);
        } else if (ctrl && wp == 'S') {
            o->Finalize(false, false);
        }
        return 0;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (!o->done) o->result.cancelled = true;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void RenderAnnotatedRegion(const uint8_t* fullBgra, UINT fullW, UINT fullH,
                           RECT cropRect, const std::vector<AnnotItem>& items,
                           std::vector<uint8_t>& outBgra, UINT& outW, UINT& outH) {
    outBgra.clear();
    outW = 0;
    outH = 0;
    if (!fullBgra || fullW == 0 || fullH == 0) return;

    RECT nr = NormalizeRect(cropRect.left, cropRect.top, cropRect.right, cropRect.bottom);
    nr.left = std::clamp(nr.left, 0L, static_cast<LONG>(fullW));
    nr.top = std::clamp(nr.top, 0L, static_cast<LONG>(fullH));
    nr.right = std::clamp(nr.right, 0L, static_cast<LONG>(fullW));
    nr.bottom = std::clamp(nr.bottom, 0L, static_cast<LONG>(fullH));
    if (nr.right <= nr.left || nr.bottom <= nr.top) return;

    outW = static_cast<UINT>(nr.right - nr.left);
    outH = static_cast<UINT>(nr.bottom - nr.top);
    const UINT srcStride = fullW * 4;
    const UINT dstStride = outW * 4;
    outBgra.resize(static_cast<size_t>(dstStride) * outH);

    for (UINT y = 0; y < outH; ++y) {
        const uint8_t* s = fullBgra + static_cast<size_t>(nr.top + y) * srcStride + static_cast<size_t>(nr.left) * 4;
        uint8_t* d = outBgra.data() + static_cast<size_t>(y) * dstStride;
        for (UINT x = 0; x < outW; ++x) {
            d[x * 4 + 0] = s[x * 4 + 0];
            d[x * 4 + 1] = s[x * 4 + 1];
            d[x * 4 + 2] = s[x * 4 + 2];
            d[x * 4 + 3] = 255;
        }
    }

    if (!items.empty()) {
        std::vector<AnnotItem> localItems;
        localItems.reserve(items.size());
        for (const auto& it : items) {
            AnnotItem copy = it;
            OffsetRect(&copy.rect, -nr.left, -nr.top);
            for (auto& pt : copy.pts) {
                pt.x -= nr.left;
                pt.y -= nr.top;
            }
            localItems.push_back(std::move(copy));
        }

        Gdiplus::GdiplusStartupInput input;
        ULONG_PTR tok = 0;
        if (Gdiplus::GdiplusStartup(&tok, &input, nullptr) == Gdiplus::Ok) {
            {
                Gdiplus::Bitmap bmp(static_cast<INT>(outW), static_cast<INT>(outH),
                                    static_cast<INT>(dstStride), PixelFormat32bppARGB, outBgra.data());
                Gdiplus::Graphics g(&bmp);
                DrawAnnotationsOnBitmap(g, outBgra.data(), outW, outH, localItems);
            }
            Gdiplus::GdiplusShutdown(tok);
        }
    }
}

RegionCaptureResult RunRegionCapture(HINSTANCE hInst, const AppConfig& cfg, HMONITOR targetMonitor) {
    RegionOverlay overlay;
    overlay.cfg = cfg;

    HMONITOR mon = targetMonitor ? targetMonitor : GetCursorMonitor();
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    int monLeft = 0, monTop = 0;
    if (mon && GetMonitorInfoW(mon, &mi)) {
        monLeft = mi.rcMonitor.left;
        monTop  = mi.rcMonitor.top;
    }

    if (!CaptureDesktopBgra(nullptr, overlay.baseBgra, overlay.screenW, overlay.screenH, overlay.result.error, mon)) {
        return overlay.result;
    }

    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR gdiTok = 0;
    if (Gdiplus::GdiplusStartup(&gdiTok, &input, nullptr) != Gdiplus::Ok) {
        overlay.result.error = L"Failed to initialize GDI+ for region capture.";
        return overlay.result;
    }

    HDC screenDc = GetDC(nullptr);
    overlay.dpi = screenDc ? static_cast<UINT>(GetDeviceCaps(screenDc, LOGPIXELSX)) : 96;
    if (overlay.dpi < 96) overlay.dpi = 96;

    overlay.memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = static_cast<LONG>(overlay.screenW);
    bi.bmiHeader.biHeight = -static_cast<LONG>(overlay.screenH);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    overlay.canvasBmp = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &overlay.canvasBits, nullptr, 0);
    if (overlay.memDc && overlay.canvasBmp) {
        overlay.oldBmp = SelectObject(overlay.memDc, overlay.canvasBmp);
    }
    if (screenDc) ReleaseDC(nullptr, screenDc);

    if (!overlay.canvasBits) {
        if (overlay.memDc) DeleteDC(overlay.memDc);
        if (overlay.canvasBmp) DeleteObject(overlay.canvasBmp);
        Gdiplus::GdiplusShutdown(gdiTok);
        overlay.result.error = L"Failed to allocate region capture canvas.";
        return overlay.result;
    }

    static bool s_registered = false;
    const wchar_t* cls = L"ZFrameRegionOverlay";
    if (!s_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = OverlayWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
        wc.lpszClassName = cls;
        RegisterClassExW(&wc);
        s_registered = true;
    }

    g_overlay = &overlay;
    overlay.hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        cls,
        L"ZFrame Region Capture",
        WS_POPUP,
        monLeft, monTop,
        static_cast<int>(overlay.screenW),
        static_cast<int>(overlay.screenH),
        nullptr, nullptr, hInst, nullptr
    );

    if (!overlay.hwnd) {
        g_overlay = nullptr;
        SelectObject(overlay.memDc, overlay.oldBmp);
        DeleteObject(overlay.canvasBmp);
        DeleteDC(overlay.memDc);
        Gdiplus::GdiplusShutdown(gdiTok);
        overlay.result.error = L"Failed to create region overlay window.";
        return overlay.result;
    }

    UINT winDpi = GetDpiForWindow(overlay.hwnd);
    if (winDpi >= 96) overlay.dpi = winDpi;

    SetWindowDisplayAffinity(overlay.hwnd, WDA_EXCLUDEFROMCAPTURE);
    overlay.Render();
    ShowWindow(overlay.hwnd, SW_SHOW);
    SetForegroundWindow(overlay.hwnd);
    SetFocus(overlay.hwnd);

    // Local modal message loop so TrayApp stays completely responsive once closed.
    MSG msg{};
    while (IsWindow(overlay.hwnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_overlay = nullptr;
    SelectObject(overlay.memDc, overlay.oldBmp);
    DeleteObject(overlay.canvasBmp);
    DeleteDC(overlay.memDc);
    Gdiplus::GdiplusShutdown(gdiTok);
    overlay.baseBgra.clear();
    overlay.baseBgra.shrink_to_fit();
    TrimIdleMemory();
    return overlay.result;
}

} // namespace zframe
