# ScrollGuard

Block accidental mouse-wheel scrolling in background apps on other monitors while your chosen game or app is focused.

**Why it exists:** Built for **Arma 3**, where the mouse wheel drives in-game world interaction (outside of ACE). With Discord, Firefox, or other apps open on a second monitor, Windows' *"Scroll inactive windows when I hover over them"* setting can cause wheel scrolls to hit the wrong monitor. With ScrollGuard running, wheel events are blocked over other apps while your game is focused—Alt+Tab away and everything scrolls normally again.

---

## Features

* **Foreground-aware & low-overhead:** Uses a `WH_MOUSE_LL` hook that only inspects `WM_MOUSEWHEEL` / `WM_MOUSEHWHEEL` events—movement, clicks, and keyboard input (including Alt+Tab) are untouched.
* **Per-Monitor DPI aware (`PerMonitorV2`):** Hit-testing matches physical mouse coordinates accurately across mixed-DPI multi-monitor setups.
* **Watch mode (`--watch`):** Protects a process by name continuously, even before it launches or across restarts/launchers (e.g., Arma 3 Launcher → `arma3_x64.exe`).
* **System tray & `--tray` mode:** Right-click tray icon to pause/resume, show/hide the console, or quit. Survives Explorer restarts.
* **Global pause hotkey:** Press **Ctrl+Alt+ScrollLock** anytime to pause/resume protection (disable with `--no-hotkey`).
* **Anti-cheat / elevated-process resilient:** Uses `PROCESS_QUERY_LIMITED_INFORMATION` with a Toolhelp snapshot fallback instead of `PROCESS_VM_READ`, avoiding false exits on BattlEye-protected games.
* **Zero-polling exit detection:** Uses `SYNCHRONIZE` handle wait in single-PID mode so ScrollGuard exits immediately when your game closes.
* **Clean interactive menu:** Skips DWM-cloaked/tool/helper windows, supports **R** to refresh, **0** for **Hover-Select**, and **Q**/**Esc** to quit.

---

## Usage

```text
ScrollGuard.exe [options]                  Interactive menu
ScrollGuard.exe [options] <process.exe>    Protect by process name
ScrollGuard.exe [options] <PID>            Protect by process ID
```

### Options

| Flag | Description |
| :--- | :--- |
| `-w`, `--watch` | Keep watching by process name (handles launchers and restarts) |
| `-t`, `--tray` | Start minimized/hidden to the system tray |
| `--no-hotkey` | Disable global `Ctrl+Alt+ScrollLock` pause/resume hotkey |
| `-v`, `--version` | Show version and exit |
| `-h`, `--help`, `/?` | Show help and exit |

### Examples

```powershell
# Interactive menu (type a number, 0 for Hover-Select, R to refresh)
.\ScrollGuard.exe

# Protect a running Arma 3 session
.\ScrollGuard.exe arma3_x64.exe

# Watch for Arma 3 before/across launches, running in the tray
.\ScrollGuard.exe --tray --watch arma3_x64.exe
```

**Exit:** Press **Ctrl+C** in the console, or right-click the **ScrollGuard** tray icon → **Quit**.

---

## How It Works

1. Installs a global `WH_MOUSE_LL` hook (plus a `EVENT_SYSTEM_FOREGROUND` hook in `--watch` mode for cached lookups).
2. On every wheel event (`WM_MOUSEWHEEL` / `WM_MOUSEHWHEEL`), if the foreground window belongs to the target app and the cursor is over a **different** process's window, the event is swallowed (`return 1`).
3. If the target app is not focused, or the cursor is over the target app, events pass through normally.

---

## Building from Source

### Requirements

* Windows 10/11 (x64)
* Visual Studio 2022/2026 or **Build Tools for Visual Studio** with *Desktop development with C++*

### Build Script (recommended)

```bat
build.bat
```

Outputs `build\ScrollGuard.exe` with embedded `PerMonitorV2` manifest and version metadata.

### Single-Command Build

```bat
cl /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ScrollGuard.cpp user32.lib kernel32.lib dwmapi.lib shell32.lib
```

---

## Testing

1. In Windows Settings → **Bluetooth & devices → Mouse**, enable **“Scroll inactive windows when I hover over them.”**
2. Focus your game on your primary monitor, hover your cursor over Discord/Firefox on your second monitor, and scroll:
   * **Without ScrollGuard:** the inactive window scrolls.
   * **With ScrollGuard:** scrolling is blocked on the inactive window.
3. Alt+Tab to Discord/Firefox and scroll again: it works normally.

---

## Limitations & Troubleshooting

* **Elevated windows on another monitor (UIPI):** Because ScrollGuard runs as `asInvoker` (non-admin), Windows prevents it from intercepting wheel events hovering over *elevated* inactive windows (e.g., Task Manager or an Administrator terminal). Keep apps at standard user privilege when possible.
* **Anti-cheat note:** ScrollGuard uses a standard user-mode `WH_MOUSE_LL` hook with no drivers, memory reading, or injection. Policies vary across games and anti-cheats; if an anti-cheat flags it, close ScrollGuard before joining protected servers.
* **Target not listed:** Some borderless/fullscreen windows don't expose standard titles. Use **Hover-Select (`0`)** or launch with `--watch arma3_x64.exe`.
* **Windows Terminal + `--tray`:** When launched inside Windows Terminal (pseudo-console), `--tray` detaches from the terminal instead of hiding it, since the host window is shared. Launch `ScrollGuard.exe` directly or via shortcut if you want the Show/Hide Console tray menu option.

---

## License

Licensed under the [MIT License](LICENSE).
