#include "traywhite/diagnostics/overlay_renderer.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace traywhite {
namespace {
constexpr wchar_t kOverlayClass[] = L"TrayWhite.TaskbarOverlay";
struct Entry {
    HWND hwnd{};
    OverlayTarget target{};
};

std::vector<Entry> g_entries;
bool g_classRegistered = false;

LRESULT CALLBACK OverlayProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool RegisterOverlayClass() {
    if (g_classRegistered) return true;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kOverlayClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    g_classRegistered = true;
    return true;
}

COLORREF SamplePixel(HDC screen, int x, int y, bool& valid) {
    const COLORREF c = GetPixel(screen, x, y);
    valid = c != CLR_INVALID;
    return c;
}

COLORREF Mix(COLORREF a, COLORREF b, double t) {
    const auto channel = [t](BYTE x, BYTE y) {
        return static_cast<BYTE>(std::clamp((1.0 - t) * x + t * y, 0.0, 255.0));
    };
    return RGB(channel(GetRValue(a), GetRValue(b)),
               channel(GetGValue(a), GetGValue(b)),
               channel(GetBValue(a), GetBValue(b)));
}

bool ReadBackgroundCorners(HWND parent, Surface surface, COLORREF (&corners)[4]) {
    RECT r{};
    if (!IsWindow(parent) || !GetWindowRect(parent, &r)) return false;
    const int width = r.right - r.left;
    const int height = r.bottom - r.top;
    if (width < 40 || height < 16) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    POINT points[8]{};
    if (surface == Surface::MainTaskbar) {
        const int xs[4] = {r.left + width/10, r.left + width/4,
                           r.left + width*11/20, r.left + width*7/10};
        const int y1 = r.top + 2, y2 = r.bottom - 3;
        for (int i = 0; i < 4; ++i) {
            points[i] = {xs[i], y1};
            points[i+4] = {xs[i], y2};
        }
    } else {
        points[0] = {r.left + 5, r.top + 5};
        points[1] = {r.right - 6, r.top + 5};
        points[2] = {r.left + 5, r.bottom - 6};
        points[3] = {r.right - 6, r.bottom - 6};
        points[4] = {r.left + width/2, r.top + 5};
        points[5] = {r.left + width/2, r.bottom - 6};
        points[6] = {r.left + 5, r.top + height/2};
        points[7] = {r.right - 6, r.top + height/2};
    }
    unsigned count = 0, red = 0, green = 0, blue = 0;
    for (const auto& p : points) {
        const COLORREF pixel = GetPixel(screen, p.x, p.y);
        if (pixel == CLR_INVALID) continue;
        red += GetRValue(pixel);
        green += GetGValue(pixel);
        blue += GetBValue(pixel);
        ++count;
    }
    ReleaseDC(nullptr, screen);
    if (count < 4) return false;
    const COLORREF average = RGB(red/count, green/count, blue/count);
    for (auto& corner : corners) corner = average;
    return true;
}

void PutPixel(BYTE* bits, int width, int x, int y, COLORREF color) {
    BYTE* p = bits + (static_cast<size_t>(y) * width + x) * 4;
    p[0] = GetBValue(color);
    p[1] = GetGValue(color);
    p[2] = GetRValue(color);
    p[3] = 255;
}

void FillInterpolated(BYTE* bits, int width, int height, const COLORREF (&c)[4]) {
    for (int y = 0; y < height; ++y) {
        const double fy = height > 1 ? static_cast<double>(y) / (height - 1) : 0.0;
        const COLORREF left = Mix(c[0], c[2], fy);
        const COLORREF right = Mix(c[1], c[3], fy);
        for (int x = 0; x < width; ++x) {
            const double fx = width > 1 ? static_cast<double>(x) / (width - 1) : 0.0;
            PutPixel(bits, width, x, y, Mix(left, right, fx));
        }
    }
}

COLORREF Foreground(IconColor color) {
    return color == IconColor::White ? RGB(255,255,255) : RGB(0,0,0);
}

void DrawTextCentered(HDC dc, const wchar_t* text, RECT r, COLORREF color, int height, bool bold = false) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    HFONT font = CreateFontW(height, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HGDIOBJ old = SelectObject(dc, font);
    DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old);
    DeleteObject(font);
}

