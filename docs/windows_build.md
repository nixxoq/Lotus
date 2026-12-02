# Native Windows build

The Windows target is the Lotus client and its Rust FFI, built with x64 MSVC. The server remains Linux-only. WSL runs the Linux build; `tools/build.bat` now initializes MSVC and invokes the native PowerShell build driver.

## Current status

The Windows client implements Win32 handle-pinned vault/recovery storage (`windows_file.hpp`, `atomic_file_windows.cpp`, `vault_windows.cpp`, `attachment_sync.cpp`), DPAPI credential storage (`credential_store_windows.cpp`), per-user `lotus://join` registry activation + single-instance IPC, portable ZIP vs installed storage paths (`app_paths.cpp`), and unified Inno Setup / portable ZIP packaging. Native Windows 11 clean-VM execution and cross-platform Live Share verification against a Linux server remain required gates before closing W5.

## Pinned build environment

`tools/windows-toolchain.json` records the shared Windows build baseline:

- Windows 11 x64 release target; native compilation CI uses Windows Server 2022 runners, not a substitute for the later Windows 11 release checks.
- Visual Studio 2022 x64 C++ tools, family 14.44, and Windows SDK 10.0.26100.0. The exact installed compiler patch is printed in build logs.
- Qt 6.10.2 `win64_msvc2022_64`, with `qtwebsockets`, `qtsvg` and `qtwebengine`. This public paired SDK was verified through the Qt repository; release packaging must review its SDK/security baseline separately. Qt 6.12 introduced separately versioned WebEngine releases, so do not mix an arbitrary Core kit with WebEngine binaries. [Qt release changes](https://www.qt.io/blog/qt-webengine-will-release-separate), [Qt Windows configurations](https://doc.qt.io/qt-6.10/windows.html).
- Rust 1.99.0, target `x86_64-pc-windows-msvc`. [Rust target support](https://doc.rust-lang.org/rustc/platform-support/windows-msvc.html).
- vcpkg commit `9eec002df1cd109f8f104cd966a763daf9751489`, libyaml 0.2.5 port 5, triplet `x64-windows-static-md`. `vcpkg.json` pins both baseline and package version. Windows links its exported `yaml` CMake target; Linux retains pkg-config.
- CMake 3.23+ and Ninja on PATH. Use a Git checkout so local build scripts are not marked as downloaded unsigned scripts.

## Build from a clean command prompt

Install the tools above and check out vcpkg at the pinned commit. Set the kit locations and Rust toolchain for the current shell:

```bat
set LOTUS_QT_ROOT=C:\Qt\6.10.2\msvc2022_64
set VCPKG_ROOT=C:\src\vcpkg
set RUSTUP_TOOLCHAIN=1.99.0
rustup toolchain install 1.99.0 --profile minimal --target x86_64-pc-windows-msvc
call tools\build.bat -Configuration Release -Test
```

The batch driver finds VS 2022 through vswhere and selects x64, SDK 10.0.26100.0 and toolset 14.44. An existing developer shell must already match these settings. `tools/build.ps1 -CheckOnly` validates the environment without configuring or building. `-SkipFetch` requires the locked Rust dependencies to be cached. `-Configuration Debug` selects the Debug CMake preset and Cargo debug profile; Debug must be verified separately from Release on Windows.

The corresponding direct commands, from a matching x64 developer shell, are:

```powershell
cargo fetch --locked --manifest-path shared/ffi/Cargo.toml --target x86_64-pc-windows-msvc
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release --parallel 2
ctest --preset windows-x64-release
```

The executable is `build/windows-x64-release/client/Lotus.exe`. It needs the Qt SDK DLL/plugin paths in this developer environment. An executable copied from CI is not the installer or self-contained ZIP planned in W4.

## Rust artifacts and test boundaries

Cargo output is isolated in each CMake build tree under `cargo/<target>/<profile>`. The build selects `lotus_core.lib` for MSVC and `liblotus_core.a` for Linux, and links native system libraries explicitly. The C++/Qt FFI test checks ABI version, Unicode text and replica update transfer. [Rust static-library linkage](https://doc.rust-lang.org/reference/linkage.html#link-staticlib).

Windows configures no server build target and no Linux server/demo subprocess fixtures. It builds the portable parser/preview/transport tests, the native FFI test and the Windows storage tests. Unix syscall wrapping remains Linux-only. Skipping Unix fixtures is not evidence of equivalent Windows recovery coverage. Cross-platform Live Share tests against a separately managed Linux server remain W5.

The storage tests use disposable local NTFS paths. They cover reserved names, legacy metadata, no-replace publication, retained old handles, sharing failures, replay over missing/newer targets, moves and archive review. Prepared journal states are not physical power-loss tests. ACL inheritance, case-only rename, adversarial races and SQLite connection-lifetime protection remain W2 gates.

## Packaging (W4)

Run `tools\package_windows.ps1 -Configuration Release` from a Windows developer shell after `tools\build.bat -Configuration Release` to produce both artifacts from one staged payload under `build\windows-x64-release\dist\`:

- `Lotus-0.1.0-windows-x64-setup.exe` (Inno Setup per-user installer installing to `%LOCALAPPDATA%\Programs\Lotus`, registering `HKCU\Software\Classes\lotus`, and storing data in `%LOCALAPPDATA%\Lotus`; uninstall removes the app and URI handler while leaving user vaults and data intact).
- `Lotus-0.1.0-windows-x64-portable.zip` (includes `lotus.portable`, storing credentials, `personal-vaults`, and portable GeoGebra assets under `LotusData\` beside `Lotus.exe`; DPAPI credentials remain bound to the current Windows user).

## Verification

`.github/workflows/build.yml` runs native Windows/MSVC builds, test suites, Windows packaging/URI smoke checks, and Linux regressions with read-only repository permissions. Native Windows 11 clean-VM execution and cross-platform Live Share against a Linux server must be recorded in `docs/implementation_plan.md` before closing W5.
