@echo off
rem Double-click: detaches the emulated NumWorks from Windows (see disconnect-usb.ps1).
rem Add -StopVM to also power the VM off (save its state).
setlocal
set "PS=pwsh.exe"
where pwsh.exe >nul 2>nul || set "PS=powershell.exe"
"%PS%" -NoProfile -ExecutionPolicy Bypass -File "%~dp0disconnect-usb.ps1" %*
echo.
pause
