[CmdletBinding()]
param(
    [string]$Version = "1.0.0",
    [string]$BuildDir = "build/release",
    [string]$OutDir = "dist"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$BuildAbs = if ([System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $RepoRoot $BuildDir }
$OutAbs   = if ([System.IO.Path]::IsPathRooted($OutDir))   { $OutDir }   else { Join-Path $RepoRoot $OutDir }

$StageDir = Join-Path $OutAbs "staging"
$ZipName  = "BetterAM-$Version-win64.zip"
$ZipPath  = Join-Path $OutAbs $ZipName
$SumsPath = Join-Path $OutAbs "SHA256SUMS.txt"

if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

$RequiredBinaries = @(
    "betteram-host.exe",
    "betteram-runtime.dll",
    "betteram.exe",
    "betteram-setup.exe",
    "sqlite3.dll"
)

foreach ($bin in $RequiredBinaries) {
    $src = Join-Path $BuildAbs $bin
    if (-not (Test-Path $src)) {
        throw "Missing required release binary: $src (build Release x64 first)."
    }
    Copy-Item $src (Join-Path $StageDir $bin) -Force
}

$OptionalBinaries = @("onnxruntime.dll", "DirectML.dll")
foreach ($opt in $OptionalBinaries) {
    $src = Join-Path $BuildAbs $opt
    if (Test-Path $src) {
        Copy-Item $src (Join-Path $StageDir $opt) -Force
    }
}

foreach ($doc in @("LICENSE", "THIRD_PARTY_NOTICES.md", "README.md")) {
    $src = Join-Path $RepoRoot $doc
    if (Test-Path $src) {
        Copy-Item $src (Join-Path $StageDir $doc) -Force
    }
}

if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }
Compress-Archive -Path (Join-Path $StageDir "*") -DestinationPath $ZipPath -CompressionLevel Optimal

$Artifacts = @($ZipPath)

# If Inno Setup (ISCC.exe) is installed on this machine/runner, also produce BetterAMSetup-<Version>.exe
$IsccPath = $null
$IsccCmd = Get-Command "ISCC.exe" -ErrorAction SilentlyContinue
if ($IsccCmd) {
    $IsccPath = $IsccCmd.Source
} else {
    foreach ($cand in @(
        "C:\Program Files (x86)\Inno Setup 6\ISCC.exe",
        "C:\Program Files\Inno Setup 6\ISCC.exe",
        (Join-Path $env:LOCALAPPDATA "Programs\Inno Setup 6\ISCC.exe")
    )) {
        if ($cand -and (Test-Path $cand)) {
            $IsccPath = $cand
            break
        }
    }
}
if ($IsccPath) {
    $IssPath = Join-Path $RepoRoot "installer\BetterAM.iss"
    if (Test-Path $IssPath) {
        & $IsccPath "/DAppVersion=$Version" $IssPath
        if ($LASTEXITCODE -ne 0) {
            throw "Inno Setup compiler failed with exit code $LASTEXITCODE"
        }
        $ExePath = Join-Path $OutAbs "BetterAMSetup-$Version.exe"
        if (Test-Path $ExePath) {
            $Artifacts += $ExePath
        }
    }
}

$HashLines = @()
foreach ($art in $Artifacts) {
    $h = (Get-FileHash -Algorithm SHA256 -Path $art).Hash.ToLowerInvariant()
    $name = [System.IO.Path]::GetFileName($art)
    $HashLines += "$h  $name"
}
Set-Content -Path $SumsPath -Value ($HashLines -join "`n") -Encoding ascii

Write-Host "Packaged Better Apple Music v$Version release artifacts:"
foreach ($line in $HashLines) {
    Write-Host "  $line"
}
