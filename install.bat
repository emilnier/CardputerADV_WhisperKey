@echo off
setlocal
cd /d "%~dp0"
title Whisper Voice Keyboard - Install

REM Thin launcher: real installer is install.ps1 (Chinese UI + progress)
where powershell >nul 2>nul
if errorlevel 1 (
  echo [ERROR] PowerShell not found. Cannot run install.ps1
  pause
  exit /b 1
)

if not exist "%~dp0install.ps1" (
  echo [ERROR] install.ps1 missing in:
  echo   %~dp0
  pause
  exit /b 1
)

echo.
echo  Launching install.ps1 ...
echo  You can choose China PyPI / HuggingFace mirrors interactively.
echo.

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
set "EC=%ERRORLEVEL%"

echo.
if not "%EC%"=="0" (
  echo  Install failed, exit code=%EC%
) else (
  echo  Install script finished.
)
pause
endlocal
exit /b %EC%