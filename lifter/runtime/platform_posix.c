/* The platform layer for Linux and macOS (platform.h): guest memory as a
 * reserved mapping committed with mprotect, the SIGSEGV handler that commits
 * pages on demand and reports real faults, and no frame, input or sound
 * output (PROSTREET_WAVDUMP writes the sound to files). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "rt.h"
#include "platform.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <execinfo.h>
#if defined(__aarch64__)
#include <asm/sigcontext.h>
#endif
#include <unistd.h>

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0x4000
#endif

/* win32.c: top of the guest heap arena (fault diagnostics). */
extern uint32_t gh_break(void);

/* ------------------------------------------------------------------ */
/* guest memory                                                        */

uint8_t *plat_mem_reserve(uint64_t size) {
    void *p = mmap(0, (size_t)size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "mem: cannot reserve 4 GB: %s\n", strerror(errno));
        exit(1);
    }
    return (uint8_t *)p;
}

int plat_mem_commit(uint8_t *p, size_t n) {
    return mprotect(p, n, PROT_READ | PROT_WRITE);
}

int plat_mem_readonly(uint8_t *p, size_t n) {
    return mprotect(p, n, PROT_READ);
}

static uint32_t g_wwatch_lo = 0, g_wwatch_hi = 0;
static int g_wwatch_armed = 0;

/* ------------------------------------------------------------------ */
/* fault reporting                                                     */

static uint8_t g_altstack[256 * 1024];

void plat_altstack_install(void) {
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_sp = g_altstack;
    ss.ss_size = sizeof g_altstack;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, 0) != 0)
        fprintf(stderr, "mem: sigaltstack: %s\n", strerror(errno));
}

