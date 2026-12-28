@echo off
rem Builds and runs test_frametimes.exe: effectlife.h at 30 to 360 FPS with even and uneven frames, against
rem the original games' own fixed steps.
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul
cl /nologo /std:c++17 /O2 /EHsc /W3 /I..\..\src\common test_frametimes.cpp /Fe:test_frametimes.exe
if errorlevel 1 exit /b 1
"%~dp0test_frametimes.exe"
