/* Guest memory: the whole 4 GB address space is reserved and the regions
 * actually in use are committed (made readable/writable) on demand, through
 * the platform layer (platform.h; platform_posix.c reserves it PROT_NONE, so
 * a bad guest access is a diagnosable SIGSEGV with a guest address, not a
 * host crash somewhere in the lifted C). */
#include "rt.h"
#include "platform.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __wasm__
uint8_t *g_mem = 0;
#endif
volatile unsigned char g_guest_lock = 0;
uint8_t g_cbits[1u << 16] = {0};   /* one bit per 16 KB page, 64 KB bitmap for 4 GB */
__thread CPU *g_cur_cpu = 0;       /* thread-local: see rt.h */

uint32_t g_itrace[ITRACE_SIZE];
uint64_t g_itrace_n = 0;
uint32_t g_watch_addr = 0, g_watch_val = 0, g_watch_prev_ip = 0;
uint32_t *g_cov = 0;
uint32_t g_last_fn = 0;
int g_prof_on = 0;

RtLog g_rtlog[RTLOG_SIZE];
uint64_t g_rtlog_n = 0;

int g_guest_exited = 0;
int g_exit_code = 0;

void rtlog(uint32_t kind, uint32_t a, uint32_t b, uint32_t c) {
    RtLog *e = &g_rtlog[(uint32_t)g_rtlog_n & (RTLOG_SIZE - 1u)];
    e->kind = kind; e->a = a; e->b = b; e->c = c;
    g_rtlog_n++;
}

static uint64_t g_committed = 0;

void mem_init(void) {
#ifdef __wasm__
    (void)plat_mem_reserve(GSZ);   /* guest memory is linear memory from 0 */
    memset(g_cbits, 0, sizeof g_cbits);
    /* Natively a guest access commits any page in 0x10000-0x70000000 on first
     * touch (platform_posix.c), so the runtime's committed checks pass for it;
     * wasm has no faults, so that range counts as committed from the start. */
    for (uint32_t pg = 0x10000u >> 14; pg < (0x70000000u >> 14) && ((uint64_t)pg << 14) < GSZ; pg++)
        g_cbits[pg >> 3] |= (uint8_t)(1u << (pg & 7));
#else
    g_mem = plat_mem_reserve(GSZ);
    memset(g_cbits, 0, sizeof g_cbits);
#endif
    fprintf(stderr, "mem: guest space reserved at %p (%llu MB)\n",
            (void *)g_mem, (unsigned long long)(GSZ >> 20));
}

void mem_commit(uint32_t addr, uint32_t size) {
    if (!size) return;
    uint64_t lo = addr & ~0x3FFF;
    uint64_t hi = ((uint64_t)addr + size + 0x3FFF) & ~0x3FFF;
    if (hi > GSZ) hi = GSZ;
    if (lo >= hi) return;
    if (plat_mem_commit(g_mem + lo, (size_t)(hi - lo)) != 0) {
        fprintf(stderr, "mem_commit(%08x,%u): %s\n",
                addr, size, strerror(errno));
        exit(1);
    }
    for (uint64_t pg = lo >> 14; pg < (hi >> 14); pg++)
        g_cbits[pg >> 3] |= (uint8_t)(1u << (pg & 7));
    g_committed += hi - lo;
}

/* PE loader.  The Phase 0 image is flat (raw offset == RVA) but this loader
 * follows the section table so a normally packed file also loads. */
int mem_load_pe(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "mem: cannot open %s: %s\n", path, strerror(errno)); return 1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    long fsz = ftell(f);
    if (fsz < 0x200) { fclose(f); fprintf(stderr, "mem: %s is too small\n", path); return 1; }
    rewind(f);
    uint8_t *buf = malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) {
        fprintf(stderr, "mem: cannot read %s\n", path); fclose(f); free(buf); return 1;
    }
    fclose(f);

    if (buf[0] != 'M' || buf[1] != 'Z') { fprintf(stderr, "mem: %s: no MZ\n", path); free(buf); return 1; }
    uint32_t peoff = *(uint32_t *)(buf + 0x3c);
    if (peoff + 0x18 > (uint32_t)fsz || *(uint32_t *)(buf + peoff) != 0x00004550u) {
        fprintf(stderr, "mem: %s: no PE header\n", path); free(buf); return 1;
    }
    uint8_t *fh = buf + peoff + 4;
    uint16_t nsec = *(uint16_t *)(fh + 2);
    uint16_t optsz = *(uint16_t *)(fh + 16);
    uint8_t *opt = fh + 20;
    uint32_t image_base = *(uint32_t *)(opt + 28);
    uint32_t size_image = *(uint32_t *)(opt + 56);
    uint32_t size_hdr = *(uint32_t *)(opt + 60);
    uint32_t entry = *(uint32_t *)(opt + 16);
    if (size_image == 0) { fprintf(stderr, "mem: SizeOfImage is 0\n"); free(buf); return 1; }
    if (image_base != 0x400000u)
        fprintf(stderr, "mem: warning: ImageBase is %08x, expected 00400000\n", image_base);

    mem_commit(image_base, size_image);
    memset(g_mem + image_base, 0, size_image);
    uint32_t hdr = size_hdr < (uint32_t)fsz ? size_hdr : (uint32_t)fsz;
    memcpy(g_mem + image_base, buf, hdr);

    uint8_t *sh = opt + optsz;
    uint32_t copied = 0;
    for (uint16_t i = 0; i < nsec; i++, sh += 40) {
        uint32_t vsize = *(uint32_t *)(sh + 8);
        uint32_t rva   = *(uint32_t *)(sh + 12);
        uint32_t rsize = *(uint32_t *)(sh + 16);
        uint32_t rptr  = *(uint32_t *)(sh + 20);
        uint32_t n = rsize < vsize ? rsize : vsize;
        if (!n) continue;
        if (rva + n > size_image) {
            fprintf(stderr, "mem: section %u runs past SizeOfImage\n", i);
            free(buf); return 1;
        }
        if ((uint64_t)rptr + n > (uint64_t)fsz) {
            fprintf(stderr, "mem: section %u raw data past EOF\n", i);
            free(buf); return 1;
        }
        memcpy(g_mem + image_base + rva, buf + rptr, n);
        copied += n;
    }
    free(buf);
    fprintf(stderr, "mem: loaded %s: ImageBase %08x, SizeOfImage %08x (%u sections, %u bytes), entry %08x\n",
            path, image_base, size_image, nsec, copied, image_base + entry);
    return 0;
}

