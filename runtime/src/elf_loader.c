/*
 * elf_loader.c - Clean-room Linux x86-64 ELF64 loader, PLT/GOT HLE binder,
 * Cranelift JIT bridge, thread attachment, and symbolized backtraces.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ol.h"
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

uint64_t ol_image_base, ol_image_size, ol_code_lo, ol_code_hi, ol_entry;
char ol_gamedir[1024];
char ol_userdir[1024];
int  ol_trace;

/* ------------------------------------------------------------------ logging */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_logf;

void ol_log(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_mu);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "outlast", buf);
#endif
    fputs(buf, stderr);
    if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', stderr);
    if (!g_logf) {
        const char *p = getenv("OL_LOGFILE");
        if (p && *p) g_logf = fopen(p, "a");
    }
    if (g_logf) {
        fputs(buf, g_logf);
        if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', g_logf);
        fflush(g_logf);
    }
    pthread_mutex_unlock(&g_log_mu);
}

static void jit_log_cb(const char *msg)
{
    if (msg) ol_log("%s", msg);
}

/* ------------------------------------------------------------------ symbol table */
typedef struct { uint64_t addr, size; const char *name; } sym_t;
static sym_t *g_syms;
static size_t g_nsyms;
static char  *g_strtab;

static int cmp_sym(const void *a, const void *b)
{
    uint64_t aa = ((const sym_t *)a)->addr;
    uint64_t bb = ((const sym_t *)b)->addr;
    return (aa > bb) - (aa < bb);
}

const char *ol_sym_name(uint64_t va, uint64_t *off_out)
{
    if (!g_syms || !g_nsyms) return NULL;
    size_t lo = 0, hi = g_nsyms;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        if (g_syms[mid].addr <= va) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return NULL;
    const sym_t *s = &g_syms[lo - 1];
    uint64_t end = s->size ? s->addr + s->size : s->addr + 0x10000;
    if (va >= s->addr && va < end) {
        if (off_out) *off_out = va - s->addr;
        return s->name;
    }
    return NULL;
}

void ol_backtrace(SeCpu *c)
{
    if (!c) return;
    uint64_t off = 0;
    const char *sn = ol_sym_name(c->rip, &off);
    ol_log("  rip %#llx (%s+%#llx) rsp %#llx rdi %#llx rsi %#llx rdx %#llx rcx %#llx rax %#llx",
           (unsigned long long)c->rip, sn ? sn : "?", (unsigned long long)off,
           (unsigned long long)c->r[R_RSP], (unsigned long long)c->r[R_RDI],
           (unsigned long long)c->r[R_RSI], (unsigned long long)c->r[R_RDX],
           (unsigned long long)c->r[R_RCX], (unsigned long long)c->r[R_RAX]);
    uint64_t rsp = c->r[R_RSP];
    if (rsp < 0x10000) return;
    int shown = 0;
    for (uint64_t p = rsp; p < rsp + 0x4000 && shown < 20; p += 8) {
        uint64_t v = 0;
        memcpy(&v, (const void *)(uintptr_t)p, 8);
        if (v >= ol_code_lo && v < ol_code_hi) {
            uint64_t soff = 0;
            const char *fn = ol_sym_name(v, &soff);
            ol_log("  [rsp+%#llx] %#llx %s+%#llx",
                   (unsigned long long)(p - rsp), (unsigned long long)v,
                   fn ? fn : "?", (unsigned long long)soff);
            shown++;
        }
    }
}

void ol_fatal(SeCpu *c, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ol_log("FATAL: %s", buf);
    ol_backtrace(c);
    fflush(stderr);
    _exit(3);
}

/* ------------------------------------------------------------------ HLE export registry & slots */
#define EXP_HT_SIZE 4096
static struct { const char *name; ol_fn fn; } g_exp_ht[EXP_HT_SIZE];

static uint32_t str_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h;
}

