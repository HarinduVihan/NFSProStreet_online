# Wasm runs

The same lift and runtime as the native build ([`native-runs.md`](native-runs.md)), compiled for `wasm32-wasip1-threads`. It runs headless under wasmtime, or in a browser through the page's host (`web/src/host`). Everything game-derived stays out of git: the module is `out/wasm/prostreet.wasm`, and the server reads the game folder from the checkout.

## Tools

These go in `deps/` (git-ignored):

| Tool | Why that version |
|---|---|
| wasi-sdk 26 or later (checked: 34) | standard wasm exception handling (`-wasm-use-legacy-eh=false`) for setjmp/longjmp; wasmtime has no legacy form |
| wasmtime 46 | the last release with wasi-threads (`-S threads`), which the guest threads use |
| Node 20 or later (checked: 22) | Playwright needs it; `npm ci` in `web/`, then `npx playwright install chromium` |

## Build and run

```
scripts/lift_boot.sh artifacts/nfs.exe.unpacked     # the same lift as native
scripts/build_wasm.sh                               # out/wasm/prostreet.wasm
scripts/run_wasm.sh artifacts/nfs.exe.unpacked 600  # under wasmtime; log in out/wasm/boot.log
```

All `PROSTREET_*` switches pass through, `PROSTREET_SCRIPT` included. Saves go in `./savedata`, preopened as `/savedata`: the game's save folder is `<cwd>/savedata`, an absolute path under WASI.

## In a browser

```
(cd web && node build.mjs)                          # the pages: web/dist, web/dist-dev
node web/tools/serve-prostreet.mjs                  # http://localhost:8080, COOP/COEP
node web/tools/browser-prostreet.mjs --secs 300     # headless Chromium; prints the runtime's log
```

The server serves the test page (`/test/hostcheck.html`), the module, and the game folder in the layout the I/O worker reads (`/data-manifest`, 1 MiB blocks, byte ranges). It lists only `game/` and the image, and it listens on 127.0.0.1 only.

The page preopens the game folder as `.` and the saves as `/savedata`, which the browser keeps in its own storage (OPFS). The runner's options:

| Option | What it does |
|---|---|
| `--env PROSTREET_X=Y` | a switch for the runtime, as natively |
| `--keep-save` | keep the saves of the last run (otherwise each run starts without a profile) |
| `--seed` | start from the server's copy of `savedata.base`, as the native runs restore it |
| `--shot out.png --every 30` | turn on `PROSTREET_LIVE=60` and save a picture of the page's canvas every 30 s |
| `--gpu` | draw with WebGPU instead ([below](#webgpu)); with `--shot`, the pictures are the back buffer read back |

`PROSTREET_LIVE=N` draws every Nth frame with the software renderer (`swrast.c`) and hands it to the page, which draws it on a canvas. It's slow, but it shows the running game with no GPU at all.

### WebGPU

With `PROSTREET_GPU=1` the runtime writes the GPU command stream ([`webgpu-plan.md`](webgpu-plan.md)) to a ring the page replays with WebGPU (`hostcheck.html?gpu`, `web/src/psgpu/player.ts`). To watch it in a desktop Chrome, open the page the runner prints with `gpu=1` instead of `gpu=offscreen`:

```
http://localhost:8080/test/hostcheck.html?wasm=/prostreet.wasm&pages=40960&pool=32&preopen=.&savepreopen=/savedata&save=prostreet-test&seed=1&fresh=1&gpu=1&arg=artifacts/nfs.exe.unpacked&env=PROSTREET_GPU=1
```

The keyboard reaches the game on that page (Enter, arrows, Esc), and so does the sound: the first click or key press starts it (browsers start audio only after one). Headless Chromium can run WebGPU (SwiftShader, `--enable-unsafe-webgpu`) but loses the device as soon as a WebGPU canvas presents, so `--gpu` uses `gpu=offscreen`: the frames are drawn but not shown, and `--shot` reads the back buffer back.

## Checked

| Check | Wasm (browser) | Native |
|---|---|---|
| First-run script from `native-runs.md`: profile created, main menu | frame 12462 | frame 12462 |
| Saved profile, `frames=5700,key=28,tap=28:FeMainMenu.fng` | frame 5842 | frame 5842 |
| Speed with no software frames | ~59 fps (paced at 60) | 60 |
| Title screen, main menu | drawn on the canvas (`PROSTREET_LIVE`), menus included | `PROSTREET_FRAMEDUMP` |
| Race Day race driven by the AI (`ai` step, PR #29), from `--seed` | race ended at frame 18959; result, rewards, back to the hub; the race drawn on the canvas | race ended at frame 18994 |

| WebGPU (`--gpu`, from `--seed`) | intro movie, title screen, menus, car select and a Race Day race drawn by WebGPU with no WebGPU errors; the GPU process stays under 500 MB; 10–20 fps on SwiftShader in a loaded VM | a race frame replayed offline (`gpurec-play.mjs`) matches `swrast`'s dump of it |

| Sound (`--gpu` or `--shot`, from `--seed`) | the game's mix plays through the page's AudioWorklet: 44,100 frames a second in and out, 10–25 ms queued, 7 underruns in 2.5 minutes | `PROSTREET_WAVDUMP=1` |

## Sound

The game mixes everything itself (EA's mixer, run as lifted code) into one streaming DirectSound buffer: 22,050 Hz stereo, written a 1 KB block at a time just ahead of the play cursor. `platform_web.c` takes each block written into that buffer while it plays, converts it to float, resamples it to 44.1 kHz and appends it to the ring that `web/src/audio`'s AudioWorklet plays (NFSU2's, `web/runtime/web/audio_proto.h`, host kind 2). The game never waits for the page: a block that doesn't fit, because nothing is playing yet, is dropped. `PROSTREET_SOUND=0` turns it off.

## What the wasm build needed

- **Short reads:** WASI runtimes return short reads for large requests. `ReadFile`/`WriteFile` now loop until the count or the end of the file.
- **Non-UTF-8 names:** a directory holding a non-UTF-8 name can't be listed under WASI (EILSEQ). The case-insensitive path lookup then tries upper case, lower case and capitalized spellings.
- **Stack depth:** a page can't size the engine stack, about 1 MB in a Chrome worker. SecuROM's obfuscated calls (`push A; push B; ret`) in a loop nested host frames: the loop at `0x52bbd0` runs 9500 times. In wasm their continuation is now a real tail call (`PUSHRET_CONT`, `cpu.h`). The `push A; jmp B` form is a tail call too: `0x1a1594e` drains a queue that way, nesting once per entry, so the slower the frame the deeper it went (it overflowed on the way into a race under WebGPU).
- **Host thread stacks:** in wasm these are only the C shadow stack, so they're 16 MB for the main thread and 4 MB for the others (`rt.h`), not native's 1 GB and 64 MB.
- **`_endthreadex`:** it jumps back to the thread entry, since wasi has no `pthread_exit`.
- **Process id:** `plat_process_id` replaces `getpid`.
- **Watchdog:** `PROSTREET_WATCHDOG=N` prints each guest thread's stack and the last runtime events every N seconds. Wasm has no signals to interrupt a stuck run.

## Not done

- The rest of WebGPU: [`webgpu-plan.md`](webgpu-plan.md) lists what the player doesn't replay yet.
- The real page (`web/src/main.ts`) instead of the test page.
