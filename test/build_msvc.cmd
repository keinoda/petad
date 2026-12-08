@echo off
rem Build solver_diff with MSVC. Extra cl arguments are passed through.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set ROOT=%~dp0..
if not exist "%ROOT%\build" mkdir "%ROOT%\build"
set OUT=%OUTNAME%
if "%OUT%"=="" set OUT=solver_diff
cl /nologo /std:c++17 /O2 /EHsc /utf-8 /W3 /wd4267 /wd4244 /I"%ROOT%\solver\upstream" /I"%ROOT%\src" %* "%ROOT%\test\solver_diff\solver_diff.cpp" /Fo"%ROOT%\build\%OUT%.obj" /Fe"%ROOT%\build\%OUT%.exe"
