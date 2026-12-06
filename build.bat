@echo off
setlocal
cd /d "%~dp0"

set "VS_VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VS_VCVARS%" (
    set "VS_VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
)
if not exist "%VS_VCVARS%" (
    echo [ERROR] Visual Studio vcvars64.bat not found!
    exit /b 1
)

call "%VS_VCVARS%" >nul
if errorlevel 1 exit /b 1

if not exist build mkdir build

echo Compiling resources...
rc.exe /nologo /c 65001 /fo build\app.res src\app.rc
if errorlevel 1 exit /b 1

echo Compiling KleeWallpaper...
cl.exe /nologo /O2 /MT /std:c++17 /EHsc /W3 /utf-8 /DNOMINMAX /DUNICODE /D_UNICODE ^
    /Isrc ^
    src\main.cpp ^
    src\config.cpp ^
    src\desktop_host.cpp ^
    src\video_engine.cpp ^
    src\smart_pause.cpp ^
    src\ui_manager.cpp ^
    build\app.res ^
    /Fe:build\KleeWallpaper.exe ^
    /Fo:build\ ^
    /link /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF ^
    user32.lib gdi32.lib d2d1.lib dwrite.lib windowscodecs.lib shell32.lib ole32.lib oleaut32.lib shlwapi.lib ^
    comctl32.lib comdlg32.lib advapi32.lib dwmapi.lib uxtheme.lib ^
    d3d11.lib dxgi.lib mfplat.lib mf.lib mfuuid.lib wtsapi32.lib powrprof.lib
if errorlevel 1 exit /b 1

powershell -NoProfile -Command "$name = [string]([char]0x53EF)+[char]0x8389+[char]0x58C1+[char]0x7EB8+'.exe'; Copy-Item -Force 'build\KleeWallpaper.exe' $name; Write-Host ('[SUCCESS] Built ' + $name + ' (' + (Get-Item $name).Length + ' bytes)')"
if errorlevel 1 exit /b 1
