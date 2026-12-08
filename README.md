# b3: static recompilation of Bayonetta 3 (bring your own dump)

This repository contains **no game content**: no code, assets, shaders, fonts or keys.
Everything game-derived is produced on the user's machine from their own dump and
lands in `work/`, which is git-ignored. `manifests/` contains only hashes used to
recognise a supported build.

**Just want to play?** Download a release and read [PLAYING.md](PLAYING.md) (it comes with the release as `README.txt`): what you need, setup, controls, and where saves and logs are. The rest of this file is for building and developing the port.

## Supported build

| Title | Title ID | Version | Program NCA SHA-256 |
|---|---|---|---|
| Bayonetta 3 | `01004A4010FEA000` | v0 (1.0.0) | `a6756c3a…87fe14` |

## Phase 1: verify and extract your dump

`b3setup` (C++, in `setup/`, built with the runtime into `work/port/build/`) does everything from the dump to the recompiler's inputs. It needs no Python and no hactool. Before the runtime is built it can also be built on its own: `cmake -S setup -B setup/build -G Ninja -DCMAKE_CXX_COMPILER=clang++`, then `cmake --build setup/build`.

Requirements:
- `prod.keys` dumped from **your own** console (e.g. with Lockpick_RCM). This build uses key generation 11, so the file must contain `header_key` and `master_key_0a` (or `key_area_key_application_0a`). The default place is `~/.switch/prod.keys`; `--keys FILE` picks another. The keys are read where they are, never copied, and no key value is printed. `b3setup keys [game.nsp]` checks the file: that the needed keys are there and complete, that `header_key` and `key_area_key_application_0a` agree with what they are derived from (when the file has the sources), and, given the game file, that the keys really decrypt it. Every problem (file missing, a title.keys file, a key missing, cut off or wrong) gets its own message and exit code 3, so the launcher can send the user back to the keys field; `inspect` reports the same in its `prod.keys:` line, and `extract` and `install` check the keys before they write anything.
- The game file and prod.keys stay where they are: the game reads its data (the RomFS) straight from the game file, decrypting as it reads, with the key derived from prod.keys at each start (it is never stored). Only a developer's decrypted copy (`--romfs-image`) needs about 15 GiB more.

```powershell
work/port/build/b3setup inspect "bayonetta 3/Bayonetta 3 [01004A4010FEA000][v0](Conv).nsp"
```
```powershell
work/port/build/b3setup verify "bayonetta 3/Bayonetta 3 [01004A4010FEA000][v0](Conv).nsp"
```
```powershell
work/port/build/b3setup extract "bayonetta 3/Bayonetta 3 [01004A4010FEA000][v0](Conv).nsp" --romfs-image
```

`inspect` lists the NSP's entries and says what the file is (game, update or DLC, title ID and version, from the content meta, or from the plaintext `.cnmt.xml` when `prod.keys` is not there) and whether it is the supported build. `inspect`, `verify`, `extract` and `install` refuse anything else with a message that says what the file is instead: an update or DLC (select the base game, v0), another version of the game, another game, an XCI (convert it to an NSP) or an NSZ (decompress it). Only the base game v0 is supported; updates are not yet.

`extract` does the following, reading straight from the NSP (no temporary copy of the NCA):
1. Finds the supported build in `manifests/` by the Program NCA's content ID and size. If some tool renamed the NCAs, the content meta finds the Program NCA instead, and the ExeFS hashes pinned in the manifest decide (step 4).
2. Decrypts the NCA header (AES-XTS with `header_key`), checks each section header's hash and decrypts the key area.
3. Decrypts the ExeFS (AES-CTR), checks its SHA-256 hash table, and writes the files to `work/exefs/`.
4. Analyses every ExeFS file into `work/analysis/` and checks the NSO segment hashes and the ExeFS hashes pinned in the manifest:
   - `<nso>.image.bin`: flat, unrelocated memory image (text | rodata | data | bss)
   - `<nso>.json`: segments, build ID, MOD0, dynamic section, relocation counts
   - `<nso>.symbols.tsv`: dynamic symbols (cross-module imports and exports, mangled)
   - `main.npdm.json`: allowed system calls and services, thread and memory settings
5. With `--romfs-image`, decrypts the RomFS image to `work/romfs.bin` (about 2 minutes). A stamp next to it skips this when it is already there.

`b3setup analyse <exefs-dir>` re-runs step 4 alone. `b3setup_test` (in `work/port/build/setup/`) runs the unit tests of these messages, the content meta parsers and the prod.keys checks; it needs no game files or keys. Titlekey-encrypted (eShop-style) dumps are not supported yet.

