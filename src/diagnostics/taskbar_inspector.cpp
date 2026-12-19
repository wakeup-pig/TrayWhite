#include "traywhite/diagnostics/taskbar_inspector.h"

#include <windows.h>
#include <ole2.h>
#include <UIAutomationClient.h>
#include <atomic>
#include <string>
#include <thread>
#include <sstream>
#include <iomanip>
#include <cmath>

#include "traywhite/diagnostics/logger.h"

namespace traywhite {
namespace {
std::atomic_bool g_running{false};
std::thread g_worker;

std::wstring BstrText(BSTR value) {
    if (!value) return {};
    std::wstring result(value, SysStringLen(value));
    SysFreeString(value);
    return result;
}

std::wstring TargetHint(std::wstring value, const std::wstring& className) {
    value += L" ";
    value += className;
    CharLowerBuffW(value.data(), static_cast<DWORD>(value.size()));
    struct Hint { const wchar_t* token; const wchar_t* label; };
    constexpr Hint hints[] = {
        {L"clock", L"Clock/Date candidate"}, {L"date", L"Clock/Date candidate"},
        {L"network", L"Wi-Fi candidate"}, {L"wi-fi", L"Wi-Fi candidate"},
        {L"wifi", L"Wi-Fi candidate"}, {L"volume", L"Volume candidate"},
        {L"audio", L"Audio candidate"}, {L"eartrumpet", L"EarTrumpet candidate"},
        {L"input", L"IME candidate"}, {L"ime", L"IME candidate"},
        {L"wechat", L"WeChat IME candidate"}, {L"微信", L"WeChat IME candidate"},
        {L"隐藏图标", L"Overflow chevron candidate"}, {L"show hidden", L"Overflow chevron candidate"},
        {L"overflow", L"Overflow candidate"}
    };
    for (const auto& hint : hints) {
        if (value.find(hint.token) != std::wstring::npos) return hint.label;
    }
    return L"";
}

std::wstring RectText(const RECT& r) {
    std::wostringstream s;
    s << L"[" << r.left << L"," << r.top << L" - " << r.right << L"," << r.bottom << L"]";
    return s.str();
}

bool SampleLuminance(const RECT& r, double& luminance) {
    const int width = r.right - r.left;
    const int height = r.bottom - r.top;
    if (width < 8 || height < 8) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    const POINT points[4] = {
        {r.left + 3, r.top + 3}, {r.right - 4, r.top + 3},
        {r.left + 3, r.bottom - 4}, {r.right - 4, r.bottom - 4}
    };
    double total = 0.0;
    unsigned valid = 0;
    for (const auto& p : points) {
        const COLORREF pixel = GetPixel(screen, p.x, p.y);
        if (pixel == CLR_INVALID) continue;
        const auto linear = [](double channel) {
            channel /= 255.0;
            return channel <= 0.04045 ? channel / 12.92
                                      : std::pow((channel + 0.055) / 1.055, 2.4);
        };
        const double rValue = linear(GetRValue(pixel));
        const double gValue = linear(GetGValue(pixel));
        const double bValue = linear(GetBValue(pixel));
        total += 0.2126 * rValue + 0.7152 * gValue + 0.0722 * bValue;
        ++valid;
    }
    ReleaseDC(nullptr, screen);
    if (valid == 0) return false;
    luminance = total / valid;
    return true;
}

void LogElement(IUIAutomationElement* element, const wchar_t* surface, unsigned depth,
                unsigned& count, IUIAutomationTreeWalker* walker) {
    if (!element || depth > 5 || count >= 80) return;
    ++count;

    BSTR name = nullptr, cls = nullptr;
    CONTROLTYPEID type = 0;
    RECT rect{};
    UIA_HWND nativeHandle = nullptr;
    element->get_CurrentName(&name);
    element->get_CurrentClassName(&cls);
    element->get_CurrentControlType(&type);
    element->get_CurrentBoundingRectangle(&rect);
    element->get_CurrentNativeWindowHandle(&nativeHandle);

    const std::wstring nameText = BstrText(name);
    const std::wstring classText = BstrText(cls);
    std::wostringstream line;
    double luminance = 0.0;
    const bool sampled = SampleLuminance(rect, luminance);
    line << L"UIA surface=" << surface << L" depth=" << depth
         << L" type=" << type << L" hwnd=0x" << std::hex
         << reinterpret_cast<UINT_PTR>(nativeHandle) << std::dec
         << L" class='" << classText << L"' name='" << nameText
         << L"' rect=" << RectText(rect);
    if (sampled) line << L" corner_luminance=" << std::fixed << std::setprecision(3) << luminance;
    const auto hint = TargetHint(nameText, classText);
    if (!hint.empty()) line << L" target_hint='" << hint << L"'";
    Logger::Write("UIA", line.str());

    if (depth == 5 || count >= 80) return;
    IUIAutomationElement* child = nullptr;
    HRESULT hr = walker->GetFirstChildElement(element, &child);
    while (SUCCEEDED(hr) && child && count < 80) {
        LogElement(child, surface, depth + 1, count, walker);
        IUIAutomationElement* next = nullptr;
        hr = walker->GetNextSiblingElement(child, &next);
        child->Release();
        child = next;
    }
    if (child) child->Release();
}

void ScanSurface(IUIAutomation* automation, IUIAutomationTreeWalker* walker,
                 const wchar_t* className, const wchar_t* label) {
    HWND hwnd = FindWindowW(className, nullptr);
    if (!hwnd) {
        Logger::Write("UIA", std::wstring(L"Surface not found: ") + label);
        return;
    }
    IUIAutomationElement* root = nullptr;
    const HRESULT hr = automation->ElementFromHandle(hwnd, &root);
    if (FAILED(hr) || !root) {
        Logger::Write("UIA", std::wstring(L"ElementFromHandle failed: ") + label);
        return;
    }
    unsigned count = 0;
    LogElement(root, label, 0, count, walker);
    root->Release();
}

void Worker() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) {
        Logger::Write("ERROR", L"Taskbar inspector COM initialization failed.");
        return;
    }

    IUIAutomation* automation = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&automation));
    if (FAILED(hr) || !automation) {
        Logger::Write("ERROR", L"Could not create Microsoft UI Automation client.");
        if (SUCCEEDED(com)) CoUninitialize();
        return;
    }

    IUIAutomationTreeWalker* walker = nullptr;
    hr = automation->get_RawViewWalker(&walker);
    if (SUCCEEDED(hr) && walker) {
        Logger::Write("INFO", L"Taskbar UIA discovery started (read-only; no visual changes).");
        while (g_running.load()) {
            ScanSurface(automation, walker, L"Shell_TrayWnd", L"MainTaskbar");
            ScanSurface(automation, walker, L"NotifyIconOverflowWindow", L"OverflowFlyout");
            for (int i = 0; i < 300 && g_running.load(); ++i) Sleep(100);
        }
        walker->Release();
    } else {
        Logger::Write("ERROR", L"Could not obtain UI Automation raw-view walker.");
    }
    automation->Release();
    if (SUCCEEDED(com)) CoUninitialize();
    Logger::Write("INFO", L"Taskbar UIA discovery stopped.");
}
}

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
