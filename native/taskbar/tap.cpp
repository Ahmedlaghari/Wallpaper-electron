// LiveWallpaperTAP.dll — loaded into explorer.exe through XAML diagnostics
// (InitializeXamlDiagnosticsEx), the mechanism TranslucentTB also uses.
//
// The Windows 11 taskbar is XAML and paints its own background rectangles
// ("BackgroundFill" / "BackgroundStroke" under Taskbar.TaskbarFrame) on top of
// the window.  While those are visible the accent policy taskbar-helper.exe
// sets on Shell_TrayWnd (clear / blur / acrylic / opaque) cannot be seen.  This
// DLL watches the taskbar's visual tree and hides or restores those rectangles.
//
// Safety rules (breaking them crashed Explorer during development):
//   * Only one instance may be active per Explorer process, even if the DLL is
//     loaded again (a named mutex guards this across DLL copies).
//   * Elements are never modified inside the tree-change notification.  Changes
//     are posted to a message window and made afterwards, on the XAML thread
//     that owns the elements, through the element's own UIElement.Opacity.
//
// Control: every XAML thread that hosts a taskbar gets a message-only window
// of class "LiveWallpaperTaskbarTAP".  Posting WM_TAP_SET with wParam = 1 hides
// the background, wParam = 0 restores it.
//
// Debugging: if %TEMP%\LiveWallpaperTAP.debug exists, activity is logged to
// %TEMP%\<dll file name>.log.

#include <windows.h>
#include <ocidl.h>
#include <xamlom.h>
#include <wrl.h>
#undef GetCurrentTime   // windows.h macro clashes with a XAML method name
#include <windows.ui.xaml.h>
#include <cstdio>
#include <cwchar>
#include <share.h>
#include <string>
#include <unordered_map>

using namespace Microsoft::WRL;
using ABI::Windows::UI::Xaml::IUIElement;

// {6B2C7A51-3F0E-4C8B-9E7A-1D5B4C2F8A90}
static const CLSID CLSID_LiveWallpaperTap =
    { 0x6b2c7a51, 0x3f0e, 0x4c8b, { 0x9e, 0x7a, 0x1d, 0x5b, 0x4c, 0x2f, 0x8a, 0x90 } };

static const wchar_t* kWindowClass = L"LiveWallpaperTaskbarTAP";
static const UINT     WM_TAP_SET   = WM_APP + 1;
static const UINT     WM_TAP_SYNC  = WM_APP + 2;   // apply current mode to new elements

static HMODULE g_module = nullptr;
static HANDLE  g_instanceMutex = nullptr;          // held by the one active instance
static ComPtr<IXamlDiagnostics> g_diagnostics;

// ── Debug log ────────────────────────────────────────────────────────────────
static bool  g_debugChecked = false;
static FILE* g_log = nullptr;

static void Logf(const wchar_t* fmt, ...) {
    if (!g_debugChecked) {
        g_debugChecked = true;
        wchar_t temp[MAX_PATH];
        if (GetTempPathW(MAX_PATH, temp)) {
            std::wstring flag = std::wstring(temp) + L"LiveWallpaperTAP.debug";
            if (GetFileAttributesW(flag.c_str()) != INVALID_FILE_ATTRIBUTES) {
                wchar_t self[MAX_PATH];
                GetModuleFileNameW(g_module, self, MAX_PATH);
                const wchar_t* base = wcsrchr(self, L'\\');
                std::wstring logName = std::wstring(base ? base + 1 : self) + L".log";
                g_log = _wfsopen((std::wstring(temp) + logName).c_str(), L"a, ccs=UTF-8", _SH_DENYNO);
            }
        }
    }
    if (!g_log) return;
    va_list args;
    va_start(args, fmt);
    vfwprintf(g_log, fmt, args);
    va_end(args);
    fputwc(L'\n', g_log);
    fflush(g_log);
}

// ── Per-thread state ─────────────────────────────────────────────────────────
struct Managed {
    ComPtr<IUIElement> element;
    bool applied = false;           // our Opacity = 0 is currently set
};

struct ThreadState {
    std::unordered_map<InstanceHandle, InstanceHandle> parent;
    std::unordered_map<InstanceHandle, std::wstring>   type;
    std::unordered_map<InstanceHandle, Managed>        backgrounds;
    bool hidden = true;             // we are only loaded when a style is active
    HWND window = nullptr;
};
static thread_local ThreadState* t_state = nullptr;

static void Apply(Managed& m, bool hidden) {
    HRESULT hr = m.element->put_Opacity(hidden ? 0.0 : 1.0);
    if (SUCCEEDED(hr)) m.applied = hidden;
    Logf(L"  %s -> 0x%08lx", hidden ? L"hide" : L"restore", static_cast<unsigned long>(hr));
}

static void Sync(ThreadState& s) {
    for (auto& kv : s.backgrounds)
        if (kv.second.applied != s.hidden) Apply(kv.second, s.hidden);
}