The Python tools in `tools/b3.py` did the same with hactool and are kept for developer reports (below). The C++ version writes byte-identical files.

## Phase 2: code analysis

```powershell
work/port/build/b3setup code
```

It writes `<mod>.functions.tsv` into `work/analysis/` for every module: every function, with its bounds, how it was found (unwind table, symbol, PLT stub, call target, pointer in data), name, and call statistics. The recompiler reads this file.

**Everything at once:** `b3setup install <game.nsp>` runs extract, code and layout, then `b3recomp gen` and `b3recomp build`, and puts `b3game.dll` next to `b3setup`. This is the end user's setup; the launcher will run it. `layout.txt` points the game at the game file (`romfs-nca <offset> <size> <game file>` and `keys <prod.keys>`), so no RomFS copy is written; if either file is moved later, the launcher and `b3port` say so. Options: `--keys`, `--work DIR` (default `work`), `--runtime DIR` (where `b3port` is; default the folder of `b3setup`), `--recomp EXE`, `--opt N`, `--romfs-image` (write the decrypted `romfs.bin` and use it instead). `b3setup layout <game.nsp>` does the same for a developer's `layout.txt`; without the game file it uses `work/romfs.bin`.

Developer reports (Python): `python tools/b3.py code` also writes:
- `<mod>.code.json`: instruction-class counts, system registers, syscall sites, which imports are called most, indirect-branch statistics, coverage gaps
- `<mod>.ghidra_symbols.txt`: for Ghidra's `ImportSymbolsScript.py`. Load `<mod>.image.bin` as raw `AARCH64:LE:64:v8A` at base 0 so the addresses line up.
- `PHASE2_SUMMARY.md`: overview of all modules

Ghidra is optional and only useful for a person reading specific functions; the pipeline doesn't need it.

## Phase 3: recompiler

`recomp/` is a C++20 tool, `b3recomp`, that turns ARMv8.0 AArch64 code into C: one C function per guest function, plus a dispatch table for indirect calls. Generated code talks to the runtime only through [recomp/include/b3cpu.h](recomp/include/b3cpu.h).

```powershell
cmake -S recomp -B recomp/build -G Ninja -DCMAKE_CXX_COMPILER=clang++
```
```powershell
cmake --build recomp/build
```
```powershell
recomp/build/b3recomp coverage work/analysis/main.image.bin work/analysis/main.functions.tsv --report work/analysis/main.unsupported.tsv
```
```powershell
recomp/build/b3recomp gen work/analysis/main.image.bin work/analysis/main.functions.tsv work/recomp/main
```

What it supports:
- **Integer:** all base A64 integer, branch, load/store, exclusive/atomic and system instructions used by the game.
- **Floating point:** scalar FP and conversions.
- **NEON:** arithmetic, compares, shuffles, TBL/TBX, immediates, shifts, by-element operations, widening/narrowing, and LD1–LD4/ST1–ST4.

**Differential tests:** `python tools/recomp_test.py` compiles `recomp/tests/*.c` both for AArch64 (then recompiles it) and natively, runs both on the same inputs, and requires bit-identical results.

Known limitations:
- FPCR modes (flush-to-zero, default NaN, rounding) aren't emulated.
- FRECPE/FRSQRTE are more precise than the hardware's estimates.
- Indirect jumps are classified at recompile time:
  - `switch` jump tables are read from the image. The table address and bounds check are traced along the control-flow graph, so they may be set up far from the jump. When no bounds check is recognised, entries are read up to the first one that cannot be a target, which never misses a real case.
  - Virtual/GOT tail calls become a dispatch.
  - Jumps to a loaded or passed-in address go through a small `switch` over the addresses the function computes itself (no data pointer points into a function body).
  - Only jumps whose target may be computed by arithmetic fall back to a `switch` over every instruction: 26 functions in `main`, 10 in `sdk`. That's correct but slow to compile.
