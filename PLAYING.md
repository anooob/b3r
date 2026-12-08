# Playing b3 (Bayonetta 3 on PC)

b3 runs Bayonetta 3 natively on Windows. It contains **no game**: you need your own copy of the game and the keys of your own Nintendo Switch. Setup turns your copy into a PC program on your PC, which takes a few minutes once.

## What you need

- **Windows 10 or 11, 64-bit.**
- **A graphics card with a current Vulkan driver** (Vulkan 1.1 or newer; NVIDIA, AMD or Intel). Tested so far only on an NVIDIA RTX 3080 Ti.
- **A 64-bit CPU with SSE4.1** (any Intel or AMD CPU from the last 15 years). Setup uses every core; tested on an 8-core Ryzen 7 7700X.
- **About 1.5 GB of free disk space** in the b3 folder, besides the game file itself (which is read where it is, not copied).
- **Your dump of Bayonetta 3**: the base game, **version 1.0.0** (title ID 01004A4010FEA000), as an **NSP** file. A cartridge dump converted from XCI to NSP works. Not supported: XCI files (convert them to NSP), NSZ, updates, DLC, and other versions of the game.
- **`prod.keys` from your own Switch** (dumped with Lockpick_RCM). It must contain `header_key` and `master_key_0a` (or `key_area_key_application_0a`). The default place is `C:\Users\<you>\.switch\prod.keys`; b3 finds it there by itself. Keys are read where they are and never copied or shown.

## Install and set up

1. Unzip `b3port-<version>-win64.zip` into a folder you can write to, such as `C:\Games\b3`. **Not** `Program Files`: b3 keeps everything it creates in its own folder.
2. Start **`b3launcher.exe`**.
3. Choose the **game file** (Browse..., or drag the NSP onto the window or onto `b3launcher.exe`). Check `prod.keys`. Each one is checked at once: green means fine, red says what is wrong.
4. Click **Set up**. It checks and decrypts the game code, translates it and compiles it for your PC: about 3.5 minutes on 8 cores, longer on fewer. **Cancel** stops it; the next Set up goes on from where it was.
5. When it is done, the launcher shows the settings. Click **Play**.

Later starts go straight to the settings. **Keep the game file and `prod.keys` where they were**: the game reads its data from the game file while you play. If you move one, the launcher asks where it is now and fixes that in a second.

## Settings and controls

The launcher sets the display mode (window, borderless or fullscreen), the monitor, the render resolution (0.5x to 4x), anti-aliasing, the scaling filter, asynchronous shaders (on: no stutter when something is drawn for the first time, but it may be missing for a moment) and the frame rate limit (60 fps like the Switch, up to 240 or unlimited; your monitor's refresh rate also limits it). The game runs at the same speed at any frame rate, and keeps its speed when the frame rate drops, down to 15 fps. **Save** keeps them; **Play** uses them. In the game, **F11** or **Alt+Enter** switches between a window and fullscreen.

**Controllers:** Xbox, PlayStation, Switch Pro and most other gamepads, over USB or Bluetooth. Buttons go by position, not by label: the bottom button (Xbox A, PlayStation Cross) is the Switch's B.

**Keyboard** (while the game window has the focus):

| | |
|---|---|
| Move / camera | W A S D / I J K L |
| A, B, X, Y | Enter, Space, F, G |
| L, R, ZL, ZR | Q, E, 1, 3 |
| Stick clicks | R (left), T (right) |
| D-pad | arrow keys |
| + / - | Esc / Tab |

## Before you play: graphics are still experimental

b3 draws the game with graphics code from an emulator, adapted for this port. It is new and not widely tested. Once, on the developer's PC, a graphics driver fault forced a restart of the whole PC. The cause was never found, and it has not happened again since. Still: **save your work in other programs before playing**, and keep your graphics driver up to date. If the screen freezes or goes black, close the game with Alt+F4 or Task Manager.

## Where things are

Everything b3 creates is in the `data` folder inside the b3 folder:

| | |
|---|---|
| Saves | `data\userdata\save\` (back this folder up to keep your progress) |
| Settings | `data\port\settings.ini` |
| Game log | `data\port\b3port.log` (the **Log** button in the launcher); empty unless **Logging** is on or the game crashed |
| Setup log | `data\setup.log` (the **Log** button on the setup screen) |
| Shader cache | `data\userdata\gpu\shader\` (makes later starts smoother; safe to delete) |
| Generated game code | `data\analysis`, `data\exefs`, `data\port\gen`, `data\port\game-obj` and `bin\b3game.dll` |

The generated game code is made from **your** copy of the game: don't share it, just as you wouldn't share the game.

**Update b3:** unzip the new version over the old folder and keep `data`. If the new version builds the game code differently, the launcher says so and Set up builds it again in one click; your saves and settings stay.

**Uninstall:** delete the b3 folder. b3 writes nothing anywhere else (your graphics driver keeps its own shader cache, as it does for every game).

## If something goes wrong

- **Setup says the game file is not supported:** it must be the base game 1.0.0 as an NSP; the message says what the file is instead (an update, DLC, another version or another game).
- **Setup says something about prod.keys:** the message names the missing or wrong key. Dump the keys again from your Switch.
- **Setup or the game fails:** the message points to the log. The **Log** buttons open it; include it when you report a problem.
- **The game misbehaves without crashing:** turn on **Logging** in the launcher (Troubleshooting), play until it happens again, and include `data\port\b3port.log` and `data\userdata\gpu\log\eden_log.txt` in your report. Turn it off again afterwards: writing logs can cause small stutters.

b3 is free software under the GNU GPL version 3 (`LICENSE.txt`); the third-party components and their licenses are listed in `THIRD_PARTY_NOTICES.md`, and `SOURCE.md` says where to get the source code.
