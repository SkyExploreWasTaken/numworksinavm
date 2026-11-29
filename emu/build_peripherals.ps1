# Compiles emu\peripherals\**\*.cs into one assembly with a fixed name
# (emu\peripherals\bin\N0120Peripherals.dll), using the Roslyn compiler that ships with
# portable Renode. Renode's own `include @x.cs` gives each compilation a random assembly
# name, so snapshots ("power off" state) could not be loaded in a later Renode process.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$renodeDir = if ($env:RENODE_DIR) { $env:RENODE_DIR } else { Join-Path $root 'tools\renode\renode_1.17.1-portable' }
if (-not (Test-Path $renodeDir)) {
    throw "Renode directory not found: $renodeDir (set RENODE_DIR to override)"
}
$srcDir = Join-Path $PSScriptRoot 'peripherals'
$outDir = Join-Path $srcDir 'bin'
$out = Join-Path $outDir 'N0120Peripherals.dll'
$renodeDll = Join-Path $renodeDir 'N0120Peripherals.dll'
$stampFile = Join-Path $outDir 'N0120Peripherals.buildstamp'
New-Item -ItemType Directory -Force $outDir | Out-Null

function Copy-ToRenodeFolder([string]$srcPath, [string]$dstPath) {
    if (Test-Path $dstPath) {
        if ((Get-FileHash $srcPath -Algorithm SHA256).Hash -eq (Get-FileHash $dstPath -Algorithm SHA256).Hash) {
            return
        }
    }
    try {
        Copy-Item $srcPath $dstPath -Force
    } catch [System.IO.IOException] {
        throw "Cannot update '$dstPath' because it is locked (is renode.exe still running?). Close Renode and retry. ($($_.Exception.Message))"
    }
}

$sources = @(Get-ChildItem $srcDir -Filter *.cs -Recurse |
    Where-Object { $_.FullName -notlike "$outDir*" } |
    Sort-Object { $_.FullName.Substring($srcDir.Length + 1) })
if ($sources.Count -eq 0) {
    throw "No .cs peripheral sources found under $srcDir"
}

$stampLines = foreach ($s in $sources) {
    $rel = $s.FullName.Substring($srcDir.Length + 1) -replace '\\', '/'
    "$rel|$($s.LastWriteTimeUtc.Ticks)|$($s.Length)"
}
$stamp = ($stampLines -join "`n") + "`n"

if ((Test-Path $out) -and (Test-Path $stampFile) -and ([IO.File]::ReadAllText($stampFile) -eq $stamp)) {
    Copy-ToRenodeFolder $out $renodeDll
    Write-Host "N0120Peripherals.dll is up to date"
    return
}

Add-Type -Path (Join-Path $renodeDir 'System.Collections.Immutable.dll') -ErrorAction SilentlyContinue
Add-Type -Path (Join-Path $renodeDir 'Microsoft.CodeAnalysis.dll')
Add-Type -Path (Join-Path $renodeDir 'Microsoft.CodeAnalysis.CSharp.dll')

$parseOpts = New-Object Microsoft.CodeAnalysis.CSharp.CSharpParseOptions([Microsoft.CodeAnalysis.CSharp.LanguageVersion]::Latest)
$trees = New-Object 'System.Collections.Generic.List[Microsoft.CodeAnalysis.SyntaxTree]'
foreach ($s in $sources) {
    $trees.Add([Microsoft.CodeAnalysis.CSharp.CSharpSyntaxTree]::ParseText([IO.File]::ReadAllText($s.FullName), $parseOpts, $s.FullName))
}
# Reference every managed assembly shipped with Renode (framework + Renode + plugins),
# except our own output (copied there).
$refs = New-Object 'System.Collections.Generic.List[Microsoft.CodeAnalysis.MetadataReference]'
foreach ($dll in Get-ChildItem $renodeDir -Filter *.dll) {
    if ($dll.Name -eq 'N0120Peripherals.dll') { continue }
    try {
        [void][Reflection.AssemblyName]::GetAssemblyName($dll.FullName)
        $refs.Add([Microsoft.CodeAnalysis.MetadataReference]::CreateFromFile($dll.FullName))
    } catch { }  # native DLL, skip
}
$opts = New-Object Microsoft.CodeAnalysis.CSharp.CSharpCompilationOptions([Microsoft.CodeAnalysis.OutputKind]::DynamicallyLinkedLibrary)
$opts = $opts.WithOptimizationLevel([Microsoft.CodeAnalysis.OptimizationLevel]::Release).WithNullableContextOptions([Microsoft.CodeAnalysis.NullableContextOptions]::Disable)
$comp = [Microsoft.CodeAnalysis.CSharp.CSharpCompilation]::Create('N0120Peripherals', $trees, $refs, $opts)

$tmpOut = Join-Path $outDir ("N0120Peripherals.{0}.tmp.dll" -f $PID)
try {
    $fs = [IO.File]::Create($tmpOut)
    try { $result = $comp.Emit($fs) } finally { $fs.Dispose() }

    $warnings = @($result.Diagnostics | Where-Object { $_.Severity -eq [Microsoft.CodeAnalysis.DiagnosticSeverity]::Warning })
    foreach ($w in $warnings | Select-Object -First 30) {
        Write-Warning $w.ToString()
    }

    if (-not $result.Success) {
        $result.Diagnostics | Where-Object { $_.Severity -eq [Microsoft.CodeAnalysis.DiagnosticSeverity]::Error } | Select-Object -First 30 | ForEach-Object { Write-Host $_.ToString() }
        throw "Compilation failed"
    }

    try {
        Move-Item -Path $tmpOut -Destination $out -Force
    } catch [System.IO.IOException] {
        throw "Cannot replace '$out' because it is locked (is renode.exe still running?). Close Renode and retry. ($($_.Exception.Message))"
    }

    # Renode picks up extra assemblies from its own folder at start-up (there is no monitor command to load one).
    Copy-ToRenodeFolder $out $renodeDll
    [IO.File]::WriteAllText($stampFile, $stamp, [Text.UTF8Encoding]::new($false))
    Write-Host "Built $out (copied into the Renode folder)"
} finally {
    if (Test-Path $tmpOut) { Remove-Item $tmpOut -Force -ErrorAction SilentlyContinue }
}
