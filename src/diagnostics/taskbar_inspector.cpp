#include "traywhite/diagnostics/taskbar_inspector.h"

#include <windows.h>
#include <UIAutomation.h>
#include <atomic>
#include <string>
#include <thread>
#include <sstream>
#include <iomanip>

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

std::wstring RectText(const RECT& r) {
    std::wostringstream s;
    s << L"[" << r.left << L"," << r.top << L " - " << r.right << L"," << r.bottom << L"]";
    return s.str();
}

void LogElement(IUIAutomationElement* element, const wchar_t* surface, unsigned depth,
                unsigned& count, IUIAutomationTreeWalker* walker) {
    if (!element || depth > 5 || count >= 160) return;
    ++count;

    BSTR name = nullptr, cls = nullptr;
    CONTROLTYPEID type = 0;
    RECT rect{};
    HWND native = nullptr;
    element->get_CurrentName(&name);
    element->get_CurrentClassName(&cls);
    element->get_CurrentControlType(&type);
    element->get_CurrentBoundingRectangle(&rect);
    element->get_CurrentNativeWindowHandle(&native);

    const std::wstring nameText = BstrText(name);
    const std::wstring classText = BstrText(cls);
    std::wostringstream line;
    line << L"UIA surface=" << surface << L" depth=" << depth
         << L" type=" << type << L" hwnd=0x" << std::hex
         << reinterpret_cast<UINT_PTR>(native) << std::dec
         << L" class='" << classText << L"' name='" << nameText
         << L"' rect=" << RectText(rect);
    Logger::Write("UIA", line.str());

    if (depth == 5 || count >= 160) return;
    IUIAutomationElement* child = nullptr;
    HRESULT hr = walker->GetFirstChildElement(element, &child);
    while (SUCCEEDED(hr) && child && count < 160) {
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
            for (int i = 0; i < 100 && g_running.load(); ++i) Sleep(100);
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