void DrawClock(HDC dc, const OverlayTarget& target, int width, int height, COLORREF color) {
    wchar_t fallbackTime[64]{}, fallbackDate[64]{};
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, nullptr, nullptr, fallbackTime, ARRAYSIZE(fallbackTime));
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, nullptr, nullptr, fallbackDate, ARRAYSIZE(fallbackDate), nullptr);
    std::wstring timeText = fallbackTime;
    std::wstring dateText = fallbackDate;
    const auto split = target.accessibleName.find_first_of(L"\r\n");
    if (split != std::wstring::npos) {
        std::wstring first = target.accessibleName.substr(0, split);
        dateText = target.accessibleName.substr(split + 1);
        const auto prefix = first.find(L"Clock ");
        if (prefix != std::wstring::npos) first.erase(prefix, 6);
        if (!first.empty()) timeText = first;
        while (!dateText.empty() && (dateText.front() == L' ' || dateText.front() == L'\r' || dateText.front() == L'\n'))
            dateText.erase(dateText.begin());
    }
    RECT top{0, 1, width, height / 2 + 1};
    RECT bottom{0, height / 2 - 1, width, height};
    DrawTextCentered(dc, timeText.c_str(), top, color, std::max(10, height / 4), true);
    DrawTextCentered(dc, dateText.c_str(), bottom, color, std::max(9, height / 5), false);
}

void DrawWifi(HDC dc, int width, int height, COLORREF color) {
    HPEN pen = CreatePen(PS_SOLID, std::max(1, width / 14), color);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    const int cx = width / 2, cy = height * 3 / 4;
    const int radius = std::min(width, height) * 2 / 5;
    for (int band = 0; band < 3; ++band) {
        const int r = radius - band * std::max(3, radius / 3);
        if (r < 3) continue;
        POINT points[17]{};
        for (int i = 0; i <= 16; ++i) {
            const double angle = (200.0 + i * 140.0 / 16.0) * 3.141592653589793 / 180.0;
            points[i] = {cx + static_cast<int>(std::cos(angle) * r),
                         cy + static_cast<int>(std::sin(angle) * r)};
        }
        Polyline(dc, points, 17);
    }
    HBRUSH dot = CreateSolidBrush(color);
    SelectObject(dc, dot);
    Ellipse(dc, cx - 2, cy - 2, cx + 3, cy + 3);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(dot);
    DeleteObject(pen);
}

void DrawVolume(HDC dc, int width, int height, COLORREF color) {
    const int unit = std::max(1, std::min(width, height) / 12);
    POINT speaker[] = {
        {width/8, height*2/5}, {width*2/5, height*2/5},
        {width*3/4, height/5}, {width*3/4, height*4/5},
        {width*2/5, height*3/5}, {width/8, height*3/5}
    };
    HBRUSH brush = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, unit, color);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    Polygon(dc, speaker, ARRAYSIZE(speaker));
    SelectObject(dc, GetStockObject(NULL_BRUSH));
    const int cx = width * 43 / 100;
    const int cy = height / 2;
    for (int band = 0; band < 2; ++band) {
        const double rx = width * (band == 0 ? 0.23 : 0.38);
        const double ry = height * (band == 0 ? 0.30 : 0.43);
        POINT wave[13]{};
        for (int i = 0; i <= 12; ++i) {
            const double angle = (-55.0 + i * 110.0 / 12.0) * 3.141592653589793 / 180.0;
            wave[i] = {cx + static_cast<int>(std::cos(angle) * rx),
                       cy + static_cast<int>(std::sin(angle) * ry)};
        }
        Polyline(dc, wave, 13);
    }
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void DrawChevron(HDC dc, int width, int height, COLORREF color) {
    HPEN pen = CreatePen(PS_SOLID, std::max(2, width / 8), color);
    HGDIOBJ old = SelectObject(dc, pen);
    POINT points[] = {{width/5,height*2/3},{width/2,height/3},{width*4/5,height*2/3}};
    Polyline(dc, points, ARRAYSIZE(points));
    SelectObject(dc, old);
    DeleteObject(pen);
}

