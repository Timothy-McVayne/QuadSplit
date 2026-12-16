@echo off
rem Find any Visual Studio with the C++ tools (also works on GitHub's build machines).
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found. & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1
cd /d "%~dp0"
cl /nologo /utf-8 /std:c++20 /EHsc /O2 /W3 quadsplit.cpp /Fe:QuadSplit.exe /link d3d11.lib dxgi.lib windowsapp.lib user32.lib dwmapi.lib gdi32.lib d3dcompiler.lib shcore.lib setupapi.lib cfgmgr32.lib shell32.lib newdev.lib /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator'" || exit /b 1
