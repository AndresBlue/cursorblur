# cursorblur

Real motion blur for the Windows mouse cursor. One C file, no dependencies. Turns itself off in games.

At rest you see the normal Windows cursor, untouched. While the mouse moves, that cursor is hidden and drawn averaged over its recent path, the way a camera shutter (or a monitor without gaps between refreshes) would show it.

## How it works

- **One continuous blur.** Every frame is the sum of the cursor along its recent path, weighted by a shutter curve and added up in linear light. The curve is built so that the frames of a steady movement leave perfectly even light at any refresh rate: no ghost copies, no pulsing.
- **One frame per refresh, on every monitor.** Each monitor has its own thread, paced by its own vblank, presenting through a DirectComposition swap chain. Mixed refresh rates (350 + 170 + 120 Hz) are fine.
- **No hooks.** The cursor is polled about every 0.5 ms, and only while it moves. At rest the program sleeps until Windows reports a movement.
- **True inversion.** Cursors that invert what's under them, like the text I-beam, really do it, also while blurred.
- **Out of the way.** Nothing is drawn at rest. The effect turns off in full-screen apps, when a window locks the mouse inside it, and over system panels it cannot draw above (Start, search, notifications, quick settings).
- If the program fails or is killed, it starts again by itself. Meanwhile, Windows brings the cursor back on the next mouse movement (or, while something captures the screen, the next time its shape changes).

## Install

Download `CursorBlur-<version>-setup.exe` from [Releases](https://github.com/AndresBlue/cursorblur/releases) and run it. It needs 64-bit Windows 10 (1703 or later) or Windows 11, with Direct3D 11. There is also a portable zip: run `cursorblur.exe`, no installation needed.

The files aren't signed by a known publisher, so Windows may warn before running them: **More info**, then **Run anyway**.

Quit with **Ctrl+Alt+Shift+Q**. Uninstall it from Windows Settings, like any app.

### Over the Start menu and other system panels

Windows keeps the Start menu, notifications and other system panels above every normal window, so over them you get the plain cursor. The installer has an option, off by default, to blur there too.

Windows only lets signed programs do that (UIAccess). With the option on, the installer signs `cursorblur.exe` with a certificate created on the spot. Only your PC trusts that certificate, and its private key is destroyed right after signing. Uninstalling removes it.

## Build

```
gcc -O2 -s -mwindows cursorblur.c -o cursorblur.exe -ld3d11 -ldxgi -ldcomp -ldwmapi -lgdi32 -luser32
```

Needs mingw-w64. `package.ps1` also builds the installer and the zip, in `dist`; it needs [Inno Setup 6](https://jrsoftware.org/isinfo.php).

## Tune

At the top of `cursorblur.c`: `TAIL_MS` (how long the blur is), `GAIN` (how bright a fast cursor looks) and `SMOOTH_MS` (path smoothing).

## Limits

- The drawn cursor runs about 6 ms plus one or two refreshes behind the real one. Clicks are not affected.
- Tested at 100% display scaling and in SDR.

## License

Copyright 2026 AndresBlue. [Apache 2.0](LICENSE).
