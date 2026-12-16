@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1
cd /d "%~dp0"
cl /utf-8 /std:c++20 /EHsc /O2 /W3 quadsplit.cpp /Fe:QuadSplit.exe /link d3d11.lib dxgi.lib windowsapp.lib user32.lib dwmapi.lib gdi32.lib d3dcompiler.lib shcore.lib setupapi.lib cfgmgr32.lib shell32.lib /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator'" || exit /b 1
