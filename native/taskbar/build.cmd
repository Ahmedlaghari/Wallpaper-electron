@echo off
rem Builds taskbar-helper.exe and LiveWallpaperTAP.dll (x64) into native\bin.
rem Requires Visual Studio 2022 (or Build Tools) with the C++ workload and a
rem Windows 10/11 SDK.  Run via: npm run build:native
setlocal
set "HERE=%~dp0"
set "OUT=%HERE%..\bin"
set "OBJ=%HERE%obj"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (
    echo Visual Studio C++ build tools were not found.
    exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

if not exist "%OUT%" mkdir "%OUT%"
if not exist "%OBJ%" mkdir "%OBJ%"

set CFLAGS=/nologo /std:c++17 /O2 /EHsc /W3 /MT /DUNICODE /D_UNICODE /Fo"%OBJ%\\"

cl %CFLAGS% /LD "%HERE%tap.cpp" /Fe"%OUT%\LiveWallpaperTAP.dll" ^
   /link /DEF:"%HERE%tap.def" ole32.lib oleaut32.lib user32.lib runtimeobject.lib || exit /b 1

cl %CFLAGS% "%HERE%taskbar-helper.cpp" /Fe"%OUT%\taskbar-helper.exe" ^
   /link /SUBSYSTEM:CONSOLE user32.lib ole32.lib psapi.lib || exit /b 1

del /q "%OUT%\*.exp" "%OUT%\*.lib" 2>nul
echo Built native\bin\taskbar-helper.exe and native\bin\LiveWallpaperTAP.dll