static LRESULT CALLBACK TapWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (t_state && msg == WM_TAP_SET) {
        t_state->hidden = wParam != 0;
        Sync(*t_state);
        return 0;
    }
    if (t_state && msg == WM_TAP_SYNC) {
        Sync(*t_state);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static ThreadState& CurrentState() {
    if (!t_state) {
        t_state = new ThreadState();   // lives as long as the thread
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc   = TapWndProc;
        wc.hInstance     = g_module;
        wc.lpszClassName = kWindowClass;
        RegisterClassExW(&wc);         // fails harmlessly if already registered
        t_state->window = CreateWindowExW(0, kWindowClass, L"", 0, 0, 0, 0, 0,
                                          HWND_MESSAGE, nullptr, g_module, nullptr);
        Logf(L"thread %lu: control window %p", GetCurrentThreadId(), t_state->window);
    }
    return *t_state;
}

static bool IsInsideTaskbar(ThreadState& s, InstanceHandle handle) {
    for (int depth = 0; depth < 96; depth++) {
        auto p = s.parent.find(handle);
        if (p == s.parent.end()) return false;
        handle = p->second;
        auto t = s.type.find(handle);
        if (t != s.type.end() && t->second == L"Taskbar.TaskbarFrame") return true;
    }
    return false;
}

class VisualTreeWatcher
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IVisualTreeServiceCallback2, FtmBase> {
public:
    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(ParentChildRelation relation, VisualElement element,
                                                 VisualMutationType mutation) override {
        ThreadState& s = CurrentState();

        if (mutation == Remove) {
            s.parent.erase(element.Handle);
            s.type.erase(element.Handle);
            s.backgrounds.erase(element.Handle);
            return S_OK;
        }

        if (relation.Parent) s.parent[element.Handle] = relation.Parent;
        if (element.Type) s.type[element.Handle] = element.Type;

        if (!element.Name || !element.Type) return S_OK;
        const std::wstring name = element.Name;
        if (name != L"BackgroundFill" && name != L"BackgroundStroke") return S_OK;
        if (wcscmp(element.Type, L"Windows.UI.Xaml.Shapes.Rectangle") != 0) return S_OK;
        if (!IsInsideTaskbar(s, element.Handle)) return S_OK;

        ComPtr<IInspectable> inspectable;
        if (FAILED(g_diagnostics->GetIInspectableFromHandle(element.Handle, &inspectable))) return S_OK;
        Managed m;
        if (FAILED(inspectable.As(&m.element))) return S_OK;
        s.backgrounds[element.Handle] = m;
        Logf(L"thread %lu: managing %s (%zu total)", GetCurrentThreadId(), name.c_str(), s.backgrounds.size());

        // Never modify the tree from inside the notification.
        if (s.window) PostMessageW(s.window, WM_TAP_SYNC, 0, 0);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) override {
        return S_OK;
    }
};

class Tap : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IObjectWithSite, FtmBase> {
    ComPtr<IUnknown> m_site;

public:
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* site) override {
        m_site = site;
        if (!site) return S_OK;

        // One active instance per Explorer process, across all DLL copies.
        wchar_t mutexName[64];
        swprintf_s(mutexName, L"Local\\LiveWallpaperTAP_%lu", GetCurrentProcessId());
        HANDLE mutex = CreateMutexW(nullptr, FALSE, mutexName);
        if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
            if (mutex) CloseHandle(mutex);
            Logf(L"SetSite: another instance is already active; staying idle");
            return S_OK;
        }
        g_instanceMutex = mutex;   // kept for the life of Explorer

        HRESULT hr = site->QueryInterface(IID_PPV_ARGS(&g_diagnostics));
        if (FAILED(hr)) { Logf(L"SetSite: no IXamlDiagnostics (0x%08lx)", static_cast<unsigned long>(hr)); return S_OK; }
        Logf(L"SetSite on thread %lu", GetCurrentThreadId());

        // AdviseVisualTreeChange hangs when called from inside SetSite, so
        // subscribe from a short-lived worker thread.
        site->AddRef();
        HANDLE thread = CreateThread(nullptr, 0, [](LPVOID param) -> DWORD {
            ComPtr<IUnknown> site;
            site.Attach(static_cast<IUnknown*>(param));
            HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ComPtr<IVisualTreeService3> service;
            HRESULT hr = site.As(&service);
            if (SUCCEEDED(hr)) {
                auto watcher = Make<VisualTreeWatcher>();
                hr = service->AdviseVisualTreeChange(watcher.Get());
            }
            Logf(L"AdviseVisualTreeChange -> 0x%08lx", static_cast<unsigned long>(hr));
            if (SUCCEEDED(init)) CoUninitialize();
            return 0;
        }, site, 0, nullptr);
        if (thread) CloseHandle(thread);
        else site->Release();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** out) override {
        if (!m_site) { *out = nullptr; return E_FAIL; }
        return m_site->QueryInterface(riid, out);
    }
};

class TapFactory : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory, FtmBase> {
public:
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** out) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto tap = Make<Tap>();
        return tap ? tap.CopyTo(riid, out) : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
};

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid, void** out) {
    if (clsid != CLSID_LiveWallpaperTap) return CLASS_E_CLASSNOTAVAILABLE;
    auto factory = Make<TapFactory>();
    return factory ? factory.CopyTo(riid, out) : E_OUTOFMEMORY;
}

// Explorer keeps the DLL for its lifetime; the elements we touched must not
// outlive our code.
extern "C" HRESULT __stdcall DllCanUnloadNow() { return S_FALSE; }

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
    }
    return TRUE;
}
