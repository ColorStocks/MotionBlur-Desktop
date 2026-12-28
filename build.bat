@echo off
windres --include-dir assets assets\app.rc -O coff -o icon.res
if errorlevel 1 goto fail
g++ -std=c++17 -O2 src\MotionMouse.cpp icon.res -o MotionMouse.exe -lgdi32 -luser32 -lwinmm -ld3d11 -ldxgi -ld3dcompiler -lshell32 -ladvapi32 -static -mwindows
if errorlevel 1 goto fail
del icon.res
echo Done! Run MotionMouse.exe
pause
exit /b
:fail
echo Build failed.
pause
