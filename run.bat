@echo off
setlocal EnableExtensions EnableDelayedExpansion
chcp 936 >nul
title Whisper Voice Keyboard Server
cd /d "%~dp0"

echo ================================================================
echo   Cardputer-ADV Whisper Keyboard - Server
echo ================================================================

REM ---- download / mirror settings (must be before python starts) ----
REM Disable HF Xet protocol: interrupted downloads often 401 on cas-server.xethub.hf.co
set "HF_HUB_DISABLE_XET=1"
set "HF_HUB_ENABLE_HF_TRANSFER=0"

if exist "%~dp0install_config.bat" (
  call "%~dp0install_config.bat"
  if defined WVK_MIRROR_NAME echo  [CFG] PyPI: %WVK_MIRROR_NAME%
  if defined HF_ENDPOINT (
    echo  [CFG] HF_ENDPOINT=%HF_ENDPOINT%
  ) else (
    REM fallback China mirror if config empty
    set "HF_ENDPOINT=https://hf-mirror.com"
    echo  [CFG] HF_ENDPOINT=%HF_ENDPOINT%  [fallback]
  )
) else (
  set "HF_ENDPOINT=https://hf-mirror.com"
  echo  [TIP] install_config.bat not found; using HF_ENDPOINT=%HF_ENDPOINT%
)

echo  [CFG] HF_HUB_DISABLE_XET=%HF_HUB_DISABLE_XET%

if not exist ".venv\Scripts\activate.bat" (
  echo  [ERROR] .venv missing. Run install.bat first.
  goto :end_fail
)
if not exist "whisper_kbd_server.py" (
  echo  [ERROR] whisper_kbd_server.py not found in this folder
  goto :end_fail
)

call ".venv\Scripts\activate.bat"
if errorlevel 1 (
  echo  [ERROR] Failed to activate venv
  goto :end_fail
)

REM NVIDIA pip wheel DLLs for ctranslate2
for /d %%I in (".venv\Lib\site-packages\nvidia\*\bin") do (
  set "PATH=%%~fI;!PATH!"
)

echo  [RUN] python whisper_kbd_server.py ...
echo  [TIP] First model download ~3GB via mirror; do not close window
echo  [TIP] If download fails again, run: fix_model_cache.bat
echo ----------------------------------------------------------------

python whisper_kbd_server.py --model large-v3 --compute-type float16 --language zh --ensemble

REM CPU only:
REM python whisper_kbd_server.py --model medium --device cpu --compute-type int8 --language zh

REM Debug no inject:
REM python whisper_kbd_server.py --inject none

REM Clipboard inject:
REM python whisper_kbd_server.py --inject clipboard

set "EC=!errorlevel!"
echo.
if not "!EC!"=="0" (
  echo  [ERROR] Server exited with code=!EC!
  echo  Hint: incomplete model / Xet 401 -^> run fix_model_cache.bat then retry
) else (
  echo  Server stopped.
)
goto :end

:end_fail
echo.
pause
endlocal
exit /b 1

:end
echo.
pause
endlocal
exit /b 0