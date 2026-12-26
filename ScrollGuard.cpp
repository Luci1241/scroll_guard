// ScrollGuard.cpp (v1.0.1)
// Purpose: When your chosen game or app is the foreground window, block
// mouse-wheel events from scrolling other (inactive) windows on other monitors.
// Built for games like Arma 3 where mouse-wheel scrolling drives world
// interaction while Discord or a browser sits open on a second monitor.
//
// Build (MSVC Developer Command Prompt):
//   cl /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ScrollGuard.cpp user32.lib kernel32.lib dwmapi.lib shell32.lib
// Or run:
//   build.bat
//
// Usage:
//   ScrollGuard.exe [options] [process.exe | PID]
//   ScrollGuard.exe --watch arma3_x64.exe
//   ScrollGuard.exe --tray --watch arma3_x64.exe
//
// Exit:
//   Press Ctrl+C in the console, or right-click the tray icon -> Quit.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <iostream>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr wchar_t kAppVersion[] = L"1.0.1";
constexpr wchar_t kTrayWindowClass[] = L"ScrollGuardTrayWnd";
constexpr UINT kWmTrayIcon = WM_APP + 1;
constexpr UINT kTrayIconId = 1;
constexpr UINT kAppIconId = 101;
constexpr int kHotkeyTogglePause = 1;

constexpr UINT kMenuIdStatus = 1001;
constexpr UINT kMenuIdTogglePause = 1002;
constexpr UINT kMenuIdToggleConsole = 1003;
constexpr UINT kMenuIdQuit = 1004;

struct AppEntry {
    HWND hwnd{};
    DWORD pid{};
    std::wstring processName;
    std::wstring windowTitle;
};

struct ConsoleModeGuard {
    HANDLE hInput = INVALID_HANDLE_VALUE;
    DWORD originalMode = 0;
    bool active = false;

    void Engage(HANDLE handle, DWORD origMode, DWORD newMode) {
        hInput = handle;
        originalMode = origMode;
        if (SetConsoleMode(hInput, newMode)) {
            active = true;
        }
    }

    void Restore() {
        if (active && hInput != INVALID_HANDLE_VALUE) {
            SetConsoleMode(hInput, originalMode);
            active = false;
        }
    }

    ~ConsoleModeGuard() {
        Restore();
    }
};

struct CliOptions {
    bool showHelp = false;
    bool showVersion = false;
    bool watchMode = false;
    bool startInTray = false;
    bool disableHotkey = false;
    std::wstring target;
};

enum class SelectResult {
    Success,
    HoverSelect,
    Refresh,
    Quit,
    Error
};

// Runtime state
HHOOK g_mouseHook = nullptr;
HWINEVENTHOOK g_foregroundHook = nullptr;
HWND g_trayHwnd = nullptr;
UINT g_wmTaskbarCreated = 0;

DWORD g_mainThreadId = 0;
HANDLE g_shutdownDoneEvent = nullptr;

DWORD g_targetPid = 0;
std::wstring g_targetName;
bool g_watchMode = false;
std::wstring g_watchName;

// Watch-mode PID caches (only accessed on the main hook thread)
DWORD g_cachedFgPid = 0;
bool g_cachedFgMatch = false;
DWORD g_cachedUnderPid = 0;
bool g_cachedUnderMatch = false;

std::atomic<bool> g_running{ true };
std::atomic<bool> g_paused{ false };

bool g_hotkeyRegistered = false;
bool g_canToggleConsole = false;
bool g_consoleHidden = false;
bool g_consoleDetached = false;
bool g_trayIconAdded = false;

ConsoleModeGuard* g_activeConsoleMode = nullptr;

// System processes to hide from the interactive list (lowercase)
const std::unordered_set<std::wstring> g_hiddenProcesses = {
    L"applicationframehost.exe",
    L"csrss.exe",
    L"dwm.exe",
    L"fontdrvhost.exe",
    L"lsass.exe",
    L"ntoskrnl.exe",
    L"services.exe",
    L"shellexperiencehost.exe",
    L"sihost.exe",
    L"smss.exe",
    L"svchost.exe",
    L"system",
    L"taskhostw.exe",
    L"textinputhost.exe",
    L"wininit.exe",
    L"winlogon.exe",
};

void EnablePerMonitorDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using SetCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
        auto fn = reinterpret_cast<SetCtxFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return;
        }
    }
    SetProcessDPIAware();
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

bool IsHiddenProcess(const std::wstring& name) {
    return g_hiddenProcesses.count(ToLower(name)) > 0;
}