static void fault_report(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = (ucontext_t *)uc_;
    static __thread int in_fault = 0;
    if (in_fault++) {
        fprintf(stderr, "\n*** RECURSIVE FAULT in signal handler! sig=%d addr=%p\n", sig, si ? si->si_addr : 0);
        _exit(4);
    }
    uintptr_t host_addr = (uintptr_t)si->si_addr;
    uint32_t guest_va = 0;
    int in_guest = 0;
    if (g_mem) {
        uintptr_t base = (uintptr_t)g_mem;
        uintptr_t off = host_addr - base;
        if (off < GSZ) { guest_va = (uint32_t)off; in_guest = 1; }
    }
    int is_write = 0;
    if (uc) {
#if defined(__x86_64__) && defined(REG_ERR)
        is_write = (uc->uc_mcontext.gregs[REG_ERR] & 0x2) != 0;
#elif defined(__aarch64__)
        /* ESR_EL1 data-abort syndrome: WnR (bit 6) is set for a write */
        {
            char *lo = (char *)uc->uc_mcontext.__reserved, *hi = lo + sizeof(uc->uc_mcontext.__reserved);
            struct _aarch64_ctx *h = (struct _aarch64_ctx *)lo;
            /* each record's header must fit before it is read, and its size
             * must keep the next one inside the reserved area */
            while ((char *)h + sizeof *h <= hi && h->magic && h->size >= sizeof *h &&
                   h->size <= (size_t)(hi - (char *)h)) {
                if (h->magic == ESR_MAGIC && h->size >= sizeof(struct esr_context)) {
                    is_write = (((struct esr_context *)h)->esr >> 6) & 1;
                    break;
                }
                h = (struct _aarch64_ctx *)((char *)h + h->size);
            }
        }
#endif
    }
    if (g_wwatch_armed && in_guest && is_write &&
        guest_va >= g_wwatch_lo && guest_va < g_wwatch_hi) {
        fprintf(stderr, "\n*** GUEST WRITE WATCH hit guest_va=0x%08x host=%p\n",
                guest_va, si->si_addr);
#if defined(__x86_64__)
        if (uc) {
            greg_t *g = uc->uc_mcontext.gregs;
            fprintf(stderr, "    host PC %p  (guest function 0x%08x)\n",
                    (void *)g[REG_RIP], guest_fn_from_host((void *)g[REG_RIP]));
            fprintf(stderr, "    eax=%08lx ecx=%08lx edx=%08lx ebx=%08lx\n",
                    (unsigned long)g[REG_RAX], (unsigned long)g[REG_RCX],
                    (unsigned long)g[REG_RDX], (unsigned long)g[REG_RBX]);
            fprintf(stderr, "    esp=%08lx ebp=%08lx esi=%08lx di=%08lx\n",
                    (unsigned long)g[REG_RSP], (unsigned long)g[REG_RBP],
                    (unsigned long)g[REG_RSI], (unsigned long)g[REG_RDI]);
        }
#elif defined(__aarch64__)
        if (uc) {
            fprintf(stderr, "    host PC %p  (guest function 0x%08x)\n",
                    (void *)uc->uc_mcontext.pc,
                    guest_fn_from_host((void *)uc->uc_mcontext.pc));
        }
#endif
        if (g_cur_cpu) {
            CPU *c = g_cur_cpu;
            fprintf(stderr, "    cpu: eip=%08x esp=%08x ebp=%08x eax=%08x ecx=%08x edx=%08x\n",
                    c->eip, c->esp, c->ebp, c->eax, c->ecx, c->edx);
            fprintf(stderr, "    cpu: ebx=%08x esi=%08x edi=%08x\n", c->ebx, c->esi, c->edi);
            if (mem_is_committed(c->esp)) guest_backtrace(c, 24);
        }
        rtlog_dump(24);
        uint64_t plo = (uint64_t)guest_va & ~0x3FFFu;
        mprotect(g_mem + plo, 0x4000, PROT_READ | PROT_WRITE);
        g_wwatch_armed = 0; /* catch first write, then allow progress */
        fprintf(stderr, "    watch: page %08llx set RW, continuing\n",
                (unsigned long long)plo);
        in_fault = 0;
        return;
    }
    /* Auto-commit page at fault address in guest address space and continue silently or with log */
    if (in_guest && guest_va >= 0x10000 && guest_va < 0x70000000) {
        mem_commit(guest_va, 0x4000);
        in_fault = 0;
        return;
    }
    fprintf(stderr, "\n*** GUEST FAULT: %s at host %p guest_va=%s%08x\n",
            sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" :
            sig == SIGILL ? "SIGILL" : sig == SIGFPE ? "SIGFPE" : "signal",
            si->si_addr, in_guest ? "0x" : "(none) ", in_guest ? guest_va : 0u);
#if defined(__x86_64__)
    if (uc) {
        greg_t *g = uc->uc_mcontext.gregs;
        fprintf(stderr, "    host PC %p  (guest function 0x%08x)\n",
                (void *)g[REG_RIP], guest_fn_from_host((void *)g[REG_RIP]));
        fprintf(stderr, "    eax=%08lx ecx=%08lx edx=%08lx ebx=%08lx\n",
                (unsigned long)g[REG_RAX], (unsigned long)g[REG_RCX],
                (unsigned long)g[REG_RDX], (unsigned long)g[REG_RBX]);
        fprintf(stderr, "    esp=%08lx ebp=%08lx esi=%08lx di=%08lx\n",
                (unsigned long)g[REG_RSP], (unsigned long)g[REG_RBP],
                (unsigned long)g[REG_RSI], (unsigned long)g[REG_RDI]);
    }
#elif defined(__aarch64__)
    if (uc) {
        fprintf(stderr, "    host PC %p  (guest function 0x%08x)\n",
                (void *)uc->uc_mcontext.pc,
                guest_fn_from_host((void *)uc->uc_mcontext.pc));
        /* host call chain, innermost first; resolve with `nm -n out/prostreet` */
        void *bt[32];
        int n = backtrace(bt, 32);
        fprintf(stderr, "    host backtrace:");
        for (int i = 0; i < n; i++) fprintf(stderr, " %p", bt[i]);
        fprintf(stderr, "\n");
    }
#endif
    if (g_cur_cpu) {
        CPU *c = g_cur_cpu;
        fprintf(stderr, "    cpu: eip=%08x esp=%08x ebp=%08x eax=%08x ecx=%08x edx=%08x\n",
                c->eip, c->esp, c->ebp, c->eax, c->ecx, c->edx);
        fprintf(stderr, "    cpu: ebx=%08x esi=%08x edi=%08x\n",
                c->ebx, c->esi, c->edi);
        fprintf(stderr, "    fault guest_va=%08x in_guest=%d committed=%d heap_brk=%08x\n",
                guest_va, in_guest, in_guest ? mem_is_committed(guest_va) : 0, gh_break());
        fprintf(stderr, "    cpu: ptr=%p fs_base=%08x gs_base=%08x  (fs:[0] -> %08x)\n",
                (void *)c, c->fs_base, c->gs_base,
                c->fs_base ? MR32(c->fs_base) : 0);
        if (mem_is_committed(c->esp))
            guest_backtrace(c, 24);
    } else {
        fprintf(stderr, "    cpu: <none> (g_cur_cpu not set on this thread)\n");
    }
    rtlog_dump(24);
    _exit(4);
}