/* Overlay one section of a clean image onto the loaded guest image.  The
 * unpacked artifact is a dump of a running process, so its .data carries
 * live heap pointers from that process (e.g. the allocator's free list at
 * 0xb4dd10).  The retail exe's .data has the initial values the game's own
 * initialisers expect; its .text is byte-identical to the artifact's. */
int mem_overlay_section(const char *path, const char *want) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "mem: overlay: cannot open %s: %s\n", path, strerror(errno)); return 1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 1; }
    long fsz = ftell(f);
    if (fsz < 0x200) { fclose(f); fprintf(stderr, "mem: overlay: %s is too small\n", path); return 1; }
    rewind(f);
    uint8_t *buf = malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) {
        fprintf(stderr, "mem: overlay: cannot read %s\n", path); fclose(f); free(buf); return 1;
    }
    fclose(f);

    uint32_t peoff = *(uint32_t *)(buf + 0x3c);
    if (peoff + 0x18 > (uint32_t)fsz || *(uint32_t *)(buf + peoff) != 0x00004550u) {
        fprintf(stderr, "mem: overlay: %s: no PE header\n", path); free(buf); return 1;
    }
    uint8_t *fh = buf + peoff + 4;
    uint16_t nsec = *(uint16_t *)(fh + 2);
    uint16_t optsz = *(uint16_t *)(fh + 16);
    uint8_t *opt = fh + 20;
    uint32_t image_base = *(uint32_t *)(opt + 28);
    uint8_t *sh = opt + optsz;
    for (uint16_t i = 0; i < nsec; i++, sh += 40) {
        const char *nm = (const char *)(sh);
        if (strncmp(nm, want, 8) != 0) continue;
        uint32_t vsize = *(uint32_t *)(sh + 8);
        uint32_t rva   = *(uint32_t *)(sh + 12);
        uint32_t rsize = *(uint32_t *)(sh + 16);
        uint32_t rptr  = *(uint32_t *)(sh + 20);
        uint32_t n = rsize < vsize ? rsize : vsize;
        if ((uint64_t)rptr + n > (uint64_t)fsz) {
            fprintf(stderr, "mem: overlay: %s raw data past EOF\n", want); free(buf); return 1;
        }
        memcpy(g_mem + image_base + rva, buf + rptr, n);
        fprintf(stderr, "mem: overlaid %s from %s: %u bytes at %08x\n",
                want, path, n, image_base + rva);
        free(buf);
        return 0;
    }
    fprintf(stderr, "mem: overlay: %s has no %s section\n", path, want);
    free(buf);
    return 1;
}

/* fault handling lives in the platform layer */
void mem_fault_handler_install(void) { plat_fault_install(); }
void mem_altstack_install(void) { plat_altstack_install(); }
void mem_watch_write_range(uint32_t lo, uint32_t hi) { plat_watch_writes(lo, hi); }

void mem_report(void) {
    fprintf(stderr, "  committed guest memory : %.1f MB in %llu pages\n",
            (double)g_committed / 1048576.0, (unsigned long long)(g_committed >> 14));
}

void itrace_dump(int n) { (void)n; }
void watch_report_change(uint32_t culprit_ip, uint32_t oldv, uint32_t newv) {
    (void)culprit_ip; (void)oldv; (void)newv;
}
#ifndef HOOK_SITE
#define HOOK_SITE(va) (va##u)
#endif

int hdfont_hook(CPU *c, uint32_t ip);
int gamefix_hook(CPU *c, uint32_t ip);
int aems_hook(CPU *c, uint32_t ip);

void guest_hook(CPU *c, uint32_t ip) {
    if (hdfont_hook(c, ip)) return;
    if (gamefix_hook(c, ip)) return;
    if (aems_hook(c, ip)) return;
}

int gamefix_hook_ret(CPU *c, uint32_t ip);
int guest_hook_ret(CPU *c, uint32_t ip) { return gamefix_hook_ret(c, ip); }
