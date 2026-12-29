// TrayWhite - keeps Windows 11 tray icons readable against the actual
// taskbar background colour (white on dark, black on light).
//
// The process is a small background helper: it samples the pixels behind the
// taskbar, decides whether the tray should be light or dark, and forwards that
// single decision to a tiny adapter loaded into Explorer. All visual work
// happens inside Explorer; this process never draws over the taskbar.
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <taskschd.h>
#include <algorithm>
#include <chrono>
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
constexpr wchar_t kOverflowFlyoutClass[] = L"TopLevelWindowForOverflowXamlIsland";
constexpr int kAppIconResource = 101;
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT_PTR kTimer = 1001;
constexpr WPARAM kWhiteRefreshFlag = 0x100;
constexpr WPARAM kFastIconRefreshFlag = 0x200;
constexpr wchar_t kLogonTaskName[] = L"TrayWhite";
// Both the logon task and the Run key pass /startup. A duplicate automatic
// launch must never undo the user's hidden-tray-icon preference, while an
// explicit launch from the desktop/Start menu still brings the icon back.
constexpr wchar_t kStartupArgument[] = L"/startup";
// The sample timer runs every 16 ms (one display frame) so a background change
// is noticed immediately and the own tray icon can fade at frame rate. The
// Explorer side is only contacted when the decision changes or on this slow
// heartbeat (to pick up tray icons that appeared or were rebuilt since the
// last pass).
constexpr UINT kTimerMs = 16;
constexpr ULONGLONG kRefreshIntervalMs = 3000;
// While icons are tinted, re-render the tracked tray glyphs a few times a
// second so in-place glyph changes (input method 中/英/A, disabled × icon)
// and rebuilt text elements are picked up promptly in both colour modes.
constexpr ULONGLONG kIconRefreshMs = 250;
// The disabled input-indicator "×" icon is recreated by Explorer when a
// flyout opens; catch it on the very next frame so the native dark glyph
// never flashes before our white overlay is shown.
constexpr ULONGLONG kFastIconRefreshMs = 16;
// Colour transitions (white ↔ black) are fast-out and settle softly: most of
// the change happens in the first ~60 ms, the rest eases to rest by 200 ms.
constexpr double kColorFadeMs = 200.0;

enum class Mode { Auto, White, Black };
Mode g_mode = Mode::Auto;
Mode g_autoContrastMode = Mode::White;
bool g_autoInitialized = false;
Mode g_lastAppliedMode = Mode::Auto;
ULONGLONG g_lastApplyTick = 0;
ULONGLONG g_lastIconRefreshTick = 0;
ULONGLONG g_lastFastIconRefreshTick = 0;
HWND g_hwnd = nullptr;
UINT g_taskbarCreatedMessage = 0;
UINT g_showTrayIconMessage = 0;
bool g_trayIconHidden = false;
bool g_trayIconAdded = false;
NOTIFYICONDATAW g_nid{};
HICON g_adaptiveTrayIcon = nullptr;
// Own tray icon colour fade (0 = black glyph, 1 = white glyph).
double g_iconWhite = 1.0;
double g_iconFrom = 1.0;
double g_iconTo = 1.0;
double g_iconFadeStart = 0.0;
bool g_iconFading = false;
bool g_iconNeedsSync = false;
ULONGLONG g_iconLastRetryTick = 0;
// Explorer may still hold a reference to an HICON briefly after NIM_MODIFY;
// destroying it immediately makes the tray keep showing a stale icon.
struct RetiredTrayIcon { HICON icon; double retiredAt; };
std::vector<RetiredTrayIcon> g_retiredTrayIcons;
ULONGLONG g_launchTick = 0;
bool g_startupLaunch = false;
bool g_explorerHooked = false;
ULONGLONG g_lastAttachAttempt = 0;
bool g_startupSyncDone = false;
bool g_firstAttachLogged = false;