void ConsoleWrite(const wchar_t* s) {
    if (!s || g_consoleDetached) {
        return;
    }

    size_t len = wcslen(s);
    if (len == 0) {
        return;
    }

    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        if (WriteConsoleW(h, s, static_cast<DWORD>(len), &written, nullptr)) {
            return;
        }

        // Fallback for redirected stdout (pipe/file): write UTF-8 bytes
        int utf8Len = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
        if (utf8Len > 0) {
            std::string utf8(static_cast<size_t>(utf8Len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), utf8.data(), utf8Len, nullptr, nullptr);
            if (WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr)) {
                return;
            }
        }
    }

    std::wcout << s;
    std::wcout.flush();
}

void ConsoleWrite(const std::wstring& s) {
    ConsoleWrite(s.c_str());
}

void ClearConsole() {
    if (g_consoleDetached) {
        return;
    }

    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) {
        return;
    }

    CONSOLE_SCREEN_BUFFER_INFO csbi{};
    if (!GetConsoleScreenBufferInfo(h, &csbi)) {
        return;
    }

    // Clear only the visible viewport so terminal scrollback history stays intact
    SHORT width = static_cast<SHORT>(csbi.srWindow.Right - csbi.srWindow.Left + 1);
    SHORT height = static_cast<SHORT>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
    if (width <= 0 || height <= 0) {
        return;
    }

    DWORD written = 0;
    for (SHORT row = 0; row < height; ++row) {
        COORD lineStart = { csbi.srWindow.Left, static_cast<SHORT>(csbi.srWindow.Top + row) };
        FillConsoleOutputCharacterW(h, L' ', static_cast<DWORD>(width), lineStart, &written);
        FillConsoleOutputAttribute(h, csbi.wAttributes, static_cast<DWORD>(width), lineStart, &written);
    }

    COORD homeCoords = { csbi.srWindow.Left, csbi.srWindow.Top };
    SetConsoleCursorPosition(h, homeCoords);
}

std::wstring ExtractBaseName(const std::wstring& path) {
    size_t p1 = path.find_last_of(L'\\');
    size_t p2 = path.find_last_of(L'/');
    size_t pos = (p1 == std::wstring::npos)
        ? p2
        : (p2 == std::wstring::npos ? p1 : (p1 > p2 ? p1 : p2));
    return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
}

bool MatchesTargetName(const std::wstring& procName, const std::wstring& targetName) {
    if (procName.empty() || targetName.empty()) {
        return false;
    }
    if (_wcsicmp(procName.c_str(), targetName.c_str()) == 0) {
        return true;
    }
    if (targetName.find(L'.') == std::wstring::npos) {
        std::wstring withExe = targetName + L".exe";
        if (_wcsicmp(procName.c_str(), withExe.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

std::wstring FindProcessNameViaToolhelp(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return L"";
    }

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    std::wstring result;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == pid) {
                result = pe.szExeFile;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }

    CloseHandle(snap);
    return result;
}

bool IsPidInToolhelp(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == pid) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }

    CloseHandle(snap);
    return found;
}

DWORD FindPidByNameViaToolhelp(const std::wstring& targetName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    DWORD foundPid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID != 0 && MatchesTargetName(pe.szExeFile, targetName)) {
                foundPid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }

    CloseHandle(snap);
    return foundPid;
}

// Get base process name from PID without requiring PROCESS_VM_READ
// (works reliably with elevated and anti-cheat-protected games like Arma 3/BattlEye)
std::wstring GetProcessNameFromPid(DWORD pid) {
    if (pid == 0) {
        return L"(unknown)";
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProc) {
        std::wstring buf(1024, L'\0');
        while (buf.size() <= 32768) {
            DWORD sz = static_cast<DWORD>(buf.size());
            if (QueryFullProcessImageNameW(hProc, 0, buf.data(), &sz)) {
                buf.resize(sz);
                CloseHandle(hProc);
                return ExtractBaseName(buf);
            }
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
                break;
            }
            buf.resize(buf.size() * 2);
        }
        CloseHandle(hProc);
    }

    std::wstring viaSnap = FindProcessNameViaToolhelp(pid);
    if (!viaSnap.empty()) {
        return viaSnap;
    }

    return L"(unknown)";
}

bool IsProcessRunning(DWORD pid) {
    if (pid == 0) {
        return false;
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        // Anti-cheat or elevated processes may deny OpenProcess; fall back to Toolhelp
        if (GetLastError() == ERROR_ACCESS_DENIED) {
            return IsPidInToolhelp(pid);
        }
        return false;
    }

    DWORD exitCode = 0;
    BOOL ok = GetExitCodeProcess(hProc, &exitCode);
    CloseHandle(hProc);
    return ok && exitCode == STILL_ACTIVE;
}

bool IsCloakedWindow(HWND hwnd) {
    DWORD cloaked = 0;
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return SUCCEEDED(hr) && cloaked != 0;
}

