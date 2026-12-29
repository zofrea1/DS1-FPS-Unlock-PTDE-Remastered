@echo off
rem Builds and runs test_evenstep.exe: src\common\evenstep.h (Remastered's step at a cap) with even and uneven
rem frames, long ones and rates below the cap.
set HERE=%~dp0
set VCVARS="C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"
cmd /c "call %VCVARS% x86 >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 /WX /I"%HERE%..\..\src\common" "%HERE%test_evenstep.cpp" /Fo"%HERE%\" /Fe"%HERE%test_evenstep.exe"" || exit /b 1
"%HERE%test_evenstep.exe"