void DrawWeChat(HDC dc, int width, int height, COLORREF outer) {
    const int diameter = std::min(width, height) * 4 / 5;
    const int left = (width - diameter) / 2, top = (height - diameter) / 2;
    HPEN outerPen = CreatePen(PS_SOLID, std::max(2, diameter / 12), outer);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    HGDIOBJ oldPen = SelectObject(dc, outerPen);
    Ellipse(dc, left, top, left + diameter, top + diameter);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(outerPen);
    const COLORREF inner = outer == RGB(255,255,255) ? RGB(0,0,0) : RGB(255,255,255);
    RECT text{left + diameter/5, top + diameter/5, left + diameter*4/5, top + diameter*4/5};
    DrawTextCentered(dc, L"文", text, inner, std::max(8, diameter/2), true);
}

void DrawGlyph(HDC dc, const OverlayTarget& target, int width, int height) {
    const COLORREF fg = Foreground(target.color);
    if (target.kind == OverlayKind::ClockDate) {
        DrawClock(dc, target, width, height, fg);
        return;
    }
    if (target.kind == OverlayKind::WifiVolumeGroup) {
        const int half = width / 2;
        int saved = SaveDC(dc);
        IntersectClipRect(dc, 0, 0, half, height);
        DrawWifi(dc, half, height, fg);
        RestoreDC(dc, saved);
        saved = SaveDC(dc);
        SetViewportOrgEx(dc, half, 0, nullptr);
        IntersectClipRect(dc, 0, 0, width - half, height);
        DrawVolume(dc, width - half, height, fg);
        RestoreDC(dc, saved);
        return;
    }

    int glyphSize = std::min(width, height);
    if (std::max(width, height) > glyphSize * 6 / 5) glyphSize = glyphSize * 3 / 4;
    const int x = (width - glyphSize) / 2;
    const int y = (height - glyphSize) / 2;
    const int saved = SaveDC(dc);
    SetViewportOrgEx(dc, x, y, nullptr);
    IntersectClipRect(dc, 0, 0, glyphSize, glyphSize);
    switch (target.kind) {
    case OverlayKind::Wifi: DrawWifi(dc, glyphSize, glyphSize, fg); break;
    case OverlayKind::Volume:
    case OverlayKind::EarTrumpet: DrawVolume(dc, glyphSize, glyphSize, fg); break;
    case OverlayKind::ChineseIme: {
        std::wstring label = target.accessibleName;
        std::wstring lower = label;
        if (!lower.empty()) CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));
        if (lower.find(L"英") != std::wstring::npos || lower.find(L"english") != std::wstring::npos ||
            lower == L"eng" || lower == L"en") {
            label = L"英";
        } else if (lower.find(L"中") != std::wstring::npos || lower.find(L"chinese") != std::wstring::npos ||
                   lower.find(L"pinyin") != std::wstring::npos || lower.empty()) {
            label = L"中";
        } else if (label.size() > 2) {
            label = L"中";
        }
        DrawTextCentered(dc, label.c_str(), RECT{0,0,glyphSize,glyphSize}, fg,
                         std::max(10, glyphSize*2/3), true);
        break;
    }
    case OverlayKind::WeChatIme: DrawWeChat(dc, glyphSize, glyphSize, fg); break;
    case OverlayKind::OverflowChevron: DrawChevron(dc, glyphSize, glyphSize, fg); break;
    case OverlayKind::ClockDate:
    case OverlayKind::WifiVolumeGroup: break;
    }
    RestoreDC(dc, saved);
}

bool IsAboveAnchor(HWND window, HWND anchor);
void PlaceAboveAnchor(HWND window, HWND anchor, const RECT& rect);

