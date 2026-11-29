# Runs the internal-flash controller self test on a bare N0120 machine (no firmware boot).
$ErrorActionPreference = 'Stop'
$emu = Split-Path -Parent $PSScriptRoot
$root = Split-Path -Parent $emu
$py = Join-Path $root '.venv\Scripts\python.exe'
& (Join-Path $emu 'build_peripherals.ps1') | Out-Null
& $py (Join-Path $PSScriptRoot 'flash_selftest.py') | Out-Null
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$work = Join-Path $emu 'logs\selftest'
Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $work | Out-Null
$r = $root.Replace([char]92, '/'); $w = $work.Replace([char]92, '/'); $t = $PSScriptRoot.Replace([char]92, '/')
$lines = @(
  'mach create "n0120"', "machine LoadPlatformDescription @$r/emu/n0120.repl",
  "flashController AttachBackingFile @$w/intflash.bin",
  "sysbus LoadBinary @$t/flash_selftest.bin 0x24000000",
  'cpu PC 0x24000001', 'emulation RunFor "2"')
foreach ($o in 0..0x11) { $a = 0x24001000 + 4 * $o; $lines += "python `"print('RESULT 0x%08X=0x%08X' % ($a, self.Machine.SystemBus.ReadDoubleWord($a)))`"" }
$lines += 'flashController Status'; $lines += 'flashController Verify'; $lines += 'quit'
$script = Join-Path $work 'selftest.resc'
$lines | Set-Content -Encoding ascii $script
$renodeDir = if ($env:RENODE_DIR) { $env:RENODE_DIR } else { Join-Path $root 'tools\renode\renode_1.17.1-portable' }
$renode = Join-Path $renodeDir 'renode.exe'
if (-not (Test-Path $renode)) {
    throw "Renode not found at $renode (set RENODE_DIR to override)"
}
$job = Start-Process $renode -ArgumentList '--console', '--disable-gui', $script -RedirectStandardOutput (Join-Path $work 'out.txt') -PassThru -NoNewWindow
if (-not $job.WaitForExit(120000)) { $job.Kill(); throw 'Renode timed out' }
& $py (Join-Path $PSScriptRoot 'flash_selftest.py') check (Join-Path $work 'out.txt')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$img = [IO.File]::ReadAllBytes((Join-Path $work 'intflash.bin'))
'backing file @0x60000: ' + (($img[0x60000..0x6000F] | % { $_.ToString('X2') }) -join ' ')
