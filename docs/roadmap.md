# Roadmap

Each phase has pass criteria that are observed, not inferred. Status is updated
only when the criteria are met.

| Phase | Goal | Status |
|---|---|---|
| 0 | Feasibility: function map, XRC coverage, import ownership | **passed** (99.92%) |
| 1 | Boot: runtime skeleton, whole executable translated and linked | in progress (pages compile) |
| 2 | First frame: D3D9Ex + D3DX forwarding shim | not started |
| 3 | Playable: input, audio, saves, movies, frame pacing | not started |
| 4 | Modern: native renderer, F1 menu, HDR, upscalers, ultrawide | not started |
| 5 | Timing: frame-rate decoupling, higher refresh rates | not started |

## Phase 0 - feasibility

- Ghidra function map covering the whole `.text` range.
- `xrc --report coverage.tsv` on the unmodified executable.
- An owner for every module in `docs/imports.md`.
- The audio path confirmed (CRI NcVoice to XAudio2_7).

**Pass:** >=98% function coverage; every import owned; audio path named.

**Result (2026-12-10): passed at 99.92%.** 41,466 functions, 35 needing
overrides, every import owned, CRI NcVoice confirmed on XAudio2_7. The
measurements are in [feasibility.md](feasibility.md).

The 35 open items are Phase 1 work: 31 x87 CRT helpers that need
`x87_helper` entries and C implementations, and 4 data ranges that XRC read as
code.

## Phase 1 - boot

- Runtime: guest memory, dispatcher, threads, the Win32 surface the CRT and
  startup need.
- All functions translate, compile and link into a single executable.
- Execution reaches the game's entry point and its own `WinMain` equivalent.

**Pass:** the process starts, creates a window, and the boot trace reaches the
point where it would create the Direct3D device.

**Progress (2026-12-10):** all 154 generated pages compile cleanly with Clang
23 in 64 s (8 jobs, 85.6 MB of objects), against `runtime/xrc_rt.h` only.
Linking is the open item: see the toolchain note in
[feasibility.md](feasibility.md).

**Progress (2026-12-10, runtime):** `runtime/rt.c` links and runs. It reserves
the 4 GB guest block at `0x7FFF0000`, maps the four sections, binds all 453
import slots to named guest addresses, and calls the entry at `0x00D78239`.
Execution reaches the CRT's first import and stops by name:
`KERNEL32.dll!GetSystemTimeAsFileTime`. That is the intended loop from here —
implement imports until the next named stop.

**Progress (2026-12-10, imports):** 118 imports implemented (90 `KERNEL32`,
28 `MSVCR100`), including `_initterm`/`_initterm_e` with guest callbacks, a
guest heap, TLS, critical sections, atomics, the printf family and the secure
CRT string routines. Execution now runs game initialisation, stopping on an
indirect call to `0x00000000` reached from `0x00C576E0`.

## Phase 2 - first frame

- `IDirect3D9Ex` and `IDirect3DDevice9` as a marshalling layer in front of
  **DXVK's `d3d9.dll`**, which backs them with Vulkan 1.3. One device
  implementation, and it is Vulkan from the start: Windows and Linux, with the
  best-tested D3D9 semantics available instead of a renderer of our own.
- `ID3DX*` objects the game uses (`ID3DXEffect`, `ID3DXEffectPool`,
  `ID3DXBuffer`, `ID3DXConstantTable`), including `D3DXCompileShader`.
- A host window for DXVK to present into, fed by the guest's `USER32` calls.

**Pass:** the title screen renders at 720p for at least one full second.

Why not forward to Microsoft's `d3d9.dll` first: the marshalling is the same
work either way, and Microsoft's runtime would make the project Windows-only
and put HDR, Reflex and upscalers permanently out of reach. DXVK is
zlib/libpng, loaded as a separate DLL, so it combines with GPL-3.0 cleanly.

## Phase 3 - playable

- Input: XInput and DirectInput.
- Audio: the dynamic XAudio2 path.
- Saves: the game's own save format, in a writable directory.
- Movies: `.sfd` playback (FFmpeg).
- Frame pacing.

**Pass:** one chapter playable start to finish with sound.

## Phase 4 - modern

- Our own present and upscale layer in front of the DXVK-backed device: HDR
  output, DLSS/FSR/XeSS, Reflex, arbitrary aspect ratio at the swapchain.
- A fully native renderer only if a feature cannot be expressed through DXVK;
  the marshalling layer is the part we own either way.
- In-game F1 overlay: display, graphics, upscaling, audio, controls.
- Native HDR, DLSS/FSR/XeSS, arbitrary aspect ratio, HUD layout.
- `recomplauncher.json`, `--prepare`/`--play`, achievements.

**Pass:** every row in the overlay works and is documented; RecompLauncher
builds and launches the result.

## Phase 5 - timing

- Decouple game logic from the 60 Hz tick.
- Raise the internal frame rate without accelerating game speed: attacks,
  buffering, QTEs, menus, hitboxes, timers.
- Port the specific fixes the third-party FPS mod enumerated as its changelog
  (mash prompts, Crow Within, HUD animations, 360 spin camera, lava bridge,
  Prologue timers) as C overrides.

**Pass:** 120 and 240 fps hold game speed, with attack buffering and QTEs
verified in game.
