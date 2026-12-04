[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [string]$Version = '0.1.0',
    [string]$OutDir = '',
    [string]$GeoGebraDir = '',
    [switch]$SkipInstaller
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if ($env:OS -ne 'Windows_NT') {
    throw 'tools/package_windows.ps1 must run natively on Windows.'
}

$projectRoot = Split-Path -Parent $PSScriptRoot
$presetName = 'windows-x64-' + $Configuration.ToLowerInvariant()
$buildRoot = Join-Path $projectRoot ("build/" + $presetName)
$exePath = Join-Path $buildRoot 'client/Lotus.exe'
if (-not (Test-Path $exePath)) {
    throw "Built Lotus.exe not found at $exePath. Run tools/build.bat first."
}

if (-not $env:LOTUS_QT_ROOT -and $env:QT_ROOT_DIR) {
    $env:LOTUS_QT_ROOT = $env:QT_ROOT_DIR
}
if (-not $env:LOTUS_QT_ROOT -or -not (Test-Path (Join-Path $env:LOTUS_QT_ROOT 'bin/windeployqt.exe'))) {
    throw 'Set LOTUS_QT_ROOT to the Qt MSVC 2022 x64 kit containing bin/windeployqt.exe.'
}

$windeployqt = Join-Path $env:LOTUS_QT_ROOT 'bin/windeployqt.exe'
$qtBin = Join-Path $env:LOTUS_QT_ROOT 'bin'

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $buildRoot 'dist'
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$stageDir = Join-Path $buildRoot 'stage'
if (Test-Path $stageDir) {
    Remove-Item -Recurse -Force $stageDir
}
New-Item -ItemType Directory -Force -Path $stageDir | Out-Null

$stagedExe = Join-Path $stageDir 'Lotus.exe'
Copy-Item -Force $exePath $stagedExe

# Copy third-party DLLs before windeployqt so transitive Qt dependencies (e.g. Qt6Xml for JKQtPlotter) are also deployed.
$stagedExtraDlls = @()
$jkqtOutDir = Join-Path $buildRoot '_deps/jkqtplotter-build/output'
if (-not (Test-Path $jkqtOutDir)) {
    throw "JKQtPlotter output directory missing at $jkqtOutDir"
}
$jkqtDlls = @(Get-ChildItem -Path $jkqtOutDir -Filter 'JKQT*.dll')
if ($jkqtDlls.Count -lt 2) {
    throw "Expected JKQTCommon6 and JKQTMathText6 DLLs in $jkqtOutDir"
}
foreach ($dll in $jkqtDlls) {
    $dest = Join-Path $stageDir $dll.Name
    Copy-Item -Force $dll.FullName $dest
    $stagedExtraDlls += $dest
}

# Copy dynamic libyaml runtime if present (static-md triplet embeds libyaml directly).
$vcpkgBin = Join-Path $projectRoot 'vcpkg_installed/x64-windows-static-md/bin'
if (Test-Path $vcpkgBin) {
    Get-ChildItem -Path $vcpkgBin -Filter '*.dll' -ErrorAction SilentlyContinue | ForEach-Object {
        $dest = Join-Path $stageDir $_.Name
        Copy-Item -Force $_.FullName $dest
        $stagedExtraDlls += $dest
    }
}

$deployMode = if ($Configuration -eq 'Debug') { '--debug' } else { '--release' }
$originalPath = $env:PATH
$env:PATH = $qtBin + ';' + $originalPath
try {
    & $windeployqt $deployMode --compiler-runtime --no-system-d3d-compiler --dir $stageDir $stagedExe
    if ($LASTEXITCODE -ne 0) {
        throw "windeployqt failed for Lotus.exe with exit code $LASTEXITCODE"
    }
    foreach ($dllPath in $stagedExtraDlls) {
        & $windeployqt $deployMode --no-compiler-runtime --no-system-d3d-compiler --dir $stageDir $dllPath
        if ($LASTEXITCODE -ne 0) {
            throw "windeployqt failed for $dllPath with exit code $LASTEXITCODE"
        }
    }
} finally {
    $env:PATH = $originalPath
}

# Copy VC++ runtime DLLs alongside executable if windeployqt placed vc_redist*.exe or if CRT DLLs exist in VC redist.
if ($env:VCToolsRedistDir) {
    $crtDir = Join-Path $env:VCToolsRedistDir 'x64/Microsoft.VC143.CRT'
    if (Test-Path $crtDir) {
        Get-ChildItem -Path $crtDir -Filter '*.dll' | ForEach-Object {
            Copy-Item -Force $_.FullName (Join-Path $stageDir $_.Name)
        }
    }
}

# Bundle offline GeoGebra assets if available.
$ggbCandidates = @()
if (-not [string]::IsNullOrWhiteSpace($GeoGebraDir)) { $ggbCandidates += $GeoGebraDir }
if (-not [string]::IsNullOrWhiteSpace($env:LOTUS_GEOGEBRA_DIR)) { $ggbCandidates += $env:LOTUS_GEOGEBRA_DIR }
$ggbCandidates += Join-Path $env:LOCALAPPDATA 'Lotus/geogebra'
$ggbCandidates += Join-Path $projectRoot 'geogebra'
foreach ($candidate in $ggbCandidates) {
    if ($candidate -and ((Test-Path (Join-Path $candidate 'deployggb.js')) -or (Test-Path (Join-Path $candidate 'GeoGebra/deployggb.js')))) {
        $destGgb = Join-Path $stageDir 'geogebra'
        Copy-Item -Recurse -Force $candidate $destGgb
        break
    }
}

# Stage license files.
$licensesDir = Join-Path $stageDir 'LICENSES'
New-Item -ItemType Directory -Force -Path $licensesDir | Out-Null
$jkqtLicense = Join-Path $buildRoot '_deps/jkqtplotter-src/LICENSE'
if (Test-Path $jkqtLicense) {
    Copy-Item -Force $jkqtLicense (Join-Path $licensesDir 'JKQtPlotter-LICENSE.txt')
}
$yamlCopyright = Join-Path $projectRoot 'vcpkg_installed/x64-windows-static-md/share/libyaml/copyright'
if (Test-Path $yamlCopyright) {
    Copy-Item -Force $yamlCopyright (Join-Path $licensesDir 'libyaml-LICENSE.txt')
}
$qtLicenses = Join-Path $env:LOTUS_QT_ROOT 'Licenses'
if (Test-Path $qtLicenses) {
    Copy-Item -Recurse -Force $qtLicenses (Join-Path $licensesDir 'Qt')
}

# Verify required staged payload before creating ZIP and installer.
$qtSuffix = if ($Configuration -eq 'Debug') { 'd' } else { '' }
$requiredFiles = @(
    'Lotus.exe',
    "Qt6Core$qtSuffix.dll",
    "Qt6Widgets$qtSuffix.dll",
    "Qt6Xml$qtSuffix.dll",
    "platforms/qwindows$qtSuffix.dll",
    "sqldrivers/qsqlite$qtSuffix.dll",
    "QtWebEngineProcess$qtSuffix.exe",
    'resources/qtwebengine_resources.pak'
)
foreach ($rel in $requiredFiles) {
    if (-not (Test-Path (Join-Path $stageDir $rel))) {
        throw "Staging verification failed: missing $rel in $stageDir"
    }
}
$tlsDlls = @(Get-ChildItem -Path (Join-Path $stageDir 'tls') -Filter '*.dll' -ErrorAction SilentlyContinue)
if ($tlsDlls.Count -eq 0) {
    throw "Staging verification failed: no Qt TLS plugin DLLs in $stageDir/tls"
}

# Create portable ZIP with lotus.portable marker so ZIP stores data beside Lotus.exe.
$zipStage = Join-Path $buildRoot 'stage-portable'
if (Test-Path $zipStage) { Remove-Item -Recurse -Force $zipStage }
Copy-Item -Recurse -Force $stageDir $zipStage
Set-Content -Path (Join-Path $zipStage 'lotus.portable') -Value 'portable' -Encoding ASCII
$zipPath = Join-Path $OutDir "Lotus-$Version-windows-x64-portable.zip"
if (Test-Path $zipPath) { Remove-Item -Force $zipPath }
Compress-Archive -Path (Join-Path $zipStage '*') -DestinationPath $zipPath -CompressionLevel Optimal
Write-Host "Created portable ZIP: $zipPath"

if (-not $SkipInstaller) {
    $isccPath = $null
    $isccCmd = Get-Command 'iscc.exe' -ErrorAction SilentlyContinue
    if ($isccCmd) {
        $isccPath = $isccCmd.Source
    } else {
        $defaultIscc = 'C:\Program Files (x86)\Inno Setup 6\ISCC.exe'
        if (Test-Path $defaultIscc) { $isccPath = $defaultIscc }
    }
    if (-not $isccPath) {
        throw 'Inno Setup compiler (ISCC.exe) not found. Install Inno Setup 6 or pass -SkipInstaller.'
    }
    $issPath = Join-Path $projectRoot 'client/packaging/lotus.iss'
    & $isccPath "/DAppVersion=$Version" "/DStageDir=$stageDir" "/DOutDir=$OutDir" $issPath
    if ($LASTEXITCODE -ne 0) {
        throw "Inno Setup compilation failed with exit code $LASTEXITCODE"
    }
    Write-Host "Created installer in: $OutDir"
}
