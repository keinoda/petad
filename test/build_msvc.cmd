@echo off
rem Usage: build_msvc.cmd NAME OUTNAME [extra cl args]   (NAME = solver_diff or solver_bench)
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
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
