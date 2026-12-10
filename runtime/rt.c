/* rt.c - the host side of the translation: guest memory, the loader, the
 * dispatcher and the fatal handlers.
 *
 * This is the first runnable runtime, deliberately small. It maps the
 * executable's sections into a 4 GB guest block, binds every import slot to a
 * reserved guest address so a call into one can be named, and dispatches
 * translated calls through xrc_fns. Imports themselves are not implemented
 * yet: the first one the game calls is reported by name and ends the run,
 * which is the intended way to walk the remaining surface.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xrc_rt.h"

XRC_THREAD u32 xrc_seg_fs, xrc_seg_gs;
u8 *xrc_mem = (u8 *)(unsigned long long)0x7fff0000ull;
volatile int xrc_gil_waiters;
unsigned xrc_tls_slot;

static void die(const char *what, unsigned long long value);

/* ---- per-thread state (xrc.h reaches it through gs:[0x1480 + 8*slot]) ---- */

XrcTls *xrc_tls_new(void) {
    XrcTls *t = (XrcTls *)calloc(1, sizeof(XrcTls));
    if (!t) die("out of memory for the thread block", 0);
    TlsSetValue(xrc_tls_slot, t);
    return t;
}

/* ---- the dispatcher ---- */

static XFn translation_of(u32 a) {
    unsigned lo = 0, hi = xrc_nfns;
    while (lo < hi) {
        unsigned m = (lo + hi) / 2;
        if (xrc_fns[m].addr == a) return xrc_fns[m].fn;
        if (xrc_fns[m].addr < a) lo = m + 1; else hi = m;
    }
    return 0;
}

/* Imports: each slot gets a guest address of its own in this range, so the
 * dispatcher can name the one that was called. */
#define IMP_BASE 0xfff00000u
#define IMP_STRIDE 16u
#define IMP_MAX 4096u

static char imp_name[IMP_MAX][96];
static unsigned imp_count;

static unsigned trace_n;
void xrc_dispatch(XCtx *c, u32 t) {
    if (trace_n < 120) { fprintf(stderr, "  [%u] call %08x from eip %08x esp %08x\
", trace_n, t, c->eip, c->esp); trace_n++; }
    XFn f = translation_of(t);
    if (f) { f(c); return; }

    if (t >= IMP_BASE && t < IMP_BASE + IMP_MAX * IMP_STRIDE) {
        unsigned i = (t - IMP_BASE) / IMP_STRIDE;
        if (i < imp_count) {
            fprintf(stderr, "runtime: import not implemented: %s (eip %08x)\n", imp_name[i], c->eip);
        } else {
            fprintf(stderr, "runtime: import slot %u out of range (eip %08x)\n", i, c->eip);
        }
        fflush(stderr);
        ExitProcess(3);
    }

    fprintf(stderr, "runtime: a call to %08x: no function there (eip %08x, esp %08x, return %08x)\n", t, c->eip, c->esp, *(u32 *)(xrc_mem + c->esp));
    fflush(stderr);
    ExitProcess(3);
}

void xrc_dispatch_ic(XCtx *c, u32 t, XIc *ic) {
    (void)ic;
    xrc_dispatch(c, t);
}

void xrc_imp_enter(u32 slot) { (void)slot; }
void xrc_preempt_n(XCtx *c) { c->pre_n = 0; }
void xrc_spin_yield(void) { SwitchToThread(); }

void xrc_bad_return(XCtx *c, u32 t) { die("returned to an unexpected address from %08x", t); (void)c; }
void xrc_stack_bad(XCtx *c, u32 t, u32 esp, u32 want) { (void)c; (void)esp; die("stack unbalanced after a call to %08x", t); }
void xrc_ud(XCtx *c, u32 a) { (void)c; die("undefined or privileged instruction at %08x", a); }
void xrc_flbad(u32 a) { die("flag mismatch at %08x", a); }
void xrc_abi_violation(u32 target, u32 ra, unsigned mask) { (void)ra; (void)mask; die("ABI violation at %08x", target); }
void xrc_int(XCtx *c, u32 n) { (void)c; die("int %02x", n); }
void xrc_set_seg(XCtx *c, u32 seg, u32 sel) { (void)c; (void)seg; (void)sel; }

static void die(const char *what, unsigned long long value) {
    fprintf(stderr, "runtime: ");
    fprintf(stderr, what, value);
    fprintf(stderr, "\n");
    fflush(stderr);
    ExitProcess(4);
}

/* ---- loading ---- */

static u8 *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open %s", 0);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *d = (u8 *)malloc((size_t)n);
    if (!d) die("cannot allocate %u bytes", (unsigned)n);
    if (fread(d, 1, (size_t)n, f) != (size_t)n) die("cannot read %s", 0);
    fclose(f);
    *size = (size_t)n;
    return d;
}

