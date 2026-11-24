@echo off
rem Builds build\screencap.exe with the MSVC toolchain (VS 2019+ with the C++ workload).
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio C++ toolchain not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
cl /nologo /std:c++17 /O2 /EHsc /utf-8 /W4 /MT /DUNICODE /D_UNICODE ^
   /Fobuild\ /Fdbuild\ /Febuild\screencap.exe src\*.cpp ^
   /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED ^
   d3d11.lib dxgi.lib windowscodecs.lib ole32.lib oleaut32.lib user32.lib gdi32.lib ^
   shell32.lib shcore.lib dwmapi.lib winmm.lib mfplat.lib mfreadwrite.lib mfuuid.lib
exit /b %errorlevel%