void ol_register(const ol_export_t *tab)
{
    for (; tab->name; tab++) {
        uint32_t h = str_hash(tab->name) & (EXP_HT_SIZE - 1);
        while (g_exp_ht[h].name && strcmp(g_exp_ht[h].name, tab->name) != 0)
            h = (h + 1) & (EXP_HT_SIZE - 1);
        g_exp_ht[h].name = tab->name;
        g_exp_ht[h].fn = tab->fn;
    }
}

ol_fn ol_find_export(const char *name)
{
    if (!name) return NULL;
    uint32_t h = str_hash(name) & (EXP_HT_SIZE - 1);
    while (g_exp_ht[h].name) {
        if (strcmp(g_exp_ht[h].name, name) == 0) return g_exp_ht[h].fn;
        h = (h + 1) & (EXP_HT_SIZE - 1);
    }
    return NULL;
}

typedef struct { const char *name; ol_fn fn; } slot_t;
static slot_t g_slots[OL_HLE_SLOTS];
static uint32_t g_nslots = 1; /* slot 0 reserved */
static pthread_mutex_t g_slot_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread uint32_t t_cur_slot;

typedef struct {
    int used;
    long tid;
    const char *volatile cur_fn;
    const char *volatile last_fn;
    volatile uint64_t last_ret;
    volatile uint64_t calls;
    volatile uint64_t arg0, arg1;
} thr_watch_t;

static thr_watch_t g_thr_watch[64];
static pthread_mutex_t g_thr_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread int t_wslot = -1;

static int get_wslot(void)
{
    if (t_wslot >= 0) return t_wslot;
    pthread_mutex_lock(&g_thr_mu);
    for (int i = 0; i < 64; i++) {
        if (!g_thr_watch[i].used) {
            g_thr_watch[i].used = 1;
            g_thr_watch[i].tid = (long)gettid();
            t_wslot = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_thr_mu);
    return t_wslot;
}

void ol_dump_threads(void)
{
    for (int i = 0; i < 64; i++) {
        if (!g_thr_watch[i].used) continue;
        uint64_t off = 0;
        const char *sym = ol_sym_name(g_thr_watch[i].last_ret, &off);
        ol_log("[watch] tid=%ld calls=%llu in=%s last=%s from=%#llx (%s+%#llx) a0=%#llx a1=%#llx",
               g_thr_watch[i].tid,
               (unsigned long long)g_thr_watch[i].calls,
               g_thr_watch[i].cur_fn ? g_thr_watch[i].cur_fn : "-",
               g_thr_watch[i].last_fn ? g_thr_watch[i].last_fn : "-",
               (unsigned long long)g_thr_watch[i].last_ret,
               sym ? sym : "?", (unsigned long long)off,
               (unsigned long long)g_thr_watch[i].arg0,
               (unsigned long long)g_thr_watch[i].arg1);
    }
}

const char *ol_current_hostfn(void)
{
    return (t_cur_slot < g_nslots && g_slots[t_cur_slot].name) ? g_slots[t_cur_slot].name : "?";
}

static void unimpl_import(SeCpu *c)
{
    ol_fatal(c, "unimplemented import '%s'", ol_current_hostfn());
}

uint64_t ol_hostfn(const char *name, ol_fn fn)
{
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 1; i < g_nslots; i++) {
        if (g_slots[i].fn == fn && g_slots[i].name && strcmp(g_slots[i].name, name) == 0) {
            pthread_mutex_unlock(&g_slot_mu);
            return OL_HLE_VA(i);
        }
    }
    if (g_nslots >= OL_HLE_SLOTS) {
        pthread_mutex_unlock(&g_slot_mu);
        ol_fatal(NULL, "out of HLE slots (%u)", g_nslots);
    }
    uint32_t idx = g_nslots++;
    g_slots[idx].name = strdup(name);
    g_slots[idx].fn = fn ? fn : unimpl_import;
    pthread_mutex_unlock(&g_slot_mu);
    return OL_HLE_VA(idx);
}

const char *ol_hostfn_name(uint64_t va)
{
    if (!OL_IS_HLE(va)) return NULL;
    uint32_t idx = (uint32_t)((va - OL_HLE_BASE) / OL_HLE_STRIDE);
    return idx < g_nslots ? g_slots[idx].name : NULL;
}