struct ExplorerHookState {
    DWORD threadId = 0;
    HHOOK hook = nullptr;
    HHOOK retHook = nullptr;
    HMODULE module = nullptr;
};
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
    const std::wstring command = L"\"" + std::wstring(path) + L"\" " + kStartupArgument;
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
    if (rc != ERROR_SUCCESS) return false;
    // Keep the Run fallback approved: Task Manager's startup toggles write a
    // 12-byte "enabled" record (0x02 + eleven zero bytes). Without it Windows
    // may throttle or disable the entry after a boot-time tune-up.
    HKEY approved{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
            0, nullptr, 0, KEY_SET_VALUE, nullptr, &approved, nullptr) == ERROR_SUCCESS) {
        if (enabled) {
            BYTE data[12] = { 0x02 };
            RegSetValueExW(approved, L"TrayWhite", 0, REG_BINARY, data, sizeof(data));
        } else {
            RegDeleteValueW(approved, L"TrayWhite");
        }
        RegCloseKey(approved);
    }
    return true;
}

std::wstring CurrentUserName() {
    wchar_t user[256]{};
    DWORD userLength = ARRAYSIZE(user);
    if (!GetUserNameW(user, &userLength)) return std::wstring();
    wchar_t domain[256]{};
    if (GetEnvironmentVariableW(L"USERDOMAIN", domain, ARRAYSIZE(domain)) && domain[0]) {
        return std::wstring(domain) + L"\\" + user;
    }
    return user;
}

BSTR AllocBstr(const std::wstring& value) {
    return SysAllocStringLen(value.c_str(), static_cast<UINT>(value.size()));
}

