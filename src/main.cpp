#include <windows.h>
#include <shellapi.h>
#include <cmath>
#include <cstdlib>
#include <string>
#include <filesystem>
#include <fstream>

namespace {
constexpr wchar_t kClass[] = L"TrayWhiteMainWindow";
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT_PTR kTimer = 1001;
enum class Mode { Auto, White, Black };
Mode g_mode = Mode::Auto;
HWND g_hwnd = nullptr;
NOTIFYICONDATAW g_nid{};

std::wstring DataDir() {
    wchar_t* p = nullptr;
    size_t n = 0;
    _wdupenv_s(&p, &n, L"LOCALAPPDATA");
    std::wstring s = p ? p : L".";
    free(p);
    s += L"\\TrayWhite";
    std::error_code ec;
    std::filesystem::create_directories(s, ec);
    return s;
}
void Log(const std::wstring& msg) {
    std::wofstream f(DataDir() + L"\\traywhite.log", std::ios::app);
    if (f) f << msg << L"\n";
}
const wchar_t* ModeName() {
    switch (g_mode) {
    case Mode::White: return L"White";
    case Mode::Black: return L"Black";
    default: return L"Auto";
    }
}
void SetMode(Mode m) {
    g_mode = m;
    Log(std::wstring(L"Mode set: ") + ModeName());
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, TRUE);
}
bool SetStartup(bool enabled) {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return false;
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring command = L"\"" + std::wstring(path) + L"\"";
    LONG rc = enabled
        ? RegSetValueExW(key, L"TrayWhite", 0, REG_SZ,
            reinterpret_cast<const BYTE*>(command.c_str()), DWORD((command.size() + 1) * sizeof(wchar_t)))
        : RegDeleteValueW(key, L"TrayWhite");
    RegCloseKey(key);
    return rc == ERROR_SUCCESS || (!enabled && rc == ERROR_FILE_NOT_FOUND);
}
double Linear(double x) {
    return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
}
double SampleTaskbarLuma() {
    HMONITOR mon = MonitorFromWindow(GetDesktopWindow(), MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(mon, &mi)) return -1.0;
    HDC dc = GetDC(nullptr);
    if (!dc) return -1.0;
    COLORREF c = GetPixel(dc, mi.rcMonitor.right - 18, mi.rcMonitor.bottom - 8);
    ReleaseDC(nullptr, dc);
    if (c == CLR_INVALID) return -1.0;
    return 0.2126 * Linear(GetRValue(c) / 255.0)
         + 0.7152 * Linear(GetGValue(c) / 255.0)
         + 0.0722 * Linear(GetBValue(c) / 255.0);
}
void Paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT r{};
    GetClientRect(hwnd, &r);
    SetBkMode(dc, TRANSPARENT);
    const std::wstring message =
        L"TrayWhite - cloud-build engineering prototype\r\n\r\n"
        L"Mode: " + std::wstring(ModeName()) + L"\r\n"
        L"Startup registration: enabled by default\r\n\r\n"
        L"IMPORTANT: Native system tray recoloring is NOT implemented yet.\r\n"
        L"This prototype samples a screen pixel for diagnostics only.\r\n\r\n"
        L"Right-click the tray icon to change mode.\r\n"
        L"Log folder: " + DataDir();
    DrawTextW(dc, message.c_str(), -1, &r, DT_LEFT | DT_TOP | DT_WORDBREAK);
    EndPaint(hwnd, &ps);
}
void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), 1, L"Auto");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::White ? MF_CHECKED : 0), 2, L"White");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Black ? MF_CHECKED : 0), 3, L"Black");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 4, L"Open log folder");
    AppendMenuW(menu, MF_STRING, 5, L"Exit");
    POINT p{};
    GetCursorPos(&p);
    SetForegroundWindow(hwnd);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == 1) SetMode(Mode::Auto);
    if (cmd == 2) SetMode(Mode::White);
    if (cmd == 3) SetMode(Mode::Black);
    if (cmd == 4) ShellExecuteW(nullptr, L"open", DataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (cmd == 5) DestroyWindow(hwnd);
}
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        g_nid = {};
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = hwnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_nid.uCallbackMessage = WM_TRAY;
        g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(g_nid.szTip, L"TrayWhite - prototype", ARRAYSIZE(g_nid.szTip));
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        SetTimer(hwnd, kTimer, 1500, nullptr);
        SetStartup(true);
        Log(L"Started. Native tray recoloring is not implemented in this build.");
        return 0;
    case WM_TIMER: {
        const double value = SampleTaskbarLuma();
        if (value >= 0.0) {
            wchar_t line[100]{};
            swprintf_s(line, L"Sampled pixel luminance: %.3f", value);
            Log(line);
        }
        return 0;
    }
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu(hwnd);
        else if (lp == WM_LBUTTONDBLCLK) ShowWindow(hwnd, SW_SHOW);
        return 0;
    case WM_PAINT:
        Paint(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTimer);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"TrayWhite",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 560, 300,
        nullptr, nullptr, instance, nullptr);
    if (!hwnd) return 1;
    ShowWindow(hwnd, SW_HIDE);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
