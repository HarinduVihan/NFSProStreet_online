# Need for Speed: ProStreet — static recompilation

An experimental, from-scratch **static recompilation** of the 2007 PC game *Need for Speed: ProStreet*.

The game's x86 code is translated to C ahead of time. That C is compiled into a native binary and to WebAssembly, backed by a hand-written Win32 / Direct3D 9 / D3DX high-level emulation layer. The project runs both natively and directly inside modern web browsers using WebGPU and Web Audio.

> **Status: Playable in Browser (WebGPU) & Native Bootable (Headless).** 
> - **Browser**: Boots intro movies, handles profile creation and loading via OPFS, navigates menus, selects cars, streams tracks, renders via WebGPU, plays audio via Web Audio, and completes full Race Day races.
> - **Native**: Boots cleanly, loads game files, runs WinMain, executes game logic and scripts, and supports offline frame dumping via a software rasterizer. (Interactive native window is in progress).
> See [Status & What Has Been Done](#status--what-has-been-done) for details.

**Bring your own copy of the game.** This repository contains no game code, game data, shaders, or Microsoft DLLs. Everything derived from the game (lifted C, images, shader blobs) is generated locally and is git-ignored.

> Not affiliated with or endorsed by Electronic Arts. *Need for Speed* and *ProStreet* are trademarks of Electronic Arts Inc.

---

## Target Executable

The lifter operates on an **unpacked, unprotected** memory image of the ProStreet PC executable (`artifacts/nfs.exe.unpacked`). The project verifies the image with `scripts/verify_target.py`:

| Property | Value |
|---|---|
| File size | **23,756,800 bytes** (or comparable unpacked dump) |
| `.text` SHA-256 | `963934d66f447eb21e81ca66f0df8d8e8d2a598acc9f0726c3dc1e68b5e65e31` |
| Machine | i386 (`0x014c`) |
| Image base | `0x00400000` |
| Entry point | `0x00828c25` (`_WinMainCRTStartup`) |
| Sections | `.text`, `.rdata`, `.data`, `.tls`, `.rsrc`, `diabolus` |
| Functions lifted | 56,140 (+ 4,950 diabolus functions) |
| Imports bound | 371 across 15 DLLs |

> The overall file SHA-256 is **not** checked because rebuild tools reorder sections or pad files differently. Only the `.text` section hash is verified, ensuring the code matches the retail game.

---

## Status & What Has Been Done

Each milestone is validated by reproducible commands and test logs:

| Area | State | How to check |
|---|---|---|
| **x86 → C Lift** | ✅ 56,140 functions lifted across 64 shards | `scripts/lift_boot.sh artifacts/nfs.exe.unpacked` |
| **Native Runtime Build** | ✅ Compiles with warnings as errors (`STRICT=1`) | `STRICT=1 scripts/build_runtime.sh` |
| **Win32 HLE** | ✅ 371 imports bound across 15 DLLs, memory & thread management | `scripts/run_boot.sh artifacts/nfs.exe.unpacked 10` |
| **Direct3D 9 Device & State** | ✅ Textures, buffers, declarations, render states, viewports | `tests/build_d3d9_htriangle.sh`, `tests/build_d3d9_textured_quad.sh` |
| **D3DX Effects & Preshaders** | ✅ All 34 `IDI_*_FX` effects parsed and bound via `.rsrc` / `.HEAVEN` | `tests/build_d3dx_test.sh`, `tests/build_runtime_lifecycle_test.sh` |
| **Shader Translation (D3D9 → WGSL)** | ✅ 591/591 precompiled shaders translated and pass `naga` validation | `scripts/validate_wgsl.sh` |
| **Continuation Dispatch & Hooks** | ✅ Tail-call and stack-continuation handling (`sub_00428550`, `sub_01a0d570`, `sub_019f7630`) | Verified during boot without GS stack cookie aborts |
| **Browser Runtime (Wasm)** | ✅ 99 MB WebAssembly module with 56k+ functions | `scripts/build_wasm.sh` |
| **Web Frontend & WebGPU** | ✅ WebGPU renderer with vertex pulling, uniform buffers, and textures | `cd web && npm ci && node build.mjs` |
| **Web Audio** | ✅ Dynamic audio synthesis & mixing (1.26M+ samples mixed at 60 FPS) | Live in browser or `node web/tools/browser-prostreet.mjs --gpu` |
| **Game Systems: Archives & Assets** | ✅ Streams `GLOBALA.BUN`, `GlobalMemoryFile.bin`, parses `ATTRIBUTES.BIN`, loads car geometry/textures | `grep -E 'GLOBAL|CARS' out/boot.log` |
| **Menus & Race Day (Browser)** | ✅ Fully playable via WebGPU, keyboard/gamepad input, OPFS savedata | `http://localhost:8080/` |
| **Menus & Race Day (Native)** | ✅ Scripted flow into race; offline software rasterizer frame dump | `PROSTREET_FRAMEDUMP=300 scripts/run_boot.sh artifacts/nfs.exe.unpacked 15` |

Detailed milestones can be tracked in [`docs/milestones.md`](docs/milestones.md).

---

## Current Known Issues & Limitations

1. **Native Window Display**:
   - The native Linux binary currently runs headlessly or outputs frames offline to `.ppm` files via the built-in software rasterizer (`PROSTREET_FRAMEDUMP`). An interactive native display window (SDL2 / Vulkan) is currently in development.
2. **Native Audio**:
   - In the native build, EA's dynamic x86 AEMS sound modules are currently bypassed. Audio is currently supported in the browser build via the Web Audio pipeline.
3. **Compilation Time & Memory**:
   - Compiling 56,140 functions across 64 shards produces ~100 MB of native and WebAssembly code. Full builds require ~10-15 GB RAM. On lower-memory systems, limit concurrency with `J=2` or `J=4` (e.g. `J=2 scripts/build_wasm.sh`).
4. **Packed Executables & Missing `.rsrc`**:
   - SecuROM repacks often strip `.rsrc` or rename it to `.HEAVEN`. To ensure all 34 shader effects load, set `PROSTREET_HEADER_IMAGE` pointing to the full ~28.7 MB retail `nfsps.exe` (or `nfs.exe`).
5. **Campaign & Physics Edge Cases**:
   - While Race Day, Grip, and Drag modes run, extended Career progression, complex damage physics states, and certain track streamer transitions are still undergoing testing.

---

## Step-by-Step Setup Guide

Follow these steps to set up, build, and run the project from source.

### 1. Prerequisites

Ensure your system has the following installed:
- **OS**: Linux x86-64 (tested on Arch Linux, Ubuntu 22.04/24.04, Debian).
- **Compilers**: GCC or Clang with C99 support and standard build tools (`make`, `cmake`).
- **Python**: Python 3.10+ with `capstone` and `pefile`:
  ```bash
  pip install capstone pefile
  ```
- **Node.js**: Node.js 20+ and `npm`.
- **WASI-SDK** *(Required for WebAssembly/browser build)*:
  Download and extract [wasi-sdk 24.0](https://github.com/WebAssembly/wasi-sdk/releases/tag/wasi-sdk-24) into `deps/wasi-sdk`:
  ```bash
  mkdir -p deps && cd deps
  wget https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-24/wasi-sdk-24.0-x86_64-linux.tar.gz
  tar -xzf wasi-sdk-24.0-x86_64-linux.tar.gz
  mv wasi-sdk-24.0-x86_64-linux wasi-sdk
  cd ..
  ```
- *(Optional)* **naga-cli**: For validating WGSL shaders (`cargo install naga-cli`).

---

### 2. Clone the Repository

```bash
git clone https://github.com/uvindusl/nfsprostree-recompile.git
cd nfsprostree-recompile
git checkout development
```

---

### 3. Provide Game Files & Executable

1. **Link your game directory**:
   Link your installed *Need for Speed: ProStreet* game directory to `game`:
   ```bash
   ln -s "/path/to/Need for Speed ProStreet" game
   ```
   *(Alternatively, set `export PROSTREET_GAMEDIR="/path/to/Need for Speed ProStreet"`)*

2. **Place the unpacked executable**:
   Place your unpacked memory image at `artifacts/nfs.exe.unpacked` and verify it:
   ```bash
   python3 scripts/verify_target.py artifacts/nfs.exe.unpacked
   ```

3. **Set the retail header image**:
   Point `PROSTREET_HEADER_IMAGE` to the retail executable (usually `nfsps.exe`, ~28.7 MB) to provide the complete `.data` and `.rsrc` sections:
   ```bash
   export PROSTREET_HEADER_IMAGE="/path/to/Need for Speed ProStreet/nfsps.exe"
   ```

---

### 4. Lift the Executable

Translate the x86 machine code into C shards:
```bash
scripts/lift_boot.sh artifacts/nfs.exe.unpacked
```
*This generates 64 C shards under `out/lift-boot/shard_*.c` representing 56,140 functions.*

---

### 5. Build

#### Option A: Build the Browser / WebAssembly Version (Recommended)
1. Build the WebAssembly runtime:
   ```bash
   scripts/build_wasm.sh
   ```
   *(Produces `out/wasm/prostreet.wasm`)*

2. Build the web frontend and shader pipeline:
   ```bash
   cd web
   npm ci
   node build.mjs
   cd ..
   ```

#### Option B: Build the Native Linux Runtime
```bash
STRICT=1 scripts/build_runtime.sh
```
*(Produces `out/prostreet`)*

---

### 6. Run & Play

#### Play in Browser (WebGPU)
1. Start the local asset server:
   ```bash
   node web/tools/serve-prostreet.mjs --port 8080
   ```
2. Open your browser at:
   ```
   http://localhost:8080/
   ```
   *(Ensure WebGPU is enabled in your Chromium-based browser)*

3. *(Optional)* Run the automated headless browser test with 30-second verification:
   ```bash
   node web/tools/browser-prostreet.mjs --secs 30 --gpu
   ```

#### Run Native Binary
```bash
# Boot the game headlessly for 60 seconds:
scripts/run_boot.sh artifacts/nfs.exe.unpacked 60

# Or render and dump a specific frame to out/frame_300_rt*.ppm:
PROSTREET_FRAMEDUMP=300 scripts/run_boot.sh artifacts/nfs.exe.unpacked 15
```

---

## How It Works

1. **`lifter/tools/`** — Python lifter using Capstone that disassembles the binary, discovers basic blocks, jump tables, function pointers, and generates ANSI C shards.
2. **`lifter/runtime/`** — High-level emulation runtime providing:
   - Flat 4 GB virtual address space with guest pointer mapping.
   - Win32 emulation (PE loader, threads, fibers, synchronization, files, registry).
   - Direct3D 9 & D3DX HLE: device states, surface allocation, texture binding, and effect management.
3. **`shaders/` & Translator** — 591 precompiled shader blobs extracted from game archives are translated from D3D9 assembly into WGSL for WebGPU execution.
4. **`web/`** — Browser host environment:
   - WebAssembly worker running the recompilation.
   - WebGPU rendering pipeline with dynamic vertex pulling.
   - AudioWorklet / Web Audio mixing for engine and UI sound.
   - OPFS (Origin Private File System) virtual filesystem for persistent profile saves.

---

## Repository Layout

| Path | Description |
|---|---|
| `lifter/tools/` | x86-32 → C lifter, shader disassembler, WGSL translator |
| `lifter/runtime/` | Native C runtime: memory, CPU state, Win32 HLE, D3D9/D3DX HLE |
| `web/` | Web host: WebGPU renderer, Web Audio, OPFS filesystem, build scripts |
| `scripts/` | Lifter scripts, build drivers, verification tools |
| `tests/` | Unit and integration tests for graphics, lifter, and shaders |
| `docs/` | Architectural design docs, milestone checklists, and roadmaps |
| `artifacts/` | Local directory for unpacked binary (`artifacts/nfs.exe.unpacked`) |
| `out/` | Local build artifacts (`prostreet`, `prostreet.wasm`, shards) |

---

## Credits

- Based on the recompilation architecture of [th0mk/nfsu2-web](https://github.com/th0mk/nfsu2-web) (MIT) and Talha Müderrisoğlu's static recompilation work.
- Concepts inspired by [N64: Recompiled](https://github.com/N64Recomp/N64Recomp) and [XenonRecomp](https://github.com/hedge-dev/XenonRecomp).
- Parts of this project were developed with AI coding assistants.

Third-party attributions are listed in [`THIRD_PARTY.md`](THIRD_PARTY.md).

## License

MIT — see [`LICENSE`](LICENSE).
