@echo off
chcp 65001 >nul
setlocal

set "GXX="
where g++ >nul 2>nul && set "GXX=g++"
if not defined GXX if exist "C:\msys64\mingw64\bin\g++.exe" set "GXX=C:\msys64\mingw64\bin\g++.exe"
if not defined GXX if exist "C:\mingw64\bin\g++.exe" set "GXX=C:\mingw64\bin\g++.exe"
if not defined GXX if exist "%USERPROFILE%\mingw64\bin\g++.exe" set "GXX=%USERPROFILE%\mingw64\bin\g++.exe"
if not defined GXX if exist "C:\Program Files\mingw-w64\x86_64-8.1.0-posix-seh-rt_v6-rev0\mingw64\bin\g++.exe" set "GXX=C:\Program Files\mingw-w64\x86_64-8.1.0-posix-seh-rt_v6-rev0\mingw64\bin\g++.exe"

if not defined GXX (
  echo [ERROR] MinGW-w64 g++ not found. Install MSYS2 / MinGW-w64 and add g++ to PATH.
  exit /b 1
)

"%GXX%" -std=c++17 -Os -s -static -municode -mwindows -finput-charset=UTF-8 -fexec-charset=UTF-8 ^
  src\dualrec_lite.cpp -o DualRecorderLite.exe ^
  -lmf -lmfplat -lmfreadwrite -lmfuuid -lole32 -loleaut32 -lgdi32 -lshlwapi

if errorlevel 1 (
  echo [ERROR] Build failed.
  exit /b 1
)
echo Build OK: DualRecorderLite.exe
