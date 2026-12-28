@echo off
rem Builds and runs test_playedclock.exe: src\common\playedclock.h (the time played) with even and uneven frames,
rem against the original games' own fixed steps.
set HERE=%~dp0
set VCVARS="C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"
cmd /c "call %VCVARS% x86 >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 /WX /I"%HERE%..\..\src\common" "%HERE%test_playedclock.cpp" /Fo"%HERE%\" /Fe"%HERE%test_playedclock.exe"" || exit /b 1
"%HERE%test_playedclock.exe"
