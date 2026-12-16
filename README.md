# QuadSplit

QuadSplit divides one large monitor into several independent monitors on Windows 11. A 48-inch 4K display can become four 1080p screens, or two screens above one ultrawide, and Windows treats each section as a real monitor.

![The "2 on top, 1 wide below" layout on a 3840x2160 display: a video and Discord on the two top screens, a game on the wide screen below](docs/layout-2-plus-1.jpg)

*The "2 on top, 1 wide below" layout on a 3840x2160 display.*

## Why QuadSplit

Window managers such as FancyZones divide a screen into zones for window placement, but Windows still sees one monitor. Maximized and fullscreen apps fill the entire panel.

QuadSplit creates separate monitors instead. Each section has its own:

- maximize and fullscreen behavior, for video players, presentations and games;
- window snapping;
- taskbar;
- resolution and scale settings.

## Features

- **Flexible layouts.** Grids such as 2x2, 3x1 and 4x2, plus mixed layouts with screens of different sizes.
- **One-click switching.** A tray menu changes the layout or turns split mode off. Your normal monitor layout comes back when you turn it off.
- **Multi-monitor aware.** Choose which physical display to split. Other displays keep working normally.
- **Low overhead.** Only the pixels that changed are copied. The result goes straight to the display without an extra composition pass.
- **Responsive pointer.** QuadSplit draws the mouse pointer itself, right before each frame.

## Requirements

- Windows 11. Version 24H2 or later is recommended for the lowest overhead.
- A display whose resolution divides evenly by the chosen layout. For example, 3840x2160 supports 2x2 at 1920x1080 per screen, or 3x1 at 1280x2160.
- Administrator rights. Enabling and disabling the virtual display driver requires them.

## Installation

1. Download `QuadSplit-<version>.zip` from the [Releases](../../releases) page and extract it to a permanent folder, such as `C:\Tools\QuadSplit`.
2. Run `QuadSplit.exe` and approve the administrator prompt.
3. On first run, accept the offer to install the bundled Virtual Display Driver.

QuadSplit is not code-signed, so Windows may report an unknown publisher. The bundled driver is signed.

Install at the PC itself rather than over Remote Desktop. Adding monitors can interrupt a remote session.

## Usage

Run `QuadSplit.exe`. It enables the virtual monitors, arranges them, and adds an icon to the notification area. The tray menu contains:

| Menu item | Description |
|---|---|
| **Layout** | Grid layouts, listed as screens across by screens down, with the per-screen resolution. Layouts that don't divide the display evenly are unavailable. Two mixed layouts, "2 on top, 1 wide below" and "1 wide on top, 2 below", combine two standard screens with one wide screen. |
| **Display on** | The physical display to split, when more than one is connected. |
| **Turn off (gaming mode)** | Removes the virtual monitors and restores your original layout and main display. |

Press **Ctrl+Alt+Q** to turn split mode off at any time. Settings are saved in `QuadSplit.ini` next to the executable.

The largest screen in a layout becomes the main display. When all screens are the same size, the top-left screen is used.

Windows chooses a default scale for each virtual monitor. To change it, open **Settings > System > Display**. Windows remembers the setting.

### Command line

| Command | Action |
|---|---|
| `QuadSplit.exe --grid 3x1` | Saves a grid layout (3 across, 1 down) and starts. |
| `QuadSplit.exe --grid 2+1` | Saves the "2 on top, 1 wide below" layout and starts. Use `1+2` for the reverse. |
| `QuadSplit.exe off` | Turns off a running instance. |
| `QuadSplit.exe --list` | Lists connected monitors. |
| `QuadSplit.exe --selftest` | Checks the graphics setup and layout calculations without changing anything. |
| `QuadSplit.exe --install-driver` | Installs the bundled driver. |
| `QuadSplit.exe --uninstall-driver` | Removes the driver. |

### Uninstalling

Turn split mode off, run `QuadSplit.exe --uninstall-driver`, then delete the folder.

## How it works

1. The open-source [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) adds virtual monitors to Windows. QuadSplit configures their count, resolution and refresh rate.
2. QuadSplit arranges the virtual monitors where the physical display used to be, and moves the physical display aside.
3. It captures each virtual monitor with Windows Graphics Capture and copies only the areas that changed onto a fullscreen window on the physical display, pixel for pixel.
4. Turning it off disables the driver, and Windows restores the original layout.

## Known limitations

- **Latency.** Split mode adds a small amount of display delay. It is suitable for desktop work and casual games. Use gaming mode for competitive play, HDR or variable refresh rate.
- **No HDR or G-Sync** on split screens.
- **Secure screens are not visible.** Administrator (UAC) prompts, Ctrl+Alt+Del, and the lock and sign-in screens appear on a secure desktop that applications cannot capture. Turn split mode off before running anything that requires administrator approval.
- **Animated pointers**, such as the busy indicator, show a single frame.
- **OLED burn-in.** Several always-visible taskbars increase burn-in risk. Consider auto-hiding the taskbar on some screens.

## Building from source

Requirements: Visual Studio 2022 or later with the **Desktop development with C++** workload, and Windows SDK 10.0.26100 or later.

- `build.cmd` builds `QuadSplit.exe`.
- `package.ps1` builds the release zip. It downloads the pinned driver release and verifies its hash and signature.

Pushing a version tag triggers a GitHub Actions workflow that builds and publishes the release:

```
git tag v1.2.0
git push origin v1.2.0
```

## License

QuadSplit is released under the MIT License. See [LICENSE](LICENSE).

Release packages include the [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver), a separate project distributed under its own MIT License (`driver\LICENSE.txt`).
