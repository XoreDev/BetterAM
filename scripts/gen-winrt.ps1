param(
    [string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) "build\winrt-gen"),
    [string]$WinAppSdkVersion = "1.6.250205002"
)

$ErrorActionPreference = "Stop"

$cppwinrt = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Filter "cppwinrt.exe" -Recurse |
    Where-Object { $_.FullName -match '\\x64\\cppwinrt\.exe$' } |
    Sort-Object FullName -Descending |
    Select-Object -First 1 -ExpandProperty FullName

$sdkVer = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\References" -Directory |
    Sort-Object Name -Descending |
    Select-Object -First 1 -ExpandProperty Name

if (-not $cppwinrt -or -not $sdkVer) {
    throw "Windows SDK cppwinrt.exe or SDK version not found."
}

$winmdFiles = @()
$pkg = Get-AppxPackage -Name "*AppleMusic*" -ErrorAction SilentlyContinue | Select-Object -First 1
if ($pkg -and (Test-Path $pkg.InstallLocation)) {
    Write-Output "Using WinUI 3 metadata from installed Apple Music MSIX ($($pkg.Version))..."
    $winmdFiles = Get-ChildItem -Path $pkg.InstallLocation -Filter "Microsoft.*.winmd" -File |
        Select-Object -ExpandProperty FullName
}

if ($winmdFiles.Count -eq 0) {
    Write-Output "Apple Music MSIX not present; fetching Microsoft.WindowsAppSDK $WinAppSdkVersion + WebView2 metadata from NuGet..."
    $nugetDir = Join-Path (Split-Path -Parent $PSScriptRoot) "build\winappsdk-nuget"
    $nupkgZip = Join-Path $nugetDir "Microsoft.WindowsAppSDK.$WinAppSdkVersion.zip"
    $extractDir = Join-Path $nugetDir "extracted"
    $wv2Ver = "1.0.2903.40"
    $wv2Zip = Join-Path $nugetDir "Microsoft.Web.WebView2.$wv2Ver.zip"
    $wv2Dir = Join-Path $nugetDir "webview2"
    New-Item -ItemType Directory -Path $nugetDir -Force | Out-Null
    if (-not (Test-Path $extractDir)) {
        Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/Microsoft.WindowsAppSDK/$WinAppSdkVersion" -OutFile $nupkgZip -UseBasicParsing
        Expand-Archive -LiteralPath $nupkgZip -DestinationPath $extractDir -Force
    }
    if (-not (Test-Path $wv2Dir)) {
        Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/$wv2Ver" -OutFile $wv2Zip -UseBasicParsing
        Expand-Archive -LiteralPath $wv2Zip -DestinationPath $wv2Dir -Force
    }
    $winmdFiles = @(
        Get-ChildItem -Path $extractDir -Filter "Microsoft.*.winmd" -Recurse -File
        Get-ChildItem -Path $wv2Dir -Filter "Microsoft.Web.WebView2.Core.winmd" -Recurse -File
    ) | Sort-Object Name -Unique | Select-Object -ExpandProperty FullName
    if ($winmdFiles.Count -eq 0) {
        throw "Failed to locate Microsoft.*.winmd inside Microsoft.WindowsAppSDK NuGet package."
    }
}

New-Item -ItemType Directory -Path $OutDir -Force | Out-Null

$argsList = @("-input", $sdkVer)
foreach ($wm in $winmdFiles) {
    $argsList += @("-input", $wm)
}
$argsList += @(
    "-include", "Microsoft.UI.Xaml",
    "-include", "Microsoft.UI.Dispatching",
    "-include", "Microsoft.UI.Composition",
    "-include", "Microsoft.UI.Windowing",
    "-include", "Microsoft.UI.Text",
    "-include", "Windows.UI",
    "-include", "Windows.Foundation",
    "-output", $OutDir
)

& $cppwinrt @argsList
if ($LASTEXITCODE -ne 0) {
    throw "cppwinrt.exe failed with exit code $LASTEXITCODE"
}
Write-Output "Generated WinUI 3 C++/WinRT headers in $OutDir"
