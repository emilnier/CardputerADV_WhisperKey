@echo off
setlocal
chcp 936 >nul
title Fix Whisper model cache
echo.
echo  This clears incomplete HuggingFace large-v3 cache and Xet cache.
echo  Next run.bat will re-download via HF mirror (no Xet).
echo.
set "HUB=%USERPROFILE%\.cache\huggingface\hub\models--Systran--faster-whisper-large-v3"
set "XET=%USERPROFILE%\.cache\huggingface\xet"

if exist "%HUB%" (
  echo  Removing: %HUB%
  rmdir /s /q "%HUB%"
) else (
  echo  Model cache already clean.
)

if exist "%XET%" (
  echo  Removing: %XET%
  rmdir /s /q "%XET%"
)

echo.
echo  Done. Now double-click run.bat and wait for full download (~3GB).
echo  Keep window open; do not switch proxy mid-download if possible.
echo.
pause
endlocal