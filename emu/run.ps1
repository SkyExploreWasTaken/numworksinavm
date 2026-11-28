param([string]$StateDir = "", [string]$Seconds = "2", [switch]$FastBoot, [string[]]$Extra = @(), [string[]]$After = @())
# Runs the N0120 emulation headless for $Seconds of emulated time.
#  -FastBoot : skip the bootloader's slot signature check (breaks fidelity, see NOTES.md)
#  -Extra    : extra monitor commands run after boot.resc (e.g. debug hooks)
#  -After    : monitor commands run at the end (e.g. "lcd SaveScreenshot @C:/.../x.png")
# Output: emu\logs\run.log (Renode log) and emu\logs\stdout.txt (monitor output, incl. state dumps).
$root = Split-Path -Parent $PSScriptRoot
$renode = Join-Path $root 'tools\renode\renode_1.17.1-portable\renode.exe'
& (Join-Path $PSScriptRoot 'build_peripherals.ps1') | Out-Null
$logs = Join-Path $PSScriptRoot 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$script = Join-Path $logs 'run_generated.resc'
$r = $root -replace '\\', '/'
$lines = @("`$root?=@$r", "logFile @$r/emu/logs/run.log true")
if ($StateDir) { $lines += "`$state?=@$([IO.Path]::GetFullPath($StateDir).Replace([char]92, '/'))" }
$lines += "include @$r/emu/boot.resc"
if ($FastBoot) { $lines += "include @$r/emu/fastboot.resc" }
$lines += $Extra
foreach ($i in 1..[int]$Seconds) { $lines += 'emulation RunFor "1"'; $lines += "include @$r/emu/state_dump.py" }
$lines += $After
$lines += 'quit'
$lines | Set-Content -Encoding ascii $script
& $renode --console --disable-gui $script *> (Join-Path $logs 'stdout.txt')



