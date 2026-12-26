param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Release",
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found; install Visual Studio 2022 Build Tools with C++ workload."
}

$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "Visual Studio C++ x64 toolset not found."
}

$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
$preset = if ($Config -eq "Debug") { "windows-msvc-debug" } else { "windows-msvc-release" }
$buildPreset = if ($Config -eq "Debug") { "debug" } else { "release" }
$repoRoot = Split-Path -Parent $PSScriptRoot

$cmd = "call `"$vcvars`" >nul && cmake --preset $preset && cmake --build --preset $buildPreset"
if (-not $SkipTests) {
    $cmd += " && ctest --preset $buildPreset --output-on-failure"
}

Push-Location $repoRoot
try {
    cmd /c $cmd
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
} finally {
    Pop-Location
}
