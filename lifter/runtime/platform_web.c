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
#include <string.h>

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

/* Sound: the page's AudioWorklet plays a ring of float32 stereo frames at
 * 44.1 kHz (web/runtime/web/audio_proto.h, web/src/audio: NFSU2's, registered
 * as kind 2).  ProStreet's own mixer (EA's, run as lifted code) writes its
 * output into one streaming DirectSound buffer, a block at a time just ahead
 * of the play cursor (com.c moves the cursor on the wall clock).  So each
 * block written into the playing stream buffer is the next stretch of sound:
 * it is converted to float, resampled to 44.1 kHz and appended to the ring.
 * The stream is the first playing buffer written to a few times in a row
 * (the others hold one-shot sounds the game never streams).  When the page
 * does not consume (no context yet, suspended before the first click) a
 * block that does not fit is dropped: the game never waits for the page.
 * PROSTREET_SOUND=0: no ring, no sound. */
#include "../../web/runtime/web/audio_proto.h"
#include <stdatomic.h>
#define AUDIO_KIND 2
#define NBUF 2048                       /* the game makes a buffer per sound effect, and frees none we hear of */
static struct { uint32_t buf, rate, ch, bits, playing, writes; } g_snd[NBUF];
static AudioRing *g_ring;
static uint32_t g_stream;                 /* the stream buffer, once known */
static float g_prev[2];                   /* resampling: the last input frame of the previous block */
static double g_pos;                      /* resampling: the next output's position in input frames, from the block start */
static uint32_t g_dropped;

static int snd_slot(uint32_t buf) {
    for (int i = 0; i < NBUF; i++) if (g_snd[i].buf == buf) return i;
    for (int i = 0; i < NBUF; i++) if (!g_snd[i].buf) { g_snd[i].buf = buf; return i; }
    return -1;
}

void plat_audio_create(uint32_t buf, uint32_t rate, uint32_t channels, uint32_t bits, uint32_t bytes) {
    (void)bytes;
    int i = snd_slot(buf);
    if (i < 0) return;
    g_snd[i].rate = rate; g_snd[i].ch = channels; g_snd[i].bits = bits; g_snd[i].playing = 0; g_snd[i].writes = 0;
}

void plat_audio_play(uint32_t buf, int playing) {
    int i = snd_slot(buf);
    if (i >= 0) { g_snd[i].playing = (uint32_t)playing; g_snd[i].writes = 0; }
    if (!playing || g_ring) return;
    const char *e = getenv("PROSTREET_SOUND");
    if (e && !strcmp(e, "0")) return;
    g_ring = calloc(1, sizeof *g_ring);
    if (!g_ring) return;
    g_ring->h[AR_MAGIC] = AUDIO_MAGIC; g_ring->h[AR_VERSION] = AUDIO_VERSION;
    g_ring->h[AR_FRAMES] = AUDIO_RING_FRAMES; g_ring->h[AR_RATE] = AUDIO_RATE;
    g_ring->h[AR_MODE] = AR_MODE_RING; g_ring->h[AR_TARGET] = 2048;
    host_register(AUDIO_KIND, g_ring, (int)sizeof *g_ring);
    fprintf(stderr, "audio: ring for the page (%u frames at %u Hz)\n", AUDIO_RING_FRAMES, AUDIO_RATE);
}

static float snd_sample(const uint8_t *p, uint32_t bits) {
    return bits == 8 ? ((int)p[0] - 128) / 128.0f : (int16_t)(p[0] | p[1] << 8) / 32768.0f;
}

void plat_audio_unlock(uint32_t buf, uint32_t offset, const uint8_t *data, uint32_t n) {
    (void)offset;
    int i = snd_slot(buf);
    if (i < 0 || !g_ring || !g_snd[i].playing || !g_snd[i].rate || (g_snd[i].bits != 16 && g_snd[i].bits != 8)) return;
    if (!g_stream) {
        if (++g_snd[i].writes < 4) return;
        g_stream = buf;
        fprintf(stderr, "audio: stream buffer %#x (%u Hz, %u ch, %u bit)\n", buf, g_snd[i].rate, g_snd[i].ch, g_snd[i].bits);
    }
    if (buf != g_stream) return;
    uint32_t ch = g_snd[i].ch ? g_snd[i].ch : 1, fb = ch * (g_snd[i].bits / 8), nf = fb ? n / fb : 0;
    if (!nf) return;
    double step = (double)g_snd[i].rate / AUDIO_RATE;
    uint32_t w = atomic_load_explicit(&g_ring->h[AR_W], memory_order_acquire), r = atomic_load_explicit(&g_ring->h[AR_R], memory_order_acquire);
    uint32_t room = AUDIO_RING_FRAMES - (w - r), need = (uint32_t)(nf / step) + 2, k = 0;
    if (w - r > AUDIO_RING_FRAMES) room = 0;
    if (need > room) { g_dropped++; g_pos -= nf; if (g_pos < -1) g_pos = 0; return; }
    /* linear interpolation; position p in [-1, nf - 1): -1 .. 0 lies between the last frame of the previous block
     * and this block's first */
    for (double p = g_pos; p < (double)nf - 1; p += step) {
        int j = (int)(p < 0 ? -1 : (int)p);
        double t = p - j;
        for (uint32_t c = 0; c < 2; c++) {
            uint32_t cc = ch > 1 ? c : 0;
            float a = j < 0 ? g_prev[c] : snd_sample(data + (size_t)j * fb + cc * (g_snd[i].bits / 8), g_snd[i].bits);
            float b = snd_sample(data + (size_t)(j + 1) * fb + cc * (g_snd[i].bits / 8), g_snd[i].bits);
            g_ring->pcm[((w + k) & (AUDIO_RING_FRAMES - 1)) * 2 + c] = (float)(a + (b - a) * t);
        }
        k++;
        g_pos = p + step;
    }
    g_pos -= nf;
    for (uint32_t c = 0; c < 2; c++) g_prev[c] = snd_sample(data + (size_t)(nf - 1) * fb + (ch > 1 ? c : 0) * (g_snd[i].bits / 8), g_snd[i].bits);
    atomic_store_explicit(&g_ring->h[AR_W], w + k, memory_order_release);
    atomic_fetch_add_explicit(&g_ring->h[AR_MIXED], k, memory_order_relaxed);
}

/* The GPU command stream (gpu_rec.h): the page replays it with WebGPU. */
#include "gpu_rec.h"
void plat_gpu_ring(void *ctl, uint32_t size) { host_register(GR_KIND, ctl, (int)size); }
