#include "traywhite/diagnostics/overlay_renderer.h"

#include <windows.h>
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace traywhite {
namespace {
constexpr wchar_t kOverlayClass[] = L"TrayWhite.TaskbarOverlay";

struct Entry {
    HWND hwnd{};
    OverlayTarget target{};
    bool rendered{false};
};

struct PixelColor {
    double r{};
    double g{};
    double b{};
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

double Luminance(const PixelColor& c) {
    return 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
}

PixelColor ReadPixel(const BYTE* source, int width, int x, int y) {
    const BYTE* p = source + (static_cast<size_t>(y) * static_cast<size_t>(width) +
                              static_cast<size_t>(x)) * 4;
    return PixelColor{static_cast<double>(p[2]), static_cast<double>(p[1]),
                      static_cast<double>(p[0])};
}

BYTE BlendChannel(double background, double foreground, double alpha) {
    return static_cast<BYTE>(std::clamp(
        std::lround(background * (1.0 - alpha) + foreground * alpha), 0L, 255L));
}

// Recolor the captured original glyph pixels rather than drawing substitute icons.
// A local ring estimates the translucent taskbar background at each pixel. The
// contrast mask retains the source silhouette and its anti-aliased edge coverage.
bool RecolorCapturedPixels(BYTE* bits, int width, int height, IconColor color) {
    if (!bits || width < 8 || height < 8) return false;
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<BYTE> original(bits, bits + pixelCount * 4);
    std::vector<PixelColor> backgrounds(pixelCount);
    std::vector<double> contrasts;
    contrasts.reserve(pixelCount);

    const int radius = std::clamp(std::min(width, height) / 3, 2, 5);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            PixelColor sum{};
            unsigned count = 0;
            const POINT offsets[] = {
                {-radius, -radius}, {0, -radius}, {radius, -radius},
                {-radius, 0},                         {radius, 0},
                {-radius, radius},  {0, radius},  {radius, radius}
            };
            for (const auto& offset : offsets) {
                const int sx = std::clamp(static_cast<int>(x + offset.x), 0, width - 1);
                const int sy = std::clamp(static_cast<int>(y + offset.y), 0, height - 1);
                const PixelColor sample = ReadPixel(original.data(), width, sx, sy);
                sum.r += sample.r;
                sum.g += sample.g;
                sum.b += sample.b;
                ++count;
            }
            const PixelColor background{
                sum.r / count, sum.g / count, sum.b / count
            };
            const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) +
                                 static_cast<size_t>(x);
            backgrounds[index] = background;
            const double difference = std::abs(
                Luminance(ReadPixel(original.data(), width, x, y)) - Luminance(background));
            contrasts.push_back(difference);
        }
    }

    std::sort(contrasts.begin(), contrasts.end());
    const size_t percentileIndex = std::min(
        contrasts.size() - 1, (contrasts.size() * 95) / 100);
    const double peakContrast = contrasts[percentileIndex];
    if (peakContrast < 7.0) return false;

    const double threshold = std::max(2.5, peakContrast * 0.10);
    const double denominator = std::max(1.0, peakContrast - threshold);
    const double foregroundR = color == IconColor::White ? 255.0 : 0.0;
    const double foregroundG = foregroundR;
    const double foregroundB = foregroundR;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) +
                                 static_cast<size_t>(x);
            const PixelColor source = ReadPixel(original.data(), width, x, y);
            const double difference = std::abs(Luminance(source) - Luminance(backgrounds[index]));
            const double alpha = std::clamp((difference - threshold) / denominator, 0.0, 1.0);
            BYTE* destination = bits + index * 4;
            if (alpha >= 0.025) {
                destination[0] = BlendChannel(backgrounds[index].b, foregroundB, alpha);
                destination[1] = BlendChannel(backgrounds[index].g, foregroundG, alpha);
                destination[2] = BlendChannel(backgrounds[index].r, foregroundR, alpha);
            } else {
                destination[0] = original[index * 4];
                destination[1] = original[index * 4 + 1];
                destination[2] = original[index * 4 + 2];
            }
            destination[3] = 255;
        }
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

bool Render(Entry& entry) {
    if (!IsWindow(entry.hwnd)) return false;
    if (!IsWindow(entry.target.parent) || !IsWindowVisible(entry.target.parent)) {
        if (IsWindowVisible(entry.hwnd)) ShowWindow(entry.hwnd, SW_HIDE);
        return false;
    }

    const RECT rect = entry.target.screenRect;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width < 8 || height < 8 || width > 180 || height > 80) return false;

    const bool wasVisible = IsWindowVisible(entry.hwnd) != FALSE;
    if (wasVisible) ShowWindow(entry.hwnd, SW_HIDE);
    DwmFlush();

    HDC screen = GetDC(nullptr);
    if (!screen) {
        if (wasVisible) ShowWindow(entry.hwnd, SW_SHOWNOACTIVATE);
        return false;
    }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!memory || !bitmap || !bits) {
        if (bitmap) DeleteObject(bitmap);
        if (memory) DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        if (wasVisible) ShowWindow(entry.hwnd, SW_SHOWNOACTIVATE);
        return false;
    }

    HGDIOBJ oldBitmap = SelectObject(memory, bitmap);
    const BOOL captured = BitBlt(memory, 0, 0, width, height, screen,
                                 rect.left, rect.top, SRCCOPY | CAPTUREBLT);
    const bool recolored = captured &&
        RecolorCapturedPixels(static_cast<BYTE*>(bits), width, height, entry.target.color);

    POINT destination{rect.left, rect.top};
    SIZE size{width, height};
    POINT source{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    const BOOL updated = recolored && UpdateLayeredWindow(
        entry.hwnd, screen, &destination, &size, memory, &source, 0, &blend, ULW_ALPHA);

    SelectObject(memory, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);

    if (!updated) {
        if (wasVisible) ShowWindow(entry.hwnd, SW_SHOWNOACTIVATE);
        return false;
    }

    if (!IsAboveAnchor(entry.hwnd, entry.target.parent)) {
        PlaceAboveAnchor(entry.hwnd, entry.target.parent, rect);
    } else {
        SetWindowPos(entry.hwnd, nullptr, rect.left, rect.top, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    return true;
}

bool SameKey(const Entry& entry, const OverlayTarget& target) {
    return entry.target.parent == target.parent && entry.target.kind == target.kind;
}

bool SameTarget(const OverlayTarget& a, const OverlayTarget& b) {
    const bool nameMatters = a.kind == OverlayKind::ClockDate || a.kind == OverlayKind::ChineseIme;
    return a.parent == b.parent && a.kind == b.kind && a.surface == b.surface &&
           a.color == b.color && a.screenRect.left == b.screenRect.left &&
           a.screenRect.top == b.screenRect.top && a.screenRect.right == b.screenRect.right &&
           a.screenRect.bottom == b.screenRect.bottom &&
           (!nameMatters || a.accessibleName == b.accessibleName);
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
                g_entries.back().rendered = Render(g_entries.back());
            } else {
                const size_t index = static_cast<size_t>(it - g_entries.begin());
                used[index] = true;
                if (!SameTarget(it->target, target) || !it->rendered) {
                    it->target = target;
                    it->rendered = Render(*it);
                }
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
            entry.rendered = Render(entry);
        }
    }
}

void OverlayRenderer::Refresh() noexcept {
    for (auto& entry : g_entries) entry.rendered = Render(entry);
}

void OverlayRenderer::Clear() noexcept {
    for (auto& entry : g_entries) if (entry.hwnd) DestroyWindow(entry.hwnd);
    g_entries.clear();
}
}
