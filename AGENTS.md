# Pellic Project Instructions

## Project Overview

- **Target**: Lightweight, modern Windows screenshot tool with a fast capture → gallery → quick-edit workflow.
- **Tech Stack**: Native C++20, Win32 API, GDI+ (on-demand), DWM, OLE Drag & Drop, MSVC x64 (VS 2022 BuildTools), CMake + Ninja.
- **Key Non-Functional Constraint**: Average idle resident RAM usage must stay **under 10 MB** (both Private Working Set and Working Set). Never load Direct3D/GPU driver UMDs or retain large bitmaps / UI windows while idle in the tray.
- **README**: `README.md` (English, default) and `README.ja.md` (full Japanese) are switched by the links at their top; update both together.
- **UI Policy**: Clean, dark modern Windows 11 styling. Avoid unnecessary secondary labels, taglines, or permanent explanatory text; let layout, spacing, clear icons, and concise action labels communicate.

- **Element snapping** (`src/core/element_probe.*`, `element_snap.*`): UI Automation runs only in the short-lived `Pellic.exe --element-probe` helper started by the capture overlay; the tray must never create `CUIAutomation` itself (UIAutomationCore.dll does not unload and costs ~14 MB). `tests/bench_memory.ps1` audits it.
- **Recording** runs only in the short-lived `Pellic.exe --record-session=...` child (`src/recorder/`, library `pellic_recorder`, delay-loaded Media Foundation / D3D11 / DXGI). Never call recorder code from the tray, and never let the tray load `mfplat`, `d3d*`, `dxgi` or GPU drivers; `tests/bench_memory.ps1` audits this. Hotkeys are configurable (`src/core/hotkeys.*`, settings.ini `hotkey_*`); recordings go to `Videos\Pellic`. `tests/test_record.cpp` records for real and skips with `PELLIC_CI=1` or without an input desktop (`PELLIC_FORCE_REC_TESTS=1` forces it).

## Build & Test Commands

Run inside a VS 2022 Developer Command Prompt / `vcvars64.bat` environment:

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Every object is made to depend on every header (`OBJECT_DEPENDS` in `CMakeLists.txt`, checked by the `pellic_build_deps` test) because Ninja's `/showIncludes` header tracking breaks when CMake stored a wrongly decoded prefix; stale objects then disagree about class layouts and corrupt memory (the first-screenshot crash). Release builds also write `build\Pellic.pdb` (never packaged) to map WER fault offsets. After pulling on a machine that built with an older tree, delete the build directory once.

## Architecture Reference

See `docs/architecture.md` for module boundaries, shared headers, and memory lifecycle rules.

- Product data lives in `Pictures\Pellic` and `%LOCALAPPDATA%\Pellic` (settings.ini, thumbs). Portable mode (a `portable` file next to `Pellic.exe`) moves settings.ini and thumbs to `<exe dir>\data`; `src/core/portable.*` owns that rule and tests inject the exe dir. `src/core/migration.*` owns the one-time move from the previous product name; keep legacy names inside that unit and its tests.

## Microsoft Store (MSIX) build

- `scripts/package-msix.ps1` (Windows SDK `makeappx.exe` / `makepri.exe`) builds the unsigned `dist/Pellic-<x.y.z>.0.msix` from `packaging/msix/AppxManifest.xml.in` and `packaging/msix/Assets` (regenerate with `scripts/generate-msix-assets.ps1`). The Store signs it; CI does not build it. Never install, register or sideload the package or create certificates without the user asking.
- Packaged mode (`IsPackagedApp()` in `src/core/package_identity.*`) turns off portable mode and the legacy-name migration, routes autostart to the manifest StartupTask through the `--startup-task=` helper child (WinRT stays out of the tray: delay-loaded, helper only), and never elevates (no `allowElevation`, no execution alias: Store policy 10.6.3 rejected it; `capture_elevated_apps` is ignored and the settings window has no elevation row). Its shortcuts with a modifier are also registered with `RegisterHotKey` so they work over elevated windows. Keep new code behind that one call and keep the manifest identity and `TaskId` in step with `kStartupTaskId` (a test checks it). Details: `docs/architecture.md` section 8.
- `PRIVACY.md` is the Store privacy policy: update it whenever stored data, folders or network behaviour change.

## Versioning, Installer & CI

- The version is `project(Pellic VERSION x.y.z)` in `CMakeLists.txt` (single source). `-DPELLIC_BUILD_NUMBER=<n>` adds the fourth component; `resources/app.rc.in` is configured into the build directory.
- `scripts/package.ps1` builds `Pellic-Portable-<ver>.zip` and, when Inno Setup is present, `Pellic-Setup-<ver>.exe` from `installer/pellic.iss`. Keep the installer's Run value name and window class in step with `AutostartRunValueName()` and the coordinator window class.
- `.github/workflows/build.yml` builds, tests (`PELLIC_CI=1`) and packages on push to `main`, then publishes a GitHub Release. Only `GITHUB_TOKEN` and the official actions plus `ilammy/msvc-dev-cmd` are used. Tests that need a live desktop skip through `tests/ci_env.h`.
