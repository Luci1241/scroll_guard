@echo off
setlocal enabledelayedexpansion

where cl >nul 2>nul
if errorlevel 1 (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if not exist "!VSWHERE!" (
        echo Error: cl.exe not found and vswhere.exe is missing. Run from a Visual Studio Developer Command Prompt.
        exit /b 1
    )
    for /f "usebackq tokens=*" %%i in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        set "VS_PATH=%%i"
    )
    if not defined VS_PATH (
        echo Error: Could not locate a Visual Studio installation with C++ x64 build tools.
        exit /b 1
    )
    call "!VS_PATH!\VC\Auxiliary\Build\vcvars64.bat" >nul
    if errorlevel 1 (
        echo Error: Failed to initialize MSVC x64 environment.
        exit /b 1
    )
)

if not exist build mkdir build

rc /nologo /fo build\ScrollGuard.res ScrollGuard.rc
if errorlevel 1 (
    echo Error: Resource compilation failed.
    exit /b 1
)

cl /nologo /std:c++17 /O2 /EHsc /W4 /WX /DUNICODE /D_UNICODE /Fo:build\ /Fe:build\ScrollGuard.exe ScrollGuard.cpp build\ScrollGuard.res user32.lib kernel32.lib dwmapi.lib shell32.lib /link /MANIFEST:NO
if errorlevel 1 (
    echo Error: Build failed.
    exit /b 1
)

echo.
echo Build succeeded: %CD%\build\ScrollGuard.exe
exit /b 0
