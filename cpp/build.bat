@echo off
setlocal
cd /d "%~dp0"

echo === Windows build ===
echo Close spotcord first: Windows locks a running exe and the link step fails.
echo.

where cmake >nul 2>nul
if errorlevel 1 goto legacy

rem cl.exe has to be on PATH before configure, or CMake picks a generator it
rem cannot fill. The same vcvars the direct build below uses.
set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if exist "%VCVARS%" call "%VCVARS%" >nul

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 exit /b 1

cmake --build build --config Release --parallel
if errorlevel 1 exit /b 1

echo Built build\Release\spotcord.exe (or build\spotcord.exe for a single-config generator)
goto posix

:legacy
echo cmake was not found, falling back to a direct MSVC build

set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
  echo Could not find vcvars64.bat at "%VCVARS%"
  exit /b 1
)

call "%VCVARS%" >nul
if not exist build mkdir build

rc /nologo /fo build\spotcord.res src\spotcord.rc
if errorlevel 1 exit /b 1

cl /nologo /std:c++20 /EHsc /O2 /GL /Gy /Gw /DNDEBUG /MD /utf-8 /W3 /DUNICODE /D_UNICODE ^
  /I src /I third_party /I third_party\imgui /I third_party\imgui\backends ^
  /Fo:build\ /Fd:build\ ^
  /Fe:build\spotcord.exe ^
  src\main.cpp ^
  src\ui.cpp ^
  src\engine.cpp ^
  src\config.cpp ^
  src\net.cpp ^
  src\spotify.cpp ^
  src\discord.cpp ^
  src\lyrics.cpp ^
  src\login.cpp ^
  src\browsertoken.cpp ^
  src\presence.cpp ^
  build\spotcord.res ^
  third_party\imgui\imgui.cpp ^
  third_party\imgui\imgui_draw.cpp ^
  third_party\imgui\imgui_tables.cpp ^
  third_party\imgui\imgui_widgets.cpp ^
  third_party\imgui\backends\imgui_impl_win32.cpp ^
  third_party\imgui\backends\imgui_impl_dx11.cpp ^
  /link /NODEFAULTLIB:libcmt /LTCG /OPT:REF /OPT:ICF ^
  d3d11.lib dxgi.lib d3dcompiler.lib dwmapi.lib winhttp.lib windowscodecs.lib ^
  ole32.lib oleaut32.lib user32.lib gdi32.lib shell32.lib advapi32.lib bcrypt.lib crypt32.lib ws2_32.lib

if errorlevel 1 exit /b 1

if not exist build\assets mkdir build\assets
copy /y assets\*.ttf build\assets\ >nul
copy /y assets\*.ico build\assets\ >nul
echo Built build\spotcord.exe

:posix
echo.
echo === Linux and macOS ===
echo This machine cannot produce Linux ELF or macOS Mach-O binaries: the POSIX
echo targets need their own toolchain, and macOS needs Apple's SDK. Build them
echo on a Linux or macOS host with:
echo.
echo     ./build.sh
echo.
echo   Debian/Ubuntu: sudo apt install build-essential cmake libglfw3-dev libgl1-mesa-dev libcurl4-openssl-dev
echo   Fedora:        sudo dnf install gcc-c++ cmake glfw-devel mesa-libGL-devel libcurl-devel
echo   macOS:         brew install cmake glfw curl pkg-config
echo.
echo The same tree builds all three from CMakeLists.txt; only the window,
echo network, autostart and token-import layers differ per platform.
