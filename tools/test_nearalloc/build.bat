@echo off
rem Builds test_nearalloc.exe (the Remastered hooks' page search, src\dsr\nearalloc.cpp; see test_nearalloc.cpp), and
rem test_nearalloc_fixed.exe, the same at Remastered's own fixed image base (0x140000000, no relocations).
rem Run each with a, then with b.
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul
cl /nologo /std:c++17 /O2 /EHsc /W3 /I..\..\src\common /I..\..\src\dsr test_nearalloc.cpp ..\..\src\dsr\nearalloc.cpp /Fe:test_nearalloc.exe
if errorlevel 1 exit /b 1
cl /nologo /std:c++17 /O2 /EHsc /W3 /I..\..\src\common /I..\..\src\dsr test_nearalloc.cpp ..\..\src\dsr\nearalloc.cpp /Fe:test_nearalloc_fixed.exe /link /BASE:0x140000000 /DYNAMICBASE:NO /FIXED
if errorlevel 1 exit /b 1
rem fill_above.exe: the same situation in the game itself (see fill_above.cpp).
cl /nologo /std:c++17 /O2 /EHsc /W3 fill_above.cpp /Fe:fill_above.exe