/* O(1) PLT stub VA -> HLE slot mapping + .init section VA */
static uint64_t g_plt_base, g_plt_end;
static uint32_t *g_plt_slots;
static size_t g_plt_count;
static uint64_t g_init_va, g_init_sz;

static void dispatch_slot(SeCpu *c, uint32_t idx)
{
    slot_t *s = &g_slots[idx];
    if (ol_trace) ol_log("[imp] %s(rdi=%#llx rsi=%#llx rdx=%#llx)",
                         s->name ? s->name : "?",
                         (unsigned long long)c->r[R_RDI],
                         (unsigned long long)c->r[R_RSI],
                         (unsigned long long)c->r[R_RDX]);
    int ws = get_wslot();
    const char *prev_fn = NULL;
    if (ws >= 0) {
        uint64_t ret_va = 0;
        memcpy(&ret_va, (const void *)(uintptr_t)c->r[R_RSP], 8);
        prev_fn = g_thr_watch[ws].cur_fn;
        g_thr_watch[ws].cur_fn = s->name;
        g_thr_watch[ws].last_fn = s->name;
        g_thr_watch[ws].last_ret = ret_va;
        g_thr_watch[ws].arg0 = c->r[R_RDI];
        g_thr_watch[ws].arg1 = c->r[R_RSI];
        g_thr_watch[ws].calls++;
    }
    uint32_t prev = t_cur_slot;
    t_cur_slot = idx;
    s->fn(c);
    t_cur_slot = prev;
    if (ws >= 0) g_thr_watch[ws].cur_fn = prev_fn;
}

/* ------------------------------------------------------------------ CPUID / XGETBV */
static int32_t se_cpuid_cb(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t *out)
{
    (void)ctx; (void)subleaf;
    out[0] = out[1] = out[2] = out[3] = 0;
    switch (leaf) {
    case 0:
        out[0] = 1;
        out[1] = 0x756e6547u; /* GenuineIntel */
        out[3] = 0x49656e69u;
        out[2] = 0x6c65746eu;
        break;
    case 1:
        out[0] = 0x000306A9u;
        out[1] = 0x00040800u;
        out[2] = (1u << 0) | (1u << 9) | (1u << 19) | (1u << 20); /* SSE3, SSSE3, SSE4.1, SSE4.2 */
        out[3] = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 11)
               | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;
    case 0x80000000u:
        out[0] = 0x80000001u;
        break;
    case 0x80000001u:
        out[2] = 1u;
        out[3] = (1u << 29) | (1u << 20) | (1u << 11);
        break;
    default:
        break;
    }
    return 1;
}

static int32_t se_xgetbv_cb(void *ctx, uint32_t xcr, uint64_t *out)
{
    (void)ctx;
    *out = (xcr == 0) ? 0x3ull : 0ull;
    return 1;
}