std::wstring GetWindowTitleText(HWND hwnd) {
    int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) {
        return L"[No Title]";
    }
    std::wstring title(static_cast<size_t>(len) + 1, L'\0');
    int written = GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
    if (written <= 0) {
        return L"[No Title]";
    }
    title.resize(static_cast<size_t>(written));
    return title.empty() ? L"[No Title]" : title;
}

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam) {
    if (!IsWindowVisible(hwnd) || IsCloakedWindow(hwnd)) {
        return TRUE;
    }

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    bool isAppWindow = (exStyle & WS_EX_APPWINDOW) != 0;
    if ((exStyle & WS_EX_TOOLWINDOW) != 0 && !isAppWindow) {
        return TRUE;
    }
    if (GetWindow(hwnd, GW_OWNER) != nullptr && !isAppWindow) {
        return TRUE;
    }

    RECT rc{};
    if (!GetWindowRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
        return TRUE;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        return TRUE;
    }

    auto& out = *reinterpret_cast<std::vector<AppEntry>*>(lParam);
    std::wstring title = GetWindowTitleText(hwnd);

    // Deduplicate by PID, preferring a titled window over [No Title]
    auto it = std::find_if(out.begin(), out.end(), [pid](const AppEntry& e) {
        return e.pid == pid;
    });
    if (it != out.end()) {
        if (it->windowTitle == L"[No Title]" && title != L"[No Title]") {
            it->hwnd = hwnd;
            it->windowTitle = std::move(title);
        }
        return TRUE;
    }

    std::wstring procName = GetProcessNameFromPid(pid);
    if (IsHiddenProcess(procName)) {
        return TRUE;
    }

    AppEntry entry{};
    entry.hwnd = hwnd;
    entry.pid = pid;
    entry.processName = std::move(procName);
    entry.windowTitle = std::move(title);
    out.push_back(std::move(entry));
    return TRUE;
}

std::vector<AppEntry> EnumerateApps() {
    std::vector<AppEntry> apps;
    apps.reserve(256);
    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&apps));

    std::sort(apps.begin(), apps.end(), [](const AppEntry& a, const AppEntry& b) {
        int c = _wcsicmp(a.processName.c_str(), b.processName.c_str());
        if (c != 0) {
            return c < 0;
        }
        return _wcsicmp(a.windowTitle.c_str(), b.windowTitle.c_str()) < 0;
    });
    return apps;
}

DWORD FindPidByName(const std::wstring& name) {
    auto apps = EnumerateApps();
    for (const auto& app : apps) {
        if (MatchesTargetName(app.processName, name)) {
            return app.pid;
        }
    }
    return FindPidByNameViaToolhelp(name);
}

