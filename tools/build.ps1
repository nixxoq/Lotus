[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [switch]$Test,
    [switch]$SkipFetch,
    [switch]$CheckOnly
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$projectRoot = Split-Path -Parent $PSScriptRoot
$toolchain = Get-Content (Join-Path $PSScriptRoot 'windows-toolchain.json') -Raw | ConvertFrom-Json
if ($env:OS -ne 'Windows_NT') { throw 'This script builds natively on Windows. Use tools/build.sh on Linux/WSL.' }
foreach ($command in @('cl.exe', 'cmake.exe', 'ninja.exe', 'rustup.exe', 'cargo.exe', 'rustc.exe')) {
    if (-not (Get-Command $command -ErrorAction SilentlyContinue)) { throw "Missing tool: $command. Run tools/build.bat from cmd.exe or use an x64 VS 2022 developer shell." }
}
if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64') { throw 'The MSVC developer environment must target x64.' }
if (-not $env:VCToolsVersion.StartsWith($toolchain.msvcToolset + '.')) { throw "MSVC toolset $($toolchain.msvcToolset) is required." }
if ($env:WindowsSDKVersion.TrimEnd('\') -ne $toolchain.windowsSdk) { throw "Windows SDK $($toolchain.windowsSdk) is required." }
if (-not $env:LOTUS_QT_ROOT -and $env:QT_ROOT_DIR) { $env:LOTUS_QT_ROOT = $env:QT_ROOT_DIR }
if (-not $env:LOTUS_QT_ROOT -or -not (Test-Path (Join-Path $env:LOTUS_QT_ROOT 'lib/cmake/Qt6/Qt6Config.cmake'))) {
    throw 'Set LOTUS_QT_ROOT to the Qt MSVC 2022 x64 kit directory.'
}
if (-not $env:VCPKG_ROOT -or -not (Test-Path (Join-Path $env:VCPKG_ROOT 'scripts/buildsystems/vcpkg.cmake'))) { throw 'Set VCPKG_ROOT to the pinned vcpkg checkout.' }
$vcpkgHead = (& git -C $env:VCPKG_ROOT rev-parse HEAD)
if ($LASTEXITCODE -ne 0 -or $vcpkgHead.Trim() -ne $toolchain.vcpkg) { throw 'VCPKG_ROOT does not match tools/windows-toolchain.json.' }
$qtVersion = (& (Join-Path $env:LOTUS_QT_ROOT 'bin/qmake.exe') -query QT_VERSION)
if ($LASTEXITCODE -ne 0 -or $qtVersion.Trim() -ne $toolchain.qt) { throw "Qt $($toolchain.qt) is required for this Windows preset." }
$rustVersion = (& rustc --version)
if ($LASTEXITCODE -ne 0 -or -not $rustVersion.StartsWith('rustc ' + $toolchain.rust + ' ')) { throw "Use Rust $($toolchain.rust) for this Windows preset." }
$installedTargets = (& rustup target list --installed)
if ($LASTEXITCODE -ne 0 -or $toolchain.rustTarget -notin $installedTargets) { throw "Install the Rust target: rustup target add $($toolchain.rustTarget)" }
$env:PATH = (Join-Path $env:LOTUS_QT_ROOT 'bin') + ';' + $env:PATH
Write-Host "Qt $qtVersion; $rustVersion; MSVC $env:VCToolsVersion; SDK $env:WindowsSDKVersion"
if ($CheckOnly) { return }
$preset = 'windows-x64-' + $Configuration.ToLowerInvariant()
Push-Location $projectRoot
try {
    if (-not $SkipFetch) {
        & cargo fetch --locked --manifest-path shared/ffi/Cargo.toml --target $toolchain.rustTarget
        if ($LASTEXITCODE -ne 0) { throw 'Fetching Rust FFI dependencies failed.' }
    }
    & cmake --preset $preset
    if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed.' }
    & cmake --build --preset $preset --parallel
    if ($LASTEXITCODE -ne 0) { throw 'CMake build failed.' }
    if ($Test) {
        $env:QT_QPA_PLATFORM = 'offscreen'
        $jkqtOutDir = Join-Path $projectRoot "build/$preset/_deps/jkqtplotter-build/output"
        if (Test-Path $jkqtOutDir) {
            $env:PATH = "$jkqtOutDir;$env:PATH"
        }
        & ctest --preset $preset --output-on-failure
        if ($LASTEXITCODE -ne 0) { throw 'Native Windows tests failed.' }
    }
} finally { Pop-Location }