bool Render(Entry& entry) {
    if (!IsWindow(entry.hwnd)) return false;
    if (!IsWindow(entry.target.parent) || !IsWindowVisible(entry.target.parent)) {
        if (IsWindowVisible(entry.hwnd)) ShowWindow(entry.hwnd, SW_HIDE);
        return false;
    }
    RECT rect = entry.target.screenRect;
    if (rect.right <= rect.left || rect.bottom <= rect.top) return false;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width < 8 || height < 8 || width > 180 || height > 80) return false;

    COLORREF corners[4]{};
    if (!ReadBackgroundCorners(entry.target.parent, entry.target.surface, corners)) return false;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!memory || !bitmap || !bits) {
        if (bitmap) DeleteObject(bitmap);
        if (memory) DeleteDC(memory);
        if (screen) ReleaseDC(nullptr, screen);
        return false;
    }
    HGDIOBJ oldBitmap = SelectObject(memory, bitmap);
    FillInterpolated(static_cast<BYTE*>(bits), width, height, corners);
    DrawGlyph(memory, entry.target, width, height);
    // GDI drawing does not preserve the alpha byte in a 32-bit DIB.
    // The patch is intentionally opaque so it replaces the old glyph cleanly.
    BYTE* pixelBytes = static_cast<BYTE*>(bits);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            pixelBytes[(static_cast<size_t>(y) * width + x) * 4 + 3] = 255;
        }
    }

    POINT destination{rect.left, rect.top};
    SIZE size{width, height};
    POINT source{0,0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    const BOOL updated = UpdateLayeredWindow(entry.hwnd, screen, &destination, &size,
                                             memory, &source, 0, &blend, ULW_ALPHA);
    SelectObject(memory, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    if (!updated) return false;

    // Keep the overlay unowned to avoid cross-process input-queue attachment.
    // Insert it immediately above the taskbar surface, but below any popup that
    // is already above that surface (calendar, tooltip, or overflow flyout).
    if (!IsAboveAnchor(entry.hwnd, entry.target.parent)) {
        PlaceAboveAnchor(entry.hwnd, entry.target.parent, rect);
    } else if (!IsWindowVisible(entry.hwnd)) {
        SetWindowPos(entry.hwnd, nullptr, rect.left, rect.top, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    return true;
}

bool IsAboveAnchor(HWND window, HWND anchor) {
    HWND current = GetWindow(anchor, GW_HWNDPREV);
    for (unsigned depth = 0; current && depth < 128; ++depth) {
        if (current == window) return true;
        current = GetWindow(current, GW_HWNDPREV);
    }
    return false;
}

void PlaceAboveAnchor(HWND window, HWND anchor, const RECT& rect) {
    HWND insertAfter = GetWindow(anchor, GW_HWNDPREV);
    if (!insertAfter) {
        const LONG_PTR style = GetWindowLongPtrW(anchor, GWL_EXSTYLE);
        insertAfter = (style & WS_EX_TOPMOST) ? HWND_TOPMOST : HWND_TOP;
    }
    SetWindowPos(window, insertAfter, rect.left, rect.top,
                 rect.right - rect.left, rect.bottom - rect.top,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

bool SameKey(const Entry& entry, const OverlayTarget& target) {
    return entry.target.parent == target.parent && entry.target.kind == target.kind;
}

} // namespace

void OverlayRenderer::Update(const std::vector<OverlayTarget>& targets) noexcept {
    try {
        if (!RegisterOverlayClass()) return;
        std::vector<bool> used(g_entries.size(), false);
        for (const auto& target : targets) {
            if (!IsWindow(target.parent)) continue;
            auto it = std::find_if(g_entries.begin(), g_entries.end(), [&](const Entry& e) {
                return SameKey(e, target);
            });
            if (it == g_entries.end()) {
                Entry entry{};
                entry.target = target;
                entry.hwnd = CreateWindowExW(
                    WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                    kOverlayClass, L"", WS_POPUP,
                    0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
                if (!entry.hwnd) continue;
                g_entries.push_back(entry);
                used.push_back(true);
                Render(g_entries.back());
            } else {
                const size_t index = static_cast<size_t>(it - g_entries.begin());
                used[index] = true;
                it->target = target;
                Render(*it);
            }
        }
        for (size_t i = g_entries.size(); i-- > 0;) {
            if (i < used.size() && used[i]) continue;
            if (g_entries[i].hwnd) DestroyWindow(g_entries[i].hwnd);
            g_entries.erase(g_entries.begin() + static_cast<std::ptrdiff_t>(i));
        }
    } catch (...) {}
}

void OverlayRenderer::SetSurfaceColors(IconColor main, IconColor overflow) noexcept {
    for (auto& entry : g_entries) {
        const IconColor next = entry.target.surface == Surface::MainTaskbar ? main : overflow;
        if (entry.target.color != next) {
            entry.target.color = next;
            Render(entry);
        }
    }
}

void OverlayRenderer::Refresh() noexcept {
    for (auto& entry : g_entries) Render(entry);
}

void OverlayRenderer::Clear() noexcept {
    for (auto& entry : g_entries) if (entry.hwnd) DestroyWindow(entry.hwnd);
    g_entries.clear();
}
}
