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
#include <new>
#include <utility>

#include "traywhite/diagnostics/logger.h"
#include "traywhite/core/color_policy.h"
#include "traywhite/diagnostics/overlay_renderer.h"

namespace traywhite {
namespace {
std::atomic_bool g_running{false};
std::atomic<DisplayMode> g_displayMode{DisplayMode::Auto};
std::thread g_worker;
HWND g_owner = nullptr;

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

bool IsAutomationRoot(const std::wstring& cls) {
    return cls == L"Shell_TrayWnd" || cls == L"Shell_SecondaryTrayWnd" ||
           cls == L"NotifyIconOverflowWindow" ||
           cls == L"TopLevelWindowForOverflowXamlIsland";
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

bool SampleSurfaceLuminance(const RECT& r, Surface surface, double& luminance) {
    const int width = r.right - r.left;
    const int height = r.bottom - r.top;
    if (width < 40 || height < 16) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    POINT points[8]{};
    if (surface == Surface::MainTaskbar) {
        const int x1 = r.left + width * 3 / 4;
        const int x2 = r.left + width * 4 / 5;
        const int x3 = r.left + width * 9 / 10;
        const int x4 = r.right - 4;
        // Sample the top/bottom margins near the notification area, where these targets live.
        const int y1 = r.top + 2;
        const int y2 = r.bottom - 3;
        points[0] = {x1, y1}; points[1] = {x2, y1};
        points[2] = {x3, y1}; points[3] = {x4, y1};
        points[4] = {x1, y2}; points[5] = {x2, y2};
        points[6] = {x3, y2}; points[7] = {x4, y2};
    } else {
        points[0] = {r.left + 5, r.top + 5};
        points[1] = {r.right - 6, r.top + 5};
        points[2] = {r.left + 5, r.bottom - 6};
        points[3] = {r.right - 6, r.bottom - 6};
        points[4] = {r.left + width / 2, r.top + 5};
        points[5] = {r.left + width / 2, r.bottom - 6};
        points[6] = {r.left + 5, r.top + height / 2};
        points[7] = {r.right - 6, r.top + height / 2};
    }
    double values[8]{};
    unsigned valid = 0;
    for (const auto& p : points) {
        const COLORREF pixel = GetPixel(screen, p.x, p.y);
        if (pixel == CLR_INVALID) continue;
        values[valid++] = 0.2126 * LinearChannel(GetRValue(pixel))
                        + 0.7152 * LinearChannel(GetGValue(pixel))
                        + 0.0722 * LinearChannel(GetBValue(pixel));
    }
    ReleaseDC(nullptr, screen);
    if (valid < 4) return false;
    std::sort(values, values + valid);
    const unsigned first = valid >= 6 ? 1 : 0;
    const unsigned last = valid >= 6 ? valid - 1 : valid;
    double sum = 0.0;
    for (unsigned i = first; i < last; ++i) sum += values[i];
    luminance = sum / static_cast<double>(last - first);
    return true;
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
    std::wstring lowerClass = className;
    if (!value.empty()) CharLowerBuffW(value.data(), static_cast<DWORD>(value.size()));
    if (!lowerClass.empty()) CharLowerBuffW(lowerClass.data(), static_cast<DWORD>(lowerClass.size()));

    if (value.find(L"eartrumpet") != std::wstring::npos)
        return L"EarTrumpet candidate";
    if (value.find(L"隐藏图标") != std::wstring::npos || value.find(L"show hidden") != std::wstring::npos ||
        value.find(L"overflow chevron") != std::wstring::npos ||
        lowerClass == L"systemtray.chevroniconview")
        return L"Overflow chevron candidate";
    if (value.find(L"quick settings") != std::wstring::npos ||
        value.find(L"快速设置") != std::wstring::npos ||
        value.find(L"网络和音量") != std::wstring::npos ||
        value.find(L"controlcenterbutton") != std::wstring::npos)
        return L"Wi-Fi/volume group candidate";
    if (value.find(L"网络") != std::wstring::npos || value.find(L"wi-fi") != std::wstring::npos ||
        value.find(L"wifi") != std::wstring::npos || value.find(L"network") != std::wstring::npos ||
        value.find(L"internet") != std::wstring::npos)
        return L"Wi-Fi candidate";
    if (value.find(L"音量") != std::wstring::npos || value.find(L"volume") != std::wstring::npos ||
        value.find(L"speakers") != std::wstring::npos || value.find(L"audio") != std::wstring::npos ||
        lowerClass == L"systemtray.omnibuttoncenter")
        return L"Native volume candidate";
    if (value.find(L"输入法") != std::wstring::npos ||
        value.find(L"中文") != std::wstring::npos ||
        value.find(L"chinese") != std::wstring::npos ||
        value.find(L"pinyin") != std::wstring::npos ||
        value.find(L"拼音") != std::wstring::npos ||
        value.find(L"english") != std::wstring::npos ||
        value.rfind(L"中 ", 0) == 0 || value.rfind(L"英 ", 0) == 0 ||
        value.rfind(L"eng ", 0) == 0 || value.rfind(L"en ", 0) == 0)
        return L"IME candidate";
    if (lowerClass == L"systemtray.accentbutton")
        return L"Wi-Fi candidate";
    if (lowerClass == L"systemtray.omnibuttoncenter" ||
        lowerClass == L"systemtray.omnibuttonright")
        return L"Native volume candidate";
    if (lowerClass == L"systemtray.omnibutton")
        return L"Clock/Date candidate";
    if (lowerClass == L"systemtray.languagetexticoncontent" ||
        lowerClass == L"systemtray.languageimageiconcontent")
        return L"IME candidate";
    if (value.find(L"时钟") != std::wstring::npos || value.find(L"日期") != std::wstring::npos ||
        value.find(L"clock") != std::wstring::npos)
        return L"Clock/Date candidate";
    if (lowerClass.find(L"systemtray.iconview") == 0)
        return L"System tray icon collection candidate";
    if (value.find(L"overflow") != std::wstring::npos)
        return L"Overflow surface candidate";
    if (lowerClass.find(L"systemtray.") == 0 || lowerClass.find(L"taskbar.") == 0)
        return L"Windows 11 XAML taskbar candidate";
    return {};
}

const wchar_t* OverlayKindName(OverlayKind kind) {
    switch (kind) {
    case OverlayKind::ClockDate: return L"ClockDate";
    case OverlayKind::Wifi: return L"WiFi";
    case OverlayKind::Volume: return L"NativeVolume";
    case OverlayKind::WifiVolumeGroup: return L"WiFiVolumeGroup";
    case OverlayKind::ChineseIme: return L"ChineseIME";
    case OverlayKind::EarTrumpet: return L"EarTrumpet";
    case OverlayKind::OverflowChevron: return L"OverflowChevron";
    }
    return L"Unknown";
}

bool ResolveOverlayKind(const std::wstring& hint, OverlayKind& kind) {
    if (hint == L"EarTrumpet candidate") { kind = OverlayKind::EarTrumpet; return true; }
    if (hint == L"Overflow chevron candidate") { kind = OverlayKind::OverflowChevron; return true; }
    if (hint == L"Clock/Date candidate") { kind = OverlayKind::ClockDate; return true; }
    if (hint == L"Wi-Fi candidate") { kind = OverlayKind::Wifi; return true; }
    if (hint == L"Wi-Fi/volume group candidate") { kind = OverlayKind::WifiVolumeGroup; return true; }
    if (hint == L"Native volume candidate") { kind = OverlayKind::Volume; return true; }
    if (hint == L"IME candidate") { kind = OverlayKind::ChineseIme; return true; }
    return false;
}

void LogElement(IUIAutomationElement* element, const wchar_t* surfaceName, Surface surface,
                IconColor color, HWND parent, unsigned depth, unsigned& count,
                IUIAutomationTreeWalker* walker, std::vector<OverlayTarget>& targets,
                const std::wstring& inheritedHint = {}, const std::wstring& inheritedName = {}) {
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
    const auto ownHint = TargetHint(nameText + L" " + automationText + L" " + helpTextValue, classText);
    OverlayKind ownKind{};
    const bool ownNodeIsTarget = ResolveOverlayKind(ownHint, ownKind);
    // Generic XAML/container hints must not break a recognized ancestor's identity.
    const auto hint = ownNodeIsTarget ? ownHint : inheritedHint;
    const auto effectiveName = !nameText.empty() ? nameText :
        (!helpTextValue.empty() ? helpTextValue : inheritedName);
    double luminance = 0.0;
    const bool sampled = ownHint.empty() ? false : SampleLuminance(rect, luminance);
    OverlayKind overlayKind{};
    if (ResolveOverlayKind(hint, overlayKind) &&
        rect.right - rect.left >= 8 && rect.bottom - rect.top >= 8 &&
        rect.right - rect.left <= 180 && rect.bottom - rect.top <= 80) {
        auto duplicate = std::find_if(targets.begin(), targets.end(), [&](const OverlayTarget& t) {
            return t.parent == parent && t.kind == overlayKind;
        });
        if (duplicate == targets.end()) {
            targets.push_back(OverlayTarget{parent, rect, overlayKind, surface, color, effectiveName});
        } else if (overlayKind != OverlayKind::ClockDate &&
                   overlayKind != OverlayKind::WifiVolumeGroup) {
            const long newArea = (rect.right - rect.left) * (rect.bottom - rect.top);
            const long oldArea = (duplicate->screenRect.right - duplicate->screenRect.left) *
                                 (duplicate->screenRect.bottom - duplicate->screenRect.top);
            if (newArea > 0 && newArea < oldArea) {
                *duplicate = OverlayTarget{parent, rect, overlayKind, surface, color, effectiveName};
            }
        }
    }

    std::wostringstream line;
    line << L"UIA surface=" << surfaceName << L" depth=" << depth
         << L" type=" << type << L" hwnd=0x" << std::hex
         << reinterpret_cast<UINT_PTR>(nativeHandle) << std::dec
         << L" class='" << classText << L"' automationId='" << automationText
         << L"' name='" << nameText << L"' help='" << helpTextValue
         << L"' rect=" << RectText(rect);
    if (!ownHint.empty()) line << L" node_hint='" << ownHint << L"'";
    if (!hint.empty()) line << L" target_hint='" << hint << L"'";
    if (sampled) line << L" corner_luminance=" << std::fixed << std::setprecision(3) << luminance;
    const bool taskbarNode = depth <= 2 || !hint.empty() ||
        classText.find(L"SystemTray.") == 0 || classText.find(L"Taskbar.") == 0;
    if (taskbarNode) Logger::Write("UIA", line.str());

    if (depth >= 10 || count >= 700) return;
    IUIAutomationElement* child = nullptr;
    HRESULT hr = walker->GetFirstChildElement(element, &child);
    while (SUCCEEDED(hr) && child && count < 700) {
        LogElement(child, surfaceName, surface, color, parent, depth + 1, count, walker, targets,
                   hint, effectiveName);
        IUIAutomationElement* next = nullptr;
        hr = walker->GetNextSiblingElement(child, &next);
        child->Release();
        child = next;
    }
    if (child) child->Release();
}

void ScanWindow(IUIAutomation* automation, IUIAutomationTreeWalker* walker,
                const WindowRecord& window, HWND overlayParent, Surface surface, IconColor color,
                std::vector<OverlayTarget>& targets) {
    IUIAutomationElement* root = nullptr;
    const HRESULT hr = automation->ElementFromHandle(window.hwnd, &root);
    if (FAILED(hr) || !root) {
        Logger::Write("UIA", std::wstring(L"ElementFromHandle failed: ") + window.className);
        return;
    }
    unsigned count = 0;
    LogElement(root, window.className.c_str(), surface, color, overlayParent, 0, count, walker, targets);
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

    Logger::Write("INFO", L"Taskbar discovery and click-through overlay adaptation active.");
    std::wstring previousSignature;
    IconColor mainColor = IconColor::Black;
    IconColor overflowColor = IconColor::Black;
    bool mainInitialized = false;
    bool overflowInitialized = false;
    std::wstring previousTargetSignature;
    ULONGLONG nextUiScan = 0;
    while (g_running.load()) {
        std::vector<WindowRecord> windows;
        EnumWindows(EnumTaskbarWindows, reinterpret_cast<LPARAM>(&windows));
        std::wostringstream signature;
        for (const auto& window : windows) {
            signature << reinterpret_cast<UINT_PTR>(window.hwnd) << L":" << window.className
                      << L":" << window.rect.left << L"," << window.rect.top << L","
                      << window.rect.right << L"," << window.rect.bottom
                      << L":visible=" << (IsWindowVisible(window.hwnd) ? 1 : 0) << L";";
        }
        const auto currentSignature = signature.str();
        if (currentSignature != previousSignature) {
            Logger::Write("WINDOW", L"Taskbar-related windows or geometry changed.");
            for (const auto& window : windows) {
                std::wostringstream line;
                line << L"hwnd=0x" << std::hex << reinterpret_cast<UINT_PTR>(window.hwnd)
                     << std::dec << L" class='" << window.className << L"' title='"
                     << window.title << L"' rect=" << RectText(window.rect)
                     << L" visible=" << (IsWindowVisible(window.hwnd) ? 1 : 0);
                Logger::Write("WINDOW", line.str());
            }
            previousSignature = currentSignature;
            nextUiScan = 0;
        }

        HWND visibleNotifyOverflow = nullptr;
        for (const auto& candidate : windows) {
            if (candidate.className == L"NotifyIconOverflowWindow" && IsWindowVisible(candidate.hwnd)) {
                visibleNotifyOverflow = candidate.hwnd;
                break;
            }
        }
        const bool hasVisibleNotifyOverflow = visibleNotifyOverflow != nullptr;
        for (const auto& window : windows) {
            const bool isMain = window.className == L"Shell_TrayWnd" ||
                                window.className == L"Shell_SecondaryTrayWnd";
            const bool isOverflow = window.className == L"NotifyIconOverflowWindow" ||
                                    window.className == L"TopLevelWindowForOverflowXamlIsland";
            if ((!isMain && !isOverflow) || !IsWindowVisible(window.hwnd)) continue;
            if (hasVisibleNotifyOverflow &&
                window.className == L"TopLevelWindowForOverflowXamlIsland") continue;
            double luminance = 0.0;
            const Surface surface = isMain ? Surface::MainTaskbar : Surface::OverflowFlyout;
            if (!SampleSurfaceLuminance(window.rect, surface, luminance)) continue;
            const SurfaceSample sample{surface, luminance, true};
            IconColor& previous = isMain ? mainColor : overflowColor;
            bool& initialized = isMain ? mainInitialized : overflowInitialized;
            const IconColor decided = ColorPolicy::Decide(g_displayMode.load(), sample, previous, 0.08);
            if (!initialized || decided != previous) {
                previous = decided;
                initialized = true;
                Logger::Write("COLOR", std::wstring(isMain ? L"Main taskbar -> " : L"Overflow flyout -> ") +
                    (decided == IconColor::White ? L"WHITE" : L"BLACK") +
                    L" (luminance=" + std::to_wstring(luminance) + L")");
                if (g_owner) PostMessageW(g_owner, kTrayWhiteColorsMessage,
                    static_cast<WPARAM>(mainColor), static_cast<LPARAM>(overflowColor));
            }
        }

        const ULONGLONG now = GetTickCount64();
        if (now >= nextUiScan) {
            std::vector<OverlayTarget> targets;
            for (const auto& window : windows) {
                if (!g_running.load()) break;
                if (!IsAutomationRoot(window.className)) continue;
                const bool isMain = window.className == L"Shell_TrayWnd" ||
                                    window.className == L"Shell_SecondaryTrayWnd";
                if ((isMain && !mainInitialized) || (!isMain && !overflowInitialized)) continue;
                const Surface surface = isMain ? Surface::MainTaskbar : Surface::OverflowFlyout;
                const IconColor color = isMain ? mainColor : overflowColor;
                HWND overlayParent = window.hwnd;
                if (window.className == L"TopLevelWindowForOverflowXamlIsland" && visibleNotifyOverflow)
                    overlayParent = visibleNotifyOverflow;
                ScanWindow(automation, walker, window, overlayParent, surface, color, targets);
            }
            std::wostringstream targetSignature;
            for (const auto& target : targets) {
                targetSignature << reinterpret_cast<UINT_PTR>(target.parent) << L":"
                    << OverlayKindName(target.kind) << L":"
                    << target.screenRect.left << L"," << target.screenRect.top << L","
                    << target.screenRect.right << L"," << target.screenRect.bottom << L":"
                    << static_cast<int>(target.surface) << L";";
            }
            const auto currentTargetSignature = targetSignature.str();
            if (currentTargetSignature != previousTargetSignature) {
                Logger::Write("TARGET", L"Selected overlay target count=" +
                    std::to_wstring(targets.size()));
                for (const auto& target : targets) {
                    std::wostringstream line;
                    line << L"kind=" << OverlayKindName(target.kind)
                         << L" parent=0x" << std::hex << reinterpret_cast<UINT_PTR>(target.parent)
                         << std::dec << L" rect=" << RectText(target.screenRect)
                         << L" surface=" << (target.surface == Surface::MainTaskbar ? L"main" : L"overflow")
                         << L" name='" << target.accessibleName << L"'";
                    Logger::Write("TARGET", line.str());
                }
                previousTargetSignature = currentTargetSignature;
            }
            if (g_owner) {
                auto* payload = new (std::nothrow) std::vector<OverlayTarget>(std::move(targets));
                if (payload && !PostMessageW(g_owner, kTrayWhiteTargetsMessage, 0,
                                             reinterpret_cast<LPARAM>(payload))) delete payload;
            }
            nextUiScan = now + 2000;
        }
        Sleep(100);
    }
    walker->Release();
    automation->Release();
    if (SUCCEEDED(com)) CoUninitialize();
    Logger::Write("INFO", L"Taskbar inspector stopped.");
}

} // namespace

void TaskbarInspector::Start(HWND owner) noexcept {
    g_owner = owner;
    bool expected = false;
    if (!g_running.compare_exchange_strong(expected, true)) return;
    try {
        g_worker = std::thread(Worker);
    } catch (...) {
        g_running = false;
        Logger::Write("ERROR", L"Could not start taskbar inspector thread.");
    }
}

void TaskbarInspector::SetMode(DisplayMode mode) noexcept {
    g_displayMode.store(mode);
}

void TaskbarInspector::Stop() noexcept {
    g_running = false;
    if (g_worker.joinable()) g_worker.join();
    g_owner = nullptr;
}
}
