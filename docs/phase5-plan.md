# Phase 5 plan: graphics via Eden's GPU emulation

Source: Eden (`git.eden-emu.dev/eden-emu/eden`, GPL-3.0), shallow clone in
`third_party/eden` (git-ignored). This project is GPL-3.0 from Phase 5 on; see `LICENSE`.

## What Eden gives us, and how coupled it is

| Eden component | Size | Depends on | How we use it |
|---|---|---|---|
| `src/common` | 167 files | (standalone) | Build as-is: logging, settings, threads, frontend window interface, pixel formats |
| `src/shader_recompiler` | 239 files | `common` only | Build as-is: Maxwell shader translation to SPIR-V |
| `src/video_core` | 442 files | `common`, `shader_recompiler` | Build as-is, Vulkan renderer only |
| `core/hle/service/nvdrv` | 36 files | Eden `core` (service framework, kernel, Host1x container) | Build as-is against shim headers |
| `core/hle/service/nvnflinger` | 34 files | Eden `core` | Build as-is against shim headers; own binder and composer glue |

`video_core` talks to the rest of the emulator only through interfaces defined in
`video_core` and `common`:

- `VideoCore::Host`: host thread registration, dirty guest-memory gathering, end-of-frame.
- `Core::Memory::GuestMemoryAccess` and `Tegra::MaxwellDeviceMemoryManager`: guest memory.
- `Core::Frontend::EmuWindow` / `GraphicsContext`: the window and Vulkan surface.
- `Tegra::GPU`: created with the host, bound to a renderer, receives channels,
  address spaces and command lists from nvdrv, and composited frames from nvnflinger.

## Steps

1. **Build the libraries.** *Done (2026-12-02):* `python tools/build_eden.py` builds glslang,
   then `runtime/eden/CMakeLists.txt` with clang-cl into `work/eden-build`. It produces
   `common.lib`, `shader_recompiler.lib`, `video_core.lib` and their dependency libraries.
2. **Adapter layer.** *Done:* `runtime/eden/glue/` implements the host side and
   `runtime/src/gpu/b3gpu.h` is the C API between it and the runtime. Guest memory is dual-mapped,
   and GPU writes are tracked through page faults. The window was plain Win32 at first; since
   2026-12-04 the runtime owns it through SDL3 (`runtime/src/platform.cpp`) and passes its native
   handles to b3gpu in `B3GpuHost::window`.
3. **nvdrv.** *Done:* Eden's `nvdrv` sources are compiled unmodified; the few other `core/` headers
   they include are replaced by small shims in `runtime/eden/shim/`.
4. **nvnflinger + vi.** *Done* the same way, with our own `vi` service in front.
5. **First frame.** *Done (2026-12-03):* the chapter select scene renders at 60 fps.

## Open issues

- **GPU crash (2026-12-03, unsolved).** NVIDIA driver log, RTX 3080 Ti, driver 32.0.16.2140:
  - 09:33: "Shader Program Header 18 Error" and "3D HEIGHT CT Violation".
  - 09:54: "Illegal Instruction Encoding" on many shader cores. The frame rate fell from 60 to 0
    and the PC had to be restarted.
  - Suspects, none proven: invalid Vulkan usage or SPIR-V from the renderer; a torn
    `vulkan_pipelines.bin` after a killed process. Both shader caches from that session are in
    `work/userdata/gpu/shader-quarantine-20261203/`.
  - Added since: exit on device loss, driver pipeline cache off. These limit the damage; they are
    not a fix.
  - Validation on lavapipe (CPU driver, 2026-12-03, `work/vktest/tools/run.sh`; `MODE=sync|gpu`): the game
    reaches the nvdec open. Reported violations, none shown to be the cause:
    - `vkCreateDevice-01387`: `VK_KHR_shader_quad_control` enabled without an extension it requires.
    - `vkCmdEndQuery-07007`: occlusion query begun outside a render pass, ended inside one.
    - `vkCmdDraw*-08608`: `vkCmdBindVertexBuffers2` with strides on pipelines whose stride is not dynamic.
    - Sync validation: WRITE_AFTER_WRITE, depth layout transition vs. depth clear (barrier lacks early fragment tests).
    - GPU-assisted validation reported nothing more. No SPIR-V errors, but NVIDIA gets different
      shaders (device profile), so that says little about the real GPU.
  - Fixed (2026-12-03) as patched copies made at configure time by `b3_patch()` in
    `runtime/eden/CMakeLists.txt`; Eden's files stay untouched and configuring fails if upstream changes:
    quad_control left off, occlusion queries only begun inside a render pass, no strides with dynamic
    vertex input, early fragment tests added to the upload/copy barriers, and copy sources that go
    back to GENERAL get a destination access (it was 0, so later attachment writes were unordered;
    found with `VK_KHRONOS_VALIDATION_SYNCVAL_MESSAGE_EXTRA_PROPERTIES=1`). Rerun on lavapipe: core,
    sync and GPU-assisted validation report no errors up to the nvdec open.
  - Real GPU, 2026-12-03 18:51, 60 s, overlays off (`VK_LOADER_LAYERS_DISABLE=~implicit~`), validation on:
    no crash, no `nvlddmkm` events, reached the nvdec open at 30 fps. One new error, NVIDIA only: a
    stencil-export shader module was created without `VK_EXT_shader_stencil_export`; now built only
    when supported (patched `blit_image.cpp`). Rerun 18:54, same setup: no validation errors, no
    `nvlddmkm` events, nvdec reached.
  - Real GPU, 18:57, watchdog run (`work/vktest/tools/gpu-watch.sh`): reached gameplay (seen by the
    user; cutscenes black, no sound), mostly 30 fps, no validation errors, no `nvlddmkm` events. After
    about 7.5 minutes the process ended: `std::system_error` "Resource deadlock avoided" thrown as a GCC
    exception (0x20474343). Only the MSYS2 validation layer and SPIR-V Tools are built with GCC, so the
    exception came from the layer, not the game.
  - Real GPU, 19:07, same watchdog run with validation off (`VALID=0`): the full 10 minutes with no
    crash and no `nvlddmkm` events, 30 fps (60 fps in some scenes). This supports the validation layer
    as the cause of the 7.5-minute exit. The 09:54 crash has not come back; which fix (or the disabled
    overlays) mattered is still unknown.
