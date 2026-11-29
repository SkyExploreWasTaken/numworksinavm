param([string]$StateDir = "", 
    [Parameter(Mandatory = $true)][string[]]$Steps,
    [switch]$FastBoot,
    [string]$Resume = ""   # start from a saved snapshot instead of a cold boot
)
# Runs a scripted session headless. Each step is one of:
#   run <seconds>        advance emulated time
#   tap <Key> [ms]       press then release after ms (default 100) of emulated time
#   press <Key> / release <Key>
#   save <name>          save machine snapshot to <StateDir>\<name>.save
#   shot <name>          save emu\screens\<name>.png
#   state                dump CPU state into emu\logs\stdout.txt
#   mon <command>        any raw monitor command
# Example: .\scenario.ps1 -FastBoot -Steps 'run 4','shot home','tap Down','run 0.5','shot after'
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$renodeDir = if ($env:RENODE_DIR) { $env:RENODE_DIR } else { Join-Path $root 'tools\renode\renode_1.17.1-portable' }
$renode = Join-Path $renodeDir 'renode.exe'
if (-not (Test-Path $renode)) {
    throw "Renode not found at $renode (set RENODE_DIR to override)"
}
& (Join-Path $PSScriptRoot 'build_peripherals.ps1') | Out-Null
$logs = Join-Path $PSScriptRoot 'logs'
New-Item -ItemType Directory -Force $logs | Out-Null
$saveDir = if ($StateDir) { [IO.Path]::GetFullPath($StateDir) } else { Join-Path $PSScriptRoot 'state' }
$saveDirForward = $saveDir -replace '\\', '/'
$r = $root -replace '\\', '/'
$lines = @("`$root?=@$r", "logFile @$r/emu/logs/run.log true")
if ($Resume) {
    $lines += "Load @$((Resolve-Path $Resume).Path -replace '\\', '/')"
    $lines += 'mach set "n0120"'
} else {
    if ($StateDir) { $lines += "`$state?=@$saveDirForward" }
    $lines += "include @$r/emu/boot.resc"
    if ($FastBoot) { $lines += "include @$r/emu/fastboot.resc" }
}
foreach ($s in $Steps) {
    if ([string]::IsNullOrWhiteSpace($s)) { throw "Empty step in -Steps" }
    $w = $s.Trim() -split '\s+', 2
    $argStr = if ($w.Count -gt 1) { $w[1].Trim() } else { '' }
    [string[]]$stepArgs = @(if ($argStr) { $argStr -split '\s+' })
    switch ($w[0]) {
        'run' {
            if ($stepArgs.Count -ne 1) { throw "Step 'run' requires <seconds>: $s" }
            $lines += "emulation RunFor `"$($stepArgs[0])`""
        }
        'tap' {
            if ($stepArgs.Count -lt 1 -or $stepArgs.Count -gt 2) { throw "Step 'tap' requires <Key> [ms]: $s" }
            $ms = if ($stepArgs.Count -eq 2) { $stepArgs[1] } else { 100 }
            $lines += "kbd Tap `"$($stepArgs[0])`" $ms"
        }
        'press' {
            if ($stepArgs.Count -ne 1) { throw "Step 'press' requires <Key>: $s" }
            $lines += "kbd Press `"$($stepArgs[0])`""
        }
        'release' {
            if ($stepArgs.Count -ne 1) { throw "Step 'release' requires <Key>: $s" }
            $lines += "kbd Release `"$($stepArgs[0])`""
        }
        'save' {
            if ($stepArgs.Count -ne 1) { throw "Step 'save' requires <name>: $s" }
            New-Item -ItemType Directory -Force $saveDir | Out-Null
            $lines += "Save @$saveDirForward/$($stepArgs[0]).save"
        }
        'shot' {
            if ($stepArgs.Count -ne 1) { throw "Step 'shot' requires <name>: $s" }
            $lines += "lcd SaveScreenshot @$r/emu/screens/$($stepArgs[0]).png"
        }
        'state' {
            if ($stepArgs.Count -ne 0) { throw "Step 'state' takes no arguments: $s" }
            $lines += "include @$r/emu/state_dump.py"
        }
        'mon' {
            if (-not $argStr) { throw "Step 'mon' requires <command>: $s" }
            $lines += $argStr
        }
        default { throw "Unknown step: $s" }
    }
}
$lines += 'quit'
$script = Join-Path $logs 'scenario_generated.resc'
[IO.File]::WriteAllText($script, ($lines -join "`n") + "`n", [Text.UTF8Encoding]::new($false))
& $renode --console --disable-gui $script *> (Join-Path $logs 'stdout.txt')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