void plat_fault_install(void) {
#if defined(__aarch64__)
    /* backtrace() loads its unwinder (and takes the loader lock) on first
     * use; do that here, so the fatal report only walks the stack. */
    { void *bt[2]; (void)backtrace(bt, 2); }
#endif
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fault_report;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    sigaction(SIGILL, &sa, 0);
    sigaction(SIGFPE, &sa, 0);
}

void plat_watch_writes(uint32_t lo, uint32_t hi) {
    if (hi <= lo || !g_mem) return;
    g_wwatch_lo = lo;
    g_wwatch_hi = hi;
    g_wwatch_armed = 1;
    uint64_t plo = (uint64_t)lo & ~0x3FFFu;
    uint64_t phi = ((uint64_t)hi + 0x3FFFu) & ~0x3FFFu;
    if (phi > GSZ) phi = GSZ;
    if (mprotect(g_mem + plo, (size_t)(phi - plo), PROT_READ) != 0)
        fprintf(stderr, "mem: watch mprotect RO failed [%08x,%08x): %s\n", lo, hi, strerror(errno));
    else
        fprintf(stderr, "mem: watch writes [%08x,%08x) pages [%08llx,%08llx)\n",
                lo, hi, (unsigned long long)plo, (unsigned long long)phi);
}

uint32_t plat_process_id(void) { return (uint32_t)getpid(); }

/* ------------------------------------------------------------------ */
/* frame and input: nothing is shown and no host keyboard is read      */

void plat_present(unsigned long frame) { (void)frame; }

void plat_input_poll(uint8_t *state, uint32_t size) { (void)state; (void)size; }

void plat_gpu_ring(void *ctl, uint32_t size) { (void)ctl; (void)size; }

void plat_frame(const uint8_t *bgra, uint32_t w, uint32_t h, uint32_t pitch, long frame) {
    (void)bgra; (void)w; (void)h; (void)pitch; (void)frame;
}

/* ------------------------------------------------------------------ */
/* sound: nothing is played.  PROSTREET_WAVDUMP=1 appends every
 * unlocked range to out/audio/dsbuf_<buf>.pcm, with its format in the
 * .txt next to it.                                                     */

static int wavdump_on(void) {
    static int wav = -1;
    if (wav < 0) { const char *e = getenv("PROSTREET_WAVDUMP"); wav = e && *e == '1'; }
    return wav;
}

void plat_audio_create(uint32_t buf, uint32_t rate, uint32_t channels, uint32_t bits, uint32_t bytes) {
    (void)buf; (void)rate; (void)channels; (void)bits; (void)bytes;
}

void plat_audio_play(uint32_t buf, int playing) { (void)buf; (void)playing; }

void plat_audio_unlock(uint32_t buf, uint32_t offset, const uint8_t *data, uint32_t n) {
    (void)offset;
    if (!wavdump_on()) return;
    char name[64];
    mkdir("out", 0755); mkdir("out/audio", 0755);
    snprintf(name, sizeof name, "out/audio/dsbuf_%08x.txt", buf);
    FILE *f = fopen(name, "r");
    if (f) fclose(f);
    else if ((f = fopen(name, "w"))) {
        /* the format is kept in the buffer object: +28 channels | bits << 16, +32 rate (com.c) */
        fprintf(f, "rate %u channels %u bits %u\n", MR32(buf + 32), MR32(buf + 28) & 0xffff, MR32(buf + 28) >> 16);
        fclose(f);
    }
    snprintf(name, sizeof name, "out/audio/dsbuf_%08x.pcm", buf);
    if ((f = fopen(name, "ab"))) { fwrite(data, 1, n, f); fclose(f); }
}