/* ------------------------------------------------------------------ JIT -> Host bridge */
static int32_t se_dispatch_bridge(SeCpu *sc, uint64_t target)
{
    if (target == g_init_va && g_init_sz > 0) {
        /* Execute every E8 rel32 call inside ELF .init (call_gmon_start, frame_dummy, __do_global_ctors_aux). */
        uint64_t ret_addr = 0;
        memcpy(&ret_addr, (const void *)(uintptr_t)sc->r[R_RSP], 8);
        const uint8_t *b = (const uint8_t *)(uintptr_t)g_init_va;
        for (uint64_t off = 0; off + 5 <= g_init_sz; off++) {
            if (b[off] == 0xE8) {
                int32_t rel = 0;
                memcpy(&rel, b + off + 1, 4);
                uint64_t callee = g_init_va + off + 5ull + (uint64_t)(int64_t)rel;
                if (callee >= ol_code_lo && callee < ol_code_hi) {
                    ol_call(sc, callee, 0);
                }
                off += 4;
            }
        }
        sc->r[R_RSP] += 8;
        sc->rip = ret_addr;
        return SE_OK;
    }

    uint32_t slot = 0;
    if (OL_IS_HLE(target)) {
        slot = (uint32_t)((target - OL_HLE_BASE) / OL_HLE_STRIDE);
    } else if (target >= g_plt_base && target < g_plt_end) {
        size_t pi = (size_t)((target - g_plt_base) >> 4);
        if (pi < g_plt_count) slot = g_plt_slots[pi];
        if (!slot) {
            /* Follow `ff 25 disp32` PLT jmp if unindexed */
            const uint8_t *b = (const uint8_t *)(uintptr_t)target;
            if (b[0] == 0xFF && b[1] == 0x25) {
                int32_t disp = 0;
                memcpy(&disp, b + 2, 4);
                uint64_t got_va = target + 6ull + (uint64_t)(int64_t)disp;
                uint64_t dst = 0;
                memcpy(&dst, (const void *)(uintptr_t)got_va, 8);
                if (OL_IS_HLE(dst)) slot = (uint32_t)((dst - OL_HLE_BASE) / OL_HLE_STRIDE);
            }
        }
    }

    if (!slot || slot >= g_nslots) {
        ol_fatal(sc, "dispatch to unknown target %#llx (not in code %#llx..%#llx or PLT %#llx..%#llx)",
                 (unsigned long long)target,
                 (unsigned long long)ol_code_lo, (unsigned long long)ol_code_hi,
                 (unsigned long long)g_plt_base, (unsigned long long)g_plt_end);
    }

    /* At entry [rsp] holds guest return address; stack args start at [rsp+8]. */
    uint64_t ret_addr = 0;
    memcpy(&ret_addr, (const void *)(uintptr_t)sc->r[R_RSP], 8);
    dispatch_slot(sc, slot);
    sc->r[R_RSP] += 8;
    sc->rip = ret_addr;
    return SE_OK;
}

/* ------------------------------------------------------------------ Thread CPU & Host->Guest call */
static __thread SeCpu *t_cpu;
static __thread uint8_t *t_stack;
static __thread size_t   t_stack_sz;
static __thread uint8_t *t_tcb_mem;

