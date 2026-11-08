// taskbar-helper.exe — keeps the Windows taskbar styled while Live Wallpaper runs.
//
//   taskbar-helper.exe <path to LiveWallpaperTAP.dll>
//
// stdin, one command per line:
//   "<accentState> <abgrColor>"   0 = default look, 1 opaque, 2 clear, 3 blur, 4 acrylic
//   "exit"                        restore the default look and quit
// Closing stdin (the app quit or crashed) also restores the taskbar.
//
// Explorer resets the accent whenever the taskbar repaints, so it is
// re-applied a few times per second.  On Windows 11 the taskbar's own XAML
// background covers the accent; LiveWallpaperTAP.dll (loaded into Explorer on
// demand) hides that background while a style is active.

#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

struct AccentPolicy { int State; int Flags; DWORD Color; int Animation; };
struct CompositionData { DWORD Attribute; PVOID Data; SIZE_T Size; };
using SetWindowCompositionAttributeFn = BOOL (WINAPI*)(HWND, CompositionData*);
using InitializeXamlDiagnosticsExFn  = HRESULT (WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, CLSID, LPCWSTR);

// Must match tap.cpp.
static const CLSID CLSID_LiveWallpaperTap =
    { 0x6b2c7a51, 0x3f0e, 0x4c8b, { 0x9e, 0x7a, 0x1d, 0x5b, 0x4c, 0x2f, 0x8a, 0x90 } };
static const wchar_t* kTapWindowClass = L"LiveWallpaperTaskbarTAP";
static const UINT     WM_TAP_SET      = WM_APP + 1;

static std::atomic<int>   g_state{0};
static std::atomic<DWORD> g_color{0};
static std::atomic<bool>  g_running{true};
static std::wstring       g_tapPath;
static SetWindowCompositionAttributeFn g_swca = nullptr;

static std::vector<HWND> Taskbars() {
    std::vector<HWND> list;
    if (HWND main = FindWindowExW(nullptr, nullptr, L"Shell_TrayWnd", nullptr)) list.push_back(main);
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) list.push_back(h);
    return list;
}

static std::vector<HWND> TapWindows() {
    std::vector<HWND> list;
    HWND h = nullptr;
    while ((h = FindWindowExW(HWND_MESSAGE, h, kTapWindowClass, nullptr)) != nullptr) list.push_back(h);
    return list;
}

static void SetAccent(HWND hwnd, int state, DWORD color) {
    if (!g_swca) return;
    AccentPolicy accent = { state, 2, color, 0 };
    CompositionData data = { 19 /* WCA_ACCENT_POLICY */, &accent, sizeof(accent) };
    g_swca(hwnd, &data);
}

static void PostToTap(bool hidden) {
    for (HWND w : TapWindows()) PostMessageW(w, WM_TAP_SET, hidden ? 1 : 0, 0);
}

// Hand the taskbar back to Explorer's own styling.
static void Restore() {
    PostToTap(false);
    for (HWND h : Taskbars()) {
        SetAccent(h, 0, 0);
        DWORD_PTR result;
        SendMessageTimeoutW(h, WM_THEMECHANGED, 0, 0, SMTO_ABORTIFHUNG, 500, &result);
        SendMessageTimeoutW(h, WM_DWMCOMPOSITIONCHANGED, 0, 0, SMTO_ABORTIFHUNG, 500, &result);
    }
}

static void Log(const char* text, HRESULT hr = S_OK) {
    if (hr == S_OK) std::fprintf(stderr, "%s\n", text);
    else std::fprintf(stderr, "%s (0x%08lx)\n", text, static_cast<unsigned long>(hr));
    std::fflush(stderr);
}

