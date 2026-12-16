# QuadSplit

Split one big monitor into several real virtual monitors on Windows 11. A 4K 48" screen becomes four 1080p 24" screens, and Windows treats each one as its own monitor. Maximize, snapping, per-monitor taskbars, fullscreen video and presentations all work per section, not just per window zone.

Tools like FancyZones or DisplayFusion monitor splitting only divide the screen for window placement. Fullscreen apps still fill the whole panel. QuadSplit gives Windows actual separate monitors.

## How it works

1. The open-source [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) (MIT) adds virtual monitors to Windows.
2. QuadSplit sets the driver to the right count and resolution, and arranges the virtual monitors in a grid that takes the physical monitor's place.
3. It captures the virtual monitors and draws them 1:1, pixel for pixel, on a fullscreen window over the physical monitor. It draws the mouse pointer itself, right before each frame, so the pointer stays responsive.
4. Turning it off disables the driver, and Windows restores your normal monitor layout.

## Requirements

- Windows 11 (24H2 or later recommended).
- A physical monitor whose resolution divides evenly by the layout. For example, 3840x2160 gives 2x2 at 1920x1080, or 3x1 at 1280x2160.
- Admin rights. Turning the driver on and off needs them, so Windows asks for approval when QuadSplit starts.

## Install

1. Download the driver-only zip from the [Virtual Display Driver releases](https://github.com/VirtualDrivers/Virtual-Display-Driver/releases) (for example `VirtualDisplayDriver-x64.Driver.Only.zip`) and extract it.
2. Create `C:\VirtualDisplayDriver\` and copy the zip's `vdd_settings.xml` into it. QuadSplit edits this file for you later. If you have more than one GPU, set `<gpu><friendlyname>` in it to the GPU that drives your monitor.
3. Install the driver: Device Manager > Action > Add legacy hardware > Next > "Install the hardware that I manually select" > Display adapters > Have Disk > pick `MttVDD.inf` > "Virtual Display Driver".
4. Build QuadSplit (see below), or use a release build if one is published.

Install drivers at the PC itself, not over Remote Desktop. Adding monitors can disrupt a remote session.

## Use

Run `QuadSplit.exe`. It turns on the virtual monitors, arranges them, and adds a tray icon near the clock. The tray menu has:

- **Layout**: screens across by screens down, such as "2 across × 2 down" or "3 across × 1 down", with each screen's resolution shown. Layouts that don't divide your screen evenly are grayed out.
- **Display on**: which physical monitor shows the grid, if you have more than one. Other monitors keep working normally.
- **Turn off (gaming mode)**: removes the virtual monitors and restores your normal layout.

Ctrl+Alt+Q also turns it off. Your choices are saved in `QuadSplit.ini` next to the exe.

Command line options:

- `QuadSplit.exe --grid 3x1` saves a layout (3 screens across, 1 down) and starts.
- `QuadSplit.exe off` turns off a running instance.
- `QuadSplit.exe --list` lists monitors.
- `QuadSplit.exe --selftest` checks the drawing setup and layout math without changing anything.

Windows picks a scale (100%, 125%...) for each virtual monitor by itself. Set it once in Settings > Display and Windows remembers it.

## Build

Needs Visual Studio 2022 or later with the C++ desktop workload and a Windows 11 SDK. Run `build.cmd`. If your Visual Studio is installed elsewhere, edit the `vcvars64.bat` path in it.

## Limits

- Adds about one frame of display delay. That's fine for work, not for games, so turn it off before gaming.
- Window contents can trail the mouse pointer slightly while you drag them.
- No HDR in split mode.
- Animated pointers, like the busy spinner, show a single frame.
- OLED panels: several always-visible taskbars raise burn-in risk. Consider auto-hiding some of them.

## License

MIT. See [LICENSE](LICENSE). The Virtual Display Driver is a separate project under its own MIT license.
