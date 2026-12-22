# cursorblur

Real motion blur for the Windows mouse cursor. One C file, no dependencies. Turns itself off in games.

At rest you see the normal Windows cursor, untouched. While the mouse moves, that cursor is hidden and drawn averaged over its recent path, the way a camera shutter (or a monitor without gaps between refreshes) would show it.

## How it works

- **One continuous blur.** Every frame is the sum of the cursor along its recent path, weighted by a shutter curve and added up in linear light. The curve is built so that the frames of a steady movement leave perfectly even light at any refresh rate: no ghost copies, no pulsing.
- **One frame per refresh, on every monitor.** Each monitor has its own thread, paced by its own vblank, presenting through a DirectComposition swap chain. Mixed refresh rates (350 + 170 + 120 Hz) are fine.
- **No hooks.** The cursor is polled about every 0.5 ms, and only while it moves. At rest the program sleeps until Windows reports a movement.
- **True inversion.** Cursors that invert what's under them, like the text I-beam, really do it, also while blurred.
- **Out of the way.** Nothing is drawn at rest. The effect turns off in full-screen apps, when a window locks the mouse inside it, and over system panels it cannot draw above (Start, search, notifications, quick settings).
- If the program is killed, Windows brings the cursor back on the next mouse movement (or, while something captures the screen, the next time its shape changes).

## Build

```
gcc -O2 -s -mwindows cursorblur.c -o cursorblur.exe -ld3d11 -ldxgi -ldcomp -ldwmapi -lgdi32 -luser32
```

Needs mingw-w64 to build, and Windows 10 or later with Direct3D 11 to run.

## Use

Run `cursorblur.exe`. Quit with **Ctrl+Alt+Shift+Q**. To start it with Windows, put it in `shell:startup`.

Run like that, it can't draw above the Start menu, notifications and other system panels: Windows keeps those above every normal window, so over them you get the plain cursor. To blur there too, install it with:

```
powershell -ExecutionPolicy Bypass -File install.ps1
```

That asks for administrator rights, copies the program to Program Files and signs it with a certificate created on the spot, which is what Windows requires to let a program draw above the system (UIAccess). Only your PC trusts that certificate, and its private key is destroyed right after signing. `install.ps1 -Uninstall` undoes everything.

## Tune

At the top of `cursorblur.c`: `TAIL_MS` (how long the blur is), `GAIN` (how bright a fast cursor looks) and `SMOOTH_MS` (path smoothing).

## Limits

- The drawn cursor runs about 6 ms plus one or two refreshes behind the real one. Clicks are not affected.
- Tested at 100% display scaling and in SDR.