- Generated files are cut at content-defined boundaries, named after their first function, and declare only the functions they call. Adding or removing a function therefore recompiles one or two files. A clean build of the game library takes about 3.5 minutes on 8 cores, a rebuild with nothing changed under a second.
- **`-O2` is the default, and stays so** (`--opt N` in `build_port.py` and `b3setup install`). Measured 2026-12-06 on a Ryzen 7 7700X (8 cores, 16 threads), clean builds of the same generated code, and 6 cores simulated by pinning the build to 12 threads:

  | | 8 cores | 6 cores | `b3game.dll` | game CPU time |
  |---|---|---|---|---|
  | `-O2` | 210 s | 255 s | 134 MiB | 35.5 s, 39.3 s |
  | `-O1` | 194 s | 246 s | 138 MiB | 52.3 s, 52.3 s |

  `-O1` saves only 4-8% of the build, once per install, and costs about 40% more CPU every time the game runs (game CPU time: b3port with the null renderer and no input, booting to the title and attract sequence, measured over the same 90 s window in alternating runs; both produced the same frames, so the CPU did the same work). The game's busiest thread needed 26-27 s at `-O1` against 17-18 s at `-O2`, so on a slower CPU `-O1` is the one that would drop frames first.
- `RET` is assumed to return to the C caller.

## Phase 4: runtime

`runtime/` stands in for the Switch's operating system. `tools/build_port.py` recompiles every module (`rtld`, `main`, `subsdk0`, `sdk`) at its load address, builds the runtime and then the game library. Build Eden's GPU library first (see Phase 5).

The port comes in two parts:
- **`b3port`** (with `b3launcher`): the runtime. It contains no game code and is the same for everyone.
- **`b3game.dll`** (`libb3game.so` on Linux): the recompiled game code, built from your own dump and kept on your machine. `b3port` loads it from its own folder at start-up (a `game <path>` line in `layout.txt` picks another file) and refuses one built for a different runtime ABI (`B3_ABI_VERSION` in `b3cpu.h`).

**Runs on a clean Windows 10/11.** Everything the port ships (`b3port`, `b3launcher`, `b3setup`, `b3recomp`, `b3gpu.dll`) links the Visual C++ runtime statically (`/MT`, `CMAKE_MSVC_RUNTIME_LIBRARY` in each CMake project), so no Visual C++ redistributable is needed; the Universal CRT they use is part of Windows. FFmpeg's DLLs import only Windows itself, and LLVM's `clang` and `lld-link` are built the same way. A static library built against the DLL runtime fails to link (`RuntimeLibrary` mismatch) rather than slipping through. `b3port` and `b3gpu.dll` each have their own copy of the runtime, which is safe because nothing allocated on one side is freed on the other and neither changes environment variables.

`b3recomp build` builds the game library with nothing but `clang` and `lld-link` (`ld.lld` on Linux) and clang's own headers: no Visual Studio, Windows SDK, CMake or Ninja. The generated code includes only `b3cpu.h`; its `<string.h>` and `<math.h>` come from `recomp/include/freestanding/` and map to compiler builtins. The library imports the `rt_*` functions from `b3port.exe` (through `b3port.lib`, written by the runtime build) and `fma`/`fmaf` from Windows' own `ucrtbase.dll`. It compiles the largest files first, as many at a time as there are cores and GiB of free memory, and reuses objects that are up to date, so an interrupted build continues where it stopped. It looks for the tools in `--toolchain DIR`, then a `toolchain` folder next to `b3recomp`, `B3_LLVM_BIN`, `C:\Program Files\LLVM\bin` and `PATH`:
```powershell
recomp/build/b3recomp build work/port/gen work/port/build/b3game.dll --runtime-lib work/port/build/b3port.lib --obj-dir work/port/game-obj
```

**Versions.** The recompiler has a build ID: a hash of its sources and of the headers the game code is compiled against (`recomp/cmake/b3_build_id.cmake`, line endings ignored; `b3recomp --version` prints it). `b3port` and `b3launcher` are built with the same ID.
- `b3recomp gen` writes `gen.stamp` into each module's folder: the ID, the module, its load address, hashes of its inputs and the options. When the stamp matches, it skips the module.
- `b3recomp build` refuses modules stamped by another recompiler. It writes the library's stamp into the library and next to it (`b3game.stamp`), and skips the build when nothing changed.
- `b3port` refuses a game library from another recompiler, and the launcher shows it as a problem. So a new version of the port always rebuilds the game code; when the generated code comes out the same, that only relinks. `B3_ANY_GAME_BUILD=1` loads the library anyway (debugging only).

`tools/build_port.py` rebuilds the recompiler first, so the IDs always agree. With nothing changed, the whole script takes about a second.

```powershell
python tools/build_eden.py
```
```powershell
python tools/build_port.py
```
```powershell
work/port/build/b3launcher
```