// The Run key is started by Explorer only after the desktop is up. A logon
// scheduled task with zero delay is launched as soon as the user session
// begins, so TrayWhite is already waiting when the taskbar appears. This
// keeps the task in sync with the app's "start at logon" preference.
bool SyncStartupTask(bool enabled) {
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool shouldUninit = SUCCEEDED(init);
    bool ok = false;
    ITaskService* service = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
        IID_ITaskService, reinterpret_cast<void**>(&service));
    if (SUCCEEDED(hr) && service) {
        VARIANT none;
        VariantInit(&none);
        hr = service->Connect(none, none, none, none);
        if (SUCCEEDED(hr)) {
            BSTR rootPath = SysAllocString(L"\\");
            ITaskFolder* folder = nullptr;
            hr = service->GetFolder(rootPath, &folder);
            SysFreeString(rootPath);
            if (SUCCEEDED(hr) && folder) {
                BSTR taskName = SysAllocString(kLogonTaskName);
                if (!enabled) {
                    hr = folder->DeleteTask(taskName, 0);
                    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) hr = S_OK;
                    ok = SUCCEEDED(hr);
                } else {
                    ITaskDefinition* task = nullptr;
                    hr = service->NewTask(0, &task);
                    if (SUCCEEDED(hr) && task) {
                        IRegistrationInfo* info = nullptr;
                        if (SUCCEEDED(task->get_RegistrationInfo(&info)) && info) {
                            BSTR author = SysAllocString(L"TrayWhite");
                            info->put_Author(author);
                            SysFreeString(author);
                            BSTR description = SysAllocString(L"Start TrayWhite as soon as the user logs on");
                            info->put_Description(description);
                            SysFreeString(description);
                            info->Release();
                        }
                        const std::wstring user = CurrentUserName();
                        IPrincipal* principal = nullptr;
                        if (SUCCEEDED(task->get_Principal(&principal)) && principal) {
                            BSTR userBstr = AllocBstr(user);
                            principal->put_UserId(userBstr);
                            SysFreeString(userBstr);
                            principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
                            principal->put_RunLevel(TASK_RUNLEVEL_LUA);
                            principal->Release();
                        }
                        ITaskSettings* settings = nullptr;
                        if (SUCCEEDED(task->get_Settings(&settings)) && settings) {
                            settings->put_Enabled(VARIANT_TRUE);
                            settings->put_Hidden(VARIANT_FALSE);
                            settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
                            settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
                            settings->put_AllowHardTerminate(VARIANT_TRUE);
                            settings->put_StartWhenAvailable(VARIANT_TRUE);
                            BSTR noLimit = SysAllocString(L"PT0S");
                            settings->put_ExecutionTimeLimit(noLimit);
                            SysFreeString(noLimit);
                            settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
                            settings->put_Priority(4);
                            settings->Release();
                        }
                        ITriggerCollection* triggers = nullptr;
                        if (SUCCEEDED(task->get_Triggers(&triggers)) && triggers) {
                            ITrigger* trigger = nullptr;
                            if (SUCCEEDED(triggers->Create(TASK_TRIGGER_LOGON, &trigger)) && trigger) {
                                ILogonTrigger* logon = nullptr;
                                if (SUCCEEDED(trigger->QueryInterface(IID_ILogonTrigger,
                                        reinterpret_cast<void**>(&logon))) && logon) {
                                    BSTR userBstr = AllocBstr(user);
                                    logon->put_UserId(userBstr);
                                    SysFreeString(userBstr);
                                    BSTR noDelay = SysAllocString(L"PT0S");
                                    logon->put_Delay(noDelay);
                                    SysFreeString(noDelay);
                                    logon->put_Enabled(VARIANT_TRUE);
                                    logon->Release();
                                }
                                trigger->Release();
                            }
                            triggers->Release();
                        }
                        IActionCollection* actions = nullptr;
                        if (SUCCEEDED(task->get_Actions(&actions)) && actions) {
                            IAction* action = nullptr;
                            if (SUCCEEDED(actions->Create(TASK_ACTION_EXEC, &action)) && action) {
                                IExecAction* exec = nullptr;
                                if (SUCCEEDED(action->QueryInterface(IID_IExecAction,
                                        reinterpret_cast<void**>(&exec))) && exec) {
                                    wchar_t exePath[MAX_PATH]{};
                                    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
                                    std::wstring exe(exePath);
                                    const size_t separator = exe.find_last_of(L"\\/");
                                    const std::wstring dir = separator == std::wstring::npos
                                        ? std::wstring() : exe.substr(0, separator);
                                    BSTR pathBstr = AllocBstr(exe);
                                    exec->put_Path(pathBstr);
                                    SysFreeString(pathBstr);
                                    BSTR argsBstr = AllocBstr(kStartupArgument);
                                    exec->put_Arguments(argsBstr);
                                    SysFreeString(argsBstr);
                                    if (!dir.empty()) {
                                        BSTR dirBstr = AllocBstr(dir);
                                        exec->put_WorkingDirectory(dirBstr);
                                        SysFreeString(dirBstr);
                                    }
                                    exec->Release();
                                }
                                action->Release();
                            }
                            actions->Release();
                        }
                        VARIANT empty;
                        VariantInit(&empty);
                        IRegisteredTask* registered = nullptr;
                        hr = folder->RegisterTaskDefinition(taskName, task,
                            TASK_CREATE_OR_UPDATE, empty, empty,
                            TASK_LOGON_INTERACTIVE_TOKEN, empty, &registered);
                        if (registered) registered->Release();
                        ok = SUCCEEDED(hr);
                        task->Release();
                    }
                }
                SysFreeString(taskName);
                folder->Release();
            }
        }
        service->Release();
    }
    if (shouldUninit) CoUninitialize();
    return ok;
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
        const bool taskSynced = SyncStartupTask(enable);
        Log(std::wstring(enable ? L"Startup enabled" : L"Startup disabled") +
            (taskSynced ? L" (logon task synced)." : L" (logon task sync failed)."));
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
    const bool added = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
    // A redundant NIM_ADD (e.g. two TaskbarCreated notifications) can fail
    // while the icon is already present. Never let that clear a successful
    // state: doing so would make every later NIM_MODIFY colour update skip.
    if (added) {
        g_trayIconAdded = true;
        g_iconNeedsSync = true;
    }
    return added;
}

// Running the EXE again (or the tray menu) brings the hidden icon back.
void ShowTrayIcon() {
    const bool wasHidden = g_trayIconHidden;
    g_trayIconHidden = false;
    WriteHiddenPreference(false);
    if (!g_trayIconAdded) AddTrayIcon();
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

double NowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

double Linear(double x) {
    return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
}

// Quick take-off, gentle landing: clearly responds at once yet never snaps.
double EaseOutCubic(double t) {
    t = t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t);
    const double inv = 1.0 - t;
    return 1.0 - inv * inv * inv;
}

