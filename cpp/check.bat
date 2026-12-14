@echo off
setlocal enabledelayedexpansion

set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
  echo Could not find vcvars64.bat at "%VCVARS%"
  exit /b 1
)

call "%VCVARS%" >nul
if not exist build mkdir build

set "SOURCES=%*"
if "%SOURCES%"=="" set "SOURCES=src\main.cpp src\ui.cpp src\engine.cpp src\config.cpp src\net.cpp src\spotify.cpp src\discord.cpp src\lyrics.cpp src\login.cpp src\browsertoken.cpp src\presence.cpp"

cl /nologo /std:c++20 /EHsc /MD /utf-8 /W3 /DUNICODE /D_UNICODE ^
  /I src /I third_party /I third_party\imgui /I third_party\imgui\backends ^
  %SOURCES% /Fo:build\ /c
exit /b %ERRORLEVEL%