**Setup screen.** When the game is not set up (no game library, one built by another version of the port, no `layout.txt`, or the game file or `prod.keys` it names has moved), the launcher opens on a setup screen instead of the settings. It has two fields, **Game file** and **prod.keys**, each with **Browse...**; files can also be dropped on the window (a `.keys` file goes to prod.keys, anything else to the game file) or given on the command line (`b3launcher <game.nsp> [prod.keys]`, which is what dragging the NSP onto `b3launcher.exe` does). prod.keys is filled in from `~/.switch/prod.keys` when it exists, and both fields from the old `layout.txt` when there is one. Each file is checked as soon as it is picked, in the background, with the same code as `b3setup` (`b3setup_core`): the game file must be the supported build, and the keys must be complete and decrypt that game file. The result shows under the field in green or red. **Set up** is enabled when both are green; it runs `b3setup install <game> --keys <keys> --work <work> --runtime <launcher folder>` and writes its whole output to `work/setup.log` (the **Log** button opens it). While it runs, the launcher shows the time so far and the last line of output (b3setup writes it unbuffered, so it is current). It takes about 3.5 minutes with 16 cores, nearly all of it compiling. **Cancel** (or closing the window) ends b3setup and everything it started: they run in a Windows job object. The objects compiled so far are kept, so the next **Set up** only compiles the rest. When it ends well, the launcher goes on to the settings screen; if it fails, the message says whether the keys were the problem (exit code 3) or points to the log. Later starts open on the settings screen. The setup screen only comes back when something needs it, and then says what:
- **Set up the game:** the first time (or the game library or `layout.txt` is gone). The whole install.
- **Update the game code:** a new version of the port built with another recompiler. The fields are filled in from the last setup, so it is one click; the whole install runs, and code that came out the same only relinks.
- **Find the game files:** the game file or `prod.keys` has moved. The game library is still good, so **Set up** runs only `b3setup layout` with the new paths (well under a second, from `work/analysis`). Putting the file back also works: the screen checks once a second and goes to the settings by itself.

