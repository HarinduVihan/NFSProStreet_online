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

void plat_input_poll(uint8_t *state, uint32_t size) { (void)state; (void)size; }

void plat_audio_create(uint32_t buf, uint32_t rate, uint32_t channels, uint32_t bits, uint32_t bytes) {
    (void)buf; (void)rate; (void)channels; (void)bits; (void)bytes;
}

void plat_audio_play(uint32_t buf, int playing) { (void)buf; (void)playing; }

void plat_audio_unlock(uint32_t buf, uint32_t offset, const uint8_t *data, uint32_t n) {
    (void)buf; (void)offset; (void)data; (void)n;
}