- **Cutscene video:** Eden's FFmpeg decoder is built when FFmpeg 8.x is at `work/ffmpeg/sdk` (2026-12-03:
  BtbN n8.1.4 LGPL shared build). The game's movies are VP9; on the null renderer FFmpeg opens a vp9
  decoder and reports no errors over about 80 s. On the real GPU (2026-12-03, about 19:40) the user saw the
  cutscene video play. `nvdec_emulation` is forced to
  CPU, so no GPU video decoder is used. The stub stays as the fallback.
- **Sound:** a trace (2026-12-03) shows the game mixes its own audio and plays it through `audout:u`
  (about 90 buffers a second); `audren:u` is only used for its audio device part, and `hwopus` only
  for work-buffer sizes. A 2-minute `B3_AUDIO_DUMP` recording has real signal (peaks up to 15000)
  from about 30 s in. Earlier test runs were silent because they set `B3_MUTE=1`. Heard by the user
  (title, button sounds, monologue, cutscene), with crackling in the monologue and cutscene: the
  recording is clean, the device ran dry, because buffers went back to the game only once played and
  the game keeps few ~10 ms buffers queued. Now they go back 60 ms early (`B3_AUDIO_CUSHION`):
  underruns in 90 s on the null renderer went from 9 (cushion 0) to 0, and the user heard crackling
  only in the cushion-0 run. Real GPU, 2026-12-03 20:10, 5 min with sound, user playing (DualSense):
  no underruns, no `nvlddmkm` events, 30 fps (60 in some scenes); the user found sound in sync with
  cutscenes and gameplay.
  A port of Eden's `audio_core` renderer was built and then removed again, because this game never
  opens a renderer; `audren:u` keeps its small silent implementation.
- **Frame drops:** dips slow the game down, because its speed follows the frame rate, and in
  cutscenes the sound drifts ahead. Measured 2026-12-07 with `B3_PROFILE=1` (two 12-15 minute runs
  by the user, warm and cold shader cache):
  - *Pipeline compiles.* The driver compiles a new pipeline on Eden's worker threads; the Vulkan
    worker then waits for it at the first draw, 100-220 ms at a time (cold cache: 40 GPU-side
    waits of 50 ms or more, 5.1 s; warm: 14, 2.0 s). The cutscene that drifted with a cold cache did
    not with a warm one. Eased by the `async_shaders` setting (on by default): a third run with both
    the port's and NVIDIA's shader caches empty still had 70 compile waits (3.6 s, up to 388 ms),
    because Eden still waits for full-screen passes, small render targets and compute shaders;
    the user found the sound more in sync, but not all drops gone. These waits happen once per
    pipeline (both caches keep them).
  - *RomFS reads under the kernel lock.* Each read (5-70 ms, decrypting from the game file) held the
    kernel lock, stopping the main thread and the audio thread: 4.5 s in the warm run. Reads now run
    without it.
  - Still open: a few GPU-side stalls of 300-650 ms at scene changes (the GPU thread waits for the
    GPU inside one command list, the game waits on a syncpoint); write faults that wait for the GPU
    (up to 99 ms); log lines written under the kernel lock take 3-7 ms each, up to 90 ms
    (save-data opens, service lookups), although a plain write takes 0.004 ms.
- **Controllers:** SDL3 gamepads (`runtime/src/input.cpp`, 2026-12-04), all merged into player 1 and mapped
  by position; keyboard by scancode while the window has the focus. Replaced the XInput + raw-HID
  DualSense code of 2026-12-03. Checked 2026-12-04 with `B3_INPUT_LOG=1` (DualSense and keyboard): every button,
  the d-pad and both sticks over their full range; resize, minimise and fullscreen (F11, Alt+Enter) on Vulkan.
- **Linux:** the window and input code is portable (SDL3, X11 or Wayland handles to Vulkan); the rest is untested.

## Licensing notes

- Every ported file keeps its SPDX header and copyright lines.
- Our own new files are GPL-3.0-or-later.
- The project still contains no game content.
