# Shared helpers for N0120 USB/IP & Renode monitor scripts.

function Resolve-N0120Tools([string]$Root) {
    $usbip = if ($env:N0120_USBIP) { $env:N0120_USBIP }
             elseif ($env:USBIP_EXE) { $env:USBIP_EXE }
             else { 'C:\Program Files\USBip\usbip.exe' }
    $dfuUtil = if ($env:N0120_DFU_UTIL) { $env:N0120_DFU_UTIL }
               elseif ($env:DFU_UTIL) { $env:DFU_UTIL }
               else { Join-Path $Root 'tools\dfu-util\dfu-util-0.11-binaries\win64\dfu-util.exe' }
    $python = if ($env:N0120_PYTHON) { $env:N0120_PYTHON }
              else { Join-Path $Root '.venv\Scripts\python.exe' }
    return [pscustomobject]@{
        Usbip   = $usbip
        DfuUtil = $dfuUtil
        Python  = $python
    }
}

function Get-UsbIpVhciIds {
    return @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.FriendlyName -like 'USBip*Host Controller*' } |
        ForEach-Object { $_.InstanceId })
}

function Test-IsVirtualUsbIp([string]$InstanceId, [string[]]$VhciIds) {
    $id = $InstanceId
    for ($i = 0; $i -lt 6 -and $id; $i++) {
        if ($VhciIds -contains $id) { return $true }
        try {
            $id = (Get-PnpDeviceProperty -InstanceId $id -KeyName 'DEVPKEY_Device_Parent' -ErrorAction Stop).Data
        } catch {
            return $false
        }
    }
    return $false
}

function Assert-NoRealCalculator([string[]]$VhciIds = $null) {
    if ($null -eq $VhciIds) {
        $VhciIds = Get-UsbIpVhciIds
    }
    $real = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_0483&PID_(A291|DF11)' } |
        Where-Object { -not (Test-IsVirtualUsbIp $_.InstanceId $VhciIds) })
    if ($real) {
        throw ("a real NumWorks/STM32 DFU device is plugged in ($($real[0].FriendlyName), $($real[0].InstanceId)). " +
            'Unplug the real calculator (it has the same serial number as the VM), then run this again.')
    }
}

function Test-TcpPort([int]$Port, [int]$TimeoutMs = 1000) {
    $c = New-Object System.Net.Sockets.TcpClient
    try {
        $iar = $c.BeginConnect('127.0.0.1', $Port, $null, $null)
        return ($iar.AsyncWaitHandle.WaitOne($TimeoutMs) -and $c.Connected)
    } catch {
        return $false
    } finally {
        $c.Close()
    }
}

function Invoke-ExternalTool([string]$Exe, [string[]]$Arguments, [int]$TimeoutSec = 60) {
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.Arguments = ($Arguments | ForEach-Object {
        if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ }
    }) -join ' '
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $p = [Diagnostics.Process]::Start($psi)
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    if (-not $p.WaitForExit($TimeoutSec * 1000)) {
        try { $p.Kill() } catch { }
        return @{ Code = -1; Out = "timed out after $TimeoutSec s" }
    }
    return @{ Code = $p.ExitCode; Out = ($outTask.Result + $errTask.Result).Trim() }
}

