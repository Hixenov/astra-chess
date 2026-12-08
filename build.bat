@echo off
rem Build astra.exe with MSVC (Visual Studio Build Tools). Usage: build.bat [out.exe]
setlocal enabledelayedexpansion
set "OUT=%~1"
if "%OUT%"=="" set "OUT=astra.exe"
where cl >nul 2>nul && goto :compile
set "VCVARS="
for /d %%v in ("%ProgramFiles(x86)%\Microsoft Visual Studio\*" "%ProgramFiles%\Microsoft Visual Studio\*") do (
  for /d %%e in ("%%~v\*") do (
    if exist "%%~e\VC\Auxiliary\Build\vcvars64.bat" if not defined VCVARS set "VCVARS=%%~e\VC\Auxiliary\Build\vcvars64.bat"
  )
)
if not defined VCVARS (echo vcvars64.bat not found & exit /b 1)
call "%VCVARS%" >nul
:compile
if not exist build-msvc mkdir build-msvc
cl /nologo /std:c++17 /O2 /Oi /GL /EHsc /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /arch:AVX2 /W3 /Fobuild-msvc\ /Fe"%OUT%" src\*.cpp /link /LTCG
exit /b %errorlevel%