**Launcher:** `b3launcher` (next to `b3port`) sets the display and graphics options, then starts the game with **Play**. It saves them to `work/port/settings.ini`. `b3port` reads that file at start-up, so starting `b3port` directly uses the same settings (`--settings <file>` picks another file):
- **Display mode:** windowed (with a window size), borderless window (fullscreen at the desktop resolution) or exclusive fullscreen (a resolution and refresh rate from the monitor's list). With several monitors, you can pick which one. In game, F11 or Alt+Enter switches between a window and fullscreen.
- **Render resolution:** 0.5x to 4x of the game's own resolution (1x is the docked 1920 x 1080 output), through Eden's resolution scaling.
- **Anti-aliasing:** off, FXAA or SMAA, applied to the finished frame.
- **Scaling filter:** how the frame is fitted to the window: area (the default; averages pixels when shrinking, so a render resolution above the window size works as supersampling), bilinear, bicubic, Lanczos, AMD FSR or nearest neighbour.
- **Asynchronous shaders** (`async_shaders`, on by default): the graphics driver compiles a new shader pipeline on a worker thread, and without this the first draw that uses it waits for the compile, 100-200 ms at a time. A frame that takes longer than 1/15 s costs the game time (see the frame rate limit) while sound plays on in real time, so cutscenes drift out of sync. With it on, such a draw is skipped until the pipeline is ready (Eden still waits for small render targets and draws that write memory), so an effect seen for the first time may be missing for a moment. The disk shader cache keeps every pipeline, so this matters once per pipeline.
- **Frame rate limit** (`frame_rate_limit`, 60 by default): 30, 60, 120, 144, 165 or 240 fps, or unlimited. Presentation waits for vertical sync, so the monitor's refresh rate is a limit too. The game's speed does not depend on it (see below).
- **Logging** (`logging`, off by default): the runtime's log (stderr, which the launcher sends to `b3port.log`) and Eden's GPU log (`<data>/gpu/log/eden_log.txt` and the console). Both write each line on the thread that logs it, sometimes a guest thread holding the kernel lock or the GPU thread, and a write to a console or a busy hard disk can take tens of milliseconds, so they are off for playing. Off, the runtime keeps its last 64 lines in memory and writes them only with a fatal error or a failed start, and Eden's log is never started (its log calls then do nothing). `B3_LOG=1`, `B3_TRACE`, `B3_PROFILE`, `B3_FPS` and `B3_INPUT_LOG` turn the runtime's log on, `B3_GPU_LOG` Eden's.

**Game speed and frame rate.** On the Switch, the game's main loop calls a frame timer once a frame (`main+0xC2E8B0`) that sets the frame's *step*, how many 1/60 s frames the game advances, which everything that moves scales by. In gameplay and menus the step is the measured frame time over 16.667 ms, clamped to 1..2: the game never steps less than a 60 fps frame (it can't run faster than 60 fps) and slows down below 30 fps. In cutscenes, which the game runs at 30 fps, and on 15 fps loading screens the step is fixed per frame, so a late frame slows the picture while sound plays on. The runtime replaces that timer ([runtime/src/frame_timing.cpp](runtime/src/frame_timing.cpp)), keeping the game's code but with other bounds: the measured step goes from 60 / `frame_rate_limit` (0.5 at 120 fps) to 4 (15 fps), and a fixed step is scaled by how long the frame took compared with the frame time of the game's frame-rate mode, also down to 15 fps. Below 15 fps, or over a hitch longer than 1/15 s, the game still slows down, as most PC games do, so that one frame never moves things too far. Recompiled code calls the timer directly, so the runtime overwrites the start of its compiled code with a jump; it does this only when the timer's code is the expected one (a hash of its 300 bytes). The GPU side composes frames the game shows at swap interval 1 (its 60 fps mode) at the limit, or as soon as they are queued when there is none ([runtime/eden/glue/services.cpp](runtime/eden/glue/services.cpp)); at longer swap intervals (its 30 and 15 fps modes) and for the vsync event it stays at 60 Hz, so cutscenes and loading screens are shown at the game's own rate.

The game's output goes to `work/port/b3port.log`. The launcher hides while the game runs and closes when the game ends normally. If the game fails, the launcher comes back with the exit code and a button that opens the log. `b3launcher --play` starts the game at once with the saved settings, for a desktop shortcut.

Or start the game without the launcher:
```powershell
work/port/build/b3port work/port/layout.txt
```

**Warning: GPU safety.** On 2026-12-03 a run on an RTX 3080 Ti ended in GPU driver errors ("Illegal Instruction Encoding") and the whole PC went down. The cause is not known yet. Save your work before running with the Vulkan renderer. `B3_RENDERER=null` runs the game without touching the GPU (black window) and is the right choice for work that isn't about graphics.

What the runtime has so far:
- **Guest memory:** reserves a 39-bit address space, maps regions with Horizon memory states, and answers `QueryMemory`.
- **Loader:** maps each module with the right segment permissions.
- **Threads:** guest threads run on host threads.
- **Kernel:** handles, events, Horizon mutexes, condition variables and address arbiters, heap/stack/physical mapping and `GetInfo`.
- **Crash reports:** show the last game function entered, the registers, and the caller as `module+offset`.

**IPC:** HIPC/CMIF requests (including domains and control messages) and TIPC, decoded in `runtime/src/ipc.cpp`. Services are C++ classes in `runtime/src/services/`:
- `sm:`: service manager.
- `lm`: logging.
- `apm`: performance modes.
- `appletOE`: applet manager, including library applets.
- `aoc:u`, `pctl`: no DLC, no parental restrictions.
- `time:u`: clocks, time shared memory, time zones.
- `set`, `set:sys`: settings.
- `bsd:u`, `sfdnsres`: offline networking.
- `hid`: a Pro Controller for player 1, fed from the host's gamepad or keyboard.
- `acc:u0`: one local user, no network account.
- `nifm:u`, `prepo:u`: offline network, play reports discarded.
- `audout:u`: PCM sound through `waveOut`. Bayonetta 3 mixes its own audio and plays it all through this service; a recording of it (`B3_AUDIO_DUMP`) has real signal.
- `audren:u`: the game only uses its audio device part (names, volume). `hwopus`: only work-buffer sizes are asked for; decoding returns silence.
- `mm:u`: video clock requests.
- `nvdrv`, `vi`: handled by Eden's code in `b3gpu`.
- `fsp-srv`:
  - RomFS straight from the game file (layout line `romfs-nca`), decrypted with AES-CTR as it is read (AES-NI: several GB/s), or from a decrypted `romfs.bin` (layout line `romfs`; `b3setup extract <nsp> --romfs-image`).
  - Save data and SD card as folders in `work/userdata/`.

Unimplemented commands stop the run with the service name, command id and arguments. Set `B3_LENIENT=1` to let them return success instead, for exploration only.

**Debugging build:** `python tools/build_port.py --check-calls` builds into `work/port-check` and verifies the stack pointer and callee-saved registers after every call. It finds miscompiled functions.

**Controls** (player 1 is always a Pro Controller):
- **Gamepad:** XInput, or a Sony DualSense / DualSense Edge over USB or Bluetooth (read as raw HID, Windows only). Buttons map by position: Xbox A and PlayStation Cross, the bottom button, are the Switch's B. Other controllers need Steam Input or DS4Windows to appear as XInput. `B3_INPUT_LOG=1` prints DualSense changes.
- **Keyboard:**

| Keys | Switch |
|---|---|
| WASD / IJKL | left / right stick |
| Arrow keys | d-pad |
| Enter, Space, F, G | A, B, X, Y |
| Q, E, 1, 3 | L, R, ZL, ZR |
| R, T | stick clicks |
| Esc, Tab | Plus, Minus |

**Environment variables:**

| Variable | Effect |
|---|---|
| `B3_RENDERER=null` | No GPU use at all |
| `B3_GPU_DEBUG=1` | Vulkan validation; needs the Khronos validation layer installed, otherwise it does nothing |
| `B3_LOG=1` | Write the runtime's log, whatever the `logging` setting says |
| `B3_GPU_LOG=<filter>` | Eden's log filter, for example `*:Error` (turns Eden's log on, whatever the `logging` setting says); also writes every line to `<data>/gpu/log/eden_log.txt` at once |
| `B3_TRACE=1` / `2` | Log kernel and IPC calls / also guest backtraces |
| `B3_FULLSCREEN=1` | Start in fullscreen, whatever `settings.ini` says |
| `B3_FPS=1` | Log the frame rate every second |
| `B3_MAX_FRAME_STEP=<n>` | Largest step of the game's frame timer, in 1/60 s frames (default 4: full speed down to 15 fps; the game's own is 2) |
| `B3_PROFILE=1` / `<ms>` | Slow-frame profiler: for every frame of 40 ms (or `<ms>`) or more, log what took 1 ms or more in it (kernel lock held or waited for, GPU calls, page faults, GPU thread work, waits for the GPU, pipeline compiles, presentation), plus a frame-time summary every 10 s. See [runtime/src/profile.hpp](runtime/src/profile.hpp) |
| `B3_INPUT_LOG=1` | Log DualSense button and stick changes |
| `B3_AUTO_PRESS=<hex mask>` | Tap buttons every 2 s in unattended runs (1 = A, 400 = Plus) |
| `B3_MUTE=1` | No sound output |
| `B3_AUDIO_DUMP=<file.wav>` | Also write all sound output to a WAV file |
| `B3_AUDIO_CUSHION=<ms>` | Sound kept queued ahead of playback (default 60; 0 = none, which crackles) |
| `B3_LENIENT=1` | Unimplemented IPC commands succeed (exploration only) |
| `B3_ANY_GAME_BUILD=1` | Load a game library built by another recompiler version (debugging only) |

Status: with the null renderer the game boots, runs its title scene, reacts to the controller and starts the opening movie at 30 fps. With Vulkan (2026-12-03, RTX 3080 Ti) it reaches gameplay at about 30 fps, with A tapped by `B3_AUTO_PRESS`. With the optional FFmpeg decoder (see below) cutscene video plays; without it cutscenes are black. Sound plays through `audout`: title music, menu sounds, speech and cutscene audio were heard on 2026-12-03, in sync with the picture. The longest run so far is 10 minutes without a crash.

## Phase 5: graphics (in progress)

Graphics come from Eden's GPU emulation (`video_core`, `shader_recompiler`, plus ported `nvdrv` and `nvnflinger` services). The plan is in [docs/phase5-plan.md](docs/phase5-plan.md).

```powershell
python tools/build_eden.py --package work/b3gpu-package
```

`build_eden.py` fetches Eden's source into `third_party/eden` (git-ignored) at commit `33bd5c78d6f4d97e7c7d6167096e798b82da2c54` (2 December 2026), the version the port is tested with (`EDEN_COMMIT` in the script); only that commit is downloaded. An existing checkout at another version stops the build; `B3_EDEN_ANY=1` builds it anyway, at your own risk, since some Eden files are patched at build time.

**b3gpu package.** `--package DIR` copies `b3gpu.dll`, `b3gpu.lib` and the DLLs it needs into DIR with `b3gpu.txt`: the interface ID, Eden's commit, whether FFmpeg is in, and SHA-256 of each file. A release ships this package, and `b3port` can be built against it without Eden's source: `python tools/build_port.py --gpu DIR` (CMake: `-DB3_GPU_DIR=DIR`; the default is `work/eden-build`).

**Interface ID.** The interface between `b3port` and `b3gpu.dll` is the C header [runtime/src/gpu/b3gpu.h](runtime/src/gpu/b3gpu.h). Its hash (`runtime/cmake/b3gpu_interface.cmake`) is built into both. CMake refuses a b3gpu package made for another interface, and `b3port` checks `b3gpu_interface_id()` at start-up and refuses a `b3gpu.dll` from another version, so changing the header means rebuilding b3gpu.

**Shader cache.** Eden's disk shader cache is on and lives with the rest of the port's data, in `<data>/gpu/shader/<title ID>/vulkan.bin` (`work/userdata/gpu/shader/01004a4010fea000/` here). Every pipeline the game uses is appended to it as it is first compiled, and at start-up `b3gpu` builds all of them before the game runs, so the second run does not compile (or stutter on) anything the first one saw. `b3port.log` says how many: `[gpu] shader cache: 1965 pipelines built in 5.4 s` (0.6 s once the graphics driver's own cache is warm). Measured: a run with no cache compiled 122 pipelines in the title and menus; the next run loaded those 122 and added none. Two changes from upstream:
- A process that ends while a pipeline is being appended (crash, killed, closed at that moment) leaves a cut-off last entry. Eden would then delete the whole cache, so every shader compiles again; the port's patch (`runtime/eden/CMakeLists.txt`, `shader_environment.cpp`) keeps the complete entries and trims the file back to them. Tested by cutting 777 bytes off a 1965-pipeline cache: 1964 loaded, and the file was trimmed to the last complete entry.
- Vulkan's driver pipeline cache (`vulkan_pipelines.bin`) stays off: it is rewritten in place at exit, so a killed process could leave a torn file for the driver to load. NVIDIA and AMD drivers keep their own disk cache of compiled shaders anyway, which is what makes the second start fast.

`build_eden.py` also builds glslang from source, then Eden's `common`, `shader_recompiler` and `video_core` with clang-cl, and links them with its `nvdrv` and `nvnflinger` services into `b3gpu.dll` (`runtime/eden/CMakeLists.txt`, output in `work/eden-build`). The runtime uses it through [runtime/src/gpu/b3gpu.h](runtime/src/gpu/b3gpu.h).
- **Fetched from source:** Boost, lz4, zstd, xbyak, zbic, sirit, SPIRV-Headers, Vulkan-Headers, Vulkan-Utility-Libraries, VulkanMemoryAllocator, and FFmpeg headers (only when no FFmpeg package is present).
- **Video decoding:** cutscenes are VP9, decoded on the CPU with Eden's FFmpeg decoder, which uses only avcodec and avutil. `tools/build_ffmpeg.py` builds a small FFmpeg for it: FFmpeg n8.1.4 from source, LGPL only, shared, with just the VP9 decoder, Windows threads and the SIMD assembly; everything else (other codecs, formats, filters, programs, network, hardware decoders) is left out. `avcodec-62.dll` and `avutil-60.dll` come to 2.8 MiB (the full BtbN build was 98 MiB). It installs into `work/ffmpeg/vp9` with FFmpeg's license files and `FFMPEG-SOURCE.txt` (source link and configure options), which the b3gpu package ships next to the DLLs. `build_eden.py` runs it when `work/ffmpeg/vp9` is missing; `--package` refuses a b3gpu without FFmpeg unless `--no-ffmpeg` is given. It needs [MSYS2](https://www.msys2.org/) for FFmpeg's configure and make (`winget install MSYS2.MSYS2`, then in MSYS2: `pacman -S --needed make nasm diffutils pkgconf`; another location: `B3_MSYS2`) and the MSVC build tools. Without FFmpeg the decoder is a stub and cutscenes stay black.
- **Video decoding on Linux:** set `B3_FFMPEG_DIR` to a prefix with FFmpeg 8.x headers and libraries; untested.
- **Window:** Win32 only (`runtime/eden/glue/window_win32.cpp`). There is no Linux window backend yet, and nothing has been run on Linux.
- **Device loss:** the process exits at once if the GPU device is lost, and the Vulkan driver pipeline cache is off.

## Release bundle

```powershell
python tools/make_release.py
```

builds what a player downloads: `work/release/b3port-<version>-win64.zip` (about 76 MiB, 210 MiB unpacked) and, next to it, the corresponding source (`b3port-<version>-source/`, from `release_legal.py source`). The version is `git describe`; uncommitted changes are refused, since the release has to match a commit (`--allow-dirty` for a test build, `--no-source` to skip the source archives, `--gpu DIR` to use an existing b3gpu package). The recompiler and the runtime are built from scratch in `work/release/build`, never taken from a developer build folder, and b3gpu comes from `build_eden.py --package`.

The bundle is a portable folder; the player unpacks it anywhere they can write to and starts `b3launcher.exe`:

| | |
|---|---|
| `b3launcher.exe` | setup, settings, Play |
| `README.txt` | the player's guide, [PLAYING.md](PLAYING.md) |
| `bin/` | `b3port` (with `b3port.lib`, which the game library links against), `b3setup`, `b3recomp`, `b3gpu.dll`, FFmpeg's `avcodec`/`avutil`. Setup writes `b3game.dll` here. |
| `include/` | the headers the game code is compiled against (`b3recomp` looks in `<its folder>/../include`) |
| `toolchain/` | `clang.exe` and `lld-link.exe` from the installed LLVM release, unmodified, with clang's headers in `lib/clang/<major>/include`; `b3setup` passes it to `b3recomp` with `--toolchain`. Nothing else of LLVM is needed: the game library links with `/nodefaultlib`. |
| `manifests/` | the supported game build (hashes only) |
| `LICENSE.txt`, `THIRD_PARTY_NOTICES.md`, `SOURCE.md`, `licenses/` | from `release_legal.py notices --llvm` |
| `b3bundle.txt` | version, commit, recompiler build ID, b3gpu interface and Eden commit, LLVM version, SHA-256 of every file |
| `data/` | not in the bundle: created by setup, the bundle's `work/` (layout, analysis, settings, logs, saves) |

The launcher knows it is in a bundle when `bin/b3port.exe` is next to it; then it runs `b3setup install --work data --runtime bin`.

Before zipping, the bundle is checked, and the release fails on any finding: a file outside the list above; a name only game-derived files have (`b3game`, `layout.txt`, `*.keys`, `*.nsp`/`*.nca`/`*.nso`, ExeFS file names, `romfs*`, generated code, logs) or a `data`/`gen`/`analysis`/`exefs`/`userdata` folder; a file identical (size, then SHA-256) to anything in `work/` other than the tool builds (`eden-build`, `ffmpeg`, `b3gpu-package`, `tools`, `release`, and the runtime programs in `port*/build`); and the path of the user folder of the PC that built it, in any file (UTF-8 or UTF-16). Tested by planting a `b3game.dll`, a `data/` folder, a copy of `main.npdm` renamed to `.json`, and a user-folder path: all four were caught.

## License

GPL-3.0 (see [LICENSE](LICENSE)). The project includes code derived from [Eden](https://git.eden-emu.dev/eden-emu/eden), itself a fork of yuzu. Ported files keep their original copyright and SPDX headers.

**In a binary release** (`tools/release_legal.py`, run after `build_eden.py` and the runtime build, which fetch the sources it reads):
- `release_legal.py notices --out <release dir> [--llvm]` writes `LICENSE.txt`, `THIRD_PARTY_NOTICES.md` (every component: version, license, which binaries, upstream), `SOURCE.md` and `licenses/<component>/` with each component's license files as its authors ship them. Components: this port, Eden and the externals compiled from it (bc_decoder MPL-2.0, stb MIT, LLVM demangler, FidelityFX FSR), Boost, LZ4, Zstandard, Xbyak, sirit, SPIR-V Headers, Vulkan-Headers, Vulkan-Utility-Libraries, Vulkan Memory Allocator, FFmpeg (LGPL), SDL, Dear ImGui, compiler-rt, and LLVM when the release bundles clang and lld (`--llvm`).
- `release_legal.py source --out <dir>` writes the corresponding source: this repository at HEAD (it refuses uncommitted changes, so the archive matches the binaries), Eden at `EDEN_COMMIT`, and every library compiled into a shipped binary at exactly the version built, with `SOURCES.txt` (SHA-256, license, upstream). About 150 MiB, most of it Boost's upstream tarball. Publish the archives with the release (GPL-3.0 section 6).
- Two licenses worth knowing: sirit's source files carry BSD-3-Clause headers while its repository also ships GPL-3.0 and AGPL-3.0 texts (all compatible here, and its source is published); zbic (GPL-2.0) is fetched because Eden's `common` library declares it, but nothing in b3gpu calls it, so it is not in any binary.

## Roadmap

1. Extraction and verification (done)
2. Analysis: function discovery (Ghidra plus emulator tracing), syscall, service and NVN usage catalogue (done)
3. Recompiler: AArch64 → C, with an indirect-branch table and an interpreter fallback (done)
4. Runtime: Horizon system calls and services (filesystem, input, audio, display) (done; gameplay reached)
5. **Graphics: GPU emulation on Vulkan first** (in progress), then NVN reimplemented on Vulkan
6. Installer: recompile and build on the user's machine from their own dump
7. Validation against an emulator, then enhancements
