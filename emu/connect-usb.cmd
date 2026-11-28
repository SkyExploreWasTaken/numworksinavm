@echo off
rem Double-click: connects the emulated NumWorks to Windows over USB (see connect-usb.ps1).
setlocal
set "PS=pwsh.exe"
where pwsh.exe >nul 2>nul || set "PS=powershell.exe"
"%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0connect-usb.ps1" %*
echo.
pause