DWORD PidFromPoint(POINT pt) {
    HWND h = WindowFromPoint(pt);
    if (!h) {
        return 0;
    }
    HWND root = GetAncestor(h, GA_ROOT);
    if (!root) {
        root = h;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(root, &pid);
    return pid;
}

void InvalidateWatchCache() {
    g_cachedFgPid = 0;
    g_cachedFgMatch = false;
    g_cachedUnderPid = 0;
    g_cachedUnderMatch = false;
}

void CALLBACK ForegroundEventProc(
    HWINEVENTHOOK /*hWinEventHook*/,
    DWORD /*event*/,
    HWND /*hwnd*/,
    LONG /*idObject*/,
    LONG /*idChild*/,
    DWORD /*idEventThread*/,
    DWORD /*dwmsEventTime*/) {
    InvalidateWatchCache();
}

bool IsWatchedPid(DWORD pid, DWORD& cachedPid, bool& cachedMatch) {
    if (pid == 0) {
        return false;
    }
    if (pid == cachedPid) {
        return cachedMatch;
    }
    std::wstring name = GetProcessNameFromPid(pid);
    cachedPid = pid;
    cachedMatch = MatchesTargetName(name, g_watchName);
    return cachedMatch;
}

LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && !g_paused.load(std::memory_order_relaxed)) {
        if (wParam == WM_MOUSEWHEEL || wParam == WM_MOUSEHWHEEL) {
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg) {
                GetWindowThreadProcessId(fg, &fgPid);
            }

            if (fgPid != 0) {
                bool fgMatches = g_watchMode
                    ? IsWatchedPid(fgPid, g_cachedFgPid, g_cachedFgMatch)
                    : (fgPid == g_targetPid);

                if (fgMatches) {
                    const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
                    DWORD underPid = PidFromPoint(info->pt);
                    bool underMatches = (underPid == fgPid);
                    if (!underMatches && g_watchMode && underPid != 0) {
                        underMatches = IsWatchedPid(underPid, g_cachedUnderPid, g_cachedUnderMatch);
                    }
                    if (!underMatches) {
                        return 1;
                    }
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

BOOL WINAPI ConsoleCtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT ||
        type == CTRL_CLOSE_EVENT || type == CTRL_SHUTDOWN_EVENT) {
        g_running = false;
        if (g_activeConsoleMode) {
            g_activeConsoleMode->Restore();
        }
        if (g_mainThreadId != 0) {
            PostThreadMessageW(g_mainThreadId, WM_QUIT, 0, 0);
        }
        if (g_trayHwnd) {
            PostMessageW(g_trayHwnd, WM_CLOSE, 0, 0);
        }
        if ((type == CTRL_CLOSE_EVENT || type == CTRL_SHUTDOWN_EVENT) && g_shutdownDoneEvent) {
            WaitForSingleObject(g_shutdownDoneEvent, 500);
        }
        return TRUE;
    }
    return FALSE;
}

std::wstring BuildTrayTooltip() {
    std::wstring status = g_paused.load() ? L"Paused" : (g_watchMode ? L"Watching" : L"Active");
    std::wstring target = g_watchMode ? g_watchName : g_targetName;
    std::wstring tip = L"ScrollGuard [" + status + L"]: " + target;
    constexpr size_t kMaxTipChars = 127;
    if (tip.size() > kMaxTipChars) {
        tip.resize(kMaxTipChars - 3);
        tip += L"...";
    }
    return tip;
}

HICON LoadAppIcon(bool smallIcon) {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
    int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
    HICON icon = static_cast<HICON>(LoadImageW(
        hInst,
        MAKEINTRESOURCEW(kAppIconId),
        IMAGE_ICON,
        cx,
        cy,
        LR_DEFAULTCOLOR | LR_SHARED));
    if (!icon) {
        icon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    return icon;
}

void UpdateTrayIcon(DWORD message) {
    if (!g_trayHwnd) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_trayHwnd;
    nid.uID = kTrayIconId;
    if (message == NIM_DELETE) {
        Shell_NotifyIconW(NIM_DELETE, &nid);
        g_trayIconAdded = false;
        return;
    }
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kWmTrayIcon;
    nid.hIcon = LoadAppIcon(true);
    std::wstring tip = BuildTrayTooltip();
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    if (Shell_NotifyIconW(message, &nid)) {
        g_trayIconAdded = true;
    }
}

void TogglePaused() {
    bool nowPaused = !g_paused.load();
    g_paused.store(nowPaused);
    if (g_trayIconAdded) {
        UpdateTrayIcon(NIM_MODIFY);
    }
    ConsoleWrite(nowPaused
        ? L"[ScrollGuard] Protection PAUSED.\r\n"
        : L"[ScrollGuard] Protection RESUMED.\r\n");
}

void ToggleConsoleVisibility() {
    if (!g_canToggleConsole) {
        return;
    }
    HWND hCon = GetConsoleWindow();
    if (!hCon) {
        return;
    }
    if (g_consoleHidden) {
        ShowWindow(hCon, SW_SHOW);
        SetForegroundWindow(hCon);
        g_consoleHidden = false;
    }
    else {
        ShowWindow(hCon, SW_HIDE);
        g_consoleHidden = true;
    }
}

void ShowTrayContextMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    std::wstring target = g_watchMode ? g_watchName : (g_targetName + L" (PID " + std::to_wstring(g_targetPid) + L")");
    std::wstring statusText = (g_paused.load() ? L"Paused: " : (g_watchMode ? L"Watching: " : L"Active: ")) + target;
    AppendMenuW(menu, MF_STRING | MF_GRAYED, kMenuIdStatus, statusText.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    std::wstring toggleLabel = g_paused.load() ? L"Resume Protection" : L"Pause Protection";
    if (g_hotkeyRegistered) {
        toggleLabel += L"\tCtrl+Alt+ScrollLock";
    }
    AppendMenuW(menu, MF_STRING, kMenuIdTogglePause, toggleLabel.c_str());

    if (g_canToggleConsole) {
        AppendMenuW(menu, MF_STRING, kMenuIdToggleConsole,
            g_consoleHidden ? L"Show Console" : L"Hide Console");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuIdQuit, L"Quit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK TrayWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_wmTaskbarCreated != 0 && msg == g_wmTaskbarCreated) {
        UpdateTrayIcon(NIM_ADD);
        return 0;
    }

    switch (msg) {
    case kWmTrayIcon:
        if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
            ShowTrayContextMenu(hwnd);
        }
        else if (LOWORD(lParam) == WM_LBUTTONDBLCLK) {
            if (g_canToggleConsole) {
                ToggleConsoleVisibility();
            }
            else {
                TogglePaused();
            }
        }
        return 0;

    case WM_HOTKEY:
        if (wParam == kHotkeyTogglePause) {
            TogglePaused();
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kMenuIdTogglePause:
            TogglePaused();
            break;
        case kMenuIdToggleConsole:
            ToggleConsoleVisibility();
            break;
        case kMenuIdQuit:
            g_running = false;
            PostQuitMessage(0);
            break;
        default:
            break;
        }
        return 0;

    case WM_CLOSE:
        g_running = false;
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_trayIconAdded) {
            UpdateTrayIcon(NIM_DELETE);
        }
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

bool InitTrayWindow() {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWindowProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadAppIcon(false);
    wc.hIconSm = LoadAppIcon(true);
    wc.lpszClassName = kTrayWindowClass;

    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    // Standard hidden top-level window (NOT HWND_MESSAGE) so TaskbarCreated is received
    g_trayHwnd = CreateWindowExW(
        0,
        kTrayWindowClass,
        L"ScrollGuard",
        WS_OVERLAPPED,
        CW_USEDEFAULT, CW_USEDEFAULT, 0, 0,
        nullptr,
        nullptr,
        hInst,
        nullptr);

    if (!g_trayHwnd) {
        return false;
    }

    UpdateTrayIcon(NIM_ADD);
    return true;
}

void CleanupTrayWindow() {
    if (g_trayHwnd) {
        if (g_hotkeyRegistered) {
            UnregisterHotKey(g_trayHwnd, kHotkeyTogglePause);
            g_hotkeyRegistered = false;
        }
        if (g_trayIconAdded) {
            UpdateTrayIcon(NIM_DELETE);
        }
        DestroyWindow(g_trayHwnd);
        g_trayHwnd = nullptr;
    }
}

void ConfigureConsoleForTray(bool startInTray) {
    HWND hCon = GetConsoleWindow();
    if (hCon && IsWindowVisible(hCon)) {
        wchar_t cls[64] = {};
        if (GetClassNameW(hCon, cls, static_cast<int>(std::size(cls))) > 0 &&
            _wcsicmp(cls, L"ConsoleWindowClass") == 0) {
            g_canToggleConsole = true;
            if (startInTray) {
                ShowWindow(hCon, SW_HIDE);
                g_consoleHidden = true;
            }
            return;
        }
    }

    g_canToggleConsole = false;
    if (startInTray) {
        FreeConsole();
        g_consoleDetached = true;
    }
}

DWORD HoverSelectPid() {
    ConsoleWrite(L"\r\nHover your mouse over the target app (its main window) and press Enter...\r\n");
    std::wstring dummy;
    std::getline(std::wcin, dummy);
    POINT pt{};
    GetCursorPos(&pt);
    DWORD pid = PidFromPoint(pt);
    if (pid == 0) {
        ConsoleWrite(L"Could not resolve a window under the cursor.\r\n");
    }
    return pid;
}

void PrintHeader() {
    ConsoleWrite(L"ScrollGuard v");
    ConsoleWrite(kAppVersion);
    ConsoleWrite(L" - block inactive-window scrolling when your chosen app is focused\r\n");
    ConsoleWrite(L"--------------------------------------------------------------------------------\r\n\r\n");
}

void PrintUsage(const wchar_t* exe) {
    std::wstring usage =
        L"Usage:\r\n"
        L"  " + std::wstring(exe) + L" [options]                  Interactive menu\r\n"
        L"  " + std::wstring(exe) + L" [options] <process.exe>    Protect by process name\r\n"
        L"  " + std::wstring(exe) + L" [options] <PID>            Protect by process ID\r\n"
        L"\r\n"
        L"Options:\r\n"
        L"  -w, --watch       Keep watching by process name (handles restarts/launchers)\r\n"
        L"  -t, --tray        Start minimized/hidden to the system tray\r\n"
        L"      --no-hotkey   Disable global Ctrl+Alt+ScrollLock pause/resume hotkey\r\n"
        L"  -v, --version     Show version and exit\r\n"
        L"  -h, --help, /?    Show this help message and exit\r\n"
        L"\r\n"
        L"Examples:\r\n"
        L"  " + std::wstring(exe) + L" arma3_x64.exe\r\n"
        L"  " + std::wstring(exe) + L" --watch arma3_x64.exe\r\n"
        L"  " + std::wstring(exe) + L" --tray --watch arma3_x64.exe\r\n";
    ConsoleWrite(usage);
}

std::wstring CleanWindowTitle(const std::wstring& title) {
    std::wstring clean;
    clean.reserve(title.size());

    for (wchar_t ch : title) {
        if (ch < 0x20 || ch == 0x7F) {
            if (!clean.empty() && clean.back() != L' ') {
                clean.push_back(L' ');
            }
        }
        else {
            clean.push_back(ch);
        }
    }

    size_t start = clean.find_first_not_of(L" \t");
    if (start == std::wstring::npos) {
        return L"[No Title]";
    }
    size_t end = clean.find_last_not_of(L" \t");
    clean = clean.substr(start, end - start + 1);

    constexpr size_t kMaxTitleLength = 70;
    if (clean.length() > kMaxTitleLength) {
        clean.resize(kMaxTitleLength);
        clean += L"...";
    }
    return clean;
}

void DisplayAppList(const std::vector<AppEntry>& apps) {
    ConsoleWrite(L"Available applications:\r\n");
    ConsoleWrite(L"  [0] Hover-Select (position mouse over target window)\r\n\r\n");

    for (size_t i = 0; i < apps.size(); ++i) {
        std::wstring title = CleanWindowTitle(apps[i].windowTitle);
        std::wstring line = L"  [" + std::to_wstring(i + 1) + L"] "
            + apps[i].processName + L"  -  " + title + L"\r\n";
        ConsoleWrite(line);
    }

    ConsoleWrite(L"\r\n--------------------------------------------------------------------------------\r\n");
    ConsoleWrite(L"Enter a number to select, R to refresh, or Q/Esc to quit.\r\n");
    ConsoleWrite(L"> ");
}

std::pair<SelectResult, size_t> ReadSelectionInput() {
    HANDLE hInput = GetStdHandle(STD_INPUT_HANDLE);
    if (!hInput || hInput == INVALID_HANDLE_VALUE) {
        return { SelectResult::Error, 0 };
    }

    DWORD originalMode = 0;
    if (!GetConsoleMode(hInput, &originalMode)) {
        // Redirected/piped stdin fallback
        std::wstring line;
        if (!std::getline(std::wcin, line)) {
            return { SelectResult::Quit, 0 };
        }
        size_t start = line.find_first_not_of(L" \t\r\n");
        if (start == std::wstring::npos) {
            return { SelectResult::Error, 0 };
        }
        size_t end = line.find_last_not_of(L" \t\r\n");
        line = line.substr(start, end - start + 1);

        if (line == L"R" || line == L"r") {
            return { SelectResult::Refresh, 0 };
        }
        if (line == L"Q" || line == L"q") {
            return { SelectResult::Quit, 0 };
        }
        try {
            size_t pos = 0;
            size_t choice = std::stoull(line, &pos);
            if (pos != line.size()) {
                return { SelectResult::Error, 0 };
            }
            return { (choice == 0) ? SelectResult::HoverSelect : SelectResult::Success, choice };
        }
        catch (...) {
            return { SelectResult::Error, 0 };
        }
    }

    ConsoleModeGuard modeGuard;
    modeGuard.Engage(hInput, originalMode, originalMode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT));
    g_activeConsoleMode = &modeGuard;

    std::wstring input;
    SelectResult result = SelectResult::Error;
    size_t choice = 0;

    while (g_running) {
        INPUT_RECORD record{};
        DWORD eventsRead = 0;

        if (!ReadConsoleInputW(hInput, &record, 1, &eventsRead)) {
            result = SelectResult::Error;
            break;
        }
        if (eventsRead == 0) {
            continue;
        }

        if (record.EventType != KEY_EVENT || !record.Event.KeyEvent.bKeyDown) {
            continue;
        }

        WORD vk = record.Event.KeyEvent.wVirtualKeyCode;
        wchar_t ch = record.Event.KeyEvent.uChar.UnicodeChar;

        if (ch == 0x03 || vk == VK_ESCAPE) {
            ConsoleWrite(L"\r\n");
            result = SelectResult::Quit;
            break;
        }
        if ((ch == L'Q' || ch == L'q') && input.empty()) {
            ConsoleWrite(L"Q\r\n");
            result = SelectResult::Quit;
            break;
        }
        if ((ch == L'R' || ch == L'r') && input.empty()) {
            ConsoleWrite(L"R\r\n");
            result = SelectResult::Refresh;
            break;
        }
        if (ch == L'\r') {
            ConsoleWrite(L"\r\n");
            if (input.empty()) {
                ConsoleWrite(L"No input provided. Please enter a number.\r\n> ");
                continue;
            }
            try {
                choice = std::stoull(input);
                result = (choice == 0) ? SelectResult::HoverSelect : SelectResult::Success;
            }
            catch (...) {
                ConsoleWrite(L"Invalid input. Please enter a number.\r\n> ");
                input.clear();
                continue;
            }
            break;
        }
        if (ch == L'\b') {
            if (!input.empty()) {
                input.pop_back();
                ConsoleWrite(L"\b \b");
            }
        }
        else if (ch >= L'0' && ch <= L'9') {
            input += ch;
            ConsoleWrite(std::wstring(1, ch));
        }
    }

    g_activeConsoleMode = nullptr;
    modeGuard.Restore();
    return { result, choice };
}

bool IsAllDigits(const std::wstring& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](wchar_t ch) {
        return std::iswdigit(ch) != 0;
    });
}

bool TryParsePid(const std::wstring& arg, DWORD& outPid) {
    if (!IsAllDigits(arg)) {
        return false;
    }
    try {
        unsigned long long val = std::stoull(arg);
        if (val == 0 || val > (std::numeric_limits<DWORD>::max)()) {
            return false;
        }
        outPid = static_cast<DWORD>(val);
        return true;
    }
    catch (...) {
        return false;
    }
}

bool ParseCliArgs(int argc, wchar_t* argv[], CliOptions& opts, std::wstring& errorOut) {
    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"-h" || arg == L"--help" || arg == L"/?") {
            opts.showHelp = true;
            return true;
        }
        if (arg == L"-v" || arg == L"--version") {
            opts.showVersion = true;
            return true;
        }
        if (arg == L"-w" || arg == L"--watch") {
            opts.watchMode = true;
        }
        else if (arg == L"-t" || arg == L"--tray") {
            opts.startInTray = true;
        }
        else if (arg == L"--no-hotkey") {
            opts.disableHotkey = true;
        }
        else if (!arg.empty() && arg[0] == L'-') {
            errorOut = L"Unknown option: " + arg;
            return false;
        }
        else if (opts.target.empty()) {
            opts.target = arg;
        }
        else {
            errorOut = L"Unexpected extra argument: " + arg;
            return false;
        }
    }

    if (opts.watchMode && opts.target.empty()) {
        errorOut = L"--watch requires a process name (e.g., --watch arma3_x64.exe).";
        return false;
    }
    if (opts.watchMode && IsAllDigits(opts.target)) {
        errorOut = L"--watch expects a process name, not a numeric PID.";
        return false;
    }
    return true;
}

void PumpMessages() {
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            g_running = false;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    EnablePerMonitorDpiAwareness();

    g_mainThreadId = GetCurrentThreadId();
    g_shutdownDoneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    std::wcin.tie(&std::wcout);
    std::wcout << std::unitbuf;

    CliOptions opts;
    std::wstring parseError;
    if (!ParseCliArgs(argc, argv, opts, parseError)) {
        PrintHeader();
        ConsoleWrite(L"Error: " + parseError + L"\r\n\r\n");
        PrintUsage(argv[0]);
        if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
        return 1;
    }

    if (opts.showVersion) {
        ConsoleWrite(L"ScrollGuard " + std::wstring(kAppVersion) + L"\r\n");
        if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
        return 0;
    }

    PrintHeader();

    if (opts.showHelp) {
        PrintUsage(argv[0]);
        if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
        return 0;
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    // Handle CLI target
    if (opts.watchMode) {
        g_watchMode = true;
        g_watchName = opts.target;
    }
    else if (!opts.target.empty()) {
        if (IsAllDigits(opts.target)) {
            DWORD parsedPid = 0;
            if (!TryParsePid(opts.target, parsedPid)) {
                ConsoleWrite(L"Error: Invalid PID '" + opts.target + L"'.\r\n");
                if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
                return 2;
            }
            if (!IsProcessRunning(parsedPid)) {
                ConsoleWrite(L"Error: No running process found with PID " + std::to_wstring(parsedPid) + L".\r\n");
                if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
                return 2;
            }
            g_targetPid = parsedPid;
        }
        else {
            g_targetPid = FindPidByName(opts.target);
            if (g_targetPid == 0) {
                ConsoleWrite(L"Error: No running process found matching '" + opts.target + L"'.\r\n");
                if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
                return 2;
            }
        }
    }

    // Interactive menu if no target given
    if (!g_watchMode && g_targetPid == 0) {
        while (g_running) {
            auto apps = EnumerateApps();

            if (apps.empty()) {
                ConsoleWrite(L"No visible apps found. Using Hover-Select.\r\n");
                g_targetPid = HoverSelectPid();
                if (g_targetPid == 0) {
                    if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
                    return 2;
                }
                break;
            }

            DisplayAppList(apps);

            auto [result, choice] = ReadSelectionInput();
            bool selected = false;

            switch (result) {
            case SelectResult::Refresh:
                ClearConsole();
                PrintHeader();
                ConsoleWrite(L"*** Application list refreshed ***\r\n\r\n");
                continue;

            case SelectResult::HoverSelect:
                g_targetPid = HoverSelectPid();
                if (g_targetPid == 0) {
                    if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
                    return 2;
                }
                selected = true;
                break;

            case SelectResult::Success:
                if (choice >= 1 && choice <= apps.size()) {
                    g_targetPid = apps[choice - 1].pid;
                    selected = true;
                }
                else {
                    ConsoleWrite(L"Invalid selection: enter a number between 0 and "
                        + std::to_wstring(apps.size()) + L".\r\n\r\n");
                    continue;
                }
                break;

            case SelectResult::Quit:
                ConsoleWrite(L"Goodbye.\r\n");
                if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
                return 0;

            case SelectResult::Error:
            default:
                if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
                return 2;
            }

            if (selected) {
                break;
            }
        }

        if (!g_running) {
            if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
            return 0;
        }
    }

    if (!g_watchMode) {
        g_targetName = GetProcessNameFromPid(g_targetPid);
    }

    // Initialize hidden tray window & global hotkey
    InitTrayWindow();
    if (g_trayHwnd && !opts.disableHotkey) {
        g_hotkeyRegistered = RegisterHotKey(
            g_trayHwnd, kHotkeyTogglePause, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_SCROLL) != FALSE;
    }

    // Print confirmation banner before optionally hiding/detaching console
    ConsoleWrite(L"\r\n================================================================================\r\n");
    if (g_watchMode) {
        ConsoleWrite(L"  WATCHING: Protecting " + g_watchName + L" (continuous watch mode)\r\n");
    }
    else {
        ConsoleWrite(L"  ACTIVE: Protecting " + g_targetName + L" (PID " + std::to_wstring(g_targetPid) + L")\r\n");
    }
    ConsoleWrite(L"================================================================================\r\n");
    ConsoleWrite(L"Scroll events are blocked when the target app is focused and your cursor is\r\n");
    ConsoleWrite(L"over a different application.\r\n");
    if (!opts.disableHotkey) {
        if (g_hotkeyRegistered) {
            ConsoleWrite(L"Pause/Resume hotkey: Ctrl+Alt+ScrollLock\r\n");
        }
        else {
            ConsoleWrite(L"Note: Ctrl+Alt+ScrollLock is already in use; use the tray menu to pause.\r\n");
        }
    }
    ConsoleWrite(L"Press Ctrl+C or right-click the ScrollGuard tray icon to quit.\r\n\r\n");

    g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, GetModuleHandleW(nullptr), 0);
    if (!g_mouseHook) {
        ConsoleWrite(L"Failed to install mouse hook.\r\n");
        CleanupTrayWindow();
        if (g_shutdownDoneEvent) CloseHandle(g_shutdownDoneEvent);
        return 3;
    }

    if (g_watchMode) {
        g_foregroundHook = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND,
            EVENT_SYSTEM_FOREGROUND,
            nullptr,
            ForegroundEventProc,
            0,
            0,
            WINEVENT_OUTOFCONTEXT);
    }

    ConfigureConsoleForTray(opts.startInTray);

    // Zero-polling exit detection handle for single-PID mode
    HANDLE hTargetProc = nullptr;
    if (!g_watchMode) {
        hTargetProc = OpenProcess(SYNCHRONIZE, FALSE, g_targetPid);
    }

    ULONGLONG lastCheck = GetTickCount64();
    constexpr ULONGLONG kPidFallbackIntervalMs = 2000;
    constexpr ULONGLONG kWatchCacheFlushMs = 5000;

    while (g_running) {
        if (hTargetProc) {
            DWORD waitResult = MsgWaitForMultipleObjects(1, &hTargetProc, FALSE, INFINITE, QS_ALLINPUT);
            if (waitResult == WAIT_OBJECT_0) {
                ConsoleWrite(L"\r\n[ScrollGuard] " + g_targetName + L" (PID "
                    + std::to_wstring(g_targetPid) + L") has exited.\r\n");
                ConsoleWrite(L"[ScrollGuard] Shutting down...\r\n");
                g_running = false;
                break;
            }
            if (waitResult == WAIT_OBJECT_0 + 1) {
                PumpMessages();
            }
        }
        else {
            DWORD timeoutMs = g_watchMode ? 5000 : 500;
            DWORD waitResult = MsgWaitForMultipleObjects(0, nullptr, FALSE, timeoutMs, QS_ALLINPUT);
            if (waitResult == WAIT_OBJECT_0) {
                PumpMessages();
            }

            ULONGLONG now = GetTickCount64();
            if (g_watchMode) {
                if (now - lastCheck >= kWatchCacheFlushMs) {
                    lastCheck = now;
                    InvalidateWatchCache();
                }
            }
            else if (now - lastCheck >= kPidFallbackIntervalMs) {
                lastCheck = now;
                if (!IsProcessRunning(g_targetPid)) {
                    ConsoleWrite(L"\r\n[ScrollGuard] " + g_targetName + L" (PID "
                        + std::to_wstring(g_targetPid) + L") has exited.\r\n");
                    ConsoleWrite(L"[ScrollGuard] Shutting down...\r\n");
                    g_running = false;
                }
            }
        }
    }

    if (hTargetProc) {
        CloseHandle(hTargetProc);
    }
    if (g_foregroundHook) {
        UnhookWinEvent(g_foregroundHook);
        g_foregroundHook = nullptr;
    }
    if (g_mouseHook) {
        UnhookWindowsHookEx(g_mouseHook);
        g_mouseHook = nullptr;
    }
    CleanupTrayWindow();

    ConsoleWrite(L"\r\nGoodbye.\r\n");

    if (g_shutdownDoneEvent) {
        SetEvent(g_shutdownDoneEvent);
        CloseHandle(g_shutdownDoneEvent);
        g_shutdownDoneEvent = nullptr;
    }
    return 0;
}
