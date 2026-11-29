/* The platform layer for the wasm build (platform.h).  Guest memory is the
 * module's linear memory from address 0 to GUEST_END (cpu.h); the runtime's
 * own data, heap and stacks live above it (wasm-ld --global-base=GUEST_END).
 * There are no page faults: an access past the memory's end traps.
 *
 * This first version is headless, for running under a WASI runtime
 * (wasmtime) to compare boot logs with the native build: nothing is shown,
 * no keyboard is read and nothing is played.  The browser host fills these
 * in (web/src/host; gpu_web.c, input_web.c and audio_web.c in web/runtime/web
 * do the same jobs for NFSU2). */
#include "rt.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>

/* the host's nfsu2.register: tells the page where a shared block lives (game-worker.ts) */
__attribute__((import_module("nfsu2"), import_name("register"))) int host_register(int kind, void *ptr, int size);

/* ------------------------------------------------------------------ */
/* guest memory                                                        */

static void mem_need(uint64_t end) {
    uint64_t have = (uint64_t)__builtin_wasm_memory_size(0) << 16;
    if (end <= have) return;
    if (__builtin_wasm_memory_grow(0, (size_t)((end - have + 0xffff) >> 16)) == (size_t)-1) {
        fprintf(stderr, "mem: cannot grow wasm memory to %llu MB\n", (unsigned long long)(end >> 20));
        exit(1);
    }
}

uint8_t *plat_mem_reserve(uint64_t size) {
    /* the runtime's data sits above the guest span, so the memory is at
     * least that big already; this only checks it */
    mem_need(size);
    return (uint8_t *)0;
}

int plat_mem_commit(uint8_t *p, size_t n) {
    return (uint64_t)(uintptr_t)p + n <= GSZ ? 0 : -1;
}

int plat_mem_readonly(uint8_t *p, size_t n) {
    (void)p; (void)n;
    return -1;                       /* no page protection in wasm */
}

/* ------------------------------------------------------------------ */
/* faults: a bad access traps and the host reports it                  */

void plat_fault_install(void) {}
void plat_altstack_install(void) {}

void plat_watch_writes(uint32_t lo, uint32_t hi) {
    fprintf(stderr, "mem: write watch [%08x,%08x) is not available in the wasm build\n", lo, hi);
}

uint32_t plat_process_id(void) { return 1000; }

/* ------------------------------------------------------------------ */
/* frame, input, sound: headless                                       */

void plat_present(unsigned long frame) { (void)frame; }

/* The page's picture of a software-drawn frame (PROSTREET_LIVE), registered
 * with the host as kind 8: 4 words (magic "FRM1", sequence, width, height),
 * then width x height RGBA pixels.  The sequence is odd while a frame is
 * being written and even when it is whole, so the page copies only whole
 * frames. */
#define FRAME_KIND 8
#define FRAME_MAX_W 1920
#define FRAME_MAX_H 1080
void plat_frame(const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t pitch, long frame) {
    static uint32_t *buf;
    (void)frame;
    if (w > FRAME_MAX_W || h > FRAME_MAX_H) return;
    if (!buf) {
        size_t size = 16 + (size_t)FRAME_MAX_W * FRAME_MAX_H * 4;
        if (!(buf = calloc(1, size))) return;
        buf[0] = 0x314d5246u;                       /* "FRM1" */
        host_register(FRAME_KIND, buf, (int)size);
    }
    __atomic_add_fetch(&buf[1], 1, __ATOMIC_SEQ_CST);   /* odd: writing */
    buf[2] = w; buf[3] = h;
    uint8_t *out = (uint8_t *)(buf + 4);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = bgra + (size_t)y * pitch;
        uint8_t *o = out + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++, s += 4, o += 4) { o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255; }
    }
    __atomic_add_fetch(&buf[1], 1, __ATOMIC_SEQ_CST);   /* even: whole */
}

/* The page's keyboard and mouse buttons, registered with the host as kind 9:
 * 256 DirectInput scan codes then 8 mouse buttons, each 0x80 while held (the
 * page writes them from its key and mouse events). */
#define KEYS_KIND 9
void plat_input_poll(uint8_t *state, uint32_t size) {
    static uint8_t *keys;
    if (!keys) {
        if (!(keys = calloc(1, 264))) return;
        host_register(KEYS_KIND, keys, 264);
    }
    if (size == 256) {
        for (uint32_t i = 0; i < 256; i++) state[i] |= __atomic_load_n(&keys[i], __ATOMIC_RELAXED);
    } else if (size == 16 || size == 20) {            /* DIMOUSESTATE(2): buttons from +12 */
        for (uint32_t i = 0; i < size - 12 && i < 8; i++) state[12 + i] |= __atomic_load_n(&keys[256 + i], __ATOMIC_RELAXED);
    }
}

void plat_audio_create(uint32_t buf, uint32_t rate, uint32_t channels, uint32_t bits, uint32_t bytes) {
    (void)buf; (void)rate; (void)channels; (void)bits; (void)bytes;
}

void plat_audio_play(uint32_t buf, int playing) { (void)buf; (void)playing; }

void plat_audio_unlock(uint32_t buf, uint32_t offset, const uint8_t *data, uint32_t n) {
    (void)buf; (void)offset; (void)data; (void)n;
}

/* The GPU command stream (gpu_rec.h): the page replays it with WebGPU. */
#include "gpu_rec.h"
void plat_gpu_ring(void *ctl, uint32_t size) { host_register(GR_KIND, ctl, (int)size); }