// Median luminance of a screen region sampled on a percentage grid. A single
// BitBlt into a DIB (instead of dozens of GetPixel calls, which cost several
// milliseconds each on some drivers) keeps the message loop responsive.
double SampleRegionLuma(const RECT& rect, const int* xPercents, int xCount,
                        const int* yPercents, int yCount) {
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width < 24 || height < 8) return -1.0;
    const int x0 = rect.left + (width * xPercents[0]) / 100;
    const int x1 = rect.left + (width * xPercents[xCount - 1]) / 100;
    const int y0 = rect.top + (height * yPercents[0]) / 100;
    const int y1 = rect.top + (height * yPercents[yCount - 1]) / 100;
    const int boxWidth = x1 - x0 + 1;
    const int boxHeight = y1 - y0 + 1;
    if (boxWidth <= 0 || boxHeight <= 0) return -1.0;

    HDC screen = GetDC(nullptr);
    if (!screen) return -1.0;
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = boxWidth;
    info.bmiHeader.biHeight = -boxHeight;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap = memory
        ? CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0) : nullptr;
    if (!memory || !bitmap || !pixels) {
        if (bitmap) DeleteObject(bitmap);
        if (memory) DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        return -1.0;
    }
    HGDIOBJ oldBitmap = SelectObject(memory, bitmap);
    const bool captured = BitBlt(memory, 0, 0, boxWidth, boxHeight, screen, x0, y0,
        SRCCOPY | CAPTUREBLT) != FALSE;
    SelectObject(memory, oldBitmap);

    double values[64]{};
    int count = 0;
    if (captured) {
        // The DIB memory is only valid while its bitmap is selected/owned; read
        // every sample before the bitmap is deleted below.
        const auto* bgra = static_cast<const unsigned char*>(pixels);
        for (int yi = 0; yi < yCount && count < 64; ++yi) {
            const int y = rect.top + (height * yPercents[yi]) / 100 - y0;
            if (y < 0 || y >= boxHeight) continue;
            for (int xi = 0; xi < xCount && count < 64; ++xi) {
                const int x = rect.left + (width * xPercents[xi]) / 100 - x0;
                if (x < 0 || x >= boxWidth) continue;
                const size_t offset = (static_cast<size_t>(y) * boxWidth + x) * 4;
                const double blue = bgra[offset] / 255.0;
                const double green = bgra[offset + 1] / 255.0;
                const double red = bgra[offset + 2] / 255.0;
                values[count++] = 0.2126 * Linear(red) + 0.7152 * Linear(green) +
                                  0.0722 * Linear(blue);
            }
        }
    }
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    if (count < 8) return -1.0;
    std::sort(values, values + count);
    return values[count / 2];
}

// Median luminance of the pixels behind the tray region of the taskbar.
// Sampling only the tray area (right end) matters because the taskbar can be
// translucent or cover a colourful wallpaper: the left/middle of the bar can
// differ from what sits behind the tray icons. A dense grid with a median
// makes the decision robust against glyphs, hover highlights and the IME
// indicator boxes that occasionally cover a few pixels.
double SampleTaskbarLuma() {
    HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!taskbar || !IsWindowVisible(taskbar)) return -1.0;
    RECT rect{};
    if (!GetWindowRect(taskbar, &rect)) return -1.0;
    constexpr int xPercents[] = { 80, 82, 84, 86, 88, 90, 92, 94 };
    constexpr int yPercents[] = { 12, 24, 36, 48, 60, 72, 84 };
    return SampleRegionLuma(rect, xPercents, 8, yPercents, 7);
}

// The hidden-icons flyout ("TopLevelWindowForOverflowXamlIsland") can have the
// opposite tone of the taskbar behind it (e.g. a light panel hanging over a
// dark taskbar). While it is open the tray glyph is drawn on that panel, so
// sample the panel behind the icon grid and let the glyph follow it.
bool IsOverflowFlyoutVisible(HWND* flyoutOut) {
    HWND flyout = FindWindowW(kOverflowFlyoutClass, nullptr);
    if (!flyout || !IsWindowVisible(flyout)) return false;
    if (flyoutOut) *flyoutOut = flyout;
    return true;
}

double SampleOverflowFlyoutLuma(HWND flyout) {
    RECT rect{};
    if (!flyout || !GetWindowRect(flyout, &rect)) return -1.0;
    constexpr int xPercents[] = { 14, 24, 34, 44, 54, 64, 74, 84 };
    constexpr int yPercents[] = { 15, 30, 45, 60, 75 };
    return SampleRegionLuma(rect, xPercents, 8, yPercents, 5);
}

