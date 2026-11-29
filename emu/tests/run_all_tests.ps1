param(
    [switch]$IncludeFirmwareTests,
    [string]$StateDir = ""
)
$ErrorActionPreference = 'Stop'
$emu = Split-Path -Parent $PSScriptRoot
$root = Split-Path -Parent $emu
$py = Join-Path $root '.venv\Scripts\python.exe'
if (-not (Test-Path $py)) {
    $py = (Get-Command python -ErrorAction Stop).Source
}

$results = [System.Collections.Generic.List[psobject]]::new()
$script:skipReason = $null
function Invoke-TestStep([string]$Name, [scriptblock]$Action) {
    Write-Host "`n=== $Name ==="
    $status = 'PASS'
    $detail = ''
    $script:skipReason = $null
    try {
        $global:LASTEXITCODE = 0
        & $Action
        if ($script:skipReason) {
            $status = 'SKIP'
            $detail = $script:skipReason
        }
    } catch {
        $status = 'FAIL'
        $detail = $_.Exception.Message
        Write-Host "ERROR: $detail" -ForegroundColor Red
    }
    $results.Add([pscustomobject]@{ Name = $Name; Status = $status; Detail = $detail })
}

# 1. Build C# peripherals
Invoke-TestStep 'build_peripherals' {
    & (Join-Path $emu 'build_peripherals.ps1')
    if ($LASTEXITCODE -ne 0) { throw "build_peripherals.ps1 exited with $LASTEXITCODE" }
}

# 2. Python 3 py_compile (exclude IronPython 2.7 monitor scripts)
Invoke-TestStep 'python_py_compile' {
    $ironPy = @('hw_dump.py', 'perf_dump.py', 'state_dump.py')
    $files = @()
    $files += Get-ChildItem (Join-Path $emu '*.py') -File | Where-Object { $_.Name -notin $ironPy }
    $files += Get-ChildItem (Join-Path $PSScriptRoot '*.py') -File
    $toolsScripts = Join-Path $root 'tools\scripts'
    if (Test-Path $toolsScripts) {
        $files += Get-ChildItem (Join-Path $toolsScripts '*.py') -File
    }
    $paths = @($files | ForEach-Object { $_.FullName })
    & $py -m py_compile @paths
    if ($LASTEXITCODE -ne 0) { throw "py_compile failed with exit code $LASTEXITCODE" }
    Write-Host "Compiled $($paths.Count) Python 3 files"
}

# 3. Internal flash controller self-test (optional keystone dependency)
Invoke-TestStep 'flash_selftest' {
    & $py -c "import keystone" 2>$null
    if ($LASTEXITCODE -ne 0) {
        $global:LASTEXITCODE = 0
        Write-Host 'SKIP: keystone not importable in Python environment'
        $script:skipReason = 'keystone not installed'
        return
    }
    $global:LASTEXITCODE = 0
    & (Join-Path $PSScriptRoot 'run_selftest.ps1')
    if ($LASTEXITCODE -ne 0) { throw "run_selftest.ps1 exited with $LASTEXITCODE" }
}

# 4. Peripheral self-test (firmware-free, zero keystone dependency)
Invoke-TestStep 'peripherals_selftest' {
    & $py (Join-Path $PSScriptRoot 'peripherals_selftest.py') --no-build
    if ($LASTEXITCODE -ne 0) { throw "peripherals_selftest.py exited with $LASTEXITCODE" }
}