// Paths of the XAML frameworks Explorer has loaded that support diagnostics
// (system Windows.UI.Xaml and/or the WinUI 3 Microsoft.UI.Xaml that newer
// Windows 11 builds use for the taskbar).
static std::vector<std::wstring> ExplorerXamlFrameworks(DWORD pid) {
    std::vector<std::wstring> paths;
    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!process) return paths;
    std::vector<HMODULE> modules(2048);
    DWORD needed = 0;
    for (;;) {
        const DWORD bytes = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
        if (!EnumProcessModulesEx(process, modules.data(), bytes, &needed, LIST_MODULES_64BIT)) { needed = 0; break; }
        if (needed <= bytes) break;
        modules.resize(needed / sizeof(HMODULE) + 64);
    }
    {
        const DWORD count = needed / static_cast<DWORD>(sizeof(HMODULE));
        for (DWORD i = 0; i < count; i++) {
            wchar_t path[MAX_PATH];
            if (!GetModuleFileNameExW(process, modules[i], path, MAX_PATH)) continue;
            const wchar_t* name = wcsrchr(path, L'\\');
            name = name ? name + 1 : path;
            // The taskbar uses system XAML; the add-on only supports that.
            if (_wcsicmp(name, L"Windows.UI.Xaml.dll") == 0) paths.push_back(path);
        }
    }
    CloseHandle(process);
    return paths;
}

// Load LiveWallpaperTAP.dll into Explorer through XAML diagnostics, once for
// every XAML framework Explorer uses.
static void InjectTap(DWORD pid) {
    if (g_tapPath.empty() || GetFileAttributesW(g_tapPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Log("taskbar add-on DLL not found; only the accent will be applied");
        return;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    int connected = 0;
    for (const std::wstring& framework : ExplorerXamlFrameworks(pid)) {
        HMODULE xaml = LoadLibraryExW(framework.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!xaml) continue;
        auto init = reinterpret_cast<InitializeXamlDiagnosticsExFn>(GetProcAddress(xaml, "InitializeXamlDiagnosticsEx"));
        if (!init) continue;

        // Each connection needs a unique endpoint name.
        HRESULT hr = E_FAIL;
        for (int i = 1; i <= 8 && FAILED(hr); i++) {
            wchar_t endpoint[96];
            swprintf_s(endpoint, L"VisualDiagConnection%d", i);
            hr = init(endpoint, pid, nullptr, g_tapPath.c_str(), CLSID_LiveWallpaperTap, nullptr);
            if (FAILED(hr)) hr = init(endpoint, pid, L"", g_tapPath.c_str(), CLSID_LiveWallpaperTap, L"");
        }
        if (SUCCEEDED(hr)) connected++;
        else {
            char text[600];
            sprintf_s(text, "could not connect to %ls", framework.c_str());
            Log(text, hr);
        }
    }
    if (!connected) Log("could not load the taskbar add-on into Explorer");
}

static void ReadCommands() {
    std::string line;
    while (std::getline(std::cin, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line == "exit") break;
        int state = 0; unsigned long color = 0;
        if (sscanf_s(line.c_str(), "%d %lu", &state, &color) != 2) continue;
        g_color = static_cast<DWORD>(color);
        g_state = state;
    }
    g_running = false;
}

int wmain(int argc, wchar_t** argv) {
    if (argc > 1) g_tapPath = argv[1];
    g_swca = reinterpret_cast<SetWindowCompositionAttributeFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));

    std::thread reader(ReadCommands);
    reader.detach();

    int   applied = 0;
    DWORD injectedPid = 0;
    while (g_running) {
        const int state = g_state;
        if (state != 0) {
            const DWORD color = g_color;
            for (HWND h : Taskbars()) SetAccent(h, state, color);

            // Load the add-on once per Explorer process (again after Explorer
            // restarts), and never while an instance is already active there.
            DWORD pid = 0;
            if (HWND tray = FindWindowExW(nullptr, nullptr, L"Shell_TrayWnd", nullptr))
                GetWindowThreadProcessId(tray, &pid);
            if (pid && pid != injectedPid && TapWindows().empty()) {
                injectedPid = pid;
                std::thread(InjectTap, pid).detach();
            }
            PostToTap(true);
        } else if (applied != 0) {
            Restore();
        }
        applied = state;
        Sleep(state != 0 ? 120 : 300);
    }
    if (applied != 0) Restore();
    return 0;
}
