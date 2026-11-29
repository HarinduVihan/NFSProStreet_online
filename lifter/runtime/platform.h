/* The platform layer: the calls the runtime makes that differ between the
 * native build and the browser (wasm) build.  platform_posix.c implements
 * them for Linux and macOS; a wasm build links platform_web.c instead
 * (docs/parallel-work.md, "The seam").
 *
 * Files, clocks, sleeping, threads and locks are not here: wasi-libc
 * (wasm32-wasip1-threads) provides stdio, dirent, clock_gettime,
 * clock_nanosleep and pthreads, and the page's host implements the WASI
 * calls under them (web/src/host).  What wasi lacks is virtual memory and
 * signals, and what the runtime has no output for yet is the frame, the
 * keyboard and the sound: those are below. */
#ifndef PROSTREET_PLATFORM_H
#define PROSTREET_PLATFORM_H
#include <stddef.h>
#include <stdint.h>

/* ---- guest memory ----
 * The guest address space is GSZ bytes at one host address.  Natively it is
 * reserved with no access and committed on demand: a guest access to an
 * uncommitted page faults, and the fault handler commits it (guest addresses
 * 0x10000-0x70000000) or reports the fault and exits.  wasm has no page
 * faults: there the space is ordinary linear memory, commit only records the
 * range, and a bad access is a bounds trap. */
uint8_t *plat_mem_reserve(uint64_t size);           /* exits on failure */
int plat_mem_commit(uint8_t *p, size_t n);          /* make [p, p+n) read/write; 0 on success */
int plat_mem_readonly(uint8_t *p, size_t n);        /* write watch (debugging); 0 on success */

/* Guest faults: install the handler that commits pages on demand and reports
 * real faults (guest registers, backtraces, the runtime log), and give each
 * thread an alternate stack for it.  mem_watch_write_range (mem.c) arms the
 * one-shot write watch the handler reports. */
void plat_fault_install(void);
void plat_altstack_install(void);
void plat_watch_writes(uint32_t lo, uint32_t hi);

/* The process id the guest sees (TEB, GetCurrentProcessId). */
uint32_t plat_process_id(void);

/* ---- frame ----
 * Called once per IDirect3DDevice9::Present, after the runtime's own
 * per-frame work (frame dumps, scripted input) and before the frame pacing.
 * Natively nothing is shown (swrast.c renders frames offline). */
void plat_present(unsigned long frame);

/* A frame drawn in software (swrast.c, PROSTREET_LIVE): `bgra` is the
 * guest's colour buffer, w x h pixels of 4 bytes (B, G, R, A), rows `pitch`
 * bytes apart.  Natively nothing is shown; the wasm build hands it to the
 * page. */
void plat_frame(const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t pitch, long frame);

/* ---- input ----
 * IDirectInputDevice8::GetDeviceState: `state` is the guest buffer, already
 * cleared, `size` bytes (256 keyboard scan codes; 16 or 20 for
 * DIMOUSESTATE(2)).  The host sets 0x80 for each key or button it holds down;
 * scripted keys (PROSTREET_KEYS, PROSTREET_SCRIPT) are added after this. */
void plat_input_poll(uint8_t *state, uint32_t size);

/* The GPU command stream's ring (gpu_rec.h GrCtl, `size` bytes): the wasm
 * build hands it to the page (host kind GR_KIND), which replays it with
 * WebGPU.  Natively nothing (the stream goes to a file there). */
void plat_gpu_ring(void *ctl, uint32_t size);

/* ---- sound ----
 * DirectSound buffers are guest memory; the game's mixer locks a range,
 * writes it and unlocks it.  `buf` names the buffer object (a guest
 * address).  Natively nothing is played: PROSTREET_WAVDUMP=1 writes each
 * unlocked range to out/audio/. */
void plat_audio_create(uint32_t buf, uint32_t rate, uint32_t channels, uint32_t bits, uint32_t bytes);
void plat_audio_play(uint32_t buf, int playing);
void plat_audio_unlock(uint32_t buf, uint32_t offset, const uint8_t *data, uint32_t n);

#endif
