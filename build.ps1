param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Debug",
    [switch]$Test,
    [switch]$Clean,
    [switch]$Werror
)

$ErrorActionPreference = "Stop"

$Root = $PSScriptRoot
$BuildDir = Join-Path $Root "build/$($Config.ToLower())"

if ($Clean -and (Test-Path $BuildDir)) {
    Remove-Item -Recurse -Force $BuildDir
}

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw "CMake was not found in PATH. Install CMake and a C11 compiler (GCC, Clang, or MSVC)."
}

$ConfigureArgs = @(
    "-S", $Root,
    "-B", $BuildDir,
    "-DCMAKE_BUILD_TYPE=$Config"
)

if (Get-Command ninja -ErrorAction SilentlyContinue) {
    $ConfigureArgs += @("-G", "Ninja")
}

if ($Werror) {
    $ConfigureArgs += "-DOC_WARNINGS_AS_ERRORS=ON"
}

& cmake @ConfigureArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& cmake --build $BuildDir --config $Config
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ($Test) {
    & ctest --test-dir $BuildDir -C $Config --output-on-failure
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
