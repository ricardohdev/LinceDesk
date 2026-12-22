@echo off
setlocal
rem Build oficial do LinceDesk com MinGW-w64 (w64devkit). Gera dist\LinceDesk.exe
cd /d "%~dp0"

if not defined W64DEVKIT if exist "%USERPROFILE%\tools\w64devkit\w64devkit\bin\g++.exe" set "W64DEVKIT=%USERPROFILE%\tools\w64devkit\w64devkit"
if defined W64DEVKIT set "PATH=%W64DEVKIT%\bin;%PATH%"

where g++ >nul 2>nul
if errorlevel 1 (
  echo [ERRO] g++ nao encontrado. Instale o w64devkit e defina W64DEVKIT ou adicione o bin ao PATH.
  echo        https://github.com/skeeto/w64devkit/releases
  exit /b 1
)

if not exist build mkdir build
if not exist dist mkdir dist

echo [1/3] Compilando recursos...
windres -I. src\app.rc -O coff -o build\app.res.o || exit /b 1

echo [2/3] Compilando C++...
set CXXFLAGS=-std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX
for %%F in (main service desktop launcher viewer videoview ui_theme common crypto codec net udp capture input server client scaler h264) do (
  g++ %CXXFLAGS% -c src\%%F.cpp -o build\%%F.o || exit /b 1
)

echo [3/3] Linkando...
g++ build\main.o build\service.o build\desktop.o build\launcher.o build\viewer.o build\videoview.o build\ui_theme.o build\common.o build\crypto.o build\codec.o build\net.o build\udp.o build\capture.o build\input.o build\server.o build\client.o build\scaler.o build\h264.o build\app.res.o -o dist\LinceDesk.exe -mwindows -municode -static -static-libgcc -static-libstdc++ -s -lws2_32 -lbcrypt -liphlpapi -lshlwapi -lole32 -luuid -lshell32 -ladvapi32 -luser32 -lgdi32 -lwtsapi32 -lcrypt32 -lcomctl32 -lcomdlg32 -lgdiplus -lwinmm -ld3d11 -ldxgi -lmfplat -lmfuuid -loleaut32 || exit /b 1

echo.
echo OK: dist\LinceDesk.exe
endlocal
