<#
.SYNOPSIS
    Bootstraps a portable, project-local MSYS2 UCRT64 toolchain in tools/msys64/.
.DESCRIPTION
    Downloads the MSYS2 base archive (if not already extracted), extracts it into
    tools/msys64/, initializes MSYS2, installs the UCRT64 QEMU build packages,
    and verifies the installed tools inside MSYSTEM=UCRT64.
#>
[CmdletBinding()]
param(
    [switch]$Force
)

$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
$ToolsDir = Join-Path $RepoRoot 'tools'
$MsysRoot = Join-Path $ToolsDir 'msys64'
$BashExe = Join-Path $MsysRoot 'usr\bin\bash.exe'
$ArchivePath = Join-Path $ToolsDir 'msys2-base.tar.xz'
$MsysUrl = 'https://github.com/msys2/msys2-installer/releases/download/nightly-x86_64/msys2-base-x86_64-latest.tar.xz'

$Packages = @(
    'mingw-w64-ucrt-x86_64-gcc'
    'mingw-w64-ucrt-x86_64-meson'
    'mingw-w64-ucrt-x86_64-ninja'
    'mingw-w64-ucrt-x86_64-pkgconf'
    'mingw-w64-ucrt-x86_64-glib2'
    'mingw-w64-ucrt-x86_64-pixman'
    'mingw-w64-ucrt-x86_64-SDL2'
    'mingw-w64-ucrt-x86_64-python'
    'mingw-w64-ucrt-x86_64-python-pip'
    'mingw-w64-ucrt-x86_64-dtc'
    'git'
    'diffutils'
    'make'
)

function Invoke-Ucrt64Bash {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Command
    )
    $prevMsystem = $env:MSYSTEM
    $prevChere = $env:CHERE_INVOKING
    try {
        $env:MSYSTEM = 'UCRT64'
        $env:CHERE_INVOKING = '1'
        & $BashExe -lc $Command
        if ($LASTEXITCODE -ne 0) {
            throw "MSYS2 bash command failed with exit code ${LASTEXITCODE}: $Command"
        }
    }
    finally {
        $env:MSYSTEM = $prevMsystem
        $env:CHERE_INVOKING = $prevChere
    }
}

if (-not (Test-Path $ToolsDir)) {
    New-Item -ItemType Directory -Path $ToolsDir -Force | Out-Null
}

if ($Force -and (Test-Path $MsysRoot)) {
    Write-Host "Removing existing MSYS2 directory: $MsysRoot"
    Remove-Item -Recurse -Force $MsysRoot
}

if (-not (Test-Path $BashExe)) {
    if (-not (Test-Path $ArchivePath)) {
        Write-Host "Downloading MSYS2 base archive to $ArchivePath..."
        & curl.exe -L --fail --retry 3 -o $ArchivePath $MsysUrl
        if ($LASTEXITCODE -ne 0) {
            throw "curl.exe failed with exit code $LASTEXITCODE"
        }
    }

    Write-Host "Extracting $ArchivePath into $ToolsDir..."
    & tar -xf $ArchivePath -C $ToolsDir
    if ($LASTEXITCODE -ne 0) {
        throw "tar extraction failed with exit code $LASTEXITCODE"
    }

    Remove-Item -Force $ArchivePath
    if (-not (Test-Path $BashExe)) {
        throw "Expected MSYS2 bash not found after extraction: $BashExe"
    }

    Write-Host 'Initializing MSYS2 environment...'
    Invoke-Ucrt64Bash 'exit'
}
else {
    Write-Host "MSYS2 already present at $MsysRoot"
}

Write-Host 'Synchronizing package databases and installing UCRT64 QEMU build packages...'
$pkgList = $Packages -join ' '
Invoke-Ucrt64Bash "pacman -Sy --noconfirm && pacman -S --needed --noconfirm $pkgList"

Write-Host 'Verifying UCRT64 toolchain...'
Invoke-Ucrt64Bash 'gcc --version && meson --version && ninja --version && pkg-config --modversion glib-2.0 pixman-1 sdl2'

Write-Host 'Portable MSYS2 UCRT64 toolchain setup complete.'
