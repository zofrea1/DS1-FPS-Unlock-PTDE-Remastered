@echo off
rem Builds and runs test_lang.exe (src\common\lang.cpp: translation files, tr, tr_line).
set HERE=%~dp0
set VCVARS="C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"
cmd /c "call %VCVARS% x86 >nul && cl /nologo /std:c++17 /O2 /EHsc /W3 /utf-8 /I"%HERE%..\..\src\common" "%HERE%test_lang.cpp" "%HERE%..\..\src\common\lang.cpp" /Fo"%HERE%\" /Fe"%HERE%test_lang.exe"" || exit /b 1
"%HERE%test_lang.exe"
