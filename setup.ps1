# One-time setup (PowerShell 7, Windows). Everything stays inside this folder.
#   .\setup.ps1 -Dfu path\to\firmware.dfu
# 1. downloads the pinned portable Renode release and checks its SHA-256
# 2. creates .venv (Python 3.12 with tkinter) and installs the optional analysis packages
# 3. builds the emulator's C# models (emu\build_peripherals.ps1)
# 4. builds the calculator state emu\state from YOUR firmware.dfu (emu\make_state.py)
# Optional, for USB to Windows: usbip-win2 (system-wide driver, see docs\USB.md) and dfu-util.
param([string]$Dfu = "", [switch]$SkipRenode)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$renodeVersion = '1.17.1'
$renodeUrl = "https://github.com/renode/renode/releases/download/v$renodeVersion/renode-$renodeVersion.windows-portable.zip"
$renodeSha256 = '226E7F984E9532847733EF3BEFE11063A225991E6AD7E7C1423D1F59EDF2E744'
$renodeDir = Join-Path $root "tools\renode\renode_$renodeVersion-portable"

if (-not $SkipRenode -and -not (Test-Path (Join-Path $renodeDir 'renode.exe'))) {
    New-Item -ItemType Directory -Force (Join-Path $root 'tools\renode') | Out-Null
    $zip = Join-Path $root "tools\renode\renode-$renodeVersion.windows-portable.zip"
    if (-not (Test-Path $zip)) { Write-Host "Downloading $renodeUrl"; Invoke-WebRequest $renodeUrl -OutFile $zip }
    $h = (Get-FileHash $zip -Algorithm SHA256).Hash
    if ($h -ne $renodeSha256) { throw "Renode zip SHA-256 mismatch: $h (expected $renodeSha256)" }
    Expand-Archive $zip -DestinationPath (Join-Path $root 'tools\renode') -Force
    if (-not (Test-Path (Join-Path $renodeDir 'renode.exe'))) { throw "renode.exe not found under $renodeDir after extraction" }
}

$py = Join-Path $root '.venv\Scripts\python.exe'
if (-not (Test-Path $py)) {
    $base = (Get-Command py -ErrorAction SilentlyContinue) ? 'py' : 'python'
    & $base -m venv (Join-Path $root '.venv')
}
& $py -c "import tkinter" ; if ($LASTEXITCODE -ne 0) { throw 'Python needs tkinter (install Python from python.org with Tcl/Tk)' }
& $py -m pip install --quiet capstone==5.0.9   # disassembly helper (tools\scripts\disasm.py), optional
Write-Host 'Optional: keystone-engine==0.9.2 (GPL-2.0) is only needed for emu\tests\flash_selftest.py'

& (Join-Path $root 'emu\build_peripherals.ps1')

if ($Dfu) {
    & $py (Join-Path $root 'emu\make_state.py') $Dfu (Join-Path $root 'emu\state')
    & $py (Join-Path $root 'tools\scripts\dfuse_parse.py') $Dfu (Join-Path $root 'firmware\extracted') | Out-Null
} else {
    Write-Host 'No -Dfu given: build a state later with  .venv\Scripts\python.exe emu\make_state.py firmware.dfu emu\state'
}
$usbip = Test-Path 'C:\Program Files\USBip\usbip.exe'
$dfuutil = Test-Path (Join-Path $root 'tools\dfu-util\dfu-util-0.11-binaries\win64\dfu-util.exe')
Write-Host "usbip-win2 installed: $usbip (needed only to attach the VM to Windows)"
Write-Host "dfu-util in tools\dfu-util: $dfuutil (needed only by connect/reinstall scripts)"
Write-Host 'Start the calculator with:  cd emu; .\start.ps1'