void ol_thread_attach(SeCpu *c)
{
    if (!t_stack) {
        t_stack_sz = 16u << 20;
        t_stack = mmap(NULL, t_stack_sz, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (t_stack == MAP_FAILED) ol_fatal(NULL, "guest stack mmap failed");
    }
    if (!t_tcb_mem) {
        /* 8 KB TCB buffer; fs_base sits in the middle so both +offset (fs:0x28 stack canary)
         * and -offset TLS accesses stay safely mapped. */
        t_tcb_mem = calloc(1, 8192);
        uint64_t fs_va = (uint64_t)(uintptr_t)(t_tcb_mem + 4096);
        uint64_t self = fs_va;
        uint64_t canary = 0x59a3f71c84e2b900ULL;
        memcpy(t_tcb_mem + 4096 + 0x00, &self, 8);
        memcpy(t_tcb_mem + 4096 + 0x10, &self, 8);
        memcpy(t_tcb_mem + 4096 + 0x28, &canary, 8);
    }
    memset(c, 0, sizeof *c);
    c->r[R_RSP] = ((uint64_t)(uintptr_t)(t_stack + t_stack_sz) - 256ull) & ~15ull;
    c->flags = 0x202;
    c->defined_flags = 0x8D5;
    c->mxcsr = 0x1F80;
    c->fs_base = (uint64_t)(uintptr_t)(t_tcb_mem + 4096);
    c->dispatch = se_dispatch_bridge;
    c->cpuid = se_cpuid_cb;
    c->xgetbv = se_xgetbv_cb;
    c->call_limit = 16384;
    c->step_limit = UINT64_MAX;
    c->error = SE_OK;
    t_cpu = c;
}

void ol_thread_detach(void)
{
    if (t_stack) { munmap(t_stack, t_stack_sz); t_stack = NULL; t_stack_sz = 0; }
    if (t_tcb_mem) { free(t_tcb_mem); t_tcb_mem = NULL; }
    t_cpu = NULL;
}

SeCpu *ol_thread_cpu(void)
{
    if (!t_cpu) {
        SeCpu *c = calloc(1, sizeof *c);
        ol_thread_attach(c);
    }
    return t_cpu;
}

uint64_t ol_callv(SeCpu *c, uint64_t target, int n_int, const uint64_t *iargs, int n_fp, const double *fargs)
{
    if (!c) c = ol_thread_cpu();
    if (!target) ol_fatal(c, "ol_call to NULL");

    /* Save caller state so nested host->guest callbacks (qsort, expat, audio, ctors) never clobber caller. */
    uint64_t saved_r[16];
    uint8_t  saved_xmm[16][16];
    uint64_t saved_rip = c->rip, saved_flags = c->flags;
    uint32_t saved_depth = c->call_depth;
    int32_t  saved_err = c->error;
    memcpy(saved_r, c->r, sizeof saved_r);
    memcpy(saved_xmm, c->xmm, sizeof saved_xmm);

    /* Ensure 16-byte alignment before pushing sentinel return address (so at callee entry RSP % 16 == 8). */
    uint64_t rsp = (c->r[R_RSP] - 128ull) & ~15ull;
    int stack_args = n_int > 6 ? (n_int - 6) : 0;
    if (stack_args & 1) rsp -= 8; /* keep 16-byte alignment before push */
    for (int i = stack_args - 1; i >= 0; i--) {
        rsp -= 8;
        memcpy((void *)(uintptr_t)rsp, &iargs[6 + i], 8);
    }
    uint64_t sentinel_ret = 0xDEADC0DE00000001ULL;
    rsp -= 8;
    memcpy((void *)(uintptr_t)rsp, &sentinel_ret, 8);
    c->r[R_RSP] = rsp;

    static const int ireg[6] = { R_RDI, R_RSI, R_RDX, R_RCX, R_R8, R_R9 };
    for (int i = 0; i < n_int && i < 6; i++) c->r[ireg[i]] = iargs[i];
    for (int i = 0; i < n_fp && i < 8; i++) {
        memset(c->xmm[i], 0, 16);
        memcpy(c->xmm[i], &fargs[i], 8);
    }
    c->error = SE_OK;

    int32_t rc = w64_jit_call(c, target);
    uint64_t ret = c->r[R_RAX];
    if (rc != SE_OK) {
        ol_fatal(c, "JIT execution failed rc=%d err=%d target=%#llx rip=%#llx",
                 rc, c->error, (unsigned long long)target, (unsigned long long)c->rip);
    }

    memcpy(c->r, saved_r, sizeof saved_r);
    memcpy(c->xmm, saved_xmm, sizeof saved_xmm);
    c->rip = saved_rip;
    c->flags = saved_flags;
    c->call_depth = saved_depth;
    c->error = saved_err;
    return ret;
}

uint64_t ol_call(SeCpu *c, uint64_t target, int n_int, ...)
{
    uint64_t iargs[16];
    va_list ap;
    va_start(ap, n_int);
    for (int i = 0; i < n_int && i < 16; i++) iargs[i] = va_arg(ap, uint64_t);
    va_end(ap);
    return ol_callv(c, target, n_int, iargs, 0, NULL);
}

/* ------------------------------------------------------------------ ELF64 loader */
static void fake_rtti_trap(SeCpu *c)
{
    ol_fatal(c, "unhandled C++ RTTI vtable call");
}

static uint64_t g_fake_rtti_vtbl[11];

int ol_load_elf(const char *elf_path)
{
    int fd = open(elf_path, O_RDONLY);
    if (fd < 0) { ol_log("[elf] cannot open %s: %s", elf_path, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) { close(fd); return -1; }
    size_t fsz = (size_t)st.st_size;
    uint8_t *file = mmap(NULL, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) { ol_log("[elf] mmap file failed"); return -1; }

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)file;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_machine != EM_X86_64) {
        ol_log("[elf] not an x86-64 ELF64 binary: %s", elf_path);
        munmap(file, fsz);
        return -1;
    }

    /* 1. Compute full virtual span of PT_LOAD segments */
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(file + eh->e_phoff);
    uint64_t vmin = UINT64_MAX, vmax = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t lo = ph[i].p_vaddr & ~0xFFFULL;
        uint64_t hi = (ph[i].p_vaddr + ph[i].p_memsz + 0xFFFULL) & ~0xFFFULL;
        if (lo < vmin) vmin = lo;
        if (hi > vmax) vmax = hi;
    }
    if (vmin >= vmax) { munmap(file, fsz); return -1; }

    size_t img_sz = (size_t)(vmax - vmin);
    void *mapped = mmap((void *)(uintptr_t)vmin, img_sz, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (mapped == MAP_FAILED || (uint64_t)(uintptr_t)mapped != vmin) {
        ol_log("[elf] mmap at %#llx (%zu bytes) failed: %s",
               (unsigned long long)vmin, img_sz, strerror(errno));
        munmap(file, fsz);
        return -1;
    }
    memset(mapped, 0, img_sz);

    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_filesz > 0) {
            memcpy((void *)(uintptr_t)ph[i].p_vaddr, file + ph[i].p_offset, ph[i].p_filesz);
        }
    }
    ol_image_base = vmin;
    ol_image_size = img_sz;
    ol_entry = eh->e_entry;

    /* 2. Locate sections */
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(file + eh->e_shoff);
    const char *shstr = (const char *)(file + sh[eh->e_shstrndx].sh_offset);
    const Elf64_Shdr *s_text = NULL, *s_fini = NULL, *s_init = NULL, *s_plt = NULL;
    const Elf64_Shdr *s_dynsym = NULL, *s_dynstr = NULL, *s_relaplt = NULL, *s_reladyn = NULL;
    const Elf64_Shdr *s_symtab = NULL, *s_strtab = NULL;

    for (int i = 0; i < eh->e_shnum; i++) {
        const char *nm = shstr + sh[i].sh_name;
        if (!strcmp(nm, ".text"))     s_text = &sh[i];
        else if (!strcmp(nm, ".init")) s_init = &sh[i];
        else if (!strcmp(nm, ".fini")) s_fini = &sh[i];
        else if (!strcmp(nm, ".plt"))  s_plt = &sh[i];
        else if (!strcmp(nm, ".dynsym")) s_dynsym = &sh[i];
        else if (!strcmp(nm, ".dynstr")) s_dynstr = &sh[i];
        else if (!strcmp(nm, ".rela.plt")) s_relaplt = &sh[i];
        else if (!strcmp(nm, ".rela.dyn")) s_reladyn = &sh[i];
        else if (!strcmp(nm, ".symtab")) s_symtab = &sh[i];
        else if (!strcmp(nm, ".strtab")) s_strtab = &sh[i];
    }

    if (!s_text || !s_dynsym || !s_dynstr) {
        ol_log("[elf] missing required sections (.text/.dynsym/.dynstr)");
        munmap(file, fsz);
        return -1;
    }

    ol_code_lo = s_text->sh_addr;
    ol_code_hi = s_fini ? (s_fini->sh_addr + s_fini->sh_size) : (s_text->sh_addr + s_text->sh_size);
    if (s_init) { g_init_va = s_init->sh_addr; g_init_sz = s_init->sh_size; }

    /* 3. Bind .rela.plt and .rela.dyn */
    const Elf64_Sym *dynsyms = (const Elf64_Sym *)(file + s_dynsym->sh_offset);
    size_t ndynsyms = s_dynsym->sh_size / sizeof(Elf64_Sym);
    const char *dynstr = (const char *)(file + s_dynstr->sh_offset);

    uint64_t rtti_trap = ol_hostfn("__rtti_trap", fake_rtti_trap);
    for (int i = 0; i < 11; i++) g_fake_rtti_vtbl[i] = rtti_trap;

    int total_imp = 0, unimpl = 0;
    if (s_plt && s_relaplt) {
        g_plt_base = s_plt->sh_addr;
        g_plt_end = s_plt->sh_addr + s_plt->sh_size;
        g_plt_count = s_plt->sh_size >> 4;
        g_plt_slots = calloc(g_plt_count + 1, sizeof(uint32_t));

        const Elf64_Rela *rp = (const Elf64_Rela *)(file + s_relaplt->sh_offset);
        size_t nrp = s_relaplt->sh_size / sizeof(Elf64_Rela);
        for (size_t i = 0; i < nrp; i++) {
            uint32_t si = ELF64_R_SYM(rp[i].r_info);
            if (si >= ndynsyms) continue;
            const char *nm = dynstr + dynsyms[si].st_name;
            ol_fn fn = ol_find_export(nm);
            if (!fn) unimpl++;
            total_imp++;
            uint64_t hle_va = ol_hostfn(nm, fn);
            uint32_t slot = (uint32_t)((hle_va - OL_HLE_BASE) / OL_HLE_STRIDE);
            /* Write sentinel into .got.plt entry */
            memcpy((void *)(uintptr_t)rp[i].r_offset, &hle_va, 8);
            /* Index PLT stub i+1 -> slot */
            if (i + 1 < g_plt_count) g_plt_slots[i + 1] = slot;
        }
    }

    if (s_reladyn) {
        const Elf64_Rela *rd = (const Elf64_Rela *)(file + s_reladyn->sh_offset);
        size_t nrd = s_reladyn->sh_size / sizeof(Elf64_Rela);
        for (size_t i = 0; i < nrd; i++) {
            uint32_t rt = ELF64_R_TYPE(rd[i].r_info);
            uint32_t si = ELF64_R_SYM(rd[i].r_info);
            const char *nm = (si < ndynsyms) ? (dynstr + dynsyms[si].st_name) : "";
            if (rt == R_X86_64_COPY) {
                if (!strcmp(nm, "stdin"))       { FILE *p = stdin;  memcpy((void *)(uintptr_t)rd[i].r_offset, &p, 8); }
                else if (!strcmp(nm, "stdout")) { FILE *p = stdout; memcpy((void *)(uintptr_t)rd[i].r_offset, &p, 8); }
                else if (!strcmp(nm, "stderr")) { FILE *p = stderr; memcpy((void *)(uintptr_t)rd[i].r_offset, &p, 8); }
                else if (strstr(nm, "class_type_info")) {
                    size_t csz = dynsyms[si].st_size <= sizeof(g_fake_rtti_vtbl) ? dynsyms[si].st_size : sizeof(g_fake_rtti_vtbl);
                    memcpy((void *)(uintptr_t)rd[i].r_offset, g_fake_rtti_vtbl, csz);
                } else {
                    ol_log("[elf] unhandled COPY reloc %s at %#llx", nm, (unsigned long long)rd[i].r_offset);
                }
            } else if (rt == R_X86_64_GLOB_DAT) {
                uint64_t val = 0;
                if (si < ndynsyms && dynsyms[si].st_shndx != 0) {
                    val = dynsyms[si].st_value;
                } else if (nm[0] && strcmp(nm, "__gmon_start__") != 0 && strcmp(nm, "_Jv_RegisterClasses") != 0) {
                    ol_fn fn = ol_find_export(nm);
                    if (fn) val = ol_hostfn(nm, fn);
                }
                memcpy((void *)(uintptr_t)rd[i].r_offset, &val, 8);
            } else if (rt == R_X86_64_RELATIVE) {
                uint64_t val = ol_image_base + (uint64_t)rd[i].r_addend;
                memcpy((void *)(uintptr_t)rd[i].r_offset, &val, 8);
            }
        }
    }

    /* 4. Parse .symtab for exact function boundaries & symbolized backtraces */
    uint64_t *func_ranges = NULL;
    size_t nfunc_ranges = 0;
    if (s_symtab && s_strtab) {
        g_strtab = malloc(s_strtab->sh_size);
        memcpy(g_strtab, file + s_strtab->sh_offset, s_strtab->sh_size);
        const Elf64_Sym *sy = (const Elf64_Sym *)(file + s_symtab->sh_offset);
        size_t nsy = s_symtab->sh_size / sizeof(Elf64_Sym);
        g_syms = malloc(nsy * sizeof(sym_t));
        func_ranges = malloc(nsy * 2 * sizeof(uint64_t));
        for (size_t i = 0; i < nsy; i++) {
            if (ELF64_ST_TYPE(sy[i].st_info) == STT_FUNC && sy[i].st_value >= ol_code_lo && sy[i].st_value < ol_code_hi) {
                g_syms[g_nsyms].addr = sy[i].st_value;
                g_syms[g_nsyms].size = sy[i].st_size;
                g_syms[g_nsyms].name = g_strtab + sy[i].st_name;
                g_nsyms++;
                if (sy[i].st_size > 0) {
                    func_ranges[nfunc_ranges * 2 + 0] = sy[i].st_value;
                    func_ranges[nfunc_ranges * 2 + 1] = sy[i].st_value + sy[i].st_size;
                    nfunc_ranges++;
                }
            }
        }
        qsort(g_syms, g_nsyms, sizeof(sym_t), cmp_sym);
    }

    munmap(file, fsz);

    ol_log("[elf] loaded %s at %#llx (%zu MB), entry %#llx, code %#llx..%#llx, %d imports (%d unimpl), %zu funcs",
           elf_path, (unsigned long long)ol_image_base, ol_image_size >> 20,
           (unsigned long long)ol_entry, (unsigned long long)ol_code_lo, (unsigned long long)ol_code_hi,
           total_imp, unimpl, nfunc_ranges);

    /* 5. Initialize Clean-Room Cranelift Lazy JIT */
    char cdir[1200];
    snprintf(cdir, sizeof cdir, "%s/jit_cache", ol_userdir[0] ? ol_userdir : ".");
    mkdir(cdir, 0777);
    w64_jit_set_log_hook((void *)(uintptr_t)jit_log_cb);
    int rc = ol_jit_init_elf(ol_image_base, (const uint8_t *)(uintptr_t)ol_image_base, ol_image_size,
                             ol_code_lo, ol_code_hi, func_ranges, nfunc_ranges, cdir);
    free(func_ranges);
    if (rc != 0) {
        ol_log("[jit] ol_jit_init_elf failed (%d)", rc);
        return -1;
    }
    uint64_t comp = 0, cached = 0, aot = ol_jit_aot_count();
    w64_jit_stats(&comp, &cached);
    if (aot > 0) {
        ol_log("[jit] Outlast AOT+Lazy ready (%llu AOT precompiled + %llu cached functions from %s)",
               (unsigned long long)aot, (unsigned long long)cached, cdir);
    } else {
        ol_log("[jit] Outlast Lazy JIT ready (%llu cached functions from %s)",
               (unsigned long long)cached, cdir);
    }
    return 0;
}

int ol_run(int argc, char **argv)
{
    SeCpu *c = ol_thread_cpu();
    /* Push Linux ELF _start initial stack frame: [rsp]=argc, [rsp+8]=argv[0]..NULL, envp[0]..NULL */
    uint64_t rsp = (c->r[R_RSP] - 512ull) & ~15ull;
    uint64_t *sp = (uint64_t *)(uintptr_t)rsp;
    int k = 0;
    sp[k++] = (uint64_t)argc;
    for (int i = 0; i < argc; i++) sp[k++] = (uint64_t)(uintptr_t)argv[i];
    sp[k++] = 0; /* argv terminator */
    sp[k++] = 0; /* envp terminator */
    c->r[R_RSP] = rsp;
    c->r[R_RDX] = 0; /* rtld_fini = NULL */

    ol_log("[run] entering _start at %#llx (argc=%d argv[0]=%s)",
           (unsigned long long)ol_entry, argc, argc > 0 ? argv[0] : "");
    int32_t rc = w64_jit_call(c, ol_entry);
    ol_log("[run] _start returned rc=%d rax=%#llx", rc, (unsigned long long)c->r[R_RAX]);
    return (int)c->r[R_RAX];
}
