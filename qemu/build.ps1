# Builds qemu/bin/qemu-system-arm.exe using the portable MSYS2 UCRT64 toolchain.
param([switch]$Reconfigure, [switch]$Clean)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$msysBash = Join-Path $root 'tools\msys64\usr\bin\bash.exe'
$qemuSrc = Join-Path $root 'tools\qemu-src'
$qemuBuild = Join-Path $root 'tools\qemu-build'
$hwDir = Join-Path $PSScriptRoot 'hw'
$binDir = Join-Path $PSScriptRoot 'bin'

if (-not (Test-Path $msysBash)) { throw "MSYS2 not found at $msysBash. Run qemu\setup_toolchain.ps1 first." }
if (-not (Test-Path $qemuSrc)) { throw "QEMU source not found at $qemuSrc." }

# 1. Sync qemu/hw/*.{c,h} into tools/qemu-src/hw/arm/
$armDir = Join-Path $qemuSrc 'hw\arm'
$sources = Get-ChildItem $hwDir -File | Where-Object { $_.Extension -in '.c', '.h' }
$cFiles = @($sources | Where-Object { $_.Extension -eq '.c' } | Sort-Object Name | ForEach-Object { "'$($_.Name)'" })
foreach ($f in $sources) {
    $dst = Join-Path $armDir $f.Name
    $need = -not (Test-Path $dst) -or ((Get-FileHash $f.FullName).Hash -ne (Get-FileHash $dst).Hash)
    if ($need) {
        Copy-Item $f.FullName $dst -Force
        Write-Host "Synced $($f.Name) -> hw/arm/"
    }
}

# 2. Patch hw/arm/meson.build and hw/arm/Kconfig idempotently
$mesonFile = Join-Path $armDir 'meson.build'
$mesonText = [IO.File]::ReadAllText($mesonFile)
$mesonLine = "arm_common_ss.add(when: 'CONFIG_N0120', if_true: files(" + ($cFiles -join ', ') + "))"
$mesonMarker = "# N0120_QEMU_BEGIN"
if ($mesonText -match "(?s)$mesonMarker.*?# N0120_QEMU_END") {
    $newMeson = [regex]::Replace($mesonText, "(?s)$mesonMarker.*?# N0120_QEMU_END", "$mesonMarker`n$mesonLine`n# N0120_QEMU_END")
} else {
    $newMeson = $mesonText.TrimEnd() + "`n`n$mesonMarker`n$mesonLine`n# N0120_QEMU_END`n"
}
if ($newMeson -ne $mesonText) {
    [IO.File]::WriteAllText($mesonFile, $newMeson, [Text.UTF8Encoding]::new($false))
    Write-Host "Updated hw/arm/meson.build"
}

$kconfigFile = Join-Path $armDir 'Kconfig'
$kconfigText = [IO.File]::ReadAllText($kconfigFile)
if ($kconfigText -notmatch '(?m)^config N0120\b') {
    $kconfigBlock = @"

config N0120
    bool
    default y
    depends on TCG && ARM
    select ARM_V7M
"@
    [IO.File]::WriteAllText($kconfigFile, $kconfigText.TrimEnd() + "`n" + $kconfigBlock.TrimStart("`r", "`n") + "`n", [Text.UTF8Encoding]::new($false))
    Write-Host "Updated hw/arm/Kconfig"
}

# 3. Configure and build in portable MSYS2 UCRT64
if ($Clean -and (Test-Path $qemuBuild)) {
    Remove-Item $qemuBuild -Recurse -Force
}

$srcPosix = '/' + ($qemuSrc -replace '\\', '/' -replace ':', '').ToLower()
$bldPosix = '/' + ($qemuBuild -replace '\\', '/' -replace ':', '').ToLower()
# Ensure drive letter is lowercase /c/...
$srcPosix = ($qemuSrc -replace '^([A-Za-z]):', { '/' + $_.Groups[1].Value.ToLower() }) -replace '\\', '/'
$bldPosix = ($qemuBuild -replace '^([A-Za-z]):', { '/' + $_.Groups[1].Value.ToLower() }) -replace '\\', '/'

$env:MSYSTEM = 'UCRT64'
$env:CHERE_INVOKING = '1'

$reconfFlag = if ($Reconfigure) { '1' } else { '0' }
$bashCmd = @"
set -euo pipefail
mkdir -p "$bldPosix"
cd "$bldPosix"
if [ ! -f build.ninja ] || [ "$reconfFlag" = "1" ]; then
    "$srcPosix/configure" --target-list=arm-softmmu --disable-docs --disable-werror --enable-sdl
fi
ninja qemu-system-arm.exe
"@

& $msysBash -lc $bashCmd
if ($LASTEXITCODE -ne 0) { throw "QEMU build failed (exit $LASTEXITCODE)" }

# 4. Copy qemu-system-arm.exe and UCRT64 runtime DLLs to qemu/bin/
New-Item -ItemType Directory -Force $binDir | Out-Null
$exeSrc = Join-Path $qemuBuild 'qemu-system-arm.exe'
Copy-Item $exeSrc (Join-Path $binDir 'qemu-system-arm.exe') -Force

$ucrtBin = Join-Path $root 'tools\msys64\ucrt64\bin'
$dllList = & $msysBash -lc ('ldd "' + $bldPosix + '/qemu-system-arm.exe" | awk ''/\/ucrt64\/bin\// {print $3}''')
foreach ($dllPosix in $dllList) {
    $name = Split-Path -Leaf $dllPosix
    $srcDll = Join-Path $ucrtBin $name
    if (Test-Path $srcDll) {
        Copy-Item $srcDll (Join-Path $binDir $name) -Force
    }
}
# sdl2-compat (SDL2.dll) dynamically loads SDL3.dll at runtime (not listed by ldd).
$sdl3 = Join-Path $ucrtBin 'SDL3.dll'
if (Test-Path $sdl3) { Copy-Item $sdl3 (Join-Path $binDir 'SDL3.dll') -Force }
Write-Host "Built and staged $binDir\qemu-system-arm.exe"
