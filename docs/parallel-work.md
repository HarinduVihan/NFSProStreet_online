# Working in parallel: native runtime and wasm port

Two people now work on this at the same time: one keeps improving the native runtime (lifter, boot repairs, game fixes, audio), the other ports the game to the browser (wasm + WebGPU). This page says who owns what, where the seam between the two goes, and how changes flow, so that neither blocks the other.

## Where things stand

- **Native** (`lifter/runtime/`, built by `scripts/build_runtime.sh`): the game boots from the process dump, plays the intro movies, goes through the title, the first-run Alias flow and the main menu, and plays a Race Day race. Scripted runs (`PROSTREET_SCRIPT`) and offline frame dumps (`PROSTREET_FRAMEDUMP`) are described in [`native-runs.md`](native-runs.md). Not done: EA's AEMS audio modules (calls into them are skipped).
- **Web** (`web/`, built by `web/build.sh`): it compiles a separate, older runtime (`web/runtime/web/`, inherited from nfsu2-web) and renders a WebGPU triangle; the shader translation passes the whole shader corpus (F6 in [`milestones.md`](milestones.md)). It does not contain any of the native runtime's work: the boot repairs (`boot.c`), the Win32 stand-ins (`win32.c`), D3D9 and the effect system (`com.c`, `d3dx_effect.c`), scripted input (`autotest.c`).

So the wasm port should **build `lifter/runtime` for wasm** and give it web backends, instead of porting the nfsu2-web reference HLE into `web/` (the plan in [`web-build-and-hle-port-guide.md`](web-build-and-hle-port-guide.md) predates the native runtime and would duplicate it).

## Who owns what

| Area | Owner | Files |
|---|---|---|
| Lifter and lifted code: instruction semantics, seeds, hook sites | native | `lifter/tools/`, `scripts/lift_boot.sh`, `scripts/boot_seeds.py` |
| Game-level fixes: boot repairs, game fixes, HD fonts, effects, scripted input, AEMS audio | native | `boot.c`, `gamefixes.c`, `hdfont.c`, `d3dx_effect.c`, `autotest.c`, `aems.c` (new) |
| Platform layer, native | native | `platform_posix.c` (to be split out, see below) |
| Platform layer, web | wasm | `platform_web.c` (new), WebGPU backend for the D3D9 calls |
| Browser host: page, JS/TS, WebGPU device, OPFS, audio and input glue | wasm | `web/` |
| Shared, change with care | both | `mem.c`, `win32.c`, `com.c`, `dispatch.c`, `cpu.h`, `scripts/build_runtime.sh` |

The lift is shared input: both sides must run the same commit's `scripts/lift_boot.sh` on the same `artifacts/nfs.exe.unpacked`, because the boot repairs refer to exact addresses in that dump. Changing seeds or hook sites (`HOOK_SITE`, `HOOK_RETURN_SITE`) needs a re-lift on both sides; say so in the PR.

## The seam: a platform layer

Today the native-only calls are spread over the shared files:

| What | Where |
|---|---|
| Guest address space: `mmap`, `mprotect`, the SIGSEGV handler that commits pages and reports faults | `mem.c` |
| Threads: `pthread_create` | `win32.c` (CreateThread), `boot.c` |
| Time and sleep: `clock_gettime`, `nanosleep` | `win32.c`, `com.c`, `dispatch.c` |
| Files: `fopen` and friends | `win32.c` (game files and saves), `boot.c` (header image, dump), `mem.c`, `com.c`, `swrast.c`, `d3d9_hle.c` (logs, dumps) |
| Graphics output | none yet: `com.c` keeps D3D9 state, `swrast.c` renders a frame offline |
| Sound output | none yet: DirectSound buffers in `com.c` are never played |
| Input | `com.c` (DirectInput `GetDeviceState`) reads keys from `autotest.c` / `PROSTREET_KEYS` |

`lifter/runtime/platform.h` is that seam, with no change in native behaviour. It holds only what wasi-libc cannot provide or what has no output yet:

- memory: reserve the 4 GB guest space, commit a range, make a range read-only (the write watch); install the fault handler and each thread's signal stack. wasm has no page faults: there the space is plain linear memory, commit only records the range, and the native lazy commit (any guest page in `0x10000-0x70000000` is committed on first touch) has to become explicit or a dense layout;
- frame: `plat_present` once per `Present` (native: nothing; `swrast.c` renders frames offline);
- input: `plat_input_poll` fills the DirectInput keyboard or mouse state before the scripted keys are added (native: nothing);
- sound: `plat_audio_create`, `plat_audio_play` and `plat_audio_unlock` for each DirectSound buffer (native: `PROSTREET_WAVDUMP=1` writes the unlocked ranges to `out/audio/`).

Files, clocks, sleep, threads and locks stay on POSIX calls: wasi-libc (`wasm32-wasip1-threads`, as `web/build.sh` uses) has stdio, dirent, `clock_gettime`, `clock_nanosleep` and pthreads, and the page's host already implements the WASI calls under them (`web/src/host`: `path_open`, `fd_read`, `fd_readdir`, `clock_time_get`, `thread-spawn`). Threads need SharedArrayBuffer, so the server must send COOP/COEP headers.

`platform_posix.c` holds the native code (the mmap reservation and the SIGSEGV handler moved there from `mem.c`); `platform_web.c` implements the same calls for the browser. After that, the wasm side mostly edits `platform_web.c` and `web/`, the native side mostly edits game logic, and the shared files change rarely.

## Branches and pull requests

- Work on short branches in `uvindusl/NFSProStreet_online` (both of us can push branches there) and open PRs against **`development`**.
- `development` is where PRs are merged and tested together; once a set of changes is checked there, it is merged into `main`. `main` is what works.
- Merge `development` into your branch at least once a day; keep each PR to one feature or fix.
- A PR that changes a shared file says so in its description, and the other person reviews it.
- Never commit the game image, the unpacked dump, lifted output or anything derived from them (`out/`, `gen/`, `savedata/` are git-ignored).

## A common check

The native scripted runs are the reference. `PROSTREET_SCRIPT` with `PROSTREET_FRAMEDUMP` is deterministic, so the wasm build should take the same script and reach the same states:

| Check | Native evidence |
|---|---|
| Title screen | `PROSTREET_FRAMEDUMP=6700`: the logo and "CLICK to continue" |
| Main menu from a saved profile | `script: frame N: FeMainMenu.fng has control`, N about 5840 |
| First-run Alias flow | the first-run script in `native-runs.md` reaches `FeMainMenu.fng` (frame 12462) |
| Race frame | the Race Day script with `PROSTREET_FRAMEDUMP=999999`: `swrast: frame N: 986 draws ...` |

The unit tests need no game files and should run on both builds: `tests/build_runtime_lifecycle_test.sh`, `tests/build_d3dx_test.sh`. A CI job that builds the runtime and runs them would catch breakage from either side.

## Suggested order

**wasm**
1. The platform seam above (native behaviour unchanged; both test scripts pass).
2. `lifter/runtime` compiled with the wasm toolchain (`deps/` wasi-sdk, as `web/build.sh` uses), graphics off, booting to the first `Present`; compare its log with the native log.
3. Files from the server or OPFS; then input from browser key events into DirectInput.
4. WebGPU behind the D3D9 calls, using the existing shader translation; the title screen at frame 6700 is the first target.

**native**
1. AEMS audio: lift the sound library's module banks at a fixed base, so audio runs as lifted code instead of being skipped.
2. Sound output through the platform layer (gives the Web Audio side something to play).
3. Driving: steering, finishing a lap, the remaining game-state repairs.
