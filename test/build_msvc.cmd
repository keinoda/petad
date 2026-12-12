@echo off
rem Usage: build_msvc.cmd NAME OUTNAME [extra cl args]
rem   NAME = a folder under test\ that holds NAME.cpp (solver_diff, solver_bench, graph_replay, ...)
rem   Output: build\OUTNAME.exe
rem Finds Visual Studio (or Build Tools) with the C++ x64 tools through vswhere.
rem Set VCVARS64 to the full path of vcvars64.bat to override the search.
setlocal
if "%~2"=="" (
  echo usage: build_msvc.cmd NAME OUTNAME [extra cl args] 1>&2
  exit /b 2
)
if defined VCVARS64 if exist "%VCVARS64%" goto have_vc
set VCVARS64=
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto fallback
rem vswhere is run through PATH: a quoted path with parentheses breaks inside for /f.
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VCVARS64=%%i\VC\Auxiliary\Build\vcvars64.bat"
:fallback
if not defined VCVARS64 set "VCVARS64=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if exist "%VCVARS64%" goto have_vc
echo build_msvc.cmd: Visual Studio with the C++ x64 build tools was not found. 1>&2
echo Install "Desktop development with C++" (Visual Studio or Build Tools), or set VCVARS64 to vcvars64.bat. 1>&2
exit /b 1
:have_vc
call "%VCVARS64%" >nul || exit /b 1
set ROOT=%~dp0..
set NAME=%1
set OUT=%2
shift
shift
set EXTRA=
:collect
if "%~1"=="" goto build
set EXTRA=%EXTRA% %1
shift
goto collect
:build
if not exist "%ROOT%\build" mkdir "%ROOT%\build"
cl /nologo /std:c++17 /O2 /EHsc /utf-8 /W3 /wd4267 /wd4244 /I"%ROOT%\solver\upstream" /I"%ROOT%\src" %EXTRA% "%ROOT%\test\%NAME%\%NAME%.cpp" /Fo"%ROOT%\build\%OUT%.obj" /Fe"%ROOT%\build\%OUT%.exe"
exit /b %ERRORLEVEL%
