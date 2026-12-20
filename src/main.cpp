// TrayWhite - keeps Windows 11 tray icons readable against the actual
// taskbar background colour (white on dark, black on light).
//
// The process is a small background helper: it samples the pixels behind the
// taskbar, decides whether the tray should be light or dark, and forwards that
// single decision to a tiny adapter loaded into Explorer. All visual work
// happens inside Explorer; this process never draws over the taskbar.
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {
constexpr wchar_t kClass[] = L"TrayWhiteMainWindow";
constexpr wchar_t kShowTrayIconMessageName[] = L"TrayWhite.ShowTrayIcon.v1";
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT_PTR kTimer = 1001;
constexpr WPARAM kWhiteRefreshFlag = 0x100;
// The sample timer runs every 50 ms, but the Explorer side is only contacted
// when the decision changes or on this slow heartbeat (to pick up tray icons
// that appeared or were rebuilt since the last pass).
constexpr ULONGLONG kRefreshIntervalMs = 3000;
// While icons are tinted white, re-render the tracked tray glyphs a few times
// a second so in-place glyph changes (input method 中/英/A) show up promptly.
constexpr ULONGLONG kWhiteIconRefreshMs = 250;

enum class Mode { Auto, White, Black };
Mode g_mode = Mode::Auto;
Mode g_autoContrastMode = Mode::White;
bool g_autoInitialized = false;
Mode g_lastAppliedMode = Mode::Auto;
ULONGLONG g_lastApplyTick = 0;
ULONGLONG g_lastIconRefreshTick = 0;
HWND g_hwnd = nullptr;
UINT g_taskbarCreatedMessage = 0;
UINT g_showTrayIconMessage = 0;
bool g_trayIconHidden = false;
bool g_trayIconAdded = false;
NOTIFYICONDATAW g_nid{};
HICON g_adaptiveTrayIcon = nullptr;
Mode g_trayIconMode = Mode::Auto;

struct ExplorerHookState { DWORD threadId = 0; HHOOK hook = nullptr; HMODULE module = nullptr; };
std::vector<ExplorerHookState> g_explorerHooks;

std::wstring DataDir() {
    wchar_t* value = nullptr;
    size_t length = 0;
    _wdupenv_s(&value, &length, L"LOCALAPPDATA");
    std::wstring path = value ? value : L".";
    free(value);
    path += L"\\TrayWhite";
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return path;
}

void Log(const std::wstring& message) {
    const std::wstring path = DataDir() + L"\\traywhite.log";
    std::error_code ec;
    constexpr std::uintmax_t kMaxLogBytes = 512 * 1024;
    if (std::filesystem::exists(path, ec) &&
        std::filesystem::file_size(path, ec) > kMaxLogBytes) {
        std::filesystem::remove(path + L".1", ec);
        std::filesystem::rename(path, path + L".1", ec);
    }
    SYSTEMTIME now{};
    GetLocalTime(&now);
    std::wofstream file(path, std::ios::app);
    if (file) {
        file << L"[" << now.wYear << L"-" << now.wMonth << L"-" << now.wDay
             << L" " << now.wHour << L":" << now.wMinute << L":" << now.wSecond
             << L"] " << message << L"\n";
    }
}

const wchar_t* ModeName(Mode mode) {
    switch (mode) {
    case Mode::White: return L"White";
    case Mode::Black: return L"Black";
    default: return L"Auto";
    }
}

bool SetStartup(bool enabled) {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return false;
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const std::wstring command = L"\"" + std::wstring(path) + L"\"";
    LONG rc = ERROR_SUCCESS;
    if (enabled) {
        rc = RegSetValueExW(key, L"TrayWhite", 0, REG_SZ,
            reinterpret_cast<const BYTE*>(command.c_str()),
            DWORD((command.size() + 1) * sizeof(wchar_t)));
    } else {
        rc = RegDeleteValueW(key, L"TrayWhite");
        if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

bool IsStartupEnabled() {
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    const LONG rc = RegQueryValueExW(key, L"TrayWhite", nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

bool ReadStartupPreference() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TrayWhite", 0,
            KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        if (RegQueryValueExW(key, L"Startup", nullptr, nullptr,
                reinterpret_cast<BYTE*>(&value), &size) != ERROR_SUCCESS ||
            size != sizeof(value)) {
            value = 1;
        }
        RegCloseKey(key);
    }
    return value != 0;
}

bool WriteStartupPreference(bool enabled) {
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TrayWhite", 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const DWORD value = enabled ? 1 : 0;
    const LONG rc = RegSetValueExW(key, L"Startup", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

void ToggleStartup() {
    const bool enable = !IsStartupEnabled();
    if (SetStartup(enable) && WriteStartupPreference(enable)) {
        Log(enable ? L"Startup enabled." : L"Startup disabled.");
    }
}

bool ReadHiddenPreference() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    HKEY key{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TrayWhite", 0,
            KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        if (RegQueryValueExW(key, L"TrayIconHidden", nullptr, nullptr,
                reinterpret_cast<BYTE*>(&value), &size) != ERROR_SUCCESS ||
            size != sizeof(value)) {
            value = 0;
        }
        RegCloseKey(key);
    }
    return value != 0;
}

bool WriteHiddenPreference(bool hidden) {
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TrayWhite", 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const DWORD value = hidden ? 1 : 0;
    const LONG rc = RegSetValueExW(key, L"TrayIconHidden", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

bool AddTrayIcon() {
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.hIcon = g_adaptiveTrayIcon ? g_adaptiveTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(g_nid.szTip, L"TrayWhite", ARRAYSIZE(g_nid.szTip));
    g_trayIconAdded = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
    return g_trayIconAdded;
}

// Running the EXE again (or the tray menu) brings the hidden icon back.
void ShowTrayIcon() {
    const bool wasHidden = g_trayIconHidden;
    g_trayIconHidden = false;
    WriteHiddenPreference(false);
    AddTrayIcon();
    if (wasHidden) Log(L"Tray icon shown.");
}

void HideTrayIcon() {
    if (g_trayIconHidden) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_trayIconAdded = false;
    g_trayIconHidden = true;
    WriteHiddenPreference(true);
    Log(L"Tray icon hidden; run the EXE again to show it.");
}

double Linear(double x) {
    return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
}

// Median luminance of the pixels behind the taskbar window. Sampling only
// the shell taskbar rectangle keeps this cheap (15 pixels, 20 times/second).
double SampleTaskbarLuma() {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!taskbar || !IsWindowVisible(taskbar)) return -1.0;
    RECT rect{};
    if (!GetWindowRect(taskbar, &rect)) return -1.0;
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width < 24 || height < 8) return -1.0;

    HDC dc = GetDC(nullptr);
    if (!dc) return -1.0;
    constexpr int xParts[] = { 10, 30, 50, 70, 90 };
    constexpr int yParts[] = { 25, 50, 75 };
    double values[15]{};
    int count = 0;
    for (int yp : yParts) {
        for (int xp : xParts) {
            const int x = rect.left + (width * xp) / 100;
            const int y = rect.top + (height * yp) / 100;
            const COLORREF pixel = GetPixel(dc, x, y);
            if (pixel == CLR_INVALID) continue;
            values[count++] = 0.2126 * Linear(GetRValue(pixel) / 255.0) +
                              0.7152 * Linear(GetGValue(pixel) / 255.0) +
                              0.0722 * Linear(GetBValue(pixel) / 255.0);
        }
    }
    ReleaseDC(nullptr, dc);
    if (count < 5) return -1.0;
    std::sort(values, values + count);
    return values[count / 2];
}

// Hysteresis with two consecutive confirming samples: a single bright frame
// cannot flip the tray colour, and noise near the threshold cannot chatter.
void UpdateAutoContrastMode(double luminance) {
    constexpr double kSwitchToBlack = 0.44;
    constexpr double kSwitchToWhite = 0.36;
    static Mode pendingMode = Mode::Auto;
    static unsigned pendingSamples = 0;

    if (!g_autoInitialized) {
        g_autoContrastMode = luminance >= 0.40 ? Mode::Black : Mode::White;
        g_autoInitialized = true;
        return;
    }

    Mode target = g_autoContrastMode;
    if (g_autoContrastMode == Mode::White && luminance >= kSwitchToBlack) target = Mode::Black;
    if (g_autoContrastMode == Mode::Black && luminance <= kSwitchToWhite) target = Mode::White;
    if (target == g_autoContrastMode) {
        pendingMode = Mode::Auto;
        pendingSamples = 0;
        return;
    }
    if (pendingMode != target) {
        pendingMode = target;
        pendingSamples = 1;
        return;
    }
    if (++pendingSamples >= 2) {
        g_autoContrastMode = target;
        pendingMode = Mode::Auto;
        pendingSamples = 0;
        std::wstringstream line;
        line << L"Auto contrast switched to " << (target == Mode::White ? L"White" : L"Black")
             << L" (median luminance " << luminance << L").";
        Log(line.str());
    }
}

bool ProbeExplorerXaml(HWND taskbar, int colorMode) {
    if (!taskbar || !IsWindow(taskbar)) return false;
    wchar_t className[128]{};
    GetClassNameW(taskbar, className, ARRAYSIZE(className));
    if (wcscmp(className, L"Shell_TrayWnd") != 0 &&
        wcscmp(className, L"Shell_SecondaryTrayWnd") != 0) return false;

    DWORD processId = 0;
    const DWORD threadId = GetWindowThreadProcessId(taskbar, &processId);
    if (!threadId || !processId) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) return false;
    wchar_t imagePath[MAX_PATH]{};
    DWORD imagePathLength = ARRAYSIZE(imagePath);
    const BOOL gotImage = QueryFullProcessImageNameW(process, 0, imagePath, &imagePathLength);
    CloseHandle(process);
    if (!gotImage) return false;
    const wchar_t* imageName = wcsrchr(imagePath, L'\\');
    imageName = imageName ? imageName + 1 : imagePath;
    if (_wcsicmp(imageName, L"explorer.exe") != 0) return false;

    wchar_t executablePath[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, executablePath, ARRAYSIZE(executablePath));
    if (!pathLength || pathLength >= ARRAYSIZE(executablePath)) return false;
    std::wstring adapterPath(executablePath);
    const size_t separator = adapterPath.find_last_of(L"\\/");
    if (separator == std::wstring::npos) return false;
    adapterPath.resize(separator + 1);
    adapterPath += L"TrayWhiteExplorerAdapter.dll";

    bool hookReady = false;
    for (const auto& state : g_explorerHooks) {
        if (state.threadId == threadId && state.hook && state.module) { hookReady = true; break; }
    }
    if (!hookReady) {
        HMODULE adapter = LoadLibraryW(adapterPath.c_str());
        if (!adapter) {
            Log(L"Adapter DLL could not be loaded.");
            return false;
        }
        auto hookProc = reinterpret_cast<HOOKPROC>(GetProcAddress(adapter, "TrayWhiteExplorerHook"));
        if (!hookProc) {
            FreeLibrary(adapter);
            Log(L"Adapter hook export is missing.");
            return false;
        }
        HHOOK hook = SetWindowsHookExW(WH_CALLWNDPROC, hookProc, adapter, threadId);
        if (!hook) {
            const DWORD error = GetLastError();
            FreeLibrary(adapter);
            std::wstringstream line;
            line << L"Explorer hook installation failed, error=" << error << L".";
            Log(line.str());
            return false;
        }
        g_explorerHooks.push_back({ threadId, hook, adapter });
    }

    const UINT probeMessage = RegisterWindowMessageW(L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
    DWORD_PTR result = 0;
    const BOOL sent = probeMessage && SendMessageTimeoutW(
        taskbar, probeMessage, static_cast<WPARAM>(colorMode), 0,
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, &result);
    if (!sent) {
        std::wstringstream line;
        line << L"Taskbar command timed out, error=" << GetLastError() << L".";
        Log(line.str());
    }
    return sent != FALSE;
}

void ProbeAllTaskbarXaml(int colorMode) {
    HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (primary) ProbeExplorerXaml(primary, colorMode);
    HWND after = nullptr;
    while ((after = FindWindowExW(nullptr, after, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        ProbeExplorerXaml(after, colorMode);
    }
}

void SendExplorerIconRefresh() {
    if (g_explorerHooks.empty()) return;
    const UINT probeMessage = RegisterWindowMessageW(L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
    if (!probeMessage) return;
    auto ping = [&](HWND taskbar) {
        if (!taskbar) return;
        SendMessageTimeoutW(taskbar, probeMessage, kWhiteRefreshFlag, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 250, nullptr);
    };
    ping(FindWindowW(L"Shell_TrayWnd", nullptr));
    HWND after = nullptr;
    while ((after = FindWindowExW(nullptr, after, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        ping(after);
    }
}

Mode EffectiveMode() {
    return g_mode == Mode::Auto ? g_autoContrastMode : g_mode;
}

void ReleaseExplorerHooks() {
    for (auto& state : g_explorerHooks) {
        if (state.hook) UnhookWindowsHookEx(state.hook);
        if (state.module) FreeLibrary(state.module);
    }
    g_explorerHooks.clear();
}

HICON CreateAdaptiveTrayIcon(Mode mode) {
    constexpr int kSize = 32;
    HDC screen = GetDC(nullptr);
    if (!screen) return nullptr;
    HDC memory = CreateCompatibleDC(screen);
    if (!memory) { ReleaseDC(nullptr, screen); return nullptr; }

    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = kSize;
    info.bmiHeader.biHeight = -kSize;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP colorBitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!colorBitmap || !pixels) {
        if (colorBitmap) DeleteObject(colorBitmap);
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        return nullptr;
    }
    std::memset(pixels, 0, kSize * kSize * 4);
    HGDIOBJ oldBitmap = SelectObject(memory, colorBitmap);
    SetBkMode(memory, TRANSPARENT);
    SetTextColor(memory, RGB(255, 255, 255));
    HFONT font = CreateFontW(-23, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    HGDIOBJ oldFont = font ? SelectObject(memory, font) : nullptr;
    RECT bounds{ 0, 0, kSize, kSize };
    DrawTextW(memory, L"TW", -1, &bounds, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (oldFont) SelectObject(memory, oldFont);
    if (font) DeleteObject(font);

    const bool white = mode != Mode::Black;
    auto* bgra = static_cast<unsigned char*>(pixels);
    for (int i = 0; i < kSize * kSize; ++i) {
        const unsigned char coverage = (std::max)({ bgra[i * 4], bgra[i * 4 + 1], bgra[i * 4 + 2] });
        bgra[i * 4 + 0] = white ? 255 : 0;
        bgra[i * 4 + 1] = white ? 255 : 0;
        bgra[i * 4 + 2] = white ? 255 : 0;
        bgra[i * 4 + 3] = coverage;
    }

    HBITMAP maskBitmap = CreateBitmap(kSize, kSize, 1, 1, nullptr);
    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmMask = maskBitmap;
    iconInfo.hbmColor = colorBitmap;
    HICON icon = (maskBitmap && colorBitmap) ? CreateIconIndirect(&iconInfo) : nullptr;
    if (maskBitmap) DeleteObject(maskBitmap);
    SelectObject(memory, oldBitmap);
    DeleteObject(colorBitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return icon;
}

void UpdateAdaptiveTrayIcon(Mode mode) {
    if (mode == g_trayIconMode && g_adaptiveTrayIcon) return;
    HICON next = CreateAdaptiveTrayIcon(mode);
    if (!next) return;
    HICON previous = g_adaptiveTrayIcon;
    g_adaptiveTrayIcon = next;
    g_trayIconMode = mode;
    if (g_hwnd) {
        g_nid.hIcon = next;
        g_nid.uFlags = NIF_ICON;
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
    if (previous) DestroyIcon(previous);
}

void ApplyMode(Mode mode) {
    UpdateAdaptiveTrayIcon(mode);
    ProbeAllTaskbarXaml(mode == Mode::White ? 1 : 2);
    g_lastAppliedMode = mode;
    g_lastApplyTick = GetTickCount64();
}

void ApplyModeIfNeeded() {
    const Mode effective = EffectiveMode();
    const ULONGLONG now = GetTickCount64();
    if (effective != g_lastAppliedMode || now - g_lastApplyTick >= kRefreshIntervalMs) {
        ApplyMode(effective);
        g_lastIconRefreshTick = now;
        return;
    }
    if (effective == Mode::White && now - g_lastIconRefreshTick >= kWhiteIconRefreshMs) {
        g_lastIconRefreshTick = now;
        SendExplorerIconRefresh();
    }
}

void SetMode(Mode mode) {
    g_mode = mode;
    Log(std::wstring(L"Mode set: ") + ModeName(mode));
    ApplyMode(EffectiveMode());
}

void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), 1, L"自动跟随背景");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::White ? MF_CHECKED : 0), 2, L"白色");
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Black ? MF_CHECKED : 0), 3, L"黑色");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (IsStartupEnabled() ? MF_CHECKED : 0), 6, L"开机自启动");
    AppendMenuW(menu, MF_STRING, 7, L"隐藏托盘图标");
    AppendMenuW(menu, MF_STRING, 4, L"退出");
    POINT point{};
    GetCursorPos(&point);
    SetForegroundWindow(hwnd);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
        point.x, point.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == 1) SetMode(Mode::Auto);
    if (cmd == 2) SetMode(Mode::White);
    if (cmd == 3) SetMode(Mode::Black);
    if (cmd == 4) DestroyWindow(hwnd);
    if (cmd == 6) ToggleStartup();
    if (cmd == 7) HideTrayIcon();
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_showTrayIconMessage && msg == g_showTrayIconMessage) {
        ShowTrayIcon();
        return 0;
    }
    if (g_taskbarCreatedMessage && msg == g_taskbarCreatedMessage) {
        if (!g_trayIconHidden) AddTrayIcon();
        // Explorer restarted: previous hooks and adapter state are gone.
        ReleaseExplorerHooks();
        ApplyMode(EffectiveMode());
        return 0;
    }
    switch (msg) {
    case WM_CREATE: {
        g_hwnd = hwnd;
        g_taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");
        g_showTrayIconMessage = RegisterWindowMessageW(kShowTrayIconMessageName);
        g_nid = {};
        g_nid.cbSize = sizeof(g_nid);
        g_nid.hWnd = hwnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        g_nid.uCallbackMessage = WM_TRAY;
        if (!g_adaptiveTrayIcon) {
            g_adaptiveTrayIcon = CreateAdaptiveTrayIcon(g_autoContrastMode);
            g_trayIconMode = g_autoContrastMode;
        }
        g_nid.hIcon = g_adaptiveTrayIcon ? g_adaptiveTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(g_nid.szTip, L"TrayWhite", ARRAYSIZE(g_nid.szTip));
        g_trayIconHidden = ReadHiddenPreference();
        if (!g_trayIconHidden) AddTrayIcon();
        SetTimer(hwnd, kTimer, 50, nullptr);
        SetStartup(ReadStartupPreference());
        std::wstringstream startup;
        startup << L"Started. PID=" << GetCurrentProcessId()
                << L" mode=" << ModeName(g_mode)
                << (g_trayIconHidden ? L" trayHidden=1" : L"") << L".";
        Log(startup.str());
        return 0;
    }
    case WM_TIMER: {
        const double luminance = SampleTaskbarLuma();
        if (luminance >= 0.0) {
            if (g_mode == Mode::Auto) UpdateAutoContrastMode(luminance);
        }
        ApplyModeIfNeeded();
        // Shell_NotifyIcon can fail transiently while Explorer is busy (for
        // example right after a forced restart); keep trying until it takes.
        if (!g_trayIconHidden && !g_trayIconAdded && AddTrayIcon()) {
            Log(L"Tray icon added.");
        }
        return 0;
    }
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu(hwnd);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case 1: SetMode(Mode::Auto); break;
        case 2: SetMode(Mode::White); break;
        case 3: SetMode(Mode::Black); break;
        case 5: DestroyWindow(hwnd); break;
        case 6: ToggleStartup(); break;
        case 7: HideTrayIcon(); break;
        default: break;
        }
        return 0;
    case WM_DESTROY:
        Log(L"Exit requested; restoring taskbar and tray icon colours.");
        ProbeAllTaskbarXaml(0);
        ReleaseExplorerHooks();
        KillTimer(hwnd, kTimer);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_adaptiveTrayIcon) {
            DestroyIcon(g_adaptiveTrayIcon);
            g_adaptiveTrayIcon = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    HANDLE singleInstance = CreateMutexW(nullptr, TRUE, L"Local\\TrayWhite.SingleInstance.v1");
    if (!singleInstance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // Launching the EXE again brings its tray icon back if it was hidden.
        const UINT showMessage = RegisterWindowMessageW(kShowTrayIconMessageName);
        HWND existing = FindWindowW(kClass, nullptr);
        if (showMessage && existing) {
            DWORD_PTR result = 0;
            SendMessageTimeoutW(existing, showMessage, 0, 0,
                SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &result);
        }
        CloseHandle(singleInstance);
        return 0;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    g_adaptiveTrayIcon = CreateAdaptiveTrayIcon(g_autoContrastMode);
    g_trayIconMode = g_autoContrastMode;
    wc.hIcon = g_adaptiveTrayIcon ? g_adaptiveTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"TrayWhite",
        WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    if (!hwnd) {
        CloseHandle(singleInstance);
        return 1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(singleInstance);
    return 0;
}
