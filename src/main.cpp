#include <windows.h>
#include <shellapi.h>
#include <string>
#include "traywhite/diagnostics/logger.h"
#include "traywhite/diagnostics/taskbar_inspector.h"
#include "traywhite/diagnostics/overlay_renderer.h"
#include <vector>

namespace {
constexpr wchar_t kClassName[] = L"TrayWhite.V3.Window";
constexpr UINT kTrayCallback = WM_APP + 10;
constexpr UINT_PTR kOverlayRefreshTimer = 1;
constexpr UINT kCmdAuto = 1001, kCmdBlack = 1002, kCmdWhite = 1003;
constexpr UINT kCmdStartup = 1004, kCmdExit = 1099;
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"TrayWhite";
NOTIFYICONDATAW g_nid{};
enum class Mode { Auto, Black, White };
Mode g_mode = Mode::Auto;
bool g_startup = false;

std::wstring ExecutablePath() {
    wchar_t path[32768]{};
    const DWORD n = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    return n && n < ARRAYSIZE(path) ? std::wstring(path, n) : std::wstring{};
}
bool SetStartup(bool enabled) {
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    bool ok = false;
    if (enabled) {
        const auto path = L"\"" + ExecutablePath() + L"\"";
        ok = !path.empty() && RegSetValueExW(key, kRunValue, 0, REG_SZ,
            reinterpret_cast<const BYTE*>(path.c_str()),
            static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    } else {
        const LONG rc = RegDeleteValueW(key, kRunValue);
        ok = rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
    }
    RegCloseKey(key);
    if (ok) g_startup = enabled;
    return ok;
}
bool IsStartupEnabled() {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    DWORD type = 0, bytes = 0;
    const LONG rc = RegQueryValueExW(key, kRunValue, nullptr, &type, nullptr, &bytes);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS && type == REG_SZ && bytes > sizeof(wchar_t);
}
void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), kCmdAuto, L"自动适配");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::White ? MF_CHECKED : 0), kCmdWhite, L"强制白色");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Black ? MF_CHECKED : 0), kCmdBlack, L"强制黑色");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_startup ? MF_CHECKED : 0), kCmdStartup, L"开机启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"退出 TrayWhite");
    POINT p{}; GetCursorPos(&p);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CREATE) {
        g_nid = {};
        g_nid.cbSize = sizeof(g_nid); g_nid.hWnd = hwnd; g_nid.uID = 1;
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_nid.uCallbackMessage = kTrayCallback;
        g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(g_nid.szTip, L"TrayWhite", ARRAYSIZE(g_nid.szTip));
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        g_startup = IsStartupEnabled();
        if (!g_startup) {
            // Default-enable startup on first launch; explicit opt-out is retained after it exists.
            HKEY key{};
            const bool hadValue = RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS;
            if (key) RegCloseKey(key);
            if (!hadValue) g_startup = SetStartup(true);
        }
        traywhite::Logger::Write("INFO", L"TrayWhite started. Startup registration initialized.");
        SetTimer(hwnd, kOverlayRefreshTimer, 100, nullptr);
        traywhite::TaskbarInspector::Start(hwnd);
        return 0;
    }
    if (msg == traywhite::kTrayWhiteTargetsMessage) {
        auto* targets = reinterpret_cast<std::vector<traywhite::OverlayTarget>*>(lp);
        if (targets) {
            traywhite::OverlayRenderer::Update(*targets);
            delete targets;
        }
        return 0;
    }
    if (msg == traywhite::kTrayWhiteColorsMessage) {
        traywhite::OverlayRenderer::SetSurfaceColors(
            static_cast<traywhite::IconColor>(wp),
            static_cast<traywhite::IconColor>(lp));
        return 0;
    }
    if (msg == WM_TIMER && wp == kOverlayRefreshTimer) {
        traywhite::OverlayRenderer::Refresh();
        return 0;
    }
    if (msg == kTrayCallback) {
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu(hwnd);
        return 0;
    }
    if (msg == WM_COMMAND) {
        switch (LOWORD(wp)) {
        case kCmdAuto: g_mode = Mode::Auto; traywhite::TaskbarInspector::SetMode(traywhite::DisplayMode::Auto); break;
        case kCmdBlack: g_mode = Mode::Black; traywhite::TaskbarInspector::SetMode(traywhite::DisplayMode::ForceBlack); break;
        case kCmdWhite: g_mode = Mode::White; traywhite::TaskbarInspector::SetMode(traywhite::DisplayMode::ForceWhite); break;
        case kCmdStartup:
            if (!SetStartup(!g_startup))
                traywhite::Logger::Write("ERROR", L"Could not change startup registration.");
            break;
        case kCmdExit: DestroyWindow(hwnd); return 0;
        }
        return 0;
    }
    if (msg == WM_DESTROY) {
        KillTimer(hwnd, kOverlayRefreshTimer);
        traywhite::TaskbarInspector::Stop();
        traywhite::OverlayRenderer::Clear();
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_nid.hIcon) DestroyIcon(g_nid.hIcon);
        traywhite::Logger::Write("INFO", L"TrayWhite stopped.");
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    // Keep UI Automation rectangles and screen-pixel sampling in the same physical coordinate space.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TrayWhite.V3.Singleton");
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) { if (mutex) CloseHandle(mutex); return 0; }
    WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.hInstance = instance;
    wc.lpfnWndProc = WndProc; wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        CloseHandle(mutex); return 1;
    }
    HWND hwnd = CreateWindowExW(0, kClassName, L"TrayWhite", 0, 0,0,0,0,
                                HWND_MESSAGE, nullptr, instance, nullptr);
    if (!hwnd) { CloseHandle(mutex); return 2; }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
