@echo off
rem Needs MinGW-w64 g++ (WinLibs) on PATH. x86-64-v2 runs on every PC that can run Windows 11 (v3 was no faster).
cd /d "%~dp0"
set OUT=..\..\dist\gif-snip
if not exist %OUT% mkdir %OUT%
windres app.rc -O coff -o app.res || exit /b 1
rem MinGW links its own manifest, which clashes with ours; -B. makes it pick up this empty one instead
type nul | g++ -c -x c++ - -o default-manifest.o || exit /b 1
g++ -B. -std=c++20 -O3 -march=x86-64-v2 -flto=auto -fno-rtti -municode -mwindows -static -s -Wall -Wextra -Wno-missing-field-initializers main.cpp app.res -o %OUT%\GifSnip.exe -lgdiplus -lgdi32 -ldwmapi -lcomdlg32 -lshell32 -lole32 -loleaut32 -luuid -luiautomationcore || exit /b 1
del app.res default-manifest.o
