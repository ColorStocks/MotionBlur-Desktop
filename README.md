<p align="center"><img src="assets/icon.png" width="128" alt="MotionMouse icon"></p>

# MotionMouse

Real-time motion blur for your Windows mouse pointer or your whole primary screen, controlled from an animated, clickable terminal UI. Single C++ file.

## Modes
- **MotionMouse**: blurred trail behind the pointer.
- **MotionMonitor**: directional motion blur on the primary screen, based on per-region motion estimation, plus the pointer trail.

## Build
Requires Windows 10 2004 or newer and MinGW-w64 (for example via MSYS2). Run `build.bat`, then `MotionMouse.exe`.

## Controls
| Input | Action |
|---|---|
| Click / drag / wheel | buttons and sliders |
| Arrows | select and adjust |
| 1-4 | presets: Soft, Cinema, Game, Extreme |
| M | switch mode |
| Space, Ctrl+Alt+M (global) | effect on/off |
| Q / Esc | close the panel (stays in the tray) |

Settings are saved automatically to `%APPDATA%\MotionMouse\config.ini`. Press `S` or click **Save current** to store up to 12 named configs.

## Tray
MotionMouse keeps running in the system tray (`^`). Right-click the icon to exit completely or to start it with Windows.

## Recording and streaming
The mouse trail shows up when you capture your **whole screen** (OBS Display Capture or Discord screen share). The full-screen MotionMonitor blur is not recorded.

## Notes
- Use a terminal window of at least 80x34 (Windows Terminal recommended).
- Games should run in borderless mode; exclusive fullscreen may hide the effect.
- MotionMonitor adds some latency, and some anti-cheat systems may object to overlays.

## License
MIT
