@echo off
rem Builds and runs test_rollhistory.exe: src\common\rollhistory.cpp (the roll's memory of the stick) with even
rem and uneven frames, against the games' own memory at their native rates.
set HERE=%~dp0
set VCVARS="C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"
cmd /c "call %VCVARS% x86 >nul && cl /nologo /std:c++17 /O2 /EHsc /W4 /WX /I"%HERE%..\..\src\common" "%HERE%test_rollhistory.cpp" "%HERE%..\..\src\common\rollhistory.cpp" /Fo"%HERE%\" /Fe"%HERE%test_rollhistory.exe"" || exit /b 1
"%HERE%test_rollhistory.exe"
