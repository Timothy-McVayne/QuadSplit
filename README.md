# QuadSplit

Split one big monitor into several real virtual monitors on Windows 11. A 4K 48" screen becomes four 1080p 24" screens, and Windows treats each one as its own monitor. Maximize, snapping, per-monitor taskbars, fullscreen video and presentations all work per section, not just per window zone.

Tools like FancyZones or DisplayFusion monitor splitting only divide the screen for window placement. Fullscreen apps still fill the whole panel. QuadSplit gives Windows actual separate monitors.

## How it works

1. The open-source [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) (MIT) adds virtual monitors to Windows.
2. QuadSplit sets the driver to the right count and resolution, and arranges the virtual monitors in a grid that takes the physical monitor's place. The largest screen becomes the main display (the top-left one when all are the same size).
3. It captures the virtual monitors and draws them 1:1, pixel for pixel, on a fullscreen window over the physical monitor. It draws the mouse pointer itself, right before each frame, so the pointer stays responsive.
4. Turning it off disables the driver, and Windows restores your normal monitor layout.

## Requirements

- Windows 11 (24H2 or later recommended).
- A physical monitor whose resolution divides evenly by the layout. For example, 3840x2160 gives 2x2 at 1920x1080, or 3x1 at 1280x2160.
- Admin rights. Turning the driver on and off needs them, so Windows asks for approval when QuadSplit starts.

## Install

1. Download `QuadSplit-<version>.zip` from this repository's [Releases](../../releases) page and extract it anywhere, for example `C:\Tools\QuadSplit`.
2. Run `QuadSplit.exe` and approve the admin prompt.
3. The first time, QuadSplit offers to install the bundled Virtual Display Driver. Say yes. It also picks the right GPU on PCs with more than one.

That's it. Windows may warn that the app is from an unknown publisher, because QuadSplit is not code-signed. The bundled driver itself is signed.

Install at the PC itself, not over Remote Desktop. Adding monitors can disrupt a remote session.

To remove everything: choose Turn off, then run `QuadSplit.exe --uninstall-driver` and delete the folder.
## Use

Run `QuadSplit.exe`. It turns on the virtual monitors, arranges them, and adds a tray icon near the clock. The tray menu has:

- **Layout**: screens across by screens down, such as "2 across × 2 down" or "3 across × 1 down", with each screen's resolution shown. Layouts that don't divide your screen evenly are grayed out. Two mixed layouts have screens of different sizes: "2 on top, 1 wide below" (two 1920x1080 over one 3840x1080 on a 3840x2160 panel) and "1 wide on top, 2 below".
- **Display on**: which physical monitor shows the grid, if you have more than one. Other monitors keep working normally.
- **Turn off (gaming mode)**: removes the virtual monitors and restores your normal layout.

Ctrl+Alt+Q also turns it off. Your choices are saved in `QuadSplit.ini` next to the exe.

Command line options:

- `QuadSplit.exe --grid 3x1` saves a layout (3 screens across, 1 down) and starts. `--grid 2+1` and `--grid 1+2` select the two mixed layouts.
- `QuadSplit.exe off` turns off a running instance.
- `QuadSplit.exe --list` lists monitors.
- `QuadSplit.exe --selftest` checks the drawing setup and layout math without changing anything.
- `QuadSplit.exe --install-driver` and `--uninstall-driver` install or remove the bundled driver.

Windows picks a scale (100%, 125%...) for each virtual monitor by itself. Set it once in Settings > Display and Windows remembers it.

## Build (developers only)

Needs Visual Studio 2022 or later with the C++ desktop workload and a Windows 11 SDK. `build.cmd` builds `QuadSplit.exe`. `package.ps1` builds it and makes the release zip, downloading the pinned driver release and checking its hash and signature.

To publish a release, push a version tag. GitHub Actions builds and uploads the zip:

```
git tag v1.0.0
git push origin v1.0.0
```

## Limits

- Adds about one frame of display delay. That's fine for work, not for games, so turn it off before gaming.
- Window contents can trail the mouse pointer slightly while you drag them.
- No HDR in split mode.
- Admin (UAC) prompts, Ctrl+Alt+Del, and the lock and sign-in screens don't show in split mode. Windows draws them on a secure desktop that no app can capture. Turn split mode off (Ctrl+Alt+Q) before running something that asks for admin rights.
- Animated pointers, like the busy spinner, show a single frame.
- OLED panels: several always-visible taskbars raise burn-in risk. Consider auto-hiding some of them.

## License

MIT. See [LICENSE](LICENSE). Release zips bundle the [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver), a separate project under its own MIT license (included as `driver\LICENSE.txt`).
