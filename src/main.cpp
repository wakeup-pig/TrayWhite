#include <windows.h>
#include <shellapi.h>
#include <string>
#include "traywhite/diagnostics/logger.h"

namespace {
constexpr wchar_t kClassName[] = L"TrayWhite.V3.Window";
constexpr UINT kTrayCallback = WM_APP + 10;
constexpr UINT kCmdAuto = 1001, kCmdBlack = 1002, kCmdWhite = 1003;
constexpr UINT kCmdExit = 1099;
NOTIFYICONDATAW g_nid{};
enum class Mode { Auto, Black, White };
Mode g_mode = Mode::Auto;

void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), kCmdAuto, L"自动适配");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::White ? MF_CHECKED : 0), kCmdWhite, L"强制白色");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Black ? MF_CHECKED : 0), kCmdBlack, L"强制黑色");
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
        traywhite::Logger::Write("INFO", L"TrayWhite V3 started. Color adapters are not yet enabled.");
        return 0;
    }
    if (msg == kTrayCallback) {
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU || lp == WM_LBUTTONUP) ShowMenu(hwnd);
        return 0;
    }
    if (msg == WM_COMMAND) {
        switch (LOWORD(wp)) {
        case kCmdAuto: g_mode = Mode::Auto; break;
        case kCmdBlack: g_mode = Mode::Black; break;
        case kCmdWhite: g_mode = Mode::White; break;
        case kCmdExit: DestroyWindow(hwnd); return 0;
        }
        return 0;
    }
    if (msg == WM_DESTROY) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_nid.hIcon) DestroyIcon(g_nid.hIcon);
        traywhite::Logger::Write("INFO", L"TrayWhite V3 stopped.");
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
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