function Invoke-Monitor([string]$Command, [int]$MonitorPort = 4445, [int]$TimeoutMs = 4000, [int]$Retries = 20) {
    # Renode's monitor serves one client at a time; retry briefly if busy.
    $client = $null
    for ($attempt = 1; $attempt -le $Retries; $attempt++) {
        $client = New-Object System.Net.Sockets.TcpClient
        try {
            $client.Connect('127.0.0.1', $MonitorPort)
            break
        } catch {
            $client.Close()
            $client = $null
            if ($attempt -eq $Retries) {
                throw "Renode monitor on 127.0.0.1:$MonitorPort refused the connection $Retries times: $($_.Exception.Message)"
            }
            Start-Sleep -Milliseconds 500
        }
    }
    try {
        $stream = $client.GetStream()
        $stream.ReadTimeout = 400
        $buf = New-Object byte[] 65536
        # Drain banner/telnet negotiation until initial prompt or short idle timeout.
        $bannerSb = New-Object Text.StringBuilder
        $bannerDeadline = [DateTime]::Now.AddMilliseconds(1500)
        while ([DateTime]::Now -lt $bannerDeadline) {
            try {
                $n = $stream.Read($buf, 0, $buf.Length)
                if ($n -le 0) { break }
                [void]$bannerSb.Append([Text.Encoding]::ASCII.GetString($buf, 0, $n))
                $bClean = $bannerSb.ToString() -replace '\x1b\[[0-9;]*m', '' -replace '[^\x20-\x7E\r\n]', ''
                if ($bClean -match '\((n0120|monitor)\)\s*$') { break }
            } catch {
                break
            }
        }

        $bytes = [Text.Encoding]::ASCII.GetBytes($Command + "`n")
        $stream.Write($bytes, 0, $bytes.Length)

        $isQuit = ($Command.Trim().ToLowerInvariant() -eq 'quit')
        $sb = New-Object Text.StringBuilder
        $deadline = [DateTime]::Now.AddMilliseconds($TimeoutMs)
        while ([DateTime]::Now -lt $deadline) {
            try {
                $n = $stream.Read($buf, 0, $buf.Length)
                if ($n -le 0) { break }
                [void]$sb.Append([Text.Encoding]::ASCII.GetString($buf, 0, $n))
                if (-not $isQuit) {
                    $clean = $sb.ToString() -replace '\x1b\[[0-9;]*m', '' -replace '[^\x20-\x7E\r\n]', ''
                    if ($clean -match '\((n0120|monitor)\)\s*$' -and $clean.Length -gt $Command.Trim().Length + 4) {
                        break
                    }
                }
            } catch {
                if ($isQuit -and $sb.Length -gt 0) { break }
            }
        }
        return ($sb.ToString() -replace '\x1b\[[0-9;]*m', '' -replace '[^\x20-\x7E\r\n]', '')
    } finally {
        $client.Close()
    }
}

function Get-UsbIpAttachedPorts([string]$UsbipExe, [int]$UsbIpPort = 3240, [string]$BusId = '1-0') {
    if (-not (Test-Path $UsbipExe)) { return @() }
    $r = Invoke-ExternalTool $UsbipExe @('port') 20
    if ($r.Code -ne 0) { return @() }
    $targetPat = [regex]::Escape("127.0.0.1:$UsbIpPort/$BusId") + '(?:\b|$|\s)'
    $ports = @()
    $currentPort = $null
    foreach ($line in ($r.Out -split "`r?`n")) {
        if ($line -match '^\s*Port\s+(\d+):') {
            $currentPort = [int]$Matches[1]
        } elseif ($null -ne $currentPort -and $line -match $targetPat) {
            $ports += $currentPort
            $currentPort = $null
        }
    }
    return @($ports)
}

function Stop-UsbWatcher([string]$PidFile, [string]$UsbipExe = '') {
    $stopped = $false
    if (-not (Test-Path $PidFile)) { return $false }
    $raw = (Get-Content $PidFile -ErrorAction SilentlyContinue | Select-Object -First 1)
    $wpid = 0
    if ($raw -and [int]::TryParse($raw.Trim(), [ref]$wpid) -and $wpid -gt 0) {
        $wp = Get-Process -Id $wpid -ErrorAction SilentlyContinue
        if ($wp -and $wp.ProcessName -like 'python*') {
            try {
                $children = @(Get-CimInstance Win32_Process -Filter "ParentProcessId = $wpid" -ErrorAction SilentlyContinue)
                foreach ($ch in $children) {
                    if ($ch.Name -like 'usbip*') {
                        Stop-Process -Id $ch.ProcessId -Force -ErrorAction SilentlyContinue
                    }
                }
            } catch { }
            Stop-Process -Id $wpid -Force -ErrorAction SilentlyContinue
            $stopped = $true
        }
    }
    Remove-Item $PidFile -Force -ErrorAction SilentlyContinue
    return $stopped
}
