# Read-only DFU timing: dfu-util -l and timed uploads (external flash, SRAM) from whatever
# NumWorks device (0483:a291) Windows currently sees. Never writes.
#   .\dfu_read_timing.ps1 -Label real   (results in dumps\timing\<label>-*.bin and <label>-results.txt)
param([Parameter(Mandatory = $true)][string]$Label, [int]$Runs = 3)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$dfu = if ($env:DFU_UTIL_EXE) { $env:DFU_UTIL_EXE } else { Join-Path $root 'tools\dfu-util\dfu-util-0.11-binaries\win64\dfu-util.exe' }
if (-not (Test-Path $dfu)) {
    throw "dfu-util not found at $dfu (set DFU_UTIL_EXE to override)"
}
$out = Join-Path $root 'dumps\timing'
New-Item -ItemType Directory -Force $out | Out-Null
$res = Join-Path $out "$Label-results.txt"
"== $Label  $(Get-Date -Format s)" | Set-Content $res
function Time-It([string]$name, [string[]]$dargs, [string]$file, [long]$bytes) {
    if ($file -and (Test-Path $file)) { Remove-Item $file }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $o = & $dfu @dargs 2>&1 | Out-String
    $sw.Stop()
    $s = $sw.Elapsed.TotalSeconds
    $line = if ($bytes -gt 0) { '{0,-28} {1,8:N2} s  {2,8:N1} KB/s  exit {3}' -f $name, $s, ($bytes / 1024 / $s), $LASTEXITCODE } else { '{0,-28} {1,8:N3} s  exit {2}' -f $name, $s, $LASTEXITCODE }
    if ($file -and (Test-Path $file)) { $line += '  sha256 ' + (Get-FileHash $file -Algorithm SHA256).Hash.Substring(0, 16) + '  size ' + (Get-Item $file).Length }
    $line | Add-Content $res
    Write-Host $line
    return $o
}
$l = Time-It 'dfu-util -l' @('-l') $null 0
($l -split "`n" | Where-Object { $_ -match 'Found DFU' }) | Add-Content $res
for ($i = 1; $i -le $Runs; $i++) {
    $f = Join-Path $out "$Label-ext-0x90030000-$i.bin"
    [void](Time-It "ext 0x90030000+0x7D0000 #$i" @('-d', '0483:a291', '-a', '0', '-s', '0x90030000:0x7D0000', '-U', $f) $f 0x7D0000)
}
$f = Join-Path $out "$Label-ext-first1MB.bin"
[void](Time-It 'ext 0x90030000+1MB' @('-d', '0483:a291', '-a', '0', '-s', '0x90030000:0x100000', '-U', $f) $f 0x100000)
for ($i = 1; $i -le $Runs; $i++) {
    $f = Join-Path $out "$Label-sram-$i.bin"
    [void](Time-It "sram 0x24000000+0x37000 #$i" @('-d', '0483:a291', '-a', '1', '-s', '0x24000000:0x37000', '-U', $f) $f 0x37000)
}
Get-Content $res
