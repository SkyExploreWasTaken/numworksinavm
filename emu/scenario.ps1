param([string]$StateDir = "", 
    [Parameter(Mandatory = $true)][string[]]$Steps,
    [switch]$FastBoot,
    [string]$Resume = ""   # start from a saved snapshot instead of a cold boot
)
# Runs a scripted session headless. Each step is one of:
#   run <seconds>        advance emulated time
#   tap <Key> [ms]       press then release after ms (default 100) of emulated time
#   press <Key> / release <Key>
#   shot <name>          save emu\screens\<name>.png
#   state                dump CPU state into emu\logs\stdout.txt
#   mon <command>        any raw monitor command
# Example: .\scenario.ps1 -FastBoot -Steps 'run 4','shot home','tap Down','run 0.5','shot after'
$root = Split-Path -Parent $PSScriptRoot
$renode = Join-Path $root 'tools\renode\renode_1.17.1-portable\renode.exe'
& (Join-Path $PSScriptRoot 'build_peripherals.ps1') | Out-Null
$logs = Join-Path $PSScriptRoot 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$r = $root -replace '\\', '/'
$lines = @("`$root?=@$r", "logFile @$r/emu/logs/run.log true")
if ($Resume) {
    $lines += "Load @$((Resolve-Path $Resume).Path -replace '\\', '/')"
    $lines += 'mach set "n0120"'
} else {
    if ($StateDir) { $lines += "`$state?=@$([IO.Path]::GetFullPath($StateDir).Replace([char]92, '/'))" }
    $lines += "include @$r/emu/boot.resc"
    if ($FastBoot) { $lines += "include @$r/emu/fastboot.resc" }
}
foreach ($s in $Steps) {
    $w = $s.Trim() -split '\s+', 2
    switch ($w[0]) {
        'run'     { $lines += "emulation RunFor `"$($w[1])`"" }
        'tap'     { $a = $w[1] -split '\s+'; $ms = if ($a.Count -gt 1) { $a[1] } else { 100 }; $lines += "kbd Tap `"$($a[0])`" $ms" }
        'press'   { $lines += "kbd Press `"$($w[1])`"" }
        'release' { $lines += "kbd Release `"$($w[1])`"" }
        'save'    { $lines += "Save @$r/emu/state/$($w[1]).save" }
        'shot'    { $lines += "lcd SaveScreenshot @$r/emu/screens/$($w[1]).png" }
        'state'   { $lines += "include @$r/emu/state_dump.py" }
        'mon'     { $lines += $w[1] }
        default   { throw "Unknown step: $s" }
    }
}
$lines += 'quit'
$script = Join-Path $logs 'scenario_generated.resc'
$lines | Set-Content -Encoding ascii $script
& $renode --console --disable-gui $script *> (Join-Path $logs 'stdout.txt')





