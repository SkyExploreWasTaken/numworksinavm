# Compiles emu\peripherals\**\*.cs into one assembly with a fixed name
# (emu\peripherals\bin\N0120Peripherals.dll), using the Roslyn compiler that ships with
# portable Renode. Renode's own `include @x.cs` gives each compilation a random assembly
# name, so snapshots ("power off" state) could not be loaded in a later Renode process.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$renodeDir = Join-Path $root 'tools\renode\renode_1.17.1-portable'
$srcDir = Join-Path $PSScriptRoot 'peripherals'
$outDir = Join-Path $srcDir 'bin'
$out = Join-Path $outDir 'N0120Peripherals.dll'
New-Item -ItemType Directory -Force $outDir | Out-Null

$sources = Get-ChildItem $srcDir -Filter *.cs -Recurse | Where-Object { $_.FullName -notlike "$outDir*" }
if ((Test-Path $out) -and -not ($sources | Where-Object { $_.LastWriteTime -gt (Get-Item $out).LastWriteTime })) {
    Copy-Item $out (Join-Path $renodeDir 'N0120Peripherals.dll') -Force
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
$fs = [IO.File]::Create($out)
try { $result = $comp.Emit($fs) } finally { $fs.Dispose() }
if (-not $result.Success) {
    Remove-Item $out -ErrorAction SilentlyContinue
    $result.Diagnostics | Where-Object { $_.Severity -eq [Microsoft.CodeAnalysis.DiagnosticSeverity]::Error } | Select-Object -First 30 | ForEach-Object { Write-Host $_.ToString() }
    throw "Compilation failed"
}
# Renode picks up extra assemblies from its own folder at start-up (there is no monitor command to load one).
Copy-Item $out (Join-Path $renodeDir 'N0120Peripherals.dll') -Force
Write-Host "Built $out (copied into the Renode folder)"