static u32 rd32(const u8 *d, size_t off) {
    u32 v;
    memcpy(&v, d + off, 4);
    return v;
}

static u16 rd16(const u8 *d, size_t off) {
    u16 v;
    memcpy(&v, d + off, 2);
    return v;
}

/* Loads the sections and binds the import slots. Returns the entry point. */
static u32 load(const char *path) {
    size_t size;
    u8 *d = read_file(path, &size);
    if (rd16(d, 0) != 0x5a4d) die("not an MZ image (%u)", 0);
    size_t pe = rd32(d, 0x3c);
    if (rd32(d, pe) != 0x00004550) die("not a PE image (%u)", 0);

    unsigned nsec = rd16(d, pe + 6);
    unsigned optsz = rd16(d, pe + 20);
    size_t opt = pe + 24;
    u32 base = rd32(d, opt + 28);
    u32 entry = base + rd32(d, opt + 16);
    size_t sectab = opt + optsz;

    if (base != 0x400000u) die("unexpected image base %08x", base);

    for (unsigned i = 0; i < nsec; i++) {
        size_t sh = sectab + i * 40;
        u32 vsize = rd32(d, sh + 8);
        u32 va = rd32(d, sh + 12);
        u32 rawsize = rd32(d, sh + 16);
        u32 rawptr = rd32(d, sh + 20);
        if (!rawsize) continue;
        memcpy(xrc_mem + va, d + rawptr, rawsize < vsize ? rawsize : vsize);
    }

    /* RVA -> file offset, through the section table */
    #define RVA2OFF(rva) ({ \
        u32 _r = (rva); size_t _o = 0; \
        for (unsigned _i = 0; _i < nsec; _i++) { \
            size_t _sh = sectab + _i * 40; \
            u32 _vs = rd32(d, _sh + 8), _va = rd32(d, _sh + 12); \
            u32 _rp = rd32(d, _sh + 20); \
            if (_r >= _va && _r < _va + _vs) { _o = (size_t)_r - _va + _rp; break; } \
        } \
        _o; })

    /* imports: one guest address per slot, and the name it belongs to */
    u32 imp_rva = rd32(d, opt + 104);
    if (imp_rva) {
        size_t desc = RVA2OFF(imp_rva);
        for (;; desc += 20) {
            u32 name_rva = rd32(d, desc + 12);
            if (!name_rva) break;
            const char *dll = (const char *)(d + RVA2OFF(name_rva));
            u32 thunk_rva = rd32(d, desc);
            u32 iat_rva = rd32(d, desc + 16);
            if (!thunk_rva) thunk_rva = iat_rva;
            size_t thunk = RVA2OFF(thunk_rva);
            unsigned k = 0;
            for (;; k++) {
                u32 t = rd32(d, thunk + k * 4);
                if (!t) break;
                if (imp_count >= IMP_MAX) die("more than %u imports", IMP_MAX);
                if (t & 0x80000000u) {
                    snprintf(imp_name[imp_count], sizeof imp_name[0], "%s!#%u", dll, t & 0xffffu);
                } else {
                    const char *fn = (const char *)(d + RVA2OFF(t) + 2);
                    snprintf(imp_name[imp_count], sizeof imp_name[0], "%s!%s", dll, fn);
                }
                *(u32 *)(xrc_mem + base + iat_rva + k * 4) = IMP_BASE + imp_count * IMP_STRIDE;
                imp_count++;
            }
        }
    }

    return entry;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <unmodified Bayonetta.exe>\n", argv[0]);
        return 2;
    }

    fprintf(stderr, "step: start\
"); fflush(stderr);
    xrc_tls_slot = TlsAlloc();
    if (xrc_tls_slot == TLS_OUT_OF_INDEXES) die("no TLS slot (%u)", 0);

    /* xrc.h places guest memory at a fixed host address on x86-64. */
    void *mem = VirtualAlloc((void *)(unsigned long long)XRC_FIXED_BASE,
                             0x100000000ull, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) die("cannot reserve 4 GB of guest memory (%u)", 0);

    fprintf(stderr, "step: memory reserved at %p\
", mem); fflush(stderr);
    u32 entry = load(argv[1]);
    fprintf(stderr, "runtime: %u imports bound, entry %08x\n", imp_count, entry);

    static XCtx c;
    memset(&c, 0, sizeof c);
    c.esp = 0x00f00000u;
    *(u32 *)(((u8 *)(unsigned long long)XRC_FIXED_BASE) + c.esp) = 0; /* return address: nothing has it */
    c.fcw = 0x37f;
    c.mxcsr = 0x1f80;
    c.eflags_sys = 0x202;

    XFn f = translation_of(entry);
    if (!f) die("no translation of the entry point %08x", entry);
    fprintf(stderr, "step: calling entry\
"); fflush(stderr);
    f(&c);

    fprintf(stderr, "runtime: the entry returned to %08x\n", c.eip);
    return 0;
}
