@echo off
setlocal
cd /d "%~dp0"
rem The versions from src\common\fpsu_version.h (they were typed here, and 2.4.0 nearly shipped named 2.3.0):
rem Prepare to Die Edition's and Remastered's, each zip named after its own.
for /f "tokens=3 delims= " %%v in ('findstr /c:"#define FPSU_VERSION_STR" src\common\fpsu_version.h') do set VERSION=%%~v
if "%VERSION%"=="" (
    echo No FPSU_VERSION_STR in src\common\fpsu_version.h
    exit /b 1
)
for /f "tokens=3 delims= " %%v in ('findstr /c:"#define FPSU_DSR_VERSION_STR" src\common\fpsu_version.h') do set DSR_VERSION=%%~v
if "%DSR_VERSION%"=="" (
    echo No FPSU_DSR_VERSION_STR in src\common\fpsu_version.h
    exit /b 1
)
set VCVARS="C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat"

rem Release builds of both DLLs: the [Diagnostics] tools compiled out (src\common\fpsu_buildcfg.h).
call "%~dp0build.bat" release
if errorlevel 1 exit /b 1

if exist build\release rmdir /s /q build\release
mkdir build\release\remastered build\release\ptde

rem Neither DLL may import the diagnostics' thread context, thread suspension or keyboard functions, and PTDE's may
rem not have a static TLS section (Thread Storage Directory). Remastered's links dearxan (switching the game's
rem protection off for online play), whose Rust code imports SuspendThread and GetThreadContext and has a TLS section,
rem as Prepare to Co-op's Remastered DLL does: those are allowed there.
cmd /c "call %VCVARS% x64 >nul && dumpbin /nologo /imports /headers build\ptde\xinput1_3.dll" > build\release\pe-check.txt
if errorlevel 1 exit /b 1
cmd /c "call %VCVARS% x64 >nul && dumpbin /nologo /imports /headers build\dsr\dinput8.dll" > build\release\pe-check-dsr.txt
if errorlevel 1 exit /b 1
findstr /r /c:" SuspendThread$" /c:" GetThreadContext$" /c:" SetThreadContext$" /c:" CreateToolhelp32Snapshot$" /c:" GetAsyncKeyState$" build\release\pe-check.txt
if not errorlevel 1 (
    echo The PTDE DLL imports a diagnostics function; see build\release\pe-check.txt.
    exit /b 1
)
findstr /r /c:" SetThreadContext$" /c:" CreateToolhelp32Snapshot$" /c:" GetAsyncKeyState$" build\release\pe-check-dsr.txt
if not errorlevel 1 (
    echo The Remastered DLL imports a diagnostics function; see build\release\pe-check-dsr.txt.
    exit /b 1
)
findstr /c:"of Thread Storage Directory" build\release\pe-check.txt | findstr /v /r /c:"^ *0 \[ *0\]"
if not errorlevel 1 (
    echo The PTDE DLL has a TLS section; see build\release\pe-check.txt.
    exit /b 1
)

copy /y build\dsr\dinput8.dll build\release\remastered >nul
copy /y build\ptde\xinput1_3.dll build\release\ptde >nul
copy /y build\ptde\dxvk_d3d9.dll build\release\ptde >nul
copy /y third_party\dxvk\LICENSE build\release\ptde\DXVK-LICENSE.txt >nul
copy /y README.md build\release\remastered >nul
copy /y README.md build\release\ptde >nul
copy /y LICENSE build\release\remastered >nul
copy /y LICENSE build\release\ptde >nul
copy /y third_party\dearxan\LICENSE-MIT build\release\remastered\dearxan-LICENSE-MIT.txt >nul
copy /y third_party\dearxan\LICENSE-APACHE build\release\remastered\dearxan-LICENSE-APACHE.txt >nul
copy /y third_party\dearxan\THIRD-PARTY.txt build\release\remastered\dearxan-THIRD-PARTY.txt >nul

rem The shipped INIs leave out [Diagnostics], which the release DLLs do not have.
set PSModulePath=
powershell -NoProfile -ExecutionPolicy Bypass -File tools\release_ini.ps1 -In DSR-FPS-Unlock.ini -Out build\release\remastered\DSR-FPS-Unlock.ini
if errorlevel 1 exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File tools\release_ini.ps1 -In PTDE-FPS-Unlock.ini -Out build\release\ptde\PTDE-FPS-Unlock.ini
if errorlevel 1 exit /b 1

powershell -NoProfile -Command "Compress-Archive -Path build\release\remastered\* -DestinationPath build\release\DS1-FPS-Unlock-v%DSR_VERSION%-REMASTERED-DX11.zip; Compress-Archive -Path build\release\ptde\* -DestinationPath build\release\DS1-FPS-Unlock-v%VERSION%-PTDE-DX9.zip"
if errorlevel 1 exit /b 1
echo Packaged build\release\DS1-FPS-Unlock-v%DSR_VERSION%-REMASTERED-DX11.zip and DS1-FPS-Unlock-v%VERSION%-PTDE-DX9.zip