// Hysteresis with consecutive confirming samples: a single bright frame
// cannot flip the tray colour, and noise near the threshold cannot chatter.
// Three samples (about 32 ms at the 16 ms timer) must agree before switching
// and the hysteresis band keeps colour changes calm, while the reaction
// stays well under a tenth of a second.
void UpdateAutoContrastMode(double luminance) {
    constexpr double kSwitchToBlack = 0.44;
    constexpr double kSwitchToWhite = 0.36;
    constexpr unsigned kConfirmSamples = 3;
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
    if (++pendingSamples >= kConfirmSamples) {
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
        HHOOK retHook = nullptr;
        if (auto retProc = reinterpret_cast<HOOKPROC>(
                GetProcAddress(adapter, "TrayWhiteExplorerRetHook"))) {
            retHook = SetWindowsHookExW(WH_CALLWNDPROCRET, retProc, adapter, threadId);
        }
        g_explorerHooks.push_back({ threadId, hook, retHook, adapter });
    }

    const UINT probeMessage = RegisterWindowMessageW(L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
    DWORD_PTR result = 0;
    const BOOL sent = probeMessage && SendMessageTimeoutW(
        taskbar, probeMessage, static_cast<WPARAM>(colorMode), 0,
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 1500, &result);
    if (!sent) {
        std::wstringstream line;
        line << L"Taskbar command timed out, error=" << GetLastError() << L".";
        Log(line.str());
    } else {
        if (!g_explorerHooked) {
            g_explorerHooked = true;
            if (!g_firstAttachLogged) {
                g_firstAttachLogged = true;
                std::wstringstream line;
                line << L"Explorer tint attached at "
                     << (GetTickCount64() - g_launchTick) << L" ms.";
                Log(line.str());
            }
        }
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

void SendExplorerFastIconRefresh() {
    if (g_explorerHooks.empty()) return;
    const UINT probeMessage = RegisterWindowMessageW(L"TrayWhite.ExplorerAdapter.ColorCommand.v2");
    if (!probeMessage) return;
    auto ping = [&](HWND taskbar) {
        if (!taskbar) return;
        SendMessageTimeoutW(taskbar, probeMessage, kFastIconRefreshFlag, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 120, nullptr);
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
        if (state.retHook) UnhookWindowsHookEx(state.retHook);
        // The adapter module stays loaded until this short-lived process
        // exits: unloading it right after removing the last hook made
        // Explorer's XAML tear down tray visuals while the module was going
        // away and crash. Explorer unmaps its own copy once no hook remains.
    }
    g_explorerHooks.clear();
    g_explorerHooked = false;
}

// Single-colour version of the app mark (the "duality split" tile): a disc
// cut by an S-seam, the left half solid and the right half an open ring.
// Sampled 4x4 per pixel so the 32px icon stays crisp when the shell draws it
// at 16, 20 or 24 px.
unsigned char TrayGlyphCoverage(int x, int y) {
    constexpr int kSize = 32;
    constexpr int kSuperSamples = 4;
    const double center = kSize * 0.5;
    const double radius = kSize * 0.365;
    const double halfRing = kSize * 0.108 * 0.5;
    const double amplitude = kSize * 0.085;
    int hits = 0;
    for (int sy = 0; sy < kSuperSamples; ++sy) {
        const double py = y + (sy + 0.5) / kSuperSamples;
        const double seamX = center + amplitude * std::sin((py - center) / radius * 1.42);
        for (int sx = 0; sx < kSuperSamples; ++sx) {
            const double px = x + (sx + 0.5) / kSuperSamples;
            const double dist = std::hypot(px - center, py - center);
            const bool ring = std::abs(dist - radius) <= halfRing;
            const bool fill = px <= seamX && dist <= radius;
            if (ring || fill) ++hits;
        }
    }
    return static_cast<unsigned char>(
        std::lround(255.0 * hits / (kSuperSamples * kSuperSamples)));
}

HICON CreateAdaptiveTrayIcon(double whiteLevel) {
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

    static unsigned char coverage[kSize * kSize];
    static const bool coverageReady = [] {
        for (int y = 0; y < kSize; ++y) {
            for (int x = 0; x < kSize; ++x) {
                coverage[y * kSize + x] = TrayGlyphCoverage(x, y);
            }
        }
        return true;
    }();
    (void)coverageReady;

    const double clamped = whiteLevel < 0.0 ? 0.0 : (whiteLevel > 1.0 ? 1.0 : whiteLevel);
    const unsigned char level = static_cast<unsigned char>(std::lround(255.0 * clamped));
    auto* bgra = static_cast<unsigned char*>(pixels);
    for (int i = 0; i < kSize * kSize; ++i) {
        bgra[i * 4 + 0] = level;
        bgra[i * 4 + 1] = level;
        bgra[i * 4 + 2] = level;
        bgra[i * 4 + 3] = coverage[i];
    }

    // Initialise the AND mask to 0 (opaque); transparency comes from the
    // 32-bit alpha channel in the colour DIB.
    std::vector<BYTE> maskBits((kSize * kSize + 7) / 8, 0);
    HBITMAP maskBitmap = CreateBitmap(kSize, kSize, 1, 1, maskBits.data());
    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmMask = maskBitmap;
    iconInfo.hbmColor = colorBitmap;
    HICON icon = (maskBitmap && colorBitmap) ? CreateIconIndirect(&iconInfo) : nullptr;
    if (maskBitmap) DeleteObject(maskBitmap);
    DeleteObject(colorBitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return icon;
}

void RetireTrayIcon(HICON icon) {
    if (!icon) return;
    g_retiredTrayIcons.push_back({ icon, NowMs() });
    // Keep retired icons alive for 3 s so Explorer never renders a freed HICON.
    const double now = NowMs();
    for (auto it = g_retiredTrayIcons.begin(); it != g_retiredTrayIcons.end();) {
        if (now - it->retiredAt > 3000.0) {
            DestroyIcon(it->icon);
            it = g_retiredTrayIcons.erase(it);
        } else {
            ++it;
        }
    }
}

void SwapAdaptiveTrayIcon(double whiteLevel) {
    HICON next = CreateAdaptiveTrayIcon(whiteLevel);
    if (!next) return;
    HICON previous = g_adaptiveTrayIcon;
    g_adaptiveTrayIcon = next;
    g_iconWhite = whiteLevel < 0.0 ? 0.0 : (whiteLevel > 1.0 ? 1.0 : whiteLevel);
    bool modified = false;
    DWORD error = 0;
    if (g_hwnd && g_trayIconAdded) {
        // Explorer rejects NIM_MODIFY with NIF_ICON alone on some builds;
        // keep the full flag set so the update is always accepted.
        g_nid.hIcon = next;
        g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        modified = Shell_NotifyIconW(NIM_MODIFY, &g_nid) != FALSE;
        error = modified ? 0 : GetLastError();
        g_iconNeedsSync = !modified;
        g_iconLastRetryTick = GetTickCount64();
    } else {
        g_iconNeedsSync = true;
    }
    static double lastLoggedWhite = -1.0;
    static ULONGLONG lastLogTick = 0;
    const ULONGLONG tick = GetTickCount64();
    if ((!modified && error != 0) || std::abs(g_iconWhite - lastLoggedWhite) > 0.49 ||
        (tick - lastLogTick > 4000 && std::abs(g_iconWhite - lastLoggedWhite) > 0.01)) {
        lastLoggedWhite = g_iconWhite;
        lastLogTick = tick;
        std::wstringstream line;
        line << L"Own tray icon whiteLevel=" << std::fixed << std::setprecision(2)
             << g_iconWhite << L" NIM_MODIFY=" << (modified ? L"ok"
                 : (g_trayIconAdded ? L"fail" : L"skip"))
             << L" added=" << (g_trayIconAdded ? 1 : 0);
        if (error) line << L" err=" << error;
        Log(line.str());
    }
    RetireTrayIcon(previous);
}

void UpdateAdaptiveTrayIcon(Mode mode) {
    const double target = mode == Mode::Black ? 0.0 : 1.0;
    if (!g_adaptiveTrayIcon) {
        SwapAdaptiveTrayIcon(target);
        g_iconFrom = target;
        g_iconTo = target;
        g_iconFading = false;
        return;
    }
    if (g_iconFading && g_iconTo == target) return;
    if (!g_iconFading && g_iconWhite == target) {
        g_iconTo = target;
        return;
    }
    // Ease the own TW icon from the currently shown level to the new colour.
    g_iconFrom = g_iconWhite;
    g_iconTo = target;
    g_iconFadeStart = NowMs();
    g_iconFading = g_iconFrom != g_iconTo;
}

// Driven by the 16 ms timer: advances the own tray icon's colour fade at
// frame rate with the same quick-out curve as the Explorer-side icons.
void AdvanceAdaptiveTrayIcon() {
    if (!g_iconFading) return;
    const double elapsed = NowMs() - g_iconFadeStart;
    double p = elapsed / kColorFadeMs;
    p = p < 0.0 ? 0.0 : (p > 1.0 ? 1.0 : p);
    const double eased = EaseOutCubic(p);
    double level = g_iconFrom + (g_iconTo - g_iconFrom) * eased;
    if (p >= 1.0) {
        level = g_iconTo;
        g_iconFading = false;
    }
    if (std::abs(level - g_iconWhite) >= 0.004 || p >= 1.0) {
        SwapAdaptiveTrayIcon(level);
    }
}

// Follow whatever surface currently sits behind the tray glyph: normally the
// taskbar, or the overflow flyout panel while that flyout is open.
void UpdateTrayIconForBackdrop() {
    Mode target = EffectiveMode();
    HWND flyout = nullptr;
    if (IsOverflowFlyoutVisible(&flyout)) {
        const double luminance = SampleOverflowFlyoutLuma(flyout);
        if (luminance >= 0.0) target = luminance >= 0.40 ? Mode::Black : Mode::White;
    }
    UpdateAdaptiveTrayIcon(target);
}

void ApplyMode(Mode mode) {
    UpdateTrayIconForBackdrop();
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
    if (now - g_lastIconRefreshTick >= kIconRefreshMs) {
        g_lastIconRefreshTick = now;
        SendExplorerIconRefresh();
    }
    if (effective == Mode::White && now - g_lastFastIconRefreshTick >= kFastIconRefreshMs) {
        g_lastFastIconRefreshTick = now;
        SendExplorerFastIconRefresh();
    }
}

void SetMode(Mode mode) {
    g_mode = mode;
    if (mode == Mode::Auto) {
        // Re-decide from the current pixels right away so choosing "auto"
        // never waits for the next confirming samples.
        const double luminance = SampleTaskbarLuma();
        if (luminance >= 0.0) {
            g_autoInitialized = false;
            UpdateAutoContrastMode(luminance);
        }
    }
    Log(std::wstring(L"Mode set: ") + ModeName(mode));
    ApplyMode(EffectiveMode());
}

void ShowMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g_mode == Mode::Auto ? MF_CHECKED : 0), 1, L"自动");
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
        if (!g_trayIconHidden) {
            // The shell dropped its old tray on restart: clear our state and
            // let AddTrayIcon (plus the timer fallback) re-register it.
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            g_trayIconAdded = false;
            AddTrayIcon();
        }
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
            const double initialWhite = g_autoContrastMode == Mode::Black ? 0.0 : 1.0;
            g_adaptiveTrayIcon = CreateAdaptiveTrayIcon(initialWhite);
            g_iconWhite = initialWhite;
            g_iconFrom = initialWhite;
            g_iconTo = initialWhite;
            g_iconFading = false;
        }
        g_nid.hIcon = g_adaptiveTrayIcon ? g_adaptiveTrayIcon : LoadIconW(nullptr, IDI_APPLICATION);
        lstrcpynW(g_nid.szTip, L"TrayWhite", ARRAYSIZE(g_nid.szTip));
        g_trayIconHidden = ReadHiddenPreference();
        if (!g_trayIconHidden) {
            AddTrayIcon();
        } else if (!g_startupLaunch) {
            // An explicit launch from the desktop or Start menu (with no other
            // instance running) is the user asking to show the tray icon again.
            ShowTrayIcon();
        }
        SetTimer(hwnd, kTimer, kTimerMs, nullptr);
        SetStartup(ReadStartupPreference());
        std::wstringstream startup;
        startup << L"Started. PID=" << GetCurrentProcessId()
                << L" startup=" << (GetTickCount64() - g_launchTick) << L"ms"
                << L" mode=" << ModeName(g_mode)
                << (g_trayIconHidden ? L" trayHidden=1" : L"")
                << L" args=" << (g_startupLaunch ? L"/startup" : L"none") << L".";
        Log(startup.str());
        return 0;
    }
    case WM_TIMER: {
        const ULONGLONG timerTick = GetTickCount64();
        if (g_mode == Mode::Auto) {
            const double luminance = SampleTaskbarLuma();
            if (luminance >= 0.0) UpdateAutoContrastMode(luminance);
        }
        ApplyModeIfNeeded();
        // At logon the logon task starts us before Explorer has finished
        // building the taskbar. Probe quickly so tinting attaches as soon as
        // the taskbar appears instead of waiting for the slow heartbeat.
        if (!g_explorerHooked && timerTick - g_lastAttachAttempt >= 120) {
            g_lastAttachAttempt = timerTick;
            if (FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr) {
                ApplyMode(EffectiveMode());
                g_lastIconRefreshTick = timerTick;
            }
        }
        UpdateTrayIconForBackdrop();
        AdvanceAdaptiveTrayIcon();
        // If Explorer was not ready when the icon was added or a NIM_MODIFY
        // failed, retry with the current colour until the shell accepts it.
        if (g_iconNeedsSync && g_hwnd && g_trayIconAdded && !g_iconFading &&
            timerTick - g_iconLastRetryTick >= 500) {
            SwapAdaptiveTrayIcon(g_iconWhite);
        }
        // Shell_NotifyIcon can fail transiently while Explorer is busy (for
        // example right after a forced restart); keep trying until it takes.
        if (!g_trayIconHidden && !g_trayIconAdded && AddTrayIcon()) {
            Log(L"Tray icon added.");
        }
        // Keep the zero-delay logon task in step with the startup preference,
        // but only after the first frames so boot startup stays instant.
        if (!g_startupSyncDone && timerTick - g_launchTick >= 4000) {
            g_startupSyncDone = true;
            const bool startupEnabled = ReadStartupPreference();
            const bool synced = SyncStartupTask(startupEnabled);
            Log(startupEnabled
                ? (synced ? L"Logon task verified." : L"Logon task sync failed.")
                : (synced ? L"Logon task removed." : L"Logon task removal failed."));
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
        g_iconFading = false;
        ProbeAllTaskbarXaml(0);
        ReleaseExplorerHooks();
        KillTimer(hwnd, kTimer);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_adaptiveTrayIcon) {
            DestroyIcon(g_adaptiveTrayIcon);
            g_adaptiveTrayIcon = nullptr;
        }
        for (const auto& retired : g_retiredTrayIcons) DestroyIcon(retired.icon);
        g_retiredTrayIcons.clear();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmdLine, int) {
    g_launchTick = GetTickCount64();
    const bool startupLaunch = cmdLine && wcsstr(cmdLine, kStartupArgument) != nullptr;
    g_startupLaunch = startupLaunch;
    HANDLE singleInstance = CreateMutexW(nullptr, TRUE, L"Local\\TrayWhite.SingleInstance.v1");
    if (!singleInstance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // An automatic second launch (logon task + Run key) must not reveal a
        // hidden icon or clear its persisted preference. Only an explicit user
        // launch brings the tray icon back. During early boot also ignore any
        // legacy/non-tagged automatic launcher so the hidden choice survives
        // logon even if another startup entry lacks /startup.
        // Windows can delay Run-key entries well past the first boot minute.
        // During the logon window never let an untagged automatic launch undo
        // a persisted hidden choice; only a deliberate launch from the
        // desktop or Start menu after logon brings the icon back.
        const bool hidden = ReadHiddenPreference();
        if (startupLaunch || (hidden && GetTickCount64() < 600000)) {
            if (hidden) Log(L"Automatic launch ignored while tray icon is hidden.");
            CloseHandle(singleInstance);
            return 0;
        }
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
    // Pick the right initial colour immediately when the taskbar already
    // exists (normal warm start) so there is no first-frame colour flip.
    const double initialLuma = SampleTaskbarLuma();
    if (initialLuma >= 0.0) UpdateAutoContrastMode(initialLuma);
    const double initialWhite = g_autoContrastMode == Mode::Black ? 0.0 : 1.0;
    g_adaptiveTrayIcon = CreateAdaptiveTrayIcon(initialWhite);
    g_iconWhite = initialWhite;
    g_iconFrom = initialWhite;
    g_iconTo = initialWhite;
    g_iconFading = false;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(kAppIconResource));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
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