if ($IncludeFirmwareTests) {
    $srcState = if ($StateDir) { [IO.Path]::GetFullPath($StateDir) } else { Join-Path $emu 'state' }
    $stateFiles = @('extflash.bin', 'intflash.bin', 'intflash.opt', 'device_uid.bin')

    function Copy-StateFiles([string]$From, [string]$To) {
        if (-not (Test-Path (Join-Path $From 'extflash.bin')) -or -not (Test-Path (Join-Path $From 'intflash.bin'))) {
            throw "Source state missing extflash.bin or intflash.bin in $From"
        }
        Remove-Item -Recurse -Force $To -ErrorAction SilentlyContinue
        New-Item -ItemType Directory -Force $To | Out-Null
        foreach ($f in $stateFiles) {
            $p = Join-Path $From $f
            if (Test-Path $p) { Copy-Item $p (Join-Path $To $f) -Force }
        }
    }

    # 5. Firmware cold-boot + tap OK + shot + board LedRgb + save + Resume snapshot
    Invoke-TestStep 'firmware_scenario_smoke' {
        $smokeDir = Join-Path $emu 'logs\alltests_smoke'
        $coldShot = Join-Path $emu 'screens\alltests_cold.png'
        $resumeShot = Join-Path $emu 'screens\alltests_resume.png'
        try {
            Copy-StateFiles $srcState $smokeDir
            & (Join-Path $emu 'scenario.ps1') -StateDir $smokeDir -Steps @(
                'run 12',
                'tap OK',
                'run 1',
                'shot alltests_cold',
                'mon board LedRgb',
                'save smoke'
            )
            if ($LASTEXITCODE -ne 0) { throw "scenario.ps1 cold boot exited with $LASTEXITCODE" }
            if (-not (Test-Path $coldShot) -or (Get-Item $coldShot).Length -le 0) {
                throw "Cold-boot screenshot missing or empty: $coldShot"
            }
            $snap = Join-Path $smokeDir 'smoke.save'
            if (-not (Test-Path $snap)) { throw "Snapshot not created: $snap" }

            & (Join-Path $emu 'scenario.ps1') -StateDir $smokeDir -Resume $snap -Steps @(
                'run 0.5',
                'shot alltests_resume'
            )
            if ($LASTEXITCODE -ne 0) { throw "scenario.ps1 resume exited with $LASTEXITCODE" }
            if (-not (Test-Path $resumeShot) -or (Get-Item $resumeShot).Length -le 0) {
                throw "Resume screenshot missing or empty: $resumeShot"
            }
        } finally {
            Remove-Item -Force $coldShot, $resumeShot -ErrorAction SilentlyContinue
            Remove-Item -Recurse -Force $smokeDir -ErrorAction SilentlyContinue
        }
    }

    # 6. USB/IP DFU status + 8 KB upload
    Invoke-TestStep 'usb_harness_dfu_upload' {
        & $py (Join-Path $PSScriptRoot 'usb_harness.py') --state-src $srcState -- --dfu-status --upload 0x90030000 8192
        if ($LASTEXITCODE -ne 0) { throw "usb_harness.py exited with $LASTEXITCODE" }
    }

    # 7. start.ps1 -NoViewer + frontend_probe.py live session
    Invoke-TestStep 'live_frontend_probe' {
        $liveDir = Join-Path $emu 'logs\alltests_live'
        $fePort = 4496
        $monPort = 4497
        $usbPort = 3296
        try {
            Copy-StateFiles $srcState $liveDir
            & (Join-Path $emu 'start.ps1') -Cold -NoViewer -StateDir $liveDir -FrontendPort $fePort -MonitorPort $monPort -UsbIpPort $usbPort
            if ($LASTEXITCODE -ne 0) { throw "start.ps1 -NoViewer exited with $LASTEXITCODE" }
            & $py (Join-Path $emu 'frontend_probe.py') --frontend $fePort --monitor $monPort wait 6 frame key OK frame mon quit
            if ($LASTEXITCODE -ne 0) { throw "frontend_probe.py exited with $LASTEXITCODE" }
        } finally {
            # Ensure Renode exits even if frontend_probe.py failed before 'mon quit'
            try {
                $client = [System.Net.Sockets.TcpClient]::new()
                $ar = $client.BeginConnect('127.0.0.1', $monPort, $null, $null)
                if ($ar.AsyncWaitHandle.WaitOne(1000)) {
                    $client.EndConnect($ar)
                    $bytes = [Text.Encoding]::ASCII.GetBytes("quit`n")
                    $client.GetStream().Write($bytes, 0, $bytes.Length)
                    Start-Sleep -Milliseconds 500
                }
                $client.Close()
            } catch { }
            Remove-Item -Recurse -Force $liveDir -ErrorAction SilentlyContinue
        }
    }
}

Write-Host "`n=== Test Summary ==="
$results | Format-Table -AutoSize Name, Status, Detail | Out-String | Write-Host
$failed = @($results | Where-Object { $_.Status -eq 'FAIL' }).Count
if ($failed -gt 0) {
    Write-Host "$failed test(s) failed." -ForegroundColor Red
    exit 1
}
Write-Host "All tests passed ($($results.Count) checks)." -ForegroundColor Green
exit 0
