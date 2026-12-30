# Builds the Fluent Display Windows client (run on Windows with VS 2022 Build Tools + CMake).
param(
    [string]$Configuration = "Release",
    [switch]$Test
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
$Client = Join-Path $Root "client\windows"

if (-not (Test-Path (Join-Path $Client "CMakeLists.txt"))) {
    Write-Error "client\windows\CMakeLists.txt not found. The Windows client is developed on the Windows laptop machine and synced into this repository."
}

Push-Location $Client
try {
    cmake -S . -B build -G "Visual Studio 17 2022" -A x64
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
    cmake --build build --config $Configuration --parallel
    if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
    if ($Test) {
        ctest --test-dir build -C $Configuration --output-on-failure
        if ($LASTEXITCODE -ne 0) { throw "ctest failed" }
    }
    Write-Host "Build complete: $(Join-Path $Client "build\$Configuration")"
} finally {
    Pop-Location
}
