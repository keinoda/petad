@echo off
rem Full validation of a petad candidate on the production machine (wrapper for validate_full.py).
rem Stop the miner first; at least 12 GB of free memory is required.
rem Set YOSC (the folder that holds upstream\YaneuraOu and runtime) beforehand.
rem Optional: PY (python launcher, default py), MSYS2_BASH (default C:\msys64\usr\bin\bash.exe),
rem PETAD_VALIDATE_WORK (work folder, default build\validate in this repository).
rem Does not touch the production GUI, the running petad or runtime\petad.
rem The result is <work>\<timestamp>\report.md. Exit code: 0 certified, 1 failed, 3 skipped checks, 2 not started.
setlocal
cd /d "%~dp0.."
if not defined PY set PY=py
"%PY%" scripts\validate_full.py %*
set RC=%ERRORLEVEL%
echo.
echo exit code %RC%
pause
exit /b %RC%
