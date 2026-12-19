#include "traywhite/diagnostics/taskbar_inspector.h"

#include <windows.h>
#include <ole2.h>
#include <UIAutomationClient.h>
#include <atomic>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <functional>

#include "traywhite/diagnostics/logger.h"

namespace traywhite {
namespace {
std::atomic_bool g_running{false};
std::thread g_worker;

struct WindowRecord {
    HWND hwnd{};
    std::wstring className;
    std::wstring title;
    RECT rect{};
};

std::wstring BstrText(BSTR value) {
    if (!value) return {};
    std::wstring result(value, SysStringLen(value));
    SysFreeString(value);
    return result;
}

std::wstring RectText(const RECT& r) {
    std::wostringstream s;
    s << L"[" << r.left << L"," << r.top << L" - " << r.right << L"," << r.bottom << L"]";
    return s.str();
}

bool IsInterestingClass(const std::wstring& cls) {
    static constexpr const wchar_t* names[] = {
        L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"NotifyIconOverflowWindow",
        L"TopLevelWindowForOverflowXamlIsland", L"XamlExplorerHostIslandWindow",
        L"Windows.UI.Core.CoreWindow", L"TrayNotifyWnd", L"SysPager",
        L"ToolbarWindow32", L"ClockButton", L"TrayClockWClass", L"Windows.UI.Input.InputSite.WindowClass"
    };
    return std::any_of(std::begin(names), std::end(names), [&](const wchar_t* n) {
        return _wcsicmp(cls.c_str(), n) == 0;
    });
}

BOOL CALLBACK EnumTaskbarWindows(HWND hwnd, LPARAM parameter) {
    auto* windows = reinterpret_cast<std::vector<WindowRecord>*>(parameter);
    wchar_t cls[256]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (IsInterestingClass(cls)) {
        WindowRecord record{};
        record.hwnd = hwnd;
        record.className = cls;
        wchar_t title[256]{};
        GetWindowTextW(hwnd, title, ARRAYSIZE(title));
        record.title = title;
        GetWindowRect(hwnd, &record.rect);
        windows->push_back(std::move(record));
    }
    if (_wcsicmp(cls, L"Shell_TrayWnd") == 0 || _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0)
        EnumChildWindows(hwnd, EnumTaskbarWindows, parameter);
    return TRUE;
}

double LinearChannel(BYTE channel) {
    double value = static_cast<double>(channel) / 255.0;
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

bool SampleLuminance(const RECT& r, double& luminance) {
    if (r.right - r.left < 8 || r.bottom - r.top < 8) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    const POINT points[] = {
        {r.left + 3, r.top + 3}, {r.right - 4, r.top + 3},
        {r.left + 3, r.bottom - 4}, {r.right - 4, r.bottom - 4}
    };
    double total = 0.0;
    unsigned valid = 0;
    for (const auto& p : points) {
        const COLORREF pixel = GetPixel(screen, p.x, p.y);
        if (pixel == CLR_INVALID) continue;
        total += 0.2126 * LinearChannel(GetRValue(pixel))
               + 0.7152 * LinearChannel(GetGValue(pixel))
               + 0.0722 * LinearChannel(GetBValue(pixel));
        ++valid;
    }
    ReleaseDC(nullptr, screen);
    if (!valid) return false;
    luminance = total / valid;
    return true;
}

std::wstring TargetHint(const std::wstring& name, const std::wstring& className) {
    std::wstring value = name + L" " + className;
    if (value.find(L"微信") != std::wstring::npos || value.find(L"WeChat") != std::wstring::npos || value.find(L"wechat") != std::wstring::npos)
        return L"WeChat IME candidate";
    if (value.find(L"EarTrumpet") != std::wstring::npos || value.find(L"eartrumpet") != std::wstring::npos)
        return L"EarTrumpet candidate";
    if (value.find(L"隐藏图标") != std::wstring::npos || value.find(L"Show hidden") != std::wstring::npos)
        return L"Overflow chevron candidate";
    if (value.find(L"时钟") != std::wstring::npos || value.find(L"日期") != std::wstring::npos ||
        value.find(L"Clock") != std::wstring::npos || value.find(L"Date") != std::wstring::npos ||
        className.find(L"SystemTray.OmniButton") == 0)
        return L"Clock/Date candidate";
    if (value.find(L"网络") != std::wstring::npos || value.find(L"Wi-Fi") != std::wstring::npos ||
        value.find(L"WiFi") != std::wstring::npos || value.find(L"Network") != std::wstring::npos)
        return L"Wi-Fi candidate";
    if (value.find(L"音量") != std::wstring::npos || value.find(L"Volume") != std::wstring::npos)
        return L"Native volume candidate";
    if (value.find(L"输入") != std::wstring::npos || value.find(L"IME") != std::wstring::npos ||
        value.find(L"Input") != std::wstring::npos || value.find(L"中") != std::wstring::npos)
        return L"IME candidate";
    if (className.find(L"SystemTray.IconView") == 0)
        return L"System tray icon collection candidate";
    if (value.find(L"overflow") != std::wstring::npos || value.find(L"Overflow") != std::wstring::npos)
        return L"Overflow surface candidate";
    if (className.find(L"SystemTray.") == 0 || className.find(L"Taskbar.") == 0)
        return L"Windows 11 XAML taskbar candidate";
    return {};
}

void LogElement(IUIAutomationElement* element, const wchar_t* surface, unsigned depth,
                unsigned& count, IUIAutomationTreeWalker* walker) {
    if (!element || depth > 10 || count >= 700) return;
    ++count;
    BSTR name = nullptr, cls = nullptr, automationId = nullptr, helpText = nullptr;
    CONTROLTYPEID type = 0;
    RECT rect{};
    UIA_HWND nativeHandle = nullptr;
    element->get_CurrentName(&name);
    element->get_CurrentClassName(&cls);
    element->get_CurrentAutomationId(&automationId);
    element->get_CurrentHelpText(&helpText);
    element->get_CurrentControlType(&type);
    element->get_CurrentBoundingRectangle(&rect);
    element->get_CurrentNativeWindowHandle(&nativeHandle);
    const std::wstring nameText = BstrText(name);
    const std::wstring classText = BstrText(cls);
    const std::wstring automationText = BstrText(automationId);
    const std::wstring helpTextValue = BstrText(helpText);
    const auto hint = TargetHint(nameText + L" " + automationText + L" " + helpTextValue, classText);
    double luminance = 0.0;
    const bool sampled = hint.empty() ? false : SampleLuminance(rect, luminance);

    std::wostringstream line;
    line << L"UIA surface=" << surface << L" depth=" << depth
         << L" type=" << type << L" hwnd=0x" << std::hex
         << reinterpret_cast<UINT_PTR>(nativeHandle) << std::dec
         << L" class='" << classText << L"' automationId='" << automationText
         << L"' name='" << nameText << L"' help='" << helpTextValue
         << L"' rect=" << RectText(rect);
    if (!hint.empty()) line << L" target_hint='" << hint << L"'";
    if (sampled) line << L" corner_luminance=" << std::fixed << std::setprecision(3) << luminance;
    const bool taskbarNode = depth <= 2 || !hint.empty() ||
        classText.find(L"SystemTray.") == 0 || classText.find(L"Taskbar.") == 0;
    if (taskbarNode) Logger::Write("UIA", line.str());

    if (depth >= 10 || count >= 700) return;
    IUIAutomationElement* child = nullptr;
    HRESULT hr = walker->GetFirstChildElement(element, &child);
    while (SUCCEEDED(hr) && child && count < 700) {
        LogElement(child, surface, depth + 1, count, walker);
        IUIAutomationElement* next = nullptr;
        hr = walker->GetNextSiblingElement(child, &next);
        child->Release();
        child = next;
    }
    if (child) child->Release();
}

void ScanWindow(IUIAutomation* automation, IUIAutomationTreeWalker* walker,
                const WindowRecord& window) {
    IUIAutomationElement* root = nullptr;
    const HRESULT hr = automation->ElementFromHandle(window.hwnd, &root);
    if (FAILED(hr) || !root) {
        Logger::Write("UIA", std::wstring(L"ElementFromHandle failed: ") + window.className);
        return;
    }
    unsigned count = 0;
    LogElement(root, window.className.c_str(), 0, count, walker);
    root->Release();
}

void Worker() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) {
        Logger::Write("ERROR", L"Taskbar inspector COM initialization failed.");
        g_running = false;
        return;
    }
    IUIAutomation* automation = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&automation));
    if (FAILED(hr) || !automation) {
        Logger::Write("ERROR", L"Could not create Microsoft UI Automation client.");
        if (SUCCEEDED(com)) CoUninitialize();
        g_running = false;
        return;
    }
    IUIAutomationTreeWalker* walker = nullptr;
    hr = automation->get_RawViewWalker(&walker);
    if (FAILED(hr) || !walker) {
        Logger::Write("ERROR", L"Could not obtain UI Automation raw-view walker.");
        automation->Release();
        if (SUCCEEDED(com)) CoUninitialize();
        g_running = false;
        return;
    }

    Logger::Write("INFO", L"Taskbar discovery active. Read-only inspection; no Explorer visuals are modified.");
    std::wstring previousSignature;
    while (g_running.load()) {
        std::vector<WindowRecord> windows;
        EnumWindows(EnumTaskbarWindows, reinterpret_cast<LPARAM>(&windows));
        std::wostringstream signature;
        for (const auto& window : windows) {
            signature << reinterpret_cast<UINT_PTR>(window.hwnd) << L":" << window.className << L";";
        }
        const auto currentSignature = signature.str();
        if (currentSignature != previousSignature) {
            Logger::Write("WINDOW", L"Taskbar-related top-level windows changed.");
            for (const auto& window : windows) {
                std::wostringstream line;
                line << L"hwnd=0x" << std::hex << reinterpret_cast<UINT_PTR>(window.hwnd)
                     << std::dec << L" class='" << window.className << L"' title='"
                     << window.title << L"' rect=" << RectText(window.rect)
                     << L" visible=" << (IsWindowVisible(window.hwnd) ? 1 : 0);
                Logger::Write("WINDOW", line.str());
            }
            previousSignature = currentSignature;
        }
        for (const auto& window : windows) {
            if (!g_running.load()) break;
            ScanWindow(automation, walker, window);
        }
        for (int i = 0; i < 50 && g_running.load(); ++i) Sleep(100);
    }
    walker->Release();
    automation->Release();
    if (SUCCEEDED(com)) CoUninitialize();
    Logger::Write("INFO", L"Taskbar inspector stopped.");
}

} // namespace

void TaskbarInspector::Start() noexcept {
    bool expected = false;
    if (!g_running.compare_exchange_strong(expected, true)) return;
    try {
        g_worker = std::thread(Worker);
    } catch (...) {
        g_running = false;
        Logger::Write("ERROR", L"Could not start taskbar inspector thread.");
    }
}

void TaskbarInspector::Stop() noexcept {
    g_running = false;
    if (g_worker.joinable()) g_worker.join();
}
}
