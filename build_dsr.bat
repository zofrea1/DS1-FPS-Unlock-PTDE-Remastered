@echo off
setlocal
cd /d "%~dp0"
if not exist build\dsr mkdir build\dsr

set VCVARS="C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"

rem "build_dsr.bat release" leaves the [Diagnostics] tools out (src\common\fpsu_buildcfg.h); without it they are built in.
set DIAG=
set KIND=diagnostics build
if /i "%~1"=="release" set DIAG=/DFPSU_DIAGNOSTICS=0
if /i "%~1"=="release" set KIND=release build

rem dearxan's library (online play, src\dsr\onlineguard.cpp): pinned, SHA-256 checked, fetched once.
set PSModulePath=
powershell -NoProfile -ExecutionPolicy Bypass -File tools\fetch_dearxan.ps1 -OutDir build\third_party
if errorlevel 1 exit /b 1
set DEARXAN=build\third_party\dearxan-0.5.8\dearxan.lib

rem The sources are listed in src\dsr\sources.txt (a build that bundles another mod uses the same list).
set RSP=build\dsr\sources.rsp
> %RSP% (for /f "usebackq eol=# delims=" %%f in ("src\dsr\sources.txt") do @echo %%f)
>> %RSP% echo src\dsr\extension_none.cpp

cmd /c "call %VCVARS% x64 && rc /nologo /Isrc\common /fo build\dsr\version.res src\dsr\version.rc && cl /nologo /MP /std:c++17 /O2 /MT /EHsc /W3 /LD %DIAG% /Isrc\common /Isrc\dsr /Ithird_party\dearxan\include @%RSP% build\dsr\version.res /Fobuild\dsr\ /Febuild\dsr\dinput8.dll /link /OPT:REF %DEARXAN% ntdll.lib dbghelp.lib userenv.lib ws2_32.lib wtsapi32.lib"
if errorlevel 1 exit /b 1

echo Built build\dsr\dinput8.dll (%KIND%)
