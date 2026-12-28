@echo off
rem Builds and runs test_ladderpace.exe: src\common\ladderpace.h (a slide down a ladder) with even and uneven
rem frames, against the original game's slide at 30 FPS.
set HERE=%~dp0
set VCVARS="C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"
cmd /c "call %VCVARS% x86 >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 /WX /I"%HERE%..\..\src\common" "%HERE%test_ladderpace.cpp" /Fo"%HERE%\" /Fe"%HERE%test_ladderpace.exe"" || exit /b 1
"%HERE%test_ladderpace.exe"
