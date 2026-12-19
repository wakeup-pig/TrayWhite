#include <windows.h>
#include <shellapi.h>
#include <string>

namespace {
constexpr wchar_t kWindowClass[] = L"TrayWhite.V2.MainWindow";
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kExitCommand = 1001;
constexpr UINT kModeAuto = 1101;
constexpr UINT kModeWhite = 1102;
constexpr UINT kModeBlack = 1103;
constexpr UINT kStartup = 1201;

enum class Mode { Auto, White, Black };
Mode g_mode = Mode::Auto;
bool g_startWithWindows = false;
NOTIFYICONDATAW g_icon{};

void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), kModeAuto, L"自动适配");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::White ? MF_CHECKED : 0), kModeWhite, L"始终白色");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Black ? MF_CHECKED : 0), kModeBlack, L"始终黑色");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_startWithWindows ? MF_CHECKED : 0), kStartup, L"开机启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kExitCommand, L"退出 TrayWhite");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_icon = {};
        g_icon.cbSize = sizeof(g_icon);
        g_icon.hWnd = hwnd;
        g_icon.uID = 1;
        g_icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_icon.uCallbackMessage = kTrayMessage;
        g_icon.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(g_icon.szTip, L"TrayWhite V2", ARRAYSIZE(g_icon.szTip));
        Shell_NotifyIconW(NIM_ADD, &g_icon);
        return 0;
    }
    case kTrayMessage:
        if (lp == WM_CONTEXTMENU || lp == WM_RBUTTONUP) ShowMenu(hwnd);
        else if (lp == WM_LBUTTONDBLCLK) ShowMenu(hwnd);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case kModeAuto: g_mode = Mode::Auto; break;
        case kModeWhite: g_mode = Mode::White; break;
        case kModeBlack: g_mode = Mode::Black; break;
        case kStartup:
            g_startWithWindows = !g_startWithWindows;
            break;
        case kExitCommand:
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_icon);
        if (g_icon.hIcon) DestroyIcon(g_icon.hIcon);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TrayWhite.V2.Singleton");
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = instance;
    wc.lpfnWndProc = WindowProc;
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, kWindowClass, L"TrayWhite", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
    if (!hwnd) {
        CloseHandle(mutex);
        return 1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
