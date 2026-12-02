param(
    [string]$OcPath = "",
    [int]$Runs = 3
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
if (-not $OcPath) {
    $Rel = Join-Path $Root "build/release/oc.exe"
    $Dbg = Join-Path $Root "build/debug/oc.exe"
    if (Test-Path $Rel) { $OcPath = $Rel }
    elseif (Test-Path $Dbg) { $OcPath = $Dbg }
    else { throw "Could not find oc.exe. Build Octopus first (e.g. .\build.ps1 -Config Release)." }
}

$OutDir = Join-Path $Root "build/bench"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$Benchmarks = @("fib", "sum_slice", "collatz")
$HasGcc = [bool](Get-Command gcc -ErrorAction SilentlyContinue)
$HasClang = [bool](Get-Command clang -ErrorAction SilentlyContinue)

function Measure-CommandMs([scriptblock]$Action) {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    & $Action
    $sw.Stop()
    return [math]::Round($sw.Elapsed.TotalMilliseconds, 2)
}

function Run-One([string]$Label, [string]$Exe, [int]$Count) {
    $best = [double]::PositiveInfinity
    $code = 0
    for ($i = 0; $i -lt $Count; $i++) {
        $ms = Measure-CommandMs { & $Exe }
        $code = $LASTEXITCODE
        if ($ms -lt $best) { $best = $ms }
    }
    return @{ BestMs = $best; ExitCode = $code }
}

Write-Host "Octopus Benchmark Suite (best of $Runs runs)"
Write-Host ("{0,-12} {1,-12} {2,12} {3,12} {4,8}" -f "Benchmark", "Compiler", "Compile(ms)", "Run(ms)", "Exit")
Write-Host ("-" * 60)

foreach ($name in $Benchmarks) {
    $octSrc = Join-Path $PSScriptRoot "$name.oct"
    $cSrc   = Join-Path $PSScriptRoot "$name.c"
    $expectedExit = $null

    foreach ($opt in @("-O0", "-O1", "-O2")) {
        $exe = Join-Path $OutDir "${name}_oc_${opt}.exe"
        $compMs = Measure-CommandMs { & $OcPath $opt $octSrc -o $exe }
        if ($LASTEXITCODE -ne 0) { throw "oc $opt failed on $octSrc" }
        $res = Run-One "oc $opt" $exe $Runs
        if ($null -eq $expectedExit) { $expectedExit = $res.ExitCode }
        elseif ($res.ExitCode -ne $expectedExit) {
            throw "Exit code mismatch for $name (oc $opt): got $($res.ExitCode), expected $expectedExit"
        }
        Write-Host ("{0,-12} {1,-12} {2,12:F2} {3,12:F2} {4,8}" -f $name, "oc $opt", $compMs, $res.BestMs, $res.ExitCode)
    }

    if ($HasGcc) {
        $exe = Join-Path $OutDir "${name}_gcc_O2.exe"
        $compMs = Measure-CommandMs { & gcc -O2 $cSrc -o $exe }
        if ($LASTEXITCODE -ne 0) { throw "gcc -O2 failed on $cSrc" }
        $res = Run-One "gcc -O2" $exe $Runs
        if ($res.ExitCode -ne $expectedExit) {
            throw "Exit code mismatch for $name (gcc -O2): got $($res.ExitCode), expected $expectedExit"
        }
        Write-Host ("{0,-12} {1,-12} {2,12:F2} {3,12:F2} {4,8}" -f $name, "gcc -O2", $compMs, $res.BestMs, $res.ExitCode)
    }

    if ($HasClang) {
        $exe = Join-Path $OutDir "${name}_clang_O2.exe"
        $compMs = Measure-CommandMs { & clang -O2 $cSrc -o $exe }
        if ($LASTEXITCODE -ne 0) { throw "clang -O2 failed on $cSrc" }
        $res = Run-One "clang -O2" $exe $Runs
        if ($res.ExitCode -ne $expectedExit) {
            throw "Exit code mismatch for $name (clang -O2): got $($res.ExitCode), expected $expectedExit"
        }
        Write-Host ("{0,-12} {1,-12} {2,12:F2} {3,12:F2} {4,8}" -f $name, "clang -O2", $compMs, $res.BestMs, $res.ExitCode)
    }

    Write-Host ""
}
