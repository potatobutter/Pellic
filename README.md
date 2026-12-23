# Pellic

**English** | [日本語](README.ja.md)

A lightweight screenshot and screen-recording tool for Windows: press `PrintScreen`, drag, and the capture is saved, copied and waiting in a small gallery you can drag from. `Alt`+`PrintScreen` records the screen to MP4 or GIF. It sits in the tray using under 10 MB of RAM.

<p align="center">
  <img src="docs/screenshots/capture-overlay.png" alt="Capture overlay with a drag selection" width="720">
</p>
<p align="center">
  <img src="docs/screenshots/gallery.png" alt="Gallery" width="300">
  <img src="docs/screenshots/editor-annotations.png" alt="Editor with annotations" width="420">
</p>

All screenshots are generated from synthetic test content (see [Screenshots](#screenshots)).

## Features

- **Frozen capture.** `PrintScreen` freezes the whole desktop, so animations and pop-ups cannot move under the cursor. Hover to snap to a window or to a large region element under the cursor (a browser's page content area, a sidebar, a file list; over tabs or toolbars the whole window is highlighted, and the mouse wheel steps out through the window to the whole display and back down through nested regions, including smaller regions and individual controls below the large default highlight — buttons, edits, list and tab items, text and the like, which are never the default). Once you wheel to a size, moving the mouse keeps a similar size: crossing a gap highlights the surrounding element, and a same-sized sibling snaps in without more wheeling. Wheeling back to the default size clears it, and the chosen size is remembered across restarts too. After `PrintScreen` the overlay waits for the first element answer for the cursor point, so the first highlight is normally the element itself; if none arrives within 0.5 s (0.75 s while the helper is still working), the whole window is highlighted first and refined when the answer lands. The wheel does nothing until the first highlight. Snapping has three nested settings-window toggles, all on by default: "Snapping" (window snapping; off means no highlight at all and drag-select only), "Snap to regions" (element regions via the probe helper; off keeps window-level snapping with the wheel stepping window <-> display and no helper at all), and "Snap to small elements" (off stops the wheel at the large regions only, so buttons and other small parts are no longer reached). Hovering a taskbar on any display highlights that taskbar alone. Or drag a free rectangle with a live size label and a magnifier. Selection tracks the mouse at up to 300 fps. The guide lines (selection border and magnifier) are blue by default; the settings-window row "Guide line color" picks blue, the Windows accent colour (read at each capture), red, green, yellow, pink or white from one row of colour swatches.
- **Instant display capture.** `Ctrl`+`PrintScreen` captures the active display and `Ctrl`+`Shift`+`PrintScreen` captures all displays, with no overlay, saved and copied like any other capture.
- **Screen recording.** `Alt`+`PrintScreen` opens the same selection overlay, then a dashed frame with eight handles that you can still move and resize. A dark control bar (outside the region when there is room) offers a record button, the elapsed time, output size (source / 1080p / 720p / 480p), 15 / 30 / 60 fps, the video encoder (every hardware H.264 / HEVC encoder by name, or software), the format (MP4 H.264, MP4 HEVC when available, GIF), system audio and microphone (the chevron beside the microphone opens the device list and the sensitivity, 0 to 300 % in 25 % steps, default 100 %). The microphone icon fills from the bottom with the input level before and during a recording: it stays empty in silence and turns red when the sound clips. Press the same shortcut or the stop button to finish. The frame and bar never appear in the video. Recordings go to `Videos\Pellic`; `Ctrl`+`Alt`+`PrintScreen` and `Ctrl`+`Alt`+`Shift`+`PrintScreen` record the active display or all displays. Recording runs in a separate short-lived process, so the tray stays small.
- **Configurable shortcuts.** All six capture and recording shortcuts can be changed in the settings window; duplicates are refused and each has a reset button.
- **Save and paste.** After taking a screenshot, press `Ctrl+V` in a chat to paste the image or in a File Explorer folder to copy the saved file there. Pellic saves screenshots in `Pictures\Pellic` as JPG by default, or as PNG with "Save as lossless PNG" enabled. Leave the original file in place until you paste it into File Explorer.
- **Gallery.** A dark gallery docks to the bottom-right of the primary display after each capture (opening it automatically can be turned off in settings with "Show gallery after capture"). Select several images (`Ctrl` / `Shift`) and drag them straight into a browser, chat app, Explorer or Office. Images saved by the editor carry a small pencil badge. It hides itself after a configurable delay.
- **Quick editor.** Open any capture to crop, draw rectangles and ellipses (filled, outline or mosaic) to mark or hide details, and add text. Shapes and text stay movable and resizable until you save. Save a copy (in the format chosen in settings) or overwrite the original (kept in its own format, renamed with `_edit`; this cannot be undone); either way the editor closes and the gallery shows the result. Undo / redo, zoom and pan are built in.
- **Admin windows.** An optional setting lets Pellic capture over windows of elevated applications (not in the Microsoft Store build, which never runs elevated; see [Microsoft Store build](#microsoft-store-build)).
- **Multi-monitor.** Captures spanning monitors with different resolutions and vertical offsets are stitched correctly.
- **Light by design.** Idle resident memory stays under 10 MB (working set and private working set). Pure Win32 and GDI+, no Direct3D, no GPU drivers, no runtime to install. Per-monitor DPI aware.
- **Fully offline.** Pellic never connects to the network: no update checks, telemetry or crash reports. Captures and settings stay on your PC.

The interface is available in Japanese and English. The "Language" row in the settings window decides: "Auto" (the default) follows the display language of Windows — Japanese when that is Japanese, English otherwise — while "日本語" or "English" pins one language. A change applies at once, with no restart: the settings window, the gallery, the editor, the tray menu, tooltips and toasts switch over, an open gallery or editor included, and recordings started afterwards follow.

## Download

Get the latest build from the [Releases](../../releases) page:

- **`Pellic-Setup-<version>.exe`**: per-user installer (no administrator rights). Adds a Start Menu shortcut, can optionally start Pellic with Windows, and by default turns off Snipping Tool's Print Screen shortcut so the key reaches Pellic (uninstalling puts it back; Windows may need a sign-out to apply it).
- **`Pellic-Portable-<version>.zip`**: unzip anywhere and run `Pellic.exe`. Settings stay next to the executable (see [Portable mode](#portable-mode)).

A Microsoft Store (MSIX) build is built from the same sources (see [Microsoft Store build](#microsoft-store-build)). Requires 64-bit Windows 10 (2004) or 11.

## Usage

Pellic lives in the tray. Left-click the tray icon to show or hide the gallery; right-click for the menu (capture, open gallery, open save folder, open log folder, settings, about, exit).

### Capture

| Input | Action |
| --- | --- |
| `PrintScreen` | Start a capture |
| `Ctrl`+`PrintScreen` | Capture the active display instantly |
| `Ctrl`+`Shift`+`PrintScreen` | Capture all displays instantly |
| Click | Capture the highlighted window or element |
| Mouse wheel | Highlight the parent element (up, ending at the whole display) or the child (down) |
| Drag | Capture a rectangle |
| `Enter` / `Space` | Capture the monitor under the cursor |
| `Esc` / right-click | Cancel |

### Recording

| Input | Action |
| --- | --- |
| `Alt`+`PrintScreen` | Select a region, then set up and record it |
| `Ctrl`+`Alt`+`PrintScreen` | Record the active display |
| `Ctrl`+`Alt`+`Shift`+`PrintScreen` | Record all displays |
| Drag the dashed border / handles | Move / resize the region before recording starts |
| Record button, or the same shortcut again | Start / stop |
| `Esc` | Cancel before recording starts |

Recording startup and finalization each have a 30-second limit. Recording also stops if capture or encoding stalls for 15 seconds. A static screen can be recorded normally.

If a recording fails and leaves a file, choose **Yes** in the error dialog to locate it in File Explorer. After a timeout, check the most recent session folder in `Videos\Pellic\.pending`. Each folder contains a `receipt.txt` with the intended file name. Unfinished recordings stay out of the gallery and may not play.

The shortcuts above are the defaults. Change them in the settings window.

### Gallery

| Input | Action |
| --- | --- |
| Click, `Ctrl`+click, `Shift`+click | Select one / toggle / range |
| `Ctrl`+`A` | Select all |
| Drag | Drop the selected files into another app |
| Double-click, `Enter` | Open in the editor (videos and GIFs open in the default player) |
| `Ctrl`+`C` | Copy the selected image (videos are copied as files) |
| `Delete` | Move the selection to the Recycle Bin |
| `Esc` | Close the gallery |

### Editor

| Input | Action |
| --- | --- |
| `V` or `H` / `C` / `R` / `E` / `T` / `M` | View / crop / rectangle / ellipse / text / mosaic style (rectangle or ellipse) |
| Text tool: click, then `Enter` / `Shift`+`Enter` / `Esc` | Place text, then finish / new line / cancel |
| Double-click a text | Edit it again |
| `Shift` while dragging | Constrain to a square or circle |
| Click a shape, drag it / its handles | Move / resize it (right-click or `Esc` deselects) |
| `Delete` / `Backspace` | Delete the selected shape |
| Mouse wheel | Zoom |
| `Space`+drag, middle-drag | Pan |
| `0` / `Ctrl`+`0` | Fit to window |
| `Enter` / `Esc` | Apply / cancel the crop selection |
| `Ctrl`+`Z` / `Ctrl`+`Y` or `Ctrl`+`Shift`+`Z` | Undo / redo |
| `Ctrl`+`C` | Copy the edited image |
| `Ctrl`+`S` / `Ctrl`+`Shift`+`S` | Overwrite / save as copy |

## Data locations

| What | Standard install | Portable mode |
| --- | --- | --- |
| Captures | `Pictures\Pellic` | `Pictures\Pellic` |
| Recordings | `Videos\Pellic` | `Videos\Pellic` |
| Settings (`settings.ini`) | `%LOCALAPPDATA%\Pellic` | `data\` next to `Pellic.exe` |
| Thumbnail cache | `%LOCALAPPDATA%\Pellic\thumbs` | `data\thumbs` |
| Diagnostic log and crash dumps | `%LOCALAPPDATA%\Pellic\logs` | `data\logs` |

The log (`pellic.log`, about 2 MB at most) records start, exit and errors with error codes, never what you captured; a crash leaves a dump next to it (the latest five are kept). Nothing is sent anywhere: attach them to a bug report yourself if you like. The uninstaller never deletes captures or settings.

### Microsoft Store build

The MSIX package (`scripts\package-msix.ps1`, needs the Windows SDK) runs the same executable with package identity. Settings and thumbnails use the package's private copy of `%LOCALAPPDATA%\Pellic` (Windows redirects the writes), "Start with Windows" uses the app's Windows startup task (it appears under Settings > Apps > Startup and is respected if you switch it off there), and portable mode and the old-name migration do not apply. The Store build never runs elevated and has no "Capture over elevated apps" setting. Shortcuts with `Ctrl`, `Alt`, `Shift` or `Win` still work while an elevated app is in front; a single key such as plain `PrintScreen` does not, so assign a combination in the settings window if you need it there. See [PRIVACY.md](PRIVACY.md) for what Pellic stores (nothing leaves your PC).

### Portable mode

If a file named `portable` (no extension) exists next to `Pellic.exe`, Pellic keeps its settings and thumbnail cache in a `data` folder beside the executable. The portable zip ships with this file. Delete it to switch back to the standard profile. Captures still go to `Pictures\Pellic` and recordings to `Videos\Pellic`. "Start with Windows" still works and points at the current location of the executable.

## Build from source

Requirements: Visual Studio 2022 Build Tools (MSVC x64), CMake 3.22+, Ninja.

```powershell
cmd /c '"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" && cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ctest --test-dir build --output-on-failure'
```

This produces `build\Pellic.exe` (statically linked CRT). The version comes from `project(Pellic VERSION x.y.z)` in `CMakeLists.txt`; add `-DPELLIC_BUILD_NUMBER=<n>` to set the fourth component. To build the release files after a build, run `scripts\package.ps1 -BuildNumber <n>` (the installer needs [Inno Setup 6](https://jrsoftware.org/isinfo.php); without it only the zip is produced).

The Store package is built with `scripts\package-msix.ps1` (it builds Release, stages `Pellic.exe`, the manifest from `packaging\msix\AppxManifest.xml.in` and the logos in `packaging\msix\Assets`, and runs `makeappx.exe`); it writes an unsigned `dist\Pellic-<x.y.z>.0.msix` that the Store signs. `scripts\generate-msix-assets.ps1` regenerates the logos from `resources\icon.ico`.

Tests that need a real interactive desktop (live clipboard and window enumeration, timing thresholds) are skipped when `PELLIC_CI=1` is set or no input desktop is available.

### Screenshots

The UI test (`pellic_ui_tests`) renders each window with `PrintWindow` from generated content and writes PNGs to `build\e2e_screenshots` (override with `--screenshots-dir=<dir>`). The files in `docs/screenshots` come from there.

## License

MIT. See [LICENSE](LICENSE).

