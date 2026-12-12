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
#include <stddef.h>
#include <time.h>
#include <d3d9.h>
#include <d3dx9.h>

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

/* The translated function that contains address a: what a return address on
 * the guest stack means. The table is sorted by address. */
static u32 fn_start_of(u32 a) {
    unsigned lo = 0, hi = xrc_nfns;
    u32 best = 0;
    while (lo < hi) {
        unsigned m = (lo + hi) / 2;
        if (xrc_fns[m].addr <= a) { best = xrc_fns[m].addr; lo = m + 1; } else hi = m;
    }
    return best;
}

/* Imports: each slot gets a guest address of its own in this range, so the
 * dispatcher can name the one that was called. */
#define IMP_BASE 0xfff00000u
#define IMP_STRIDE 16u
#define IMP_MAX 4096u

static char imp_name[IMP_MAX][96];
static void (*imp_fn[IMP_MAX])(XCtx *);
static struct { u32 idx, ret; } imp_ring[4096];
static unsigned imp_ring_n;
/* first-call order per import: the startup story, in order */
static unsigned char imp_seen[IMP_MAX];
static u32 imp_first[IMP_MAX];
static u32 imp_hist[IMP_MAX];           /* call count per import, for XRC_WATCH */
static volatile XCtx *g_main_ctx;       /* the main guest thread's context, for diagnostics */
static u32 g_main_hist[32];             /* last dispatches on the main thread */
static unsigned g_main_hi;
static unsigned imp_nfirst;
static unsigned imp_count;

/* stack argument i of a cdecl/stdcall import (0-based, past the return address) */
/* XRC_DEBUG=1: per-call detail that is noise in a normal run. XRC_WATCH=1
 * keeps the periodic progress summary on top of it. */
static int dbg(void) { static int on = -1; if (on < 0) on = getenv("XRC_DEBUG") ? 1 : 0; return on; }
static u32 arg_i(XCtx *c, int i) { return *(u32 *)(xrc_mem + c->esp + 4 + 4 * i); }
static void *arg_p(XCtx *c, int i) { return xrc_mem + arg_i(c, i); }
static void ret_cdecl(XCtx *c) { c->eip = *(u32 *)(xrc_mem + c->esp); c->esp += 4; }
static void ret_std(XCtx *c, unsigned bytes) { c->eip = *(u32 *)(xrc_mem + c->esp); c->esp += 4 + bytes; }

/* ---- the imports implemented so far ---- */

static CRITICAL_SECTION g_heap_lock;
static CRITICAL_SECTION g_cs_lock;

static u32 xrc_guest_heap = 0x20000000u;
static u32 g_last_error;

/* ExitProcess takes the loader lock, and DXVK has threads of its own: a fatal
 * path that calls it can deadlock instead of exiting, which makes every later
 * failure look like "still running". Fatal paths terminate the process. */
static void fatal_exit(unsigned code) {
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), code);
    for (;;) Sleep(1000);
}

static void *galloc(u32 n) {
    EnterCriticalSection(&g_heap_lock);
    u32 a = xrc_guest_heap;
    xrc_guest_heap = (xrc_guest_heap + n + 15u) & ~15u;
    LeaveCriticalSection(&g_heap_lock);
    return xrc_mem + a;
}

static void imp_GetSystemTimeAsFileTime(XCtx *c) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    memcpy(arg_p(c, 0), &ft, 8);
    ret_std(c, 4);
}

static void imp_GetCurrentProcessId(XCtx *c) { c->eax = GetCurrentProcessId(); ret_std(c, 0); }
/* The pool stores the id returned here next to each slot and matches on it when
 * a worker exits; a constant would make every worker find slot zero. */
static void imp_GetCurrentThreadId(XCtx *c) { c->eax = (u32)GetCurrentThreadId(); ret_std(c, 0); }
static void imp_GetTickCount(XCtx *c) { c->eax = GetTickCount(); ret_std(c, 0); }

static void imp_QueryPerformanceCounter(XCtx *c) {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    *(u64 *)arg_p(c, 0) = (u64)v.QuadPart;
    c->eax = 1;
    ret_std(c, 4);
}

static void imp_GetVersion(XCtx *c) { c->eax = 0x0a280105u; ret_std(c, 0); }

static void imp_IsProcessorFeaturePresent(XCtx *c) {
    u32 f = arg_i(c, 0);
    c->eax = (f == 10 /* PF_SSE2_INSTRUCTIONS_AVAILABLE */ || f == 23 /* PF_SSE3 */) ? 1 : 0;
    ret_std(c, 4);
}

static void imp_GetStartupInfoA(XCtx *c) {
    memset(arg_p(c, 0), 0, 68);
    *(u32 *)arg_p(c, 0) = 68;
    ret_std(c, 4);
}

static void imp_GetStartupInfoW(XCtx *c) {
    memset(arg_p(c, 0), 0, 104);
    *(u32 *)arg_p(c, 0) = 104;
    ret_std(c, 4);
}

/* Guest copies of the ANSI/WIDE command line and environment, constant for the
 * run: 41,466 translated functions must never see a host pointer. */
static u32 g_cmd_a, g_cmd_w, g_env_w;

static void imp_GetCommandLineA(XCtx *c) { c->eax = g_cmd_a; ret_std(c, 0); }
static void imp_GetCommandLineW(XCtx *c) { c->eax = g_cmd_w; ret_std(c, 0); }
static void imp_GetEnvironmentStringsW(XCtx *c) { c->eax = g_env_w; ret_std(c, 0); }
static void imp_FreeEnvironmentStringsW(XCtx *c) { c->eax = 1; ret_std(c, 4); }

static void imp_GetModuleHandleA(XCtx *c) { c->eax = 0x00400000u; ret_std(c, 4); }
static void imp_GetModuleHandleW(XCtx *c) { c->eax = 0x00400000u; ret_std(c, 4); }
static void imp_GetProcAddress(XCtx *c) { u32 n = arg_i(c, 1); fprintf(stderr, "runtime: GetProcAddress(0x%08x, \"%s\")\n", arg_i(c, 0), n ? (const char *)(xrc_mem + n) : "(ordinal)"); c->eax = 0; ret_std(c, 8); }

static void imp_GetLastError(XCtx *c) { c->eax = g_last_error; ret_std(c, 0); }
static void imp_SetLastError(XCtx *c) { g_last_error = arg_i(c, 0); ret_std(c, 4); }

static void imp_VirtualAlloc(XCtx *c) {
    u32 want = arg_i(c, 0);
    u32 size = arg_i(c, 1);
    void *p = galloc(size ? size : 0x1000);
    if (want && want != (u32)((u8 *)p - xrc_mem)) {
        /* the caller asked for a fixed address: serve it if it is free */
        u32 a = want;
        xrc_guest_heap = (a + size + 15u) & ~15u;
        p = xrc_mem + a;
    }
    memset(p, 0, size ? size : 0x1000);
    c->eax = (u32)((u8 *)p - xrc_mem);
    ret_std(c, 16);
}

static void imp_VirtualFree(XCtx *c) { c->eax = 1; ret_std(c, 12); }
static void imp_VirtualProtect(XCtx *c) { c->eax = 1; ret_std(c, 16); }
static void imp_VirtualQuery(XCtx *c) { c->eax = 0; ret_std(c, 12); }

static void imp_HeapCreate(XCtx *c) { c->eax = 0x00b00000u; ret_std(c, 12); }
static void imp_HeapDestroy(XCtx *c) { c->eax = 1; ret_std(c, 4); }

static void imp_HeapAlloc(XCtx *c) {
    u32 n = arg_i(c, 2);
    void *p = galloc(n ? n : 1);
    memset(p, 0, n ? n : 1);
    c->eax = (u32)((u8 *)p - xrc_mem);
    ret_std(c, 12);
}

static void imp_HeapFree(XCtx *c) { c->eax = 1; ret_std(c, 12); }
static void imp_HeapReAlloc(XCtx *c) { c->eax = arg_i(c, 2); ret_std(c, 16); }
static void imp_HeapSize(XCtx *c) { c->eax = 0; ret_std(c, 12); }

/* Guest critical sections are per object. Mapping every guest
 * CRITICAL_SECTION onto one host lock serialised unrelated work, and the game
 * holds some of those sections across blocking waits: a worker waiting for
 * another thread to enter "a" critical section then deadlocked the whole job
 * graph. Each guest address gets its own recursive host section, kept in a
 * fixed-size open-addressed table (addresses are reused, so entries stay). */
typedef struct { u32 guest; CRITICAL_SECTION cs; } GCS;
#define GCS_SIZE 8192u
static GCS g_gcs[GCS_SIZE];
static CRITICAL_SECTION g_gcs_meta;

static CRITICAL_SECTION *gcs_of(u32 guest, int create) {
    unsigned h = (guest * 2654435761u) & (GCS_SIZE - 1);
    EnterCriticalSection(&g_gcs_meta);
    for (unsigned i = 0; i < GCS_SIZE; i++) {
        GCS *e = &g_gcs[(h + i) & (GCS_SIZE - 1)];
        if (e->guest == guest) { LeaveCriticalSection(&g_gcs_meta); return &e->cs; }
        if (!e->guest) {
            if (!create) { LeaveCriticalSection(&g_gcs_meta); return 0; }
            e->guest = guest;
            InitializeCriticalSection(&e->cs);
            LeaveCriticalSection(&g_gcs_meta);
            return &e->cs;
        }
    }
    LeaveCriticalSection(&g_gcs_meta);
    fprintf(stderr, "runtime: guest critical-section table full (%08x)\n", guest);
    return 0;
}
static void imp_InitializeCriticalSectionAndSpinCount(XCtx *c) { gcs_of(arg_i(c, 0), 1); c->eax = 1; ret_std(c, 8); }
static void imp_InitializeCriticalSection(XCtx *c) { gcs_of(arg_i(c, 0), 1); ret_std(c, 4); }
static void imp_EnterCriticalSection(XCtx *c) {
    CRITICAL_SECTION *p = gcs_of(arg_i(c, 0), 1);
    if (p) EnterCriticalSection(p);
    ret_std(c, 4);
}
static void imp_LeaveCriticalSection(XCtx *c) {
    CRITICAL_SECTION *p = gcs_of(arg_i(c, 0), 0);
    if (p) LeaveCriticalSection(p);
    ret_std(c, 4);
}
static void imp_DeleteCriticalSection(XCtx *c) { ret_std(c, 4); }
static void imp_Sleep(XCtx *c) { Sleep(arg_i(c, 0)); ret_std(c, 4); }
void xrc_ret(u32 v) { fprintf(stderr, "runtime: ret %08x\n", v); }

void xrc_probe(u32 a) { fprintf(stderr, "runtime: probe [%08x] = %08x\n", a, *(u32 *)(xrc_mem + a)); }
void xrc_mark(int n) { fprintf(stderr, "runtime: mark %d\n", n); }
/* ---- WINMM: the timer resolution calls, nothing else ---- */
/* The save folder. It must be a directory that exists and is writable, or the
 * game cannot load or create system_data and sits on a black screen. It lives
 * under work/ (ignored) so nothing is written to the install or to C:\ root. */
static char g_save_root[MAX_PATH] = "C:\\Bayonetta";
static void imp_SHGetSpecialFolderPathA(XCtx *c) {
    u32 dst = arg_i(c, 1);
    const char *p = g_save_root;
    if (dst) memcpy(xrc_mem + dst, p, strlen(p) + 1);
    c->eax = 1;
    ret_std(c, 16);
}
/* ---- kernel objects: handles that are always signalled ---- */
/* No enumeration yet: the guest sees an empty directory. */
/* the guest Find* family is the real one, with the file layer */
/* OpenThread is defined with the guest threads, below: it needs the table. */
static void imp_OpenThread(XCtx *c);

static void imp_SetThreadPriorityBoost(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_SetThreadPriority(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_GetThreadPriority(XCtx *c) { c->eax = 0; ret_std(c, 4); }

/* The affinity pair is how the engine pins its worker threads. The guest is
 * 32-bit, so a mask wider than 32 CPUs is reported clamped to the low half
 * rather than truncated to zero. */
static void imp_GetProcessAffinityMask(XCtx *c) {
    DWORD_PTR proc = 0, sys = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys)) {
        if (arg_i(c, 1)) *(u32 *)arg_p(c, 1) = (u32)proc;
        if (arg_i(c, 2)) *(u32 *)arg_p(c, 2) = (u32)sys;
        c->eax = 1;
    } else {
        if (arg_i(c, 1)) *(u32 *)arg_p(c, 1) = 1;
        if (arg_i(c, 2)) *(u32 *)arg_p(c, 2) = 1;
        c->eax = 1;
    }
    ret_std(c, 12);
}

static void imp_SetThreadAffinityMask(XCtx *c);

/* CloseHandle is defined with the file layer, below: it needs both tables. */
static void imp_CloseHandle(XCtx *c);
static void imp_GetExitCodeThread(XCtx *c) { u32 p = arg_i(c, 1); if (p) *(u32 *)(xrc_mem + p) = 0; c->eax = 1; ret_std(c, 8); }
static void imp_ResumeThread(XCtx *c) { c->eax = 1; ret_std(c, 4); }
/* ---- guest kernel objects ----
 * Real host semaphores and events: a worker that waits on one must actually
 * block, or it runs before the thread that feeds it has been set up. */
typedef struct { u32 guest; HANDLE host; u8 kind; volatile LONG count; } KObj;
#define KOBJ_MAX 4096
static KObj g_kobj[KOBJ_MAX];
static unsigned g_kobj_n;                       /* high-water mark */
static u32 g_kobj_free[KOBJ_MAX];
static unsigned g_kobj_nfree;

/* The job pool's own accounting, as the guest sees it: the dispatcher posts
 * each slot's "go" semaphore and then waits on its "done" semaphore, so a
 * stall is always one slot whose "done" count never rises. XRC_POOL dumps
 * this state. */
static u32 g_last_pool;

static KObj *kobj_by_guest(u32 guest) {
    for (unsigned i = 0; i < g_kobj_n; i++)
        if (g_kobj[i].guest == guest && g_kobj[i].host) return &g_kobj[i];
    return 0;
}

/* pool entries are created with zero callbacks and filled at submit time; the
 * mapping from their wake semaphore to the entry lets ReleaseSemaphore show
 * what the submitter had filled by then. */
static struct { u32 sem, entry; } g_pool_sem[16];
static unsigned g_pool_n;

static u32 kobj_add(HANDLE h) {
    if (!h) return 0;
    unsigned i;
    if (g_kobj_nfree) i = g_kobj_free[--g_kobj_nfree];
    else if (g_kobj_n < KOBJ_MAX) i = g_kobj_n++;
    else { fprintf(stderr, "runtime: kernel object table full\n"); return 0; }
    g_kobj[i].guest = 0x00030001u + i;          /* stable for the life of the slot */
    g_kobj[i].host = h;
    g_kobj[i].kind = 0;
    g_kobj[i].count = 0;
    return g_kobj[i].guest;
}

static HANDLE kobj_find(u32 guest) {
    for (unsigned i = 0; i < g_kobj_n; i++)
        if (g_kobj[i].guest == guest && g_kobj[i].host) return g_kobj[i].host;
    return 0;
}

/* Closing a semaphore or event must free its slot and its host handle. The
 * table used to stop at 64 entries and keep closed handles forever, so late
 * in a run every create returned 0: a worker waiting on 0 gets WAIT_FAILED,
 * leaves its loop, and the join waits for a signal that will never come. */
static HANDLE kobj_take(u32 guest) {
    for (unsigned i = 0; i < g_kobj_n; i++)
        if (g_kobj[i].guest == guest && g_kobj[i].host) {
            HANDLE h = g_kobj[i].host;
            g_kobj[i].host = 0;
            if (g_kobj_nfree < KOBJ_MAX) g_kobj_free[g_kobj_nfree++] = i;
            return h;
        }
    return 0;
}
static void imp_CreateSemaphoreA(XCtx *c) {
    LONG init = (LONG)arg_i(c, 1);
    u32 g = kobj_add(CreateSemaphoreA(0, init, arg_i(c, 2), 0));
    KObj *o = kobj_by_guest(g);
    if (o) { o->kind = 1; o->count = init; }
    c->eax = g;
    if (getenv("XRC_POOL")) {
        static unsigned n;
        if (n++ < 80) fprintf(stderr, "runtime: sem %08x init %u max %u from %08x\n",
                              g, init, arg_i(c, 2), *(u32 *)(xrc_mem + c->esp));
    }
    if (getenv("XRC_WATCH")) { static unsigned n; if (n++ < 80) fprintf(stderr, "runtime: CreateSem(%u, %u) -> %08x\n", arg_i(c, 1), arg_i(c, 2), c->eax); }
    ret_std(c, 16);
}
static void imp_ReleaseSemaphore(XCtx *c) {
    u32 gh = arg_i(c, 0), gn = arg_i(c, 1);
    KObj *o = kobj_by_guest(gh);
    HANDLE h = o ? o->host : 0;
    if (getenv("XRC_WATCH")) { static unsigned n; if (n++ < 80) fprintf(stderr, "runtime: ReleaseSem(%08x, %u) host %p\n", gh, gn, (void *)h); }
    if (getenv("XRC_POOL")) {
        static unsigned n;
        if (n++ < 200) fprintf(stderr, "runtime: rel %08x n %u from %08x\n", gh, gn, *(u32 *)(xrc_mem + c->esp));
    }
    if (dbg()) for (unsigned i = 0; i < g_pool_n; i++)
        if (g_pool_sem[i].sem == gh) {
            u32 e = g_pool_sem[i].entry;
            fprintf(stderr, "runtime: pool submit entry %08x +10 %08x +14 %08x +18 %08x +1c %08x ret %08x caller %08x\n",
                    e, *(u32 *)(xrc_mem + e + 0x10), *(u32 *)(xrc_mem + e + 0x14),
                    *(u32 *)(xrc_mem + e + 0x18), *(u32 *)(xrc_mem + e + 0x1c),
                    *(u32 *)(xrc_mem + c->esp), *(u32 *)(xrc_mem + c->esp + 8));
        }
    if (h) {
        LONG prev = 0;
        c->eax = ReleaseSemaphore(h, gn, &prev) ? 1 : 0;
        if (c->eax && o && o->kind == 1) InterlockedExchangeAdd(&o->count, (LONG)gn);
    } else c->eax = 1;
    ret_std(c, 12);
}
/* ---- guest threads ----
 * Each guest thread gets a host thread, its own XCtx, its own guest stack and
 * its own TEB. Guest memory is one shared block, so no marshalling is needed
 * between them; the allocator and the critical-section imports are made safe
 * instead. */
typedef struct GThread {
    u32 start, arg;
    HANDLE h;
    u32 handle;
    u32 tid;                                /* the id GetCurrentThreadId reports */
    volatile XCtx *ctx;                     /* for XRC_WATCH: where this thread is */
    volatile u32 last_t, last_esp;          /* last dispatch, survives ExitThread */
    volatile u32 last_wait;                 /* XRC_POOL: guest handle of its last wait */
    u32 imp_h16[16];                        /* XRC_POOL: its last imports, oldest first */
    volatile unsigned imp_n16;
    volatile int alive;
    volatile unsigned trace_n;              /* for the worker trace below */
} GThread;

#define MAX_THREADS 32
static GThread g_threads[MAX_THREADS];
static unsigned g_thread_count;
static __thread GThread *g_self_thread;  /* the GThread of this host thread, if it is one */
/* A guest thread is created suspended and resumed at its creator's next
 * dispatch. That is after the creator has run the code that follows the
 * creation call - which is where guest code records that the thread is
 * running (0x00C7BBD0 stores 0x05BEA8BC right after _beginthread). Letting the
 * new thread run first inverts that order, and the worker at 0x00C7BB20 can
 * then die before the flag is set, leaving the shutdown wait at 0x00C7B330
 * waiting for a thread that no longer exists. */
static __thread HANDLE g_pending_resume;

static CRITICAL_SECTION g_heap_lock;
static CRITICAL_SECTION g_cs_lock;      /* every guest critical section */

static DWORD WINAPI host_thread(LPVOID pv) {
    GThread *t = (GThread *)pv;
    /* One context per guest thread, on that thread's own stack. A static here
     * would be shared by every worker: they would overwrite each other's
     * registers, esp and eip, and the first indirect call would use a
     * pointer some other thread had just put there. */
    XCtx ctx;
    memset(&ctx, 0, sizeof ctx);

    u32 stack = (u32)((u8 *)galloc(0x100000) - xrc_mem);
    ctx.esp = stack + 0x100000 - 0x20;
    ctx.fcw = 0x37f;
    ctx.mxcsr = 0x1f80;
    ctx.eflags_sys = 0x202;

    *(u32 *)(xrc_mem + (ctx.esp -= 4)) = t->arg;
    *(u32 *)(xrc_mem + (ctx.esp -= 4)) = 0;
    t->ctx = &ctx;
    t->alive = 1;
    g_self_thread = t;
    xrc_dispatch(&ctx, t->start);
    t->alive = 0;
    g_self_thread = 0;
    t->ctx = 0;
    return 0;
}

static GThread *thread_by_handle(u32 h) {
    for (unsigned i = 0; i < g_thread_count; i++)
        if (g_threads[i].handle == h) return &g_threads[i];
    return 0;
}

/* OpenThread(dwDesiredAccess, bInheritHandle, dwThreadId): the pool joins its
 * workers by id, so an id has to resolve back to a handle we can wait on. */
static void imp_OpenThread(XCtx *c) {
    u32 tid = arg_i(c, 2);
    for (unsigned i = 0; i < g_thread_count; i++)
        if (tid && g_threads[i].tid == tid) { c->eax = g_threads[i].handle; ret_std(c, 12); return; }
    c->eax = 0; ret_std(c, 12);
}

/* The affinity pair is how the engine pins its worker threads. */
static void imp_SetThreadAffinityMask(XCtx *c) {
    HANDLE h = thread_by_handle(arg_i(c, 0));
    if (h) SetThreadAffinityMask(h, (DWORD_PTR)arg_i(c, 1));
    c->eax = arg_i(c, 1);
    ret_std(c, 8);
}
static void imp_WaitForSingleObject(XCtx *c) {
    u32 gh = arg_i(c, 0), ms = arg_i(c, 1);
    GThread *t = thread_by_handle(gh);
    KObj *o = t ? 0 : kobj_by_guest(gh);
    HANDLE h = t ? t->h : (o ? o->host : 0);
    if (g_self_thread) g_self_thread->last_wait = gh;
    /* A null or unknown handle is not a finished wait: real Windows reports
     * WAIT_FAILED, and pretending success here lets the caller run on with a
     * job it believes has completed. */
    if (getenv("XRC_WATCH") && ms == 0xffffffffu) {
        static unsigned n;
        if (n++ < 8) {
            fprintf(stderr, "runtime: WFS(%08x) from %08x chain:", gh, *(u32 *)(xrc_mem + c->esp));
            u32 ebp = c->ebp;
            for (int k = 0; k < 14 && ebp >= 0x00e00000u && ebp < 0x00f00000u; k++) {
                u32 ra = *(u32 *)(xrc_mem + ebp + 4);
                fprintf(stderr, " %08x", ra);
                u32 next = *(u32 *)(xrc_mem + ebp);
                if (next <= ebp) break;
                ebp = next;
            }
            fprintf(stderr, "\n");
        }
    }
    c->eax = h ? (u32)WaitForSingleObject(h, ms) : 0xffffffffu;
    if (o && o->kind == 1 && c->eax == 0) InterlockedDecrement(&o->count);
    ret_std(c, 8);
}
static void imp_CreateEventA(XCtx *c) {
    u32 g = kobj_add(CreateEventA(0, arg_i(c, 1), arg_i(c, 2), 0));
    KObj *o = kobj_by_guest(g);
    if (o) o->kind = 2;
    c->eax = g;
    ret_std(c, 16);
}
static void imp_SetEvent(XCtx *c) { HANDLE h = kobj_find(arg_i(c, 0)); if (h) SetEvent(h); c->eax = 1; ret_std(c, 4); }
static void imp_ResetEvent(XCtx *c) { HANDLE h = kobj_find(arg_i(c, 0)); if (h) ResetEvent(h); c->eax = 1; ret_std(c, 4); }
static void imp_WaitForMultipleObjects(XCtx *c) { c->eax = 0; ret_std(c, 12); }
static void imp_timeBeginPeriod(XCtx *c) { timeBeginPeriod(arg_i(c, 0)); c->eax = 0; ret_std(c, 4); }
static void imp_timeEndPeriod(XCtx *c) { timeEndPeriod(arg_i(c, 0)); c->eax = 0; ret_std(c, 4); }
static void imp_timeGetTime(XCtx *c) { c->eax = (u32)timeGetTime(); ret_std(c, 0); }
/* ---- the host window ----
 * The guest asks for a window; the host needs a real HWND because that is what
 * DXVK presents into. One window, one guest handle, message pump in between. */
/* ---- function-entry tracing (-finstrument-functions) ----
 * Direct calls (XCALLD) never reach xrc_dispatch, so a ring of the latest
 * translated entries is the only way to see the call chain. The instrumented
 * pages pass host function pointers; they are resolved back to guest addresses
 * through an index built once, sorted by the pointer. */
#define RING 4096
static struct { void *fn; void *caller; } g_ring[RING];
static unsigned g_ring_n;
static const XrcFn **g_by_fn;

static int cmp_fn(const void *a, const void *b) {
    const XrcFn *x = *(const XrcFn *const *)a;
    const XrcFn *y = *(const XrcFn *const *)b;
    return (x->fn > y->fn) - (x->fn < y->fn);
}

static void build_fn_index(void) {
    g_by_fn = (const XrcFn **)malloc(xrc_nfns * sizeof *g_by_fn);
    if (!g_by_fn) return;
    for (unsigned i = 0; i < xrc_nfns; i++) g_by_fn[i] = &xrc_fns[i];
    qsort(g_by_fn, xrc_nfns, sizeof *g_by_fn, cmp_fn);
}

static u32 guest_of(void *fn) {
    if (!g_by_fn) return 0;
    unsigned lo = 0, hi = xrc_nfns;
    while (lo < hi) {
        unsigned m = (lo + hi) / 2;
        if ((void *)g_by_fn[m]->fn == fn) return g_by_fn[m]->addr;
        if ((void *)g_by_fn[m]->fn < fn) lo = m + 1; else hi = m;
    }
    return 0;
}

static unsigned g_enters;

void __cyg_profile_func_enter(void *fn, void *caller) {
    g_enters++;
    (void)caller;
    u32 g = guest_of(fn);
    if ((g >= 0x00430000u && g < 0x004c0000u) || (g >= 0x004d0000u && g < 0x00500000u)) {   /* game-level code only */
        g_ring[g_ring_n % RING].fn = fn;
        g_ring[g_ring_n % RING].caller = caller;
        g_ring_n++;
    }
}

void __cyg_profile_func_exit(void *fn, void *caller) { (void)fn; (void)caller; }

static void dump_ring(void) {
    unsigned start = g_ring_n > 600 ? g_ring_n - 600 : 0;
    unsigned shown = 0;
    fprintf(stderr, "runtime: last %u entries (oldest first):\n",
            g_ring_n < RING ? g_ring_n : RING);
    for (unsigned i = start; i < g_ring_n && shown < 600; i++, shown++) {
        fprintf(stderr, "   %08x <- %08x\n", guest_of(g_ring[i % RING].fn), guest_of(g_ring[i % RING].caller));
    }
}
static HWND g_hwnd;
static DWORD g_window_tid;
static DWORD g_main_tid;                     /* host thread of the main guest thread */
static u32 g_guest_hwnd = 0x00010001u;

static LRESULT CALLBACK host_wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    return DefWindowProcW(h, m, w, l);
}

static void ensure_window(void) {
    if (g_hwnd) return;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = host_wndproc;
    wc.hInstance = GetModuleHandleW(0);
    wc.lpszClassName = L"BayonettaRecomp";
    RegisterClassW(&wc);
    g_window_tid = GetCurrentThreadId();
    g_hwnd = CreateWindowExW(0, L"BayonettaRecomp", L"Bayonetta", WS_OVERLAPPEDWINDOW,
                             0, 0, 1280, 720, 0, 0, wc.hInstance, 0);
    if (g_hwnd) {
        ShowWindow(g_hwnd, SW_SHOW);
        /* A window that is never activated never starts a game's frame work. */
        SetForegroundWindow(g_hwnd);
        PostMessageW(g_hwnd, WM_ACTIVATEAPP, 1 /* TRUE */, 0);
        PostMessageW(g_hwnd, WM_ACTIVATE, 1 /* WA_ACTIVE */, 0);
        PostMessageW(g_hwnd, WM_SETFOCUS, 0, 0);
        PostMessageW(g_hwnd, WM_PAINT, 0, 0);
    }
}
/* ---- USER32: enough window surface for the game to set up its renderer ----
 * A fake HWND/HDC for now. DXVK will need a real window, which is the next
 * step; until the game asks for a device, these only have to be consistent. */
#define FAKE_HWND 0x00010001u
#define FAKE_HDC  0x00020001u

/* ---- ole32: COM is initialised but nothing is created yet ---- */
static u32 g_co_init;

/* ---- d3d9: D3DPERF markers are no-ops; the device itself is next ---- */
/* ---- vtable stubs ----
 * A guest address range whose entries dispatch to stubs that return `this`
 * (or 0) and pop the arguments of a thiscall, so a synthesised vtable keeps
 * the guest stack balanced. */
#define VTB_BASE 0xfe000000u
#define VTB_STRIDE 16u
#define VTB_MAX 1024u

static void (*vtb_fn[VTB_MAX])(XCtx *);
static unsigned vtb_n;
static unsigned g_vt_base_iface;        /* first stub of the generic Steam interface */
static __thread unsigned g_vtb_i;       /* index of the stub being dispatched */

/* The game calls RequestCurrentStats and then waits for UserStatsReceived_t
 * (callback 1101) before it leaves the frontend, even offline: the reference
 * recompilation synthesises that callback in its offline mode too. Registered
 * callbacks are guest CCallbackBase objects; Run(void*) is their vtable slot 0. */
#define STEAM_CB_USER_STATS 1101
static struct { u32 cb; int id; } g_steam_cb[32];
static unsigned g_steam_cbn;
static u32 g_stats_payload;
static int g_stats_pending, g_stats_delivered;

static u32 vtb_add(void (*fn)(XCtx *)) {
    if (vtb_n >= VTB_MAX) { fprintf(stderr, "runtime: vtable stub overflow\n"); ExitProcess(5); }
    u32 i = vtb_n++;
    vtb_fn[i] = fn;
    return VTB_BASE + i * VTB_STRIDE;
}

static void vtb_this0(XCtx *c) { c->eax = c->ecx; ret_std(c, 0); }
static void vtb_this1(XCtx *c) { c->eax = c->ecx; ret_std(c, 4); }
static void vtb_this2(XCtx *c) { c->eax = c->ecx; ret_std(c, 8); }
static void vtb_this3(XCtx *c) { c->eax = c->ecx; ret_std(c, 12); }
/* XRC_DEBUG: every fake-Steam method call, with the guest call site. The
 * caller sits above the return address and the stack arguments the stub will
 * pop, so the offset depends on the method's arity. */
static void steam_hit(const char *name, XCtx *c, unsigned nargs) {
    static unsigned n;
    if (!dbg() || n++ >= 160) return;
    fprintf(stderr, "runtime: steam %s -> %08x from %08x\n", name, c->eax,
            *(u32 *)(xrc_mem + c->esp + 4 * nargs));
}
static void vtb_zero0(XCtx *c) {
    if (g_vtb_i >= g_vt_base_iface && g_vtb_i < g_vt_base_iface + 32) {
        static unsigned n;
        if (n++ < 40) fprintf(stderr, "runtime: steam iface slot %u (zero0) ret %08x\n",
                              g_vtb_i - g_vt_base_iface, *(u32 *)(xrc_mem + c->esp));
    }
    c->eax = 0; steam_hit("zero0", c, 0); ret_std(c, 0);
}
/* returns 0 and pops one *stack* argument. The call site is `mov ecx,[obj];
 * push edi; call [vtbl+0x20]` - a thiscall, so `this` is in ecx and only one
 * word is on the stack. Popping 8 here instead of 4 is what made the guest
 * stack grow by four bytes on every pass of the loop at 0x00c77320. */
static void vtb_zero1(XCtx *c) {
    if (g_vtb_i >= g_vt_base_iface && g_vtb_i < g_vt_base_iface + 32) {
        static unsigned n;
        if (n++ < 40) fprintf(stderr, "runtime: steam iface slot %u (zero1) ret %08x\n",
                              g_vtb_i - g_vt_base_iface, *(u32 *)(xrc_mem + c->esp));
    }
    c->eax = 0; steam_hit("zero1", c, 1); ret_std(c, 4);
}

/* ISteamUtils008 slot 9 is GetAppID(). 0x00C7CC3C calls it and treats a zero
 * return as "Steam is not usable", which is the black-screen gate: the whole
 * Steam block at 0x5B6BE38 is then skipped. Bayonetta's Steam AppID is 460790.
 * XRC_STEAM_APPID overrides it, so the blocked and unblocked boot paths can be
 * compared in one build. */
static u32 g_steam_appid = 460790u;
static void vtb_appid(XCtx *c) { c->eax = g_steam_appid; steam_hit("appid", c, 0); ret_std(c, 0); }
/* slot 0 is read as a boolean by 0x00C7FF60 (`movzx eax, al`): the shape of
 * an ownership/availability query (BIsSubscribed and friends). */
static void vtb_one0(XCtx *c) {
    c->eax = 1; steam_hit("one0", c, 0);
    /* slot 0 of ISteamUserStats is RequestCurrentStats: its result arrives as
     * UserStatsReceived_t through SteamAPI_RunCallbacks, once. */
    if (!g_stats_delivered) g_stats_pending = 1;
    ret_std(c, 0);
}
/* ISteamApps008 slot 4 is GetCurrentGameLanguage(): its result is strcmp'd
 * against "japanese" at 0x00C77D90. A NULL return made the game read address
 * zero for the comparison; answer with the language this install uses. */
static u32 g_lang_en;
static void vtb_lang(XCtx *c) { c->eax = g_lang_en; steam_hit("lang", c, 0); ret_std(c, 0); }

/* ---- a fake ISteamUser ----
 * The game aborts startup when SteamAPI_Init fails, so it cannot run offline.
 * It only needs a user object at this point: vtable slot 2 (+0x08) is
 * GetSteamID, which returns an 8-byte id through the caller's buffer. */
static u32 g_steam_user, g_steam_client, g_fake_iface;

static void vtb_iface2(XCtx *c) { c->eax = g_fake_iface; ret_std(c, 8); }
static void vtb_iface3(XCtx *c) { c->eax = g_fake_iface; ret_std(c, 12); }
static u64 g_steamid = 0x01100001000707F6ull;   /* AppID 460790, the Steam build's */

static void vtb_steamid(XCtx *c) {
    u32 p = arg_i(c, 0);
    if (p) {
        *(u32 *)(xrc_mem + p) = (u32)g_steamid;
        *(u32 *)(xrc_mem + p + 4) = (u32)(g_steamid >> 32);
    }
    c->eax = p;
    steam_hit("steamid", c, 1);
    ret_std(c, 4);
}
static u32 g_vt_streambuf, g_vt_ios;

static void build_vtables(void) {
    { const char *e = getenv("XRC_STEAM_APPID"); if (e) g_steam_appid = (u32)strtoul(e, 0, 0); }
    void (*kinds[15])(XCtx *) = {
        vtb_this0, vtb_this0, vtb_this0, vtb_this1, vtb_this1, vtb_this0,
        vtb_this0, vtb_this0, vtb_this2, vtb_this2, vtb_this3, vtb_this2,
        vtb_this2, vtb_this0, vtb_this1
    };
    u32 sb = (u32)((u8 *)galloc(15 * 4) - xrc_mem);
    for (int i = 0; i < 15; i++) *(u32 *)(xrc_mem + sb + i * 4) = vtb_add(kinds[i]);
    g_vt_streambuf = sb;

    u32 ios = (u32)((u8 *)galloc(15 * 4) - xrc_mem);
    for (int i = 0; i < 15; i++) *(u32 *)(xrc_mem + ios + i * 4) = *(u32 *)(xrc_mem + sb + i * 4);
    g_vt_ios = ios;

    /* ISteamUser: slot 2 is GetSteamID. */
    u32 svt = (u32)((u8 *)galloc(32 * 4) - xrc_mem);
    for (int i = 0; i < 32; i++) *(u32 *)(xrc_mem + svt + i * 4) = vtb_add(i == 2 ? vtb_steamid : vtb_zero0);
    u32 sobj = (u32)((u8 *)galloc(4) - xrc_mem);
    *(u32 *)(xrc_mem + sobj) = svt;
    g_steam_user = sobj;

    /* A generic interface: every method answers 0 with no arguments. */
    g_vt_base_iface = vtb_n;
    u32 ivt = (u32)((u8 *)galloc(32 * 4) - xrc_mem);
    for (int i = 0; i < 32; i++) *(u32 *)(xrc_mem + ivt + i * 4) = vtb_add(vtb_zero0);
    /* Slots 5, 8, 0x2C and 0x34 are each called with one stack argument: zero0
     * there leaked four bytes of guest stack on every call until a ret popped a
     * data address. 0x2C is SteamController003's from 0x00C773BE, 8 from its
     * 0x00C7734E, 5 from 0x00C777A6 and 0x34 from 0x00C85318 (`push edx; call
     * [eax+0x34]`, the callee pops). */
    *(u32 *)(xrc_mem + ivt + 0 * 4) = vtb_add(vtb_one0);
    *(u32 *)(xrc_mem + ivt + 2 * 4) = vtb_add(vtb_steamid);
    *(u32 *)(xrc_mem + ivt + 3 * 4) = vtb_add(vtb_zero1);
    g_lang_en = (u32)((u8 *)galloc(8) - xrc_mem);
    memcpy(xrc_mem + g_lang_en, "english", 8);
    *(u32 *)(xrc_mem + ivt + 4 * 4) = vtb_add(vtb_lang);
    *(u32 *)(xrc_mem + ivt + 5 * 4) = vtb_add(vtb_zero1);
    *(u32 *)(xrc_mem + ivt + 8 * 4) = vtb_add(vtb_zero1);
    *(u32 *)(xrc_mem + ivt + 9 * 4) = vtb_add(vtb_appid);
    *(u32 *)(xrc_mem + ivt + 0x2C) = vtb_add(vtb_zero1);
    *(u32 *)(xrc_mem + ivt + 0x34) = vtb_add(vtb_zero1);
    u32 iobj = (u32)((u8 *)galloc(4) - xrc_mem);
    *(u32 *)(xrc_mem + iobj) = ivt;
    g_fake_iface = iobj;

    /* SteamClient017: its creation methods take (user, pipe, "Name") at the
     * slots 0x00C17B90 uses, or (pipe, "Name") for SteamUtils. */
    u32 cvt = (u32)((u8 *)galloc(40 * 4) - xrc_mem);
    for (int i = 0; i < 40; i++) *(u32 *)(xrc_mem + cvt + i * 4) = vtb_add(vtb_zero0);
    /* Every creation method 0x00C17B90 calls takes (user, pipe, "Name") except
     * SteamUtils at 0x24, which takes (pipe, "Name"). Slots taken from the
     * decompilation, not guessed. */
    const int three[] = {5, 8, 10, 11, 13, 15, 16, 17, 18, 23, 24, 25, 26, 27, 28, 29, 30, 34, 35};
    for (unsigned i = 0; i < sizeof three / sizeof three[0]; i++)
        *(u32 *)(xrc_mem + cvt + three[i] * 4) = vtb_add(vtb_iface3);
    *(u32 *)(xrc_mem + cvt + 9 * 4) = vtb_add(vtb_iface2);

    u32 cobj = (u32)((u8 *)galloc(4) - xrc_mem);
    *(u32 *)(xrc_mem + cobj) = cvt;
    g_steam_client = cobj;
}
/* ---- MSVCP100: the iostream layer the game logs through ----
 * These are MSVC 2010 member functions: `this` in ecx, callee pops the
 * arguments. The object layouts are the game's own; these only have to leave
 * them well-formed and return the stream, so a log line cannot take the
 * process down. Every unhandled name is reported once. */
static void zero_guest(u32 obj, u32 n) { memset(xrc_mem + obj, 0, n); }

static void imp_ios_ctor(XCtx *c) { zero_guest(c->ecx, 0x60); *(u32 *)(xrc_mem + c->ecx) = g_vt_ios; c->eax = c->ecx; ret_std(c, 0); }
static void imp_ios_dtor(XCtx *c) { c->eax = c->ecx; ret_std(c, 0); }
static void imp_streambuf_ctor(XCtx *c) { zero_guest(c->ecx, 0x40); *(u32 *)(xrc_mem + c->ecx) = g_vt_streambuf; c->eax = c->ecx; ret_std(c, 0); }
static void imp_iostream_ctor(XCtx *c) { zero_guest(c->ecx, 0x80); *(u32 *)(xrc_mem + c->ecx) = g_vt_ios; c->eax = c->ecx; ret_std(c, 4); }
static void imp_ostream_shl_1(XCtx *c) { c->eax = c->ecx; ret_std(c, 4); }
static void imp_ostream_shl_2(XCtx *c) { c->eax = c->ecx; ret_std(c, 8); }
static void imp_ostream_shl_manip(XCtx *c) { c->eax = c->ecx; ret_std(c, 4); }
static void imp_ostream_flush(XCtx *c) { c->eax = c->ecx; ret_std(c, 0); }
static void imp_ios_setstate(XCtx *c) { c->eax = c->ecx; ret_std(c, 8); }
/* std::_Container_base0::_Orphan_all() is an empty function when iterator
 * debugging is off, and VC9 still emits the call. */
static void imp_msvcp_orphan_all(XCtx *c) { c->eax = c->ecx; ret_std(c, 0); }
static void imp_endl(XCtx *c) { c->eax = arg_i(c, 0); ret_cdecl(c); }static void imp_xmsg(XCtx *c) { ExitProcess(3); }
static int g_watch;

/* ---- Direct3D 9 (Phase 2) ----
 * The guest is 32-bit and the host's d3d9.dll is 64-bit, so a guest never
 * holds a host pointer. What it holds is a guest object: its first dword is a
 * guest vtable of stubs, and the host interface pointer stays in this table,
 * keyed by the guest object's address. Every method marshals its arguments:
 * D3D's own structs are laid out identically on both sides except where an
 * HWND sits inside them, and a HWND is 4 bytes in the guest and 8 here.
 *
 * Slots are addressed by offsetof on the host's own vtable type, so a method's
 * index is never a number written from memory. */
#define D3D_SLOT(vt, m) (offsetof(vt, m) / sizeof(void (*)(void)))

typedef struct { u32 guest, kind, refs, extra; void *host; } D3DEntry;
enum { D3DK_D3D9 = 1, D3DK_DEV = 2, D3DK_QUERY = 3 };

/* One table for every wrapped interface. Entries are recycled when a guest
 * object is released: the game streams resources, so a fixed table with no
 * reuse lasts seconds. */
#define D3D_MAX 4096
static void d3d_release(D3DEntry *o);
static D3DEntry g_d3d[D3D_MAX];
static unsigned g_d3d_n;
static u32 g_d3d_free[D3D_MAX];
static unsigned g_d3d_nfree;
static HMODULE g_d3d9_mod;
static IDirect3D9Ex *g_d3d9;
static u32 g_vt_d3d9, g_vt_device, g_vt_query;
/* the global stub index where each object "s vtable begins: g_vtb_i is global */
static unsigned g_vt_base_d3d9, g_vt_base_dev, g_vt_base_query;

static D3DEntry *d3d_find(u32 g) {
    for (unsigned i = 0; i < g_d3d_n; i++)
        if (g_d3d[i].guest == g) return &g_d3d[i];
    return 0;
}

static D3DEntry *d3d_any(u32 kind) {
    for (unsigned i = 0; i < g_d3d_n; i++)
        if (g_d3d[i].kind == kind) return &g_d3d[i];
    return 0;
}

static void d3d_addref(D3DEntry *o);

static u32 d3d_wrap(u32 kind, void *host, u32 vtable) {
    /* GetSurfaceLevel hands back the same host surface for a given level on
     * every call; wrapping it again each time fills the table and breaks the
     * object identity the guest compares. One guest object per (kind, host). */
    for (unsigned k = 0; k < g_d3d_n; k++)
        if (g_d3d[k].kind == kind && g_d3d[k].host == host) {
            d3d_addref(&g_d3d[k]);   /* GetSurfaceLevel returns a new reference */
            return g_d3d[k].guest;
        }
    u32 g = (u32)((u8 *)galloc(0x40) - xrc_mem);
    memset(xrc_mem + g, 0, 0x40);
    *(u32 *)(xrc_mem + g) = vtable;
    unsigned i;
    if (g_d3d_nfree) i = g_d3d_free[--g_d3d_nfree];
    else if (g_d3d_n < D3D_MAX) i = g_d3d_n++;
    else { fprintf(stderr, "runtime: D3D object table full\n"); fatal_exit(6); }
    g_d3d[i].guest = g;
    g_d3d[i].kind = kind;
    g_d3d[i].host = host;
    g_d3d[i].refs = 1;
    g_d3d[i].extra = 0;
    return g;
}

/* Reference counting has to match the host object: an AddRef on the guest
 * object that did not AddRef the host would let the first Release destroy an
 * interface the game still holds. */
static void d3d_addref(D3DEntry *o) {
    if (!o || !o->kind) return;
    o->refs++;
    if (o->host) {
        void **vt = *(void ***)o->host;
        if (vt && vt[1]) ((u32 (*)(void *))vt[1])(o->host);
    }
}

/* Releasing a guest object releases what it wrapped and recycles the slot. */
static void d3d_release(D3DEntry *o) {
    if (!o || !o->kind) return;
    /* XRC_NO_RELEASE=1 keeps every host interface alive and never recycles a
     * slot: it separates "we freed something the game still uses" from every
     * other explanation for a returned-to-null. */
    if (getenv("XRC_NO_RELEASE")) return;
    if (--o->refs) return;
    if (o->host) {
        void **vt = *(void ***)o->host;
        if (vt && vt[2]) ((u32 (*)(void *))vt[2])(o->host);
    }
    o->host = 0;
    o->kind = 0;
    o->guest = 0;
    if (g_d3d_nfree < D3D_MAX) g_d3d_free[g_d3d_nfree++] = (u32)(o - g_d3d);
}

/* A guest window handle is only ever the one window the runtime made. */
static HWND d3d_hwnd(u32 g) { return (g && g == g_guest_hwnd) ? g_hwnd : 0; }

static int guid_eq(const void *a, const void *b) { return memcmp(a, b, 16) == 0; }

/* IID_IDirect3D9 / IDirect3D9Ex / IDirect3DDevice9 / IDirect3DDevice9Ex, as
 * published; defining them here avoids linking dxguid for four constants. */
static const GUID k_iid_d3d9    = {0x81bdcbca, 0x64d4, 0x426d, {0xae,0x8d,0xad,0x01,0x47,0xf4,0x27,0x5c}};
static const GUID k_iid_d3d9ex  = {0x02177241, 0x69fc, 0x400c, {0x8f,0xf1,0x93,0xa4,0x4d,0xf6,0x86,0x1d}};
static const GUID k_iid_dev9    = {0xd0223b96, 0xbf7a, 0x43fd, {0x92,0xbd,0xa4,0x3b,0x0d,0x82,0xb9,0xeb}};
static const GUID k_iid_dev9ex  = {0xb18b10ce, 0x2649, 0x405a, {0x87,0x0f,0x95,0xf7,0x77,0xd4,0x31,0x3a}};
static const GUID k_iid_query   = {0xd9771460, 0xa695, 0x4bb3, {0x92,0x7f,0x1c,0x9d,0x07,0xe5,0x16,0x08}};

/* XRC_WINDOWED=1 (or WxH): force a windowed back buffer of that size, so the
 * game does not take over the desktop while it is being brought up. The game
 * picks the largest adapter mode, so the adapter queries below are capped to
 * the same size: the projection and viewport then match the back buffer
 * instead of being a crop of a 3440x1440 surface. */
static int xrc_windowed(unsigned *w, unsigned *h) {
    static int on = -1;
    static unsigned ww, hh;
    if (on < 0) {
        const char *e = getenv("XRC_WINDOWED");
        on = 0; ww = 1280; hh = 720;
        if (e && *e) {
            on = 1;
            unsigned a = 0, b = 0;
            if (sscanf(e, "%ux%u", &a, &b) == 2 && a >= 320 && a <= 7680 && b >= 200 && b <= 4320) {
                ww = a; hh = b;
            }
        }
    }
    if (w) *w = ww;
    if (h) *h = hh;
    return on;
}

/* The guest's D3DPRESENT_PARAMETERS: the same 15 fields, but hDeviceWindow is
 * one dword, so everything after it is 4 bytes earlier than on the host. */
static void pp_from_guest(D3DPRESENT_PARAMETERS *pp, u32 g) {
    memset(pp, 0, sizeof *pp);
    if (!g) return;
    u32 *v = (u32 *)(xrc_mem + g);
    pp->BackBufferWidth = v[0];
    pp->BackBufferHeight = v[1];
    pp->BackBufferFormat = (D3DFORMAT)v[2];
    pp->BackBufferCount = v[3];
    pp->MultiSampleType = (D3DMULTISAMPLE_TYPE)v[4];
    pp->MultiSampleQuality = v[5];
    pp->SwapEffect = (D3DSWAPEFFECT)v[6];
    pp->hDeviceWindow = d3d_hwnd(v[7]);
    pp->Windowed = v[8];
    pp->EnableAutoDepthStencil = v[9];
    /* D3DPRESENT_PARAMETERS documents AutoDepthStencilFormat as ignored unless
     * EnableAutoDepthStencil is TRUE, and the game does leave D24S8 in it with
     * the flag off. DXVK validates the field regardless and rejects the device
     * with D3DERR_INVALIDCALL (it faults on that path inside our process), so
     * normalise it to what the API says the field means: nothing. */
    pp->AutoDepthStencilFormat = pp->EnableAutoDepthStencil ? (D3DFORMAT)v[10] : D3DFMT_UNKNOWN;
    pp->Flags = v[11];
    fprintf(stderr, "runtime: pp w %u h %u fmt %u count %u ms %u msq %u swap %u win %u adepth %u adfmt %u flags %08x refresh %u interval %u\n",
            v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[8], v[9], v[10], v[11], v[12], v[13]);
    pp->FullScreen_RefreshRateInHz = v[12];
    pp->PresentationInterval = v[13];
    /* A windowed back buffer of 0x0 means "the client area"; resolving it here
     * gives the swap chain a real size and costs nothing. */
    if (!pp->BackBufferWidth || !pp->BackBufferHeight) {
        RECT r;
        if (pp->hDeviceWindow && GetClientRect(pp->hDeviceWindow, &r)) {
            if (!pp->BackBufferWidth) pp->BackBufferWidth = (UINT)(r.right - r.left);
            if (!pp->BackBufferHeight) pp->BackBufferHeight = (UINT)(r.bottom - r.top);
        }
        if (dbg()) fprintf(stderr, "runtime: back buffer resolved to %ux%u\n", pp->BackBufferWidth, pp->BackBufferHeight);
        if (dbg()) { RECT wr; GetWindowRect(pp->hDeviceWindow, &wr);
          HMONITOR mon = MonitorFromWindow(pp->hDeviceWindow, MONITOR_DEFAULTTOPRIMARY);
          MONITORINFO mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi; GetMonitorInfoA(mon, &mi);
          fprintf(stderr, "runtime: window at %ld,%ld %ldx%ld on monitor %ld,%ld %ldx%ld primary %d\n",
                  wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
                  mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                  mi.rcMonitor.bottom - mi.rcMonitor.top, (mi.dwFlags & 1) ? 1 : 0); }
        if (dbg()) { char cls[64] = "?"; GetClassNameA(pp->hDeviceWindow, cls, sizeof cls);
          RECT cr; GetClientRect(pp->hDeviceWindow, &cr);
          fprintf(stderr, "runtime: window %p IsWindow %d class %s client %ldx%ld visible %d\n",
                  (void *)pp->hDeviceWindow, IsWindow(pp->hDeviceWindow), cls,
                  cr.right - cr.left, cr.bottom - cr.top, IsWindowVisible(pp->hDeviceWindow)); }
    }
    {
        unsigned w, h;
        if (xrc_windowed(&w, &h)) {
            pp->Windowed = TRUE;
            pp->BackBufferWidth = w;
            pp->BackBufferHeight = h;
            pp->FullScreen_RefreshRateInHz = 0;
            static unsigned n;
            if (n++ < 4) fprintf(stderr, "runtime: XRC_WINDOWED -> %ux%u windowed\n", w, h);
        }
    }
}

/* D3D9's COM methods are __stdcall with `this` as the first *stack* argument
 * (CINTERFACE style): the game pushes the object, then the arguments, and the
 * callee pops all of them. So arg 0 is the object and the pop is 4*(1+n). */
#define DARG(n) arg_i(c, 1 + (n))

/* The table below comes from d3d9.h via tools/gen-d3d-slots.ps1: slot order,
 * argument count and whether the boundary actually differs. */
#include "d3d9_slots.h"

static u32 g_dev_slot_n[DEV_SLOT_COUNT];     /* calls per device slot, XRC_WATCH */

/* Forward a method whose boundary does not differ. Arguments are gathered from
 * the guest stack; any that the generator flagged as an interface pointer are
 * translated from the guest object to the host interface it wraps. */
static u32 fwd_call(void *fn, void *self, const uintptr_t *a, unsigned n) {
    switch (n) {
    case 0: return ((u32 (*)(void *))fn)(self);
    case 1: return ((u32 (*)(void *, uintptr_t))fn)(self, a[0]);
    case 2: return ((u32 (*)(void *, uintptr_t, uintptr_t))fn)(self, a[0], a[1]);
    case 3: return ((u32 (*)(void *, uintptr_t, uintptr_t, uintptr_t))fn)(self, a[0], a[1], a[2]);
    case 4: return ((u32 (*)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t))fn)(self, a[0], a[1], a[2], a[3]);
    case 5: return ((u32 (*)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))fn)(self, a[0], a[1], a[2], a[3], a[4]);
    case 6: return ((u32 (*)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))fn)(self, a[0], a[1], a[2], a[3], a[4], a[5]);
    case 7: return ((u32 (*)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))fn)(self, a[0], a[1], a[2], a[3], a[4], a[5], a[6]);
    case 8: return ((u32 (*)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))fn)(self, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
    case 9: return ((u32 (*)(void *, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))fn)(self, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
    default: return 0x80004005u; /* E_FAIL: beyond the gathered arguments, reported by the caller */
    }
}
static void *d3d_host_of(u32 g) {
    if (!g) return 0;
    D3DEntry *e = d3d_find(g);
    if (e) return e->host;
    static unsigned n;
    if (n++ < 8) fprintf(stderr, "runtime: D3D object %08x is not one of ours\n", g);
    return 0;
}

/* A forwarded argument is pointer-sized: a guest pointer is 32-bit, but a host
 * interface pointer is 64-bit, and squeezing one into a u32 here is exactly the
 * truncation that made DXVK dereference half a pointer. */
/* A forwarded argument is pointer-sized and needs one of three treatments:
 * a scalar is passed as it is, an interface is translated to the host pointer it
 * wraps, and every other pointer is a guest pointer that must be rebased into
 * guest memory - which lives at xrc_mem, not at address 0. */
static u32 forward(XCtx *c, void *fn, void *self, unsigned n, unsigned short in, unsigned short ptr) {
    uintptr_t a[16];
    if (n > 16) n = 16;
    for (unsigned k = 0; k < n; k++) {
        u32 g = arg_i(c, 1 + k);
        if ((in >> k) & 1) a[k] = (uintptr_t)d3d_host_of(g);
        else if ((ptr >> k) & 1) a[k] = g ? (uintptr_t)(xrc_mem + g) : 0;
        else a[k] = (uintptr_t)g;
    }
    return fwd_call(fn, self, a, n);
}

/* The resource interfaces (vertex declarations, textures, buffers, shaders,
 * surfaces, state blocks, swap chains) all behave the same way: an interface
 * out is wrapped, an interface in is translated, everything else is forwarded. */
static u32 g_res_vt[16];
static unsigned g_res_base[16];

/* Which resource interface a slot created; the order matches the generated
 * table in work/gen/d3d9_slots.h. */
enum { IF_VDECL, IF_TEX, IF_CUBE, IF_VOLTEX, IF_VOL, IF_SURF, IF_VB, IF_IB, IF_VS, IF_PS, IF_SB, IF_SWAP };
#define D3DK_RES0 4u
#define D3DK_RES(k) (D3DK_RES0 + (k))

/* An interface handed back by the host becomes a guest object with that
 * interface's vtable; the host pointer stays in the object table. */
#define WRAP_OUT(pp, obj, k) do { if (pp) *(u32 *)(xrc_mem + (pp)) = (obj) ? d3d_wrap(D3DK_RES(k), (obj), g_res_vt[k]) : 0; } while (0)


/* ---- D3DX buffers ----
 * D3DX returns its compiled shader inside an ID3DXBuffer, whose whole purpose is
 * GetBufferPointer: a host allocation that the guest will read as a 32-bit
 * pointer. The blob is copied into guest memory once, on first ask. */
#define D3DK_BUF 32u
static u32 g_vt_buffer;
static unsigned g_vt_base_buffer;
static const GUID k_iid_buffer = {0x8ba5fb08, 0x5195, 0x40e2, {0xac,0x58,0x0d,0x98,0x9c,0x3a,0x01,0x02}};

static void buffer_method(XCtx *c) {
    u32 self = arg_i(c, 0);
    D3DEntry *o = d3d_find(self);
    ID3DXBuffer *b = o ? (ID3DXBuffer *)o->host : 0;
    unsigned slot = g_vtb_i - g_vt_base_buffer;
    if (!b) { fprintf(stderr, "runtime: ID3DXBuffer slot %u on no host buffer\n", slot); ExitProcess(6); }

    switch (slot) {
    case 0: { /* QueryInterface */
        const GUID *riid = (const GUID *)(xrc_mem + DARG(0));
        u32 ppv = DARG(1);
        if (riid && ppv && guid_eq(riid, &k_iid_buffer)) {
            *(u32 *)(xrc_mem + ppv) = o->guest;
            d3d_addref(o);
            c->eax = 0;
        } else c->eax = 0x80004002u;
        ret_std(c, 12);
        break;
    }
    case 1: d3d_addref(o); c->eax = o->refs; ret_std(c, 4); break;
    case 2: { u32 r = o->refs - 1; d3d_release(o); c->eax = r; } ret_std(c, 4); break;
    case 3: { /* GetBufferPointer: the host blob, copied into guest memory once */
        if (!o->extra) {
            u32 n = b->lpVtbl->GetBufferSize(b);
            if (n) {
                u32 g = (u32)((u8 *)galloc(n) - xrc_mem);
                memcpy(xrc_mem + g, b->lpVtbl->GetBufferPointer(b), n);
                o->extra = g;
            }
        }
        c->eax = o->extra;
        ret_std(c, 4);
        break;
    }
    case 4: c->eax = b->lpVtbl->GetBufferSize(b); ret_std(c, 4); break;
    default:
        fprintf(stderr, "runtime: ID3DXBuffer slot %u not implemented\n", slot);
        fflush(stderr);
        fatal_exit(6);
    }
}

static void query_method(XCtx *c) {
    u32 self = arg_i(c, 0);
    D3DEntry *o = d3d_find(self);
    IDirect3DQuery9 *q = o ? (IDirect3DQuery9 *)o->host : 0;
    unsigned slot = g_vtb_i - g_vt_base_query;
    static u32 qn[QUERY_SLOT_COUNT];
    if (slot < QUERY_SLOT_COUNT) qn[slot]++;
    if (getenv("XRC_WATCH") && slot < QUERY_SLOT_COUNT) {
        static u32 last;
        if (++last == 2000) for (unsigned s = 0; s < QUERY_SLOT_COUNT; s++) fprintf(stderr, "runtime: query %s x%u\n", query_names[s], qn[s]);
    }
    if (!q) { fprintf(stderr, "runtime: IDirect3DQuery9 slot %u on no host query\n", slot); ExitProcess(6); }

    if (slot == D3D_SLOT(IDirect3DQuery9Vtbl, GetDevice)) {
        D3DEntry *p = d3d_any(D3DK_DEV);
        if (DARG(0)) *(u32 *)(xrc_mem + DARG(0)) = p ? p->guest : 0;
        c->eax = 0;
        ret_std(c, 8);
        return;
    }
    /* Queries were forwarded whole to the host, so their wrapper slots were
     * never recycled: the game creates one EVENT query per draw, and the table
     * filled after a few hundred frames ("D3D object table full"). Lifetime is
     * the wrapper's job like every other kind. */
    if (slot == D3D_SLOT(IDirect3DQuery9Vtbl, Release)) {
        u32 r = o->refs - 1;
        d3d_release(o);
        c->eax = r;
        ret_std(c, 4);
        return;
    }
    if (slot == D3D_SLOT(IDirect3DQuery9Vtbl, AddRef)) {
        d3d_addref(o);
        c->eax = o->refs;
        ret_std(c, 4);
        return;
    }
    if (slot < QUERY_SLOT_COUNT && !query_manual[slot]) {
        void **vt = *(void ***)q;
        c->eax = forward(c, vt[slot], q, query_args[slot], query_in[slot], query_ptr[slot]);
        ret_std(c, 4 * (1 + query_args[slot]));
        return;
    }
    fprintf(stderr, "runtime: IDirect3DQuery9 slot %u (%s) needs marshalling\n", slot,
            slot < QUERY_SLOT_COUNT ? query_names[slot] : "?");
    fflush(stderr);
    ExitProcess(6);
}

/* ---- lock staging ----
 * D3D hands back a host pointer in D3DLOCKED_RECT.pBits (or through **ppbData),
 * and the guest's pointers are 32-bit, so that value is useless to it - the
 * guest struct is half the size of the host's. Every lock therefore goes through
 * a guest-side staging buffer with the host's own pitch, copied back at Unlock,
 * and copied in first when the caller expects the existing contents.
 *
 * The pool keeps one free list per power-of-two size, because dynamic vertex and
 * index buffers are locked every frame and the bump allocator never frees. */
#define STAGE_BUCKETS 26
static u32 g_stage[STAGE_BUCKETS];

static u32 stage_alloc(u32 n) {
    unsigned b = 0;
    while (b + 1 < STAGE_BUCKETS && (1u << b) < n) b++;
    u32 g = g_stage[b];
    if (g) { g_stage[b] = *(u32 *)(xrc_mem + g); return g + 16; }
    u32 blk = (u32)((u8 *)galloc((1u << b) + 16) - xrc_mem);
    *(u32 *)(xrc_mem + blk) = b;
    return blk + 16;
}

static void stage_free(u32 p) {
    if (!p) return;
    u32 blk = p - 16;
    unsigned b = *(u32 *)(xrc_mem + blk);
    if (b >= STAGE_BUCKETS) return;
    *(u32 *)(xrc_mem + blk) = g_stage[b];
    g_stage[b] = blk;
}

typedef struct { u32 res, key, guest; void *host; u32 bytes; int copy_out; } LockEntry;
static LockEntry g_locks[64];

static LockEntry *lock_alloc(u32 res, u32 key, u32 bytes, void *host, int copy_out) {
    if (bytes >= (64u << 20)) {
        static unsigned n;
        if (n++ < 4) fprintf(stderr, "runtime: lock of %u bytes refused\n", bytes);
        return 0;
    }
    for (int i = 0; i < 64; i++) {
        if (!g_locks[i].res) {
            LockEntry *e = &g_locks[i];
            e->res = res; e->key = key; e->bytes = bytes; e->host = host; e->copy_out = copy_out;
            e->guest = stage_alloc(bytes ? bytes : 16);
            return e;
        }
    }
    return 0;
}

static LockEntry *lock_find(u32 res, u32 key) {
    for (int i = 0; i < 64; i++)
        if (g_locks[i].res == res && g_locks[i].key == key) return &g_locks[i];
    return 0;
}

static void lock_done(LockEntry *e) {
    stage_free(e->guest);
    memset(e, 0, sizeof *e);
}

/* A DXT level's pitch counts 4-row blocks, so the byte count uses a quarter of
 * the rows; anything else is plain. */
static int d3d_is_dxt(D3DFORMAT f) {
    return f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 || f == D3DFMT_DXT5;
}

static u32 d3d_lock_bytes(int pitch, int rows, D3DFORMAT fmt) {
    if (pitch < 0) pitch = -pitch;
    if (d3d_is_dxt(fmt)) rows = (rows + 3) / 4;
    return (u32)pitch * (u32)(rows > 0 ? rows : 0);
}

/* Texture::LockRect and Surface::LockRect have the same shape, one with a
 * level in front. */
static void res_lock_rect(XCtx *c, unsigned iface, D3DEntry *o, unsigned slot) {
    int is_tex = (iface == IF_TEX);
    u32 level = is_tex ? DARG(0) : 0;
    u32 rect = is_tex ? DARG(1) : DARG(0);
    u32 out = is_tex ? DARG(2) : DARG(1);
    u32 flags = is_tex ? DARG(3) : DARG(2);

    D3DSURFACE_DESC d;
    memset(&d, 0, sizeof d);
    D3DLOCKED_RECT lr;
    memset(&lr, 0, sizeof lr);

    HRESULT hr;
    if (is_tex) {
        IDirect3DTexture9 *t = (IDirect3DTexture9 *)o->host;
        t->lpVtbl->GetLevelDesc(t, level, &d);
        hr = t->lpVtbl->LockRect(t, level, &lr, rect ? (const RECT *)(xrc_mem + rect) : 0, (DWORD)flags);
    } else {
        IDirect3DSurface9 *s = (IDirect3DSurface9 *)o->host;
        s->lpVtbl->GetDesc(s, &d);
        hr = s->lpVtbl->LockRect(s, &lr, rect ? (const RECT *)(xrc_mem + rect) : 0, (DWORD)flags);
    }
    if (FAILED(hr)) { c->eax = (u32)hr; ret_std(c, 4 * (1 + d3d_res[iface].args[slot])); return; }

    int rows = d.Height;
    if (rect) {
        const RECT *r = (const RECT *)(xrc_mem + rect);
        rows = r->bottom - r->top;
    }
    u32 bytes = d3d_lock_bytes(lr.Pitch, rows, d.Format);

    EnterCriticalSection(&g_cs_lock);
    LockEntry *e = lock_alloc(o->guest, level, bytes, lr.pBits,
                              !(flags & D3DLOCK_READONLY));
    if (e && !(flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) && lr.pBits)
        memcpy(xrc_mem + e->guest, lr.pBits, bytes);
    LeaveCriticalSection(&g_cs_lock);
    if (!e) { c->eax = 0x887600e1u; ret_std(c, 4 * (1 + d3d_res[iface].args[slot])); return; } /* D3DERR_OUTOFVIDEOMEMORY */

    static unsigned ln; if (ln++ < 12) fprintf(stderr, "runtime: LockRect %s level %u pitch %d rows %d -> %u bytes at %08x\n", d3d_res[iface].iface, level, lr.Pitch, rows, bytes, e ? e->guest : 0);
    if (out) {
        *(s32 *)(xrc_mem + out) = lr.Pitch;
        *(u32 *)(xrc_mem + out + 4) = e->guest;
    }
    c->eax = 0;
    ret_std(c, 4 * (1 + d3d_res[iface].args[slot]));
}

static void res_unlock(XCtx *c, unsigned iface, D3DEntry *o, unsigned slot) {
    u32 level = (iface == IF_TEX) ? DARG(0) : 0;
    EnterCriticalSection(&g_cs_lock);
    LockEntry *e = lock_find(o->guest, level);
    if (e && e->copy_out && e->host) memcpy(e->host, xrc_mem + e->guest, e->bytes);
    if (e) lock_done(e);
    LeaveCriticalSection(&g_cs_lock);

    HRESULT hr = 0;
    if (iface == IF_TEX) hr = ((IDirect3DTexture9 *)o->host)->lpVtbl->UnlockRect((IDirect3DTexture9 *)o->host, level);
    else if (iface == IF_SURF) hr = ((IDirect3DSurface9 *)o->host)->lpVtbl->UnlockRect((IDirect3DSurface9 *)o->host);
    c->eax = (u32)hr;
    ret_std(c, 4 * (1 + d3d_res[iface].args[slot]));
}

/* Vertex and index buffers lock a byte range and hand back a bare pointer. */
static void res_lock_range(XCtx *c, unsigned iface, D3DEntry *o, unsigned slot) {
    u32 offset = DARG(0), size = DARG(1), ppb = DARG(2), flags = DARG(3);
    void *host = 0;
    HRESULT hr;
    u32 total = 0;

    if (iface == IF_VB) {
        IDirect3DVertexBuffer9 *b = (IDirect3DVertexBuffer9 *)o->host;
        D3DVERTEXBUFFER_DESC d;
        memset(&d, 0, sizeof d);
        b->lpVtbl->GetDesc(b, &d);
        total = d.Size;
        hr = b->lpVtbl->Lock(b, offset, size, &host, (DWORD)flags);
    } else {
        IDirect3DIndexBuffer9 *b = (IDirect3DIndexBuffer9 *)o->host;
        D3DINDEXBUFFER_DESC d;
        memset(&d, 0, sizeof d);
        b->lpVtbl->GetDesc(b, &d);
        total = d.Size;
        hr = b->lpVtbl->Lock(b, offset, size, &host, (DWORD)flags);
    }
    if (FAILED(hr)) { c->eax = (u32)hr; ret_std(c, 4 * (1 + d3d_res[iface].args[slot])); return; }

    u32 bytes = size ? size : (total > offset ? total - offset : 0);
    EnterCriticalSection(&g_cs_lock);
    LockEntry *e = lock_alloc(o->guest, offset, bytes, host, !(flags & D3DLOCK_READONLY));
    if (e && !(flags & (D3DLOCK_DISCARD | D3DLOCK_NOOVERWRITE)) && host)
        memcpy(xrc_mem + e->guest, host, bytes);
    LeaveCriticalSection(&g_cs_lock);
    if (!e) { c->eax = 0x887600e1u; ret_std(c, 4 * (1 + d3d_res[iface].args[slot])); return; }

    static unsigned bn; if (bn++ < 12) fprintf(stderr, "runtime: Lock %s offset %u size %u -> %u bytes at %08x\n", d3d_res[iface].iface, offset, size, bytes, e ? e->guest : 0);
    if (ppb) *(u32 *)(xrc_mem + ppb) = e->guest;
    c->eax = 0;
    ret_std(c, 4 * (1 + d3d_res[iface].args[slot]));
}

static void res_unlock_range(XCtx *c, unsigned iface, D3DEntry *o, unsigned slot) {
    u32 offset = DARG(0);
    EnterCriticalSection(&g_cs_lock);
    LockEntry *e = lock_find(o->guest, offset);
    if (e && e->copy_out && e->host) memcpy(e->host, xrc_mem + e->guest, e->bytes);
    if (e) lock_done(e);
    LeaveCriticalSection(&g_cs_lock);

    HRESULT hr = 0;
    if (iface == IF_VB) hr = ((IDirect3DVertexBuffer9 *)o->host)->lpVtbl->Unlock((IDirect3DVertexBuffer9 *)o->host);
    else hr = ((IDirect3DIndexBuffer9 *)o->host)->lpVtbl->Unlock((IDirect3DIndexBuffer9 *)o->host);
    c->eax = (u32)hr;
    ret_std(c, 4 * (1 + d3d_res[iface].args[slot]));
}

static void res_method(XCtx *c) {
    unsigned i = 0;
    for (; i < D3D_RES_COUNT; i++)
        if (g_vtb_i >= g_res_base[i] && g_vtb_i < g_res_base[i] + d3d_res[i].count) break;
    if (i >= D3D_RES_COUNT) { fprintf(stderr, "runtime: stub %u is no resource\n", g_vtb_i); ExitProcess(6); }
    unsigned slot = g_vtb_i - g_res_base[i];
    u32 self = arg_i(c, 0);
    D3DEntry *o = d3d_find(self);
    if (!o) {
        fprintf(stderr, "runtime: %s slot %u (%s) on object %08x, which is not ours\n",
                d3d_res[i].iface, slot, slot < d3d_res[i].count ? d3d_res[i].names[slot] : "?", self);
        fflush(stderr);
        fatal_exit(6);
    }
    void *h = o->host;

    if (slot < d3d_res[i].count) {
        const char *nm = d3d_res[i].names[slot];
        if (!strcmp(nm, "LockRect")) { res_lock_rect(c, i, o, slot); return; }
        if (!strcmp(nm, "UnlockRect")) { res_unlock(c, i, o, slot); return; }
        if ((i == IF_VB || i == IF_IB) && !strcmp(nm, "Lock")) { res_lock_range(c, i, o, slot); return; }
        if ((i == IF_VB || i == IF_IB) && !strcmp(nm, "Unlock")) { res_unlock_range(c, i, o, slot); return; }
        if (i == IF_SWAP && !strcmp(nm, "Present")) {
            static unsigned sn;
            void **svt = *(void ***)h;
            HRESULT hr = (HRESULT)forward(c, svt[slot], h, d3d_res[i].args[slot], d3d_res[i].in[slot], d3d_res[i].ptr[slot]);
            if (sn < 3 || (sn % 300) == 0) fprintf(stderr, "runtime: swapchain Present #%u -> %08x\n", sn, (unsigned)hr);
            sn++;
            c->eax = (u32)hr;
            ret_std(c, 4 * (1 + d3d_res[i].args[slot]));
            return;
        }
        /* GetSurfaceLevel returns a new interface, so the generator marks it
         * manual and it needs a wrapper of its own. */
        if (i == IF_TEX && !strcmp(nm, "GetSurfaceLevel")) {
            IDirect3DSurface9 *p = 0;
            HRESULT hr = ((IDirect3DTexture9 *)h)->lpVtbl->GetSurfaceLevel((IDirect3DTexture9 *)h, (UINT)DARG(0), DARG(1) ? &p : 0);
            if (SUCCEEDED(hr)) WRAP_OUT(DARG(1), p, IF_SURF);
            c->eax = (u32)hr;
            ret_std(c, 4 * (1 + 2));
            return;
        }
    }
    /* GetDevice is the one slot every one of these interfaces shares, and it
     * hands the device back through a pointer-to-pointer. */
    if (slot < d3d_res[i].count && strcmp(d3d_res[i].names[slot], "GetDevice") == 0) {
        D3DEntry *p = d3d_any(D3DK_DEV);
        if (DARG(0)) *(u32 *)(xrc_mem + DARG(0)) = p ? p->guest : 0;
        c->eax = 0;
        ret_std(c, 8);
        return;
    }
    if (slot < d3d_res[i].count && !d3d_res[i].manual[slot]) {
        void **vt = *(void ***)h;
        c->eax = forward(c, vt[slot], h, d3d_res[i].args[slot], d3d_res[i].in[slot], d3d_res[i].ptr[slot]);
        ret_std(c, 4 * (1 + d3d_res[i].args[slot]));
        return;
    }
    fprintf(stderr, "runtime: %s slot %u (%s) needs marshalling\n", d3d_res[i].iface, slot,
            slot < d3d_res[i].count ? d3d_res[i].names[slot] : "?");
    fflush(stderr);
    ExitProcess(6);
}

static void d3d9_method(XCtx *c) {
    u32 self = arg_i(c, 0);
    D3DEntry *o = d3d_find(self);
    if (!o) o = d3d_any(D3DK_D3D9);
    IDirect3D9Ex *h = o ? (IDirect3D9Ex *)o->host : 0;
    HRESULT hr = D3D_OK;
    unsigned slot = g_vtb_i - g_vt_base_d3d9;
    static unsigned dn;
    if (dbg() && dn++ < 40) fprintf(stderr, "runtime: IDirect3D9Ex slot %u %s\n", slot, slot < D3D9_SLOT_COUNT ? d3d9_names[slot] : "?");
    if (!h) { fprintf(stderr, "runtime: IDirect3D9Ex slot %u on no host object\n", slot); ExitProcess(6); }

    switch (slot) {
    case D3D_SLOT(IDirect3D9ExVtbl, QueryInterface): {
        const GUID *riid = (const GUID *)(xrc_mem + DARG(0));
        u32 ppv = DARG(1);
        if (guid_eq(riid, &k_iid_d3d9) || guid_eq(riid, &k_iid_d3d9ex)) {
            if (ppv) *(u32 *)(xrc_mem + ppv) = o->guest;
            d3d_addref(o);
            hr = S_OK;
        } else hr = E_NOINTERFACE;
        c->eax = (u32)hr; ret_std(c, 12);
        break;
    }
    case D3D_SLOT(IDirect3D9ExVtbl, AddRef): o->refs++; c->eax = o->refs; ret_std(c, 4); break;
    case D3D_SLOT(IDirect3D9ExVtbl, Release): d3d_release(o); c->eax = o->refs; ret_std(c, 4); break;

    case D3D_SLOT(IDirect3D9ExVtbl, GetAdapterCount):
        c->eax = (u32)h->lpVtbl->GetAdapterCount(h); ret_std(c, 4); break;

    case D3D_SLOT(IDirect3D9ExVtbl, GetAdapterIdentifier): {
        D3DADAPTER_IDENTIFIER9 id;
        memset(&id, 0, sizeof id);
        hr = h->lpVtbl->GetAdapterIdentifier(h, (UINT)DARG(0), (DWORD)DARG(1), &id);
        /* The host struct is 1104 bytes and the guest's is 1100 (measured, see
         * docs/d3d-boundary.md); copying sizeof here wrote four bytes past the
         * caller's buffer. */
        if (SUCCEEDED(hr) && DARG(2)) memcpy(xrc_mem + DARG(2), &id, 1100u);
        c->eax = (u32)hr; ret_std(c, 16);
        break;
    }
    case D3D_SLOT(IDirect3D9ExVtbl, GetAdapterModeCount):
        c->eax = h->lpVtbl->GetAdapterModeCount(h, (UINT)DARG(0), (D3DFORMAT)DARG(1));
        ret_std(c, 12);
        break;

    case D3D_SLOT(IDirect3D9ExVtbl, EnumAdapterModes): {
        D3DDISPLAYMODE m;
        memset(&m, 0, sizeof m);
        hr = h->lpVtbl->EnumAdapterModes(h, (UINT)DARG(0), (D3DFORMAT)DARG(1), (UINT)DARG(2), &m);
        if (SUCCEEDED(hr)) {
            unsigned w, hh2;
            if (xrc_windowed(&w, &hh2)) { m.Width = w; m.Height = hh2; m.RefreshRate = 0; }
            if (DARG(3)) memcpy(xrc_mem + DARG(3), &m, sizeof m);
        }
        c->eax = (u32)hr; ret_std(c, 20);
        break;
    }
    case D3D_SLOT(IDirect3D9ExVtbl, GetAdapterDisplayMode): {
        D3DDISPLAYMODE m;
        memset(&m, 0, sizeof m);
        hr = h->lpVtbl->GetAdapterDisplayMode(h, (UINT)DARG(0), &m);
        if (SUCCEEDED(hr)) {
            unsigned w, hh2;
            if (xrc_windowed(&w, &hh2)) { m.Width = w; m.Height = hh2; m.RefreshRate = 0; }
            if (DARG(1)) memcpy(xrc_mem + DARG(1), &m, sizeof m);
        }
        c->eax = (u32)hr; ret_std(c, 12);
        break;
    }
    case D3D_SLOT(IDirect3D9ExVtbl, CheckDeviceType):
        c->eax = (u32)h->lpVtbl->CheckDeviceType(h, (UINT)DARG(0), (D3DDEVTYPE)DARG(1),
                                                 (D3DFORMAT)DARG(2), (D3DFORMAT)DARG(3), (BOOL)DARG(4));
        ret_std(c, 24);
        break;
    case D3D_SLOT(IDirect3D9ExVtbl, CheckDeviceFormat):
        c->eax = (u32)h->lpVtbl->CheckDeviceFormat(h, (UINT)DARG(0), (D3DDEVTYPE)DARG(1),
                                                   (D3DFORMAT)DARG(2), (DWORD)DARG(3),
                                                   (D3DRESOURCETYPE)DARG(4), (D3DFORMAT)DARG(5));
        ret_std(c, 28);
        break;
    case D3D_SLOT(IDirect3D9ExVtbl, CheckDeviceMultiSampleType): {
        DWORD q = 0;
        u32 pq = DARG(5);
        hr = h->lpVtbl->CheckDeviceMultiSampleType(h, (UINT)DARG(0), (D3DDEVTYPE)DARG(1),
                                                   (D3DFORMAT)DARG(2), (BOOL)DARG(3),
                                                   (D3DMULTISAMPLE_TYPE)DARG(4), pq ? &q : 0);
        if (pq && SUCCEEDED(hr)) *(u32 *)(xrc_mem + pq) = q;
        c->eax = (u32)hr; ret_std(c, 28);
        break;
    }
    case D3D_SLOT(IDirect3D9ExVtbl, CheckDepthStencilMatch):
        c->eax = (u32)h->lpVtbl->CheckDepthStencilMatch(h, (UINT)DARG(0), (D3DDEVTYPE)DARG(1),
                                                        (D3DFORMAT)DARG(2), (D3DFORMAT)DARG(3), (D3DFORMAT)DARG(4));
        ret_std(c, 24);
        break;

    case D3D_SLOT(IDirect3D9ExVtbl, GetDeviceCaps): {
        D3DCAPS9 caps;
        memset(&caps, 0, sizeof caps);
        hr = h->lpVtbl->GetDeviceCaps(h, (UINT)DARG(0), (D3DDEVTYPE)DARG(1), &caps);
        if (SUCCEEDED(hr) && DARG(2)) memcpy(xrc_mem + DARG(2), &caps, sizeof caps);
        c->eax = (u32)hr; ret_std(c, 16);
        break;
    }
    case D3D_SLOT(IDirect3D9ExVtbl, GetAdapterMonitor):
        c->eax = (u32)h->lpVtbl->GetAdapterMonitor(h, (UINT)DARG(0));
        ret_std(c, 8);
        break;

    case D3D_SLOT(IDirect3D9ExVtbl, CreateDevice): {
        D3DPRESENT_PARAMETERS pp;
        IDirect3DDevice9 *dev = 0;
        pp_from_guest(&pp, DARG(4));
        hr = h->lpVtbl->CreateDevice(h, (UINT)DARG(0), (D3DDEVTYPE)DARG(1), d3d_hwnd(DARG(2)),
                                     (DWORD)DARG(3), &pp, &dev);
        fprintf(stderr, "runtime: IDirect3D9Ex::CreateDevice -> %08x (host device %p)\n", (unsigned)hr, (void *)dev);
        if (SUCCEEDED(hr)) {
            if (DARG(5)) *(u32 *)(xrc_mem + DARG(5)) = d3d_wrap(D3DK_DEV, dev, g_vt_device);
            c->eax = 0;
        } else {
            if (DARG(5)) *(u32 *)(xrc_mem + DARG(5)) = 0;
            c->eax = (u32)hr;
        }
        ret_std(c, 28);
        break;
    }
    case D3D_SLOT(IDirect3D9ExVtbl, CreateDeviceEx): {
        D3DPRESENT_PARAMETERS pp;
        D3DDISPLAYMODEEX mode;
        IDirect3DDevice9Ex *dev = 0;
        pp_from_guest(&pp, DARG(4));
        memset(&mode, 0, sizeof mode);
        if (DARG(5)) memcpy(&mode, xrc_mem + DARG(5), sizeof mode);
        if (dbg()) fprintf(stderr, "runtime: CreateDeviceEx adapter %u type %u flags %08x modeptr %08x focus %08x [host thread %lu, window thread %lu]\n", DARG(0), DARG(1), DARG(3), DARG(5), DARG(2), (unsigned long)GetCurrentThreadId(), (unsigned long)g_window_tid);
        if (dbg()) fprintf(stderr, "runtime: CreateDeviceEx focus %08x, pp.hwnd %08x, %ux%u windowed %u\n",
                DARG(2), DARG(4) ? *(u32 *)(xrc_mem + DARG(4) + 0x1c) : 0,
                DARG(4) ? *(u32 *)(xrc_mem + DARG(4) + 0) : 0,
                DARG(4) ? *(u32 *)(xrc_mem + DARG(4) + 4) : 0,
                DARG(4) ? *(u32 *)(xrc_mem + DARG(4) + 0x20) : 0);
        hr = h->lpVtbl->CreateDeviceEx(h, (UINT)DARG(0), (D3DDEVTYPE)DARG(1), d3d_hwnd(DARG(2)),
                                       (DWORD)DARG(3), &pp,
                                       (DARG(5) && !xrc_windowed(0, 0)) ? &mode : 0, &dev);
        fprintf(stderr, "runtime: IDirect3D9Ex::CreateDeviceEx -> %08x (host device %p)\n", (unsigned)hr, (void *)dev);
        if (SUCCEEDED(hr)) {
            if (DARG(6)) *(u32 *)(xrc_mem + DARG(6)) = d3d_wrap(D3DK_DEV, dev, g_vt_device);
            c->eax = 0;
        } else {
            if (DARG(6)) *(u32 *)(xrc_mem + DARG(6)) = 0;
            c->eax = (u32)hr;
        }
        ret_std(c, 32);
        break;
    }
    default:
        if (slot < D3D9_SLOT_COUNT && !d3d9_manual[slot]) {
            void **vt = *(void ***)h;
            c->eax = forward(c, vt[slot], h, d3d9_args[slot], d3d9_in[slot], d3d9_ptr[slot]);
            ret_std(c, 4 * (1 + d3d9_args[slot]));
            break;
        }
        fprintf(stderr, "runtime: IDirect3D9Ex slot %u (%s) needs marshalling\n", slot,
                slot < D3D9_SLOT_COUNT ? d3d9_names[slot] : "?");
        fflush(stderr);
        fatal_exit(6);
    }
}

/* XRC_DUMPFRAME=<n>: write the back buffer to work/frame_<n>.bmp just before
 * the n-th Present. It is an internal read-back, not a screen capture: it shows
 * exactly what the runtime handed to the swap chain. */
static void dump_backbuffer(IDirect3DDevice9Ex *d, unsigned idx) {
    IDirect3DSurface9 *rt = 0, *sys = 0;
    HRESULT hr = d->lpVtbl->GetRenderTarget(d, 0, &rt);
    if (FAILED(hr) || !rt) {
        fprintf(stderr, "runtime: dump %u: GetRenderTarget %08x\n", idx, (unsigned)hr);
        if (rt) rt->lpVtbl->Release(rt);
        return;
    }
    D3DSURFACE_DESC dd;
    hr = rt->lpVtbl->GetDesc(rt, &dd);
    if (FAILED(hr)) {
        fprintf(stderr, "runtime: dump %u: GetDesc %08x\n", idx, (unsigned)hr);
        rt->lpVtbl->Release(rt);
        return;
    }
    hr = d->lpVtbl->CreateOffscreenPlainSurface(d, dd.Width, dd.Height, dd.Format,
                                                D3DPOOL_SYSTEMMEM, &sys, 0);
    if (FAILED(hr) || !sys) {
        fprintf(stderr, "runtime: dump %u: CreateOffscreenPlainSurface(%ux%u fmt %u) %08x\n",
                idx, dd.Width, dd.Height, (unsigned)dd.Format, (unsigned)hr);
        rt->lpVtbl->Release(rt);
        return;
    }
    hr = d->lpVtbl->GetRenderTargetData(d, rt, sys);
    if (FAILED(hr)) {
        fprintf(stderr, "runtime: dump %u: GetRenderTargetData %08x\n", idx, (unsigned)hr);
        sys->lpVtbl->Release(sys);
        rt->lpVtbl->Release(rt);
        return;
    }
    D3DLOCKED_RECT lr;
    hr = sys->lpVtbl->LockRect(sys, &lr, 0, D3DLOCK_READONLY);
    if (FAILED(hr)) {
        fprintf(stderr, "runtime: dump %u: LockRect %08x\n", idx, (unsigned)hr);
        sys->lpVtbl->Release(sys);
        rt->lpVtbl->Release(rt);
        return;
    }
    {
        char self[MAX_PATH], path[MAX_PATH];
        GetModuleFileNameA(0, self, sizeof self);
        char *s = strrchr(self, '\\');
        if (s) *s = 0;
        snprintf(path, sizeof path, "%s\\frame_%u.bmp", self, idx);
        FILE *f = fopen(path, "wb");
        if (f) {
            unsigned w = dd.Width, h = dd.Height, datasz = w * h * 4, filesz = 54 + datasz, off = 54, hs = 40;
            unsigned char hdr[54];
            memset(hdr, 0, sizeof hdr);
            hdr[0] = 'B'; hdr[1] = 'M';
            memcpy(hdr + 2, &filesz, 4); memcpy(hdr + 10, &off, 4); memcpy(hdr + 14, &hs, 4);
            memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4);
            unsigned short one = 1, bpp = 32;
            memcpy(hdr + 26, &one, 2); memcpy(hdr + 28, &bpp, 2); memcpy(hdr + 34, &datasz, 4);
            fwrite(hdr, 1, 54, f);
            for (unsigned y = h; y-- > 0; ) {
                unsigned char *row = (unsigned char *)lr.pBits + y * lr.Pitch;
                for (unsigned x = 0; x < w; x++) {
                    unsigned char px[4] = { row[x*4], row[x*4+1], row[x*4+2], 0 };
                    fwrite(px, 1, 4, f);
                }
            }
            fclose(f);
            fprintf(stderr, "runtime: dumped %s (%ux%u fmt %u)\n", path, w, h, (unsigned)dd.Format);
        } else {
            fprintf(stderr, "runtime: dump %u: cannot write %s\n", idx, path);
        }
    }
    sys->lpVtbl->UnlockRect(sys);
    sys->lpVtbl->Release(sys);
    rt->lpVtbl->Release(rt);
}

static void dev_method(XCtx *c) {
    u32 self = arg_i(c, 0);
    D3DEntry *o = d3d_find(self);
    if (!o) o = d3d_any(D3DK_DEV);
    IDirect3DDevice9Ex *d = o ? (IDirect3DDevice9Ex *)o->host : 0;
    unsigned slot = g_vtb_i - g_vt_base_dev;
    if (slot < DEV_SLOT_COUNT) g_dev_slot_n[slot]++;
    static unsigned en;
    if (dbg() && en++ < 200) fprintf(stderr, "runtime: device slot %u %s\n", slot, slot < DEV_SLOT_COUNT ? dev_names[slot] : "?");
    if (!d) { fprintf(stderr, "runtime: device slot %u on no host device\n", slot); ExitProcess(6); }

    switch (slot) {
    case D3D_SLOT(IDirect3DDevice9ExVtbl, QueryInterface): {
        const GUID *riid = (const GUID *)(xrc_mem + DARG(0));
        u32 ppv = DARG(1);
        if (guid_eq(riid, &k_iid_dev9) || guid_eq(riid, &k_iid_dev9ex)) {
            if (ppv) *(u32 *)(xrc_mem + ppv) = o->guest;
            d3d_addref(o);
            c->eax = 0;
        } else c->eax = 0x80004002u;
        ret_std(c, 12);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, AddRef): o->refs++; c->eax = o->refs; ret_std(c, 4); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, Release): { u32 r = o->refs - 1; d3d_release(o); c->eax = r; } ret_std(c, 4); break;

    case D3D_SLOT(IDirect3DDevice9ExVtbl, TestCooperativeLevel): c->eax = 0; ret_std(c, 4); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetAvailableTextureMem):
        c->eax = d->lpVtbl->GetAvailableTextureMem(d); ret_std(c, 4); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, BeginScene): c->eax = (u32)d->lpVtbl->BeginScene(d); ret_std(c, 4); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, EndScene): c->eax = (u32)d->lpVtbl->EndScene(d); ret_std(c, 4); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, Reset): {
        D3DPRESENT_PARAMETERS pp;
        pp_from_guest(&pp, DARG(0));
        c->eax = (u32)d->lpVtbl->Reset(d, &pp);
        fprintf(stderr, "runtime: Reset(%ux%u, %u Hz) -> %08x\n", pp.BackBufferWidth,
                pp.BackBufferHeight, pp.PresentationInterval, (unsigned)c->eax);
        ret_std(c, 8);
        break;
    }

    case D3D_SLOT(IDirect3DDevice9ExVtbl, Clear): {
        u32 rects = DARG(1);
        float z = *(float *)(xrc_mem + c->esp + 4 * (1 + 4));
        if (dbg()) { static unsigned cn; if (cn++ < 8) fprintf(stderr, "runtime: Clear flags %x color %08x rects %u\n", DARG(0), DARG(3), rects); }
        c->eax = (u32)d->lpVtbl->Clear(d, (DWORD)DARG(0),
                                       rects ? (const D3DRECT *)(xrc_mem + rects) : 0,
                                       (DWORD)DARG(2), (D3DCOLOR)DARG(3), z,
                                       (DWORD)DARG(5));
        ret_std(c, 4 * 7);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, Present): {
        { static unsigned pn; const char *df = getenv("XRC_DUMPFRAME");
          if (df && pn == (unsigned)atoi(df)) dump_backbuffer(d, pn);
          pn++; }
        u32 src = DARG(0), dst = DARG(1), dirty = DARG(3);
        HRESULT r = d->lpVtbl->Present(d,
                                       src ? (const RECT *)(xrc_mem + src) : 0,
                                       dst ? (const RECT *)(xrc_mem + dst) : 0,
                                       d3d_hwnd(DARG(2)),
                                       dirty ? (const RGNDATA *)(xrc_mem + dirty) : 0);
        static unsigned n;
        if (n < 3) fprintf(stderr, "runtime: Present -> %08x\n", (unsigned)r);
        else if ((n % 300) == 0) fprintf(stderr, "runtime: Present #%u -> %08x\n", n, (unsigned)r);
        n++;
        c->eax = (u32)r;
        ret_std(c, 4 * 5);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, PresentEx): {
        u32 src = DARG(0), dst = DARG(1), dirty = DARG(3);
        HRESULT r = d->lpVtbl->PresentEx(d,
                                         src ? (const RECT *)(xrc_mem + src) : 0,
                                         dst ? (const RECT *)(xrc_mem + dst) : 0,
                                         d3d_hwnd(DARG(2)),
                                         dirty ? (const RGNDATA *)(xrc_mem + dirty) : 0,
                                         (DWORD)DARG(4));
        c->eax = (u32)r;
        ret_std(c, 4 * 6);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateQuery): {
        IDirect3DQuery9 *q = 0;
        HRESULT r = d->lpVtbl->CreateQuery(d, (D3DQUERYTYPE)DARG(0), DARG(1) ? &q : 0);
        static unsigned qn; if (dbg() && qn++ < 8) fprintf(stderr, "runtime: CreateQuery type %u -> %08x\n", DARG(0), (unsigned)r);
        if (SUCCEEDED(r) && DARG(1)) *(u32 *)(xrc_mem + DARG(1)) = d3d_wrap(D3DK_QUERY, q, g_vt_query);
        c->eax = (u32)r;
        ret_std(c, 12);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetDirect3D): {
        D3DEntry *p = d3d_any(D3DK_D3D9);
        if (DARG(0)) *(u32 *)(xrc_mem + DARG(0)) = p ? p->guest : 0;
        c->eax = 0;
        ret_std(c, 8);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetDeviceCaps): {
        D3DCAPS9 caps;
        memset(&caps, 0, sizeof caps);
        HRESULT r = d->lpVtbl->GetDeviceCaps(d, &caps);
        if (SUCCEEDED(r) && DARG(0)) memcpy(xrc_mem + DARG(0), &caps, sizeof caps);
        c->eax = (u32)r;
        ret_std(c, 8);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetDisplayMode): {
        D3DDISPLAYMODE m;
        memset(&m, 0, sizeof m);
        HRESULT r = d->lpVtbl->GetDisplayMode(d, (UINT)DARG(0), &m);
        if (SUCCEEDED(r) && DARG(1)) memcpy(xrc_mem + DARG(1), &m, sizeof m);
        c->eax = (u32)r;
        ret_std(c, 12);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, WaitForVBlank):
        c->eax = (u32)d->lpVtbl->WaitForVBlank(d, (UINT)DARG(0)); ret_std(c, 8); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, SetMaximumFrameLatency):
        c->eax = (u32)d->lpVtbl->SetMaximumFrameLatency(d, (UINT)DARG(0)); ret_std(c, 8); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetMaximumFrameLatency): {
        UINT v = 0;
        HRESULT r = d->lpVtbl->GetMaximumFrameLatency(d, DARG(0) ? &v : 0);
        if (DARG(0)) *(u32 *)(xrc_mem + DARG(0)) = v;
        c->eax = (u32)r;
        ret_std(c, 8);
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CheckDeviceState):
        c->eax = (u32)d->lpVtbl->CheckDeviceState(d, d3d_hwnd(DARG(0))); ret_std(c, 8); break;
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateVertexDeclaration): {
        IDirect3DVertexDeclaration9 *p = 0;
        const D3DVERTEXELEMENT9 *el = DARG(0) ? (const D3DVERTEXELEMENT9 *)(xrc_mem + DARG(0)) : 0;
        HRESULT r = d->lpVtbl->CreateVertexDeclaration(d, el, DARG(1) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(1), p, IF_VDECL);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateTexture): {
        IDirect3DTexture9 *p = 0;
        HRESULT r = d->lpVtbl->CreateTexture(d, (UINT)DARG(0), (UINT)DARG(1), (UINT)DARG(2), (DWORD)DARG(3),
                                             (D3DFORMAT)DARG(4), (D3DPOOL)DARG(5), DARG(6) ? &p : 0, 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(6), p, IF_TEX);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateCubeTexture): {
        IDirect3DCubeTexture9 *p = 0;
        HRESULT r = d->lpVtbl->CreateCubeTexture(d, (UINT)DARG(0), (UINT)DARG(1), (DWORD)DARG(2),
                                                 (D3DFORMAT)DARG(3), (D3DPOOL)DARG(4), DARG(5) ? &p : 0, 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(5), p, IF_CUBE);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateVertexBuffer): {
        IDirect3DVertexBuffer9 *p = 0;
        HRESULT r = d->lpVtbl->CreateVertexBuffer(d, (UINT)DARG(0), (DWORD)DARG(1), (DWORD)DARG(2),
                                                  (D3DPOOL)DARG(3), DARG(4) ? &p : 0, 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(4), p, IF_VB);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateIndexBuffer): {
        IDirect3DIndexBuffer9 *p = 0;
        HRESULT r = d->lpVtbl->CreateIndexBuffer(d, (UINT)DARG(0), (DWORD)DARG(1), (D3DFORMAT)DARG(2),
                                                 (D3DPOOL)DARG(3), DARG(4) ? &p : 0, 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(4), p, IF_IB);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateVertexShader): {
        IDirect3DVertexShader9 *p = 0;
        HRESULT r = d->lpVtbl->CreateVertexShader(d, DARG(0) ? (const DWORD *)(xrc_mem + DARG(0)) : 0, DARG(1) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(1), p, IF_VS);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreatePixelShader): {
        IDirect3DPixelShader9 *p = 0;
        HRESULT r = d->lpVtbl->CreatePixelShader(d, DARG(0) ? (const DWORD *)(xrc_mem + DARG(0)) : 0, DARG(1) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(1), p, IF_PS);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateStateBlock): {
        IDirect3DStateBlock9 *p = 0;
        HRESULT r = d->lpVtbl->CreateStateBlock(d, (D3DSTATEBLOCKTYPE)DARG(0), DARG(1) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(1), p, IF_SB);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateDepthStencilSurface): {
        IDirect3DSurface9 *p = 0;
        HRESULT r = d->lpVtbl->CreateDepthStencilSurface(d, (UINT)DARG(0), (UINT)DARG(1), (D3DFORMAT)DARG(2),
                                                         (D3DMULTISAMPLE_TYPE)DARG(3), (DWORD)DARG(4),
                                                         (BOOL)DARG(5), DARG(6) ? &p : 0, 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(6), p, IF_SURF);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateRenderTarget): {
        IDirect3DSurface9 *p = 0;
        HRESULT r = d->lpVtbl->CreateRenderTarget(d, (UINT)DARG(0), (UINT)DARG(1), (D3DFORMAT)DARG(2),
                                                  (D3DMULTISAMPLE_TYPE)DARG(3), (DWORD)DARG(4), (BOOL)DARG(5),
                                                  DARG(6) ? &p : 0, 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(6), p, IF_SURF);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, CreateOffscreenPlainSurface): {
        IDirect3DSurface9 *p = 0;
        HRESULT r = d->lpVtbl->CreateOffscreenPlainSurface(d, (UINT)DARG(0), (UINT)DARG(1), (D3DFORMAT)DARG(2),
                                                           (D3DPOOL)DARG(3), DARG(4) ? &p : 0, 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(4), p, IF_SURF);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetSwapChain): {
        IDirect3DSwapChain9 *p = 0;
        HRESULT r = d->lpVtbl->GetSwapChain(d, (UINT)DARG(0), DARG(1) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(1), p, IF_SWAP);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetBackBuffer): {
        IDirect3DSurface9 *p = 0;
        HRESULT r = d->lpVtbl->GetBackBuffer(d, (UINT)DARG(0), (UINT)DARG(1), (D3DBACKBUFFER_TYPE)DARG(2),
                                             DARG(3) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(3), p, IF_SURF);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetRenderTarget): {
        IDirect3DSurface9 *p = 0;
        HRESULT r = d->lpVtbl->GetRenderTarget(d, (DWORD)DARG(0), DARG(1) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(1), p, IF_SURF);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetDepthStencilSurface): {
        IDirect3DSurface9 *p = 0;
        HRESULT r = d->lpVtbl->GetDepthStencilSurface(d, DARG(0) ? &p : 0);
        if (SUCCEEDED(r)) WRAP_OUT(DARG(0), p, IF_SURF);
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    case D3D_SLOT(IDirect3DDevice9ExVtbl, GetTexture): {
        IDirect3DBaseTexture9 *p = 0;
        HRESULT r = d->lpVtbl->GetTexture(d, (DWORD)DARG(0), DARG(1) ? &p : 0);
        if (SUCCEEDED(r) && DARG(1)) *(u32 *)(xrc_mem + DARG(1)) = p ? (u32)d3d_wrap(D3DK_RES(IF_TEX), p, g_res_vt[IF_TEX]) : 0;
        c->eax = (u32)r;
        ret_std(c, 4 * (1 + dev_args[slot]));
        break;
    }
    default:
        if (slot < DEV_SLOT_COUNT && !dev_manual[slot]) {
            void **vt = *(void ***)d;
            c->eax = forward(c, vt[slot], d, dev_args[slot], dev_in[slot], dev_ptr[slot]);
            if (dbg() && slot < DEV_SLOT_COUNT &&
                (!strcmp(dev_names[slot], "StretchRect") || !strcmp(dev_names[slot], "GetBackBuffer"))) {
                static unsigned sn, gn;
                if ((!strcmp(dev_names[slot], "StretchRect") && sn++ < 8) ||
                    (!strcmp(dev_names[slot], "GetBackBuffer") && gn++ < 8))
                    fprintf(stderr, "runtime: %s -> %08x\n", dev_names[slot], c->eax);
            }
            if (dbg() && slot < DEV_SLOT_COUNT && !strcmp(dev_names[slot], "DrawPrimitive")) {
                IDirect3DVertexShader9 *vs = 0; IDirect3DPixelShader9 *ps = 0;
                IDirect3DBaseTexture9 *tx = 0; IDirect3DVertexBuffer9 *vb = 0;
                UINT off = 0, stride = 0;
                d->lpVtbl->GetVertexShader(d, &vs);
                d->lpVtbl->GetPixelShader(d, &ps);
                d->lpVtbl->GetTexture(d, 0, &tx);
                d->lpVtbl->GetStreamSource(d, 0, &vb, &off, &stride);
                /* One line per distinct draw shape, not the first ten identical
                 * ones: the shape is what says whether a scene is submitted. */
                u32 sig = (DARG(0) & 0xff) | ((DARG(2) & 0xffff) << 8) | (tx ? 0x80000000u : 0) | (stride << 24);
                static u32 seen[16];
                static unsigned nseen;
                unsigned k;
                for (k = 0; k < nseen; k++) if (seen[k] == sig) break;
                if (k == nseen && nseen < 16) {
                    seen[nseen++] = sig;
                    fprintf(stderr, "runtime: draw shape type %u count %u tex %u stride %u (first seen)\n",
                            DARG(0), DARG(2), tx ? 1 : 0, stride);
                }
                if (vs) vs->lpVtbl->Release(vs);
                if (ps) ps->lpVtbl->Release(ps);
                if (tx) tx->lpVtbl->Release(tx);
                if (vb) vb->lpVtbl->Release(vb);
            }
            if (dbg() && slot < DEV_SLOT_COUNT && !strcmp(dev_names[slot], "SetTexture")) {
                static unsigned tn, t0;
                if (DARG(0) == 0 && t0 < 8) {
                    u32 gt0 = DARG(1);
                    D3DEntry *te0 = gt0 ? d3d_find(gt0) : 0;
                    fprintf(stderr, "runtime: SetTexture stage 0 guest %08x host %p kind %u from %08x\n",
                            gt0, te0 ? te0->host : 0, te0 ? te0->kind : 0,
                            *(u32 *)(xrc_mem + c->esp));
                    t0++;
                }
                if (tn++ < 12) {
                    u32 gt = DARG(1);
                    D3DEntry *te = gt ? d3d_find(gt) : 0;
                    fprintf(stderr, "runtime: SetTexture stage %u guest %08x host %p kind %u from %08x in %08x\n",
                            DARG(0), gt, te ? te->host : 0, te ? te->kind : 0,
                            *(u32 *)(xrc_mem + c->esp), fn_start_of(*(u32 *)(xrc_mem + c->esp)));
                }
            }
            if (dbg() && slot < DEV_SLOT_COUNT && !strcmp(dev_names[slot], "SetViewport")) {
                static unsigned vn;
                u32 vp = DARG(0);
                if (vn++ < 4 && vp)
                    fprintf(stderr, "runtime: SetViewport %u,%u %ux%u\n",
                            *(u32 *)(xrc_mem + vp), *(u32 *)(xrc_mem + vp + 4),
                            *(u32 *)(xrc_mem + vp + 8), *(u32 *)(xrc_mem + vp + 12));
            }
            ret_std(c, 4 * (1 + dev_args[slot]));
            break;
        }
        fprintf(stderr, "runtime: IDirect3DDevice9Ex slot %u (%s) needs marshalling\n", slot,
                slot < DEV_SLOT_COUNT ? dev_names[slot] : "?");
        fflush(stderr);
        fatal_exit(6);
    }
}

/* ---- D3DX constant tables ----
 * The compiled shader's constant table is another COM interface, and its
 * D3DXHANDLEs are pointers *into* the shader blob. The guest cannot hold a host
 * pointer, so a handle is handed out as an offset into the guest copy of the
 * same blob and translated back on the way in - a bijection, not a lookup. */
#define D3DK_CT 33u
static u32 g_vt_ct;
static unsigned g_vt_base_ct;

/* the guest copy of the table's blob, made once */
static u32 ct_blob(D3DEntry *o) {
    if (!o->extra) {
        ID3DXBuffer *b = (ID3DXBuffer *)o->host;
        u32 n = b->lpVtbl->GetBufferSize(b);
        if (n) {
            u32 g = (u32)((u8 *)galloc(n) - xrc_mem);
            memcpy(xrc_mem + g, b->lpVtbl->GetBufferPointer(b), n);
            o->extra = g;
        }
    }
    return o->extra;
}

/* A D3DXHANDLE is an opaque pointer into D3DX's own structures - it is not
 * reliably an offset into the blob, so it is mapped rather than computed: the
 * guest gets a small id, and the id maps back to the host pointer. */
static struct { u32 g; D3DXHANDLE h; } g_cth[1024];
static unsigned g_ctn;

static u32 ct_handle_out(D3DEntry *o, D3DXHANDLE h) {
    (void)o;
    if (!h) return 0;
    for (unsigned i = 0; i < g_ctn; i++)
        if (g_cth[i].h == h) return g_cth[i].g;
    if (g_ctn >= 1024) return 0;
    g_cth[g_ctn].g = 0x30000000u + g_ctn * 4u;
    g_cth[g_ctn].h = h;
    return g_cth[g_ctn++].g;
}

static D3DXHANDLE ct_handle_in(D3DEntry *o, u32 g) {
    (void)o;
    for (unsigned i = 0; i < g_ctn; i++)
        if (g_cth[i].g == g) return g_cth[i].h;
    return 0;
}
static void ct_method(XCtx *c) {
    u32 self = arg_i(c, 0);
    D3DEntry *o = d3d_find(self);
    ID3DXConstantTable *ct = o ? (ID3DXConstantTable *)o->host : 0;
    unsigned slot = g_vtb_i - g_vt_base_ct;
    if (!ct) { fprintf(stderr, "runtime: ID3DXConstantTable slot %u on no host table\n", slot); ExitProcess(6); }
    IDirect3DDevice9 *dev = (IDirect3DDevice9 *)d3d_host_of(DARG(0));

    switch (slot) {
    case D3D_SLOT(ID3DXConstantTableVtbl, QueryInterface): {
        u32 ppv = DARG(1);
        if (ppv) *(u32 *)(xrc_mem + ppv) = o->guest;
        d3d_addref(o);
        c->eax = 0;
        ret_std(c, 12);
        break;
    }
    case D3D_SLOT(ID3DXConstantTableVtbl, AddRef): d3d_addref(o); c->eax = o->refs; ret_std(c, 4); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, Release): { u32 r = o->refs - 1; d3d_release(o); c->eax = r; } ret_std(c, 4); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, GetBufferPointer): c->eax = ct_blob(o); ret_std(c, 4); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, GetBufferSize):
        c->eax = ((ID3DXBuffer *)ct)->lpVtbl->GetBufferSize((ID3DXBuffer *)ct); ret_std(c, 4); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, GetDesc): {
        D3DXCONSTANTTABLE_DESC d;
        memset(&d, 0, sizeof d);
        HRESULT hr = ct->lpVtbl->GetDesc(ct, &d);
        /* the struct is char[256] + two DWORDs on both sides */
        if (SUCCEEDED(hr) && DARG(0)) memcpy(xrc_mem + DARG(0), &d, sizeof d);
        c->eax = (u32)hr; ret_std(c, 8);
        break;
    }
    case D3D_SLOT(ID3DXConstantTableVtbl, GetConstantByName): {
        const char *name = DARG(1) ? (const char *)(xrc_mem + DARG(1)) : 0;
        D3DXHANDLE h = ct->lpVtbl->GetConstantByName(ct, ct_handle_in(o, DARG(0)), name);
        c->eax = ct_handle_out(o, h);
        ret_std(c, 12);
        break;
    }
    case D3D_SLOT(ID3DXConstantTableVtbl, GetConstant): {
        D3DXHANDLE h = ct->lpVtbl->GetConstant(ct, ct_handle_in(o, DARG(0)), (UINT)DARG(1));
        c->eax = ct_handle_out(o, h);
        ret_std(c, 12);
        break;
    }
    case D3D_SLOT(ID3DXConstantTableVtbl, GetSamplerIndex):
        c->eax = ct->lpVtbl->GetSamplerIndex(ct, ct_handle_in(o, DARG(0))); ret_std(c, 8); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, GetConstantElement): {
        D3DXHANDLE h = ct->lpVtbl->GetConstantElement(ct, ct_handle_in(o, DARG(0)), (UINT)DARG(1));
        c->eax = ct_handle_out(o, h);
        ret_std(c, 12);
        break;
    }
    case D3D_SLOT(ID3DXConstantTableVtbl, SetBoolArray):
        c->eax = (u32)ct->lpVtbl->SetBoolArray(ct, dev, ct_handle_in(o, DARG(1)),
                                               (const WINBOOL *)(xrc_mem + DARG(2)), (UINT)DARG(3));
        ret_std(c, 20); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetIntArray):
        c->eax = (u32)ct->lpVtbl->SetIntArray(ct, dev, ct_handle_in(o, DARG(1)),
                                              (const INT *)(xrc_mem + DARG(2)), (UINT)DARG(3));
        ret_std(c, 20); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetFloatArray):
        c->eax = (u32)ct->lpVtbl->SetFloatArray(ct, dev, ct_handle_in(o, DARG(1)),
                                                (const FLOAT *)(xrc_mem + DARG(2)), (UINT)DARG(3));
        ret_std(c, 20); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetVectorArray):
        c->eax = (u32)ct->lpVtbl->SetVectorArray(ct, dev, ct_handle_in(o, DARG(1)),
                                                 (const D3DXVECTOR4 *)(xrc_mem + DARG(2)), (UINT)DARG(3));
        ret_std(c, 20); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetMatrixArray):
        c->eax = (u32)ct->lpVtbl->SetMatrixArray(ct, dev, ct_handle_in(o, DARG(1)),
                                                 (const D3DXMATRIX *)(xrc_mem + DARG(2)), (UINT)DARG(3));
        ret_std(c, 20); break;    case D3D_SLOT(ID3DXConstantTableVtbl, SetDefaults):
        c->eax = (u32)ct->lpVtbl->SetDefaults(ct, dev); ret_std(c, 8); break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetValue):
        c->eax = (u32)ct->lpVtbl->SetValue(ct, dev, ct_handle_in(o, DARG(1)),
                                           DARG(2) ? (const void *)(xrc_mem + DARG(2)) : 0, (UINT)DARG(3));
        ret_std(c, 20);
        break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetBool):
        c->eax = (u32)ct->lpVtbl->SetBool(ct, dev, ct_handle_in(o, DARG(1)), (WINBOOL)DARG(2));
        ret_std(c, 16);
        break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetInt):
        c->eax = (u32)ct->lpVtbl->SetInt(ct, dev, ct_handle_in(o, DARG(1)), (INT)DARG(2));
        ret_std(c, 16);
        break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetFloat):
        c->eax = (u32)ct->lpVtbl->SetFloat(ct, dev, ct_handle_in(o, DARG(1)),
                                           *(const float *)(xrc_mem + c->esp + 4 + 8));
        ret_std(c, 16);
        break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetVector):
        c->eax = (u32)ct->lpVtbl->SetVector(ct, dev, ct_handle_in(o, DARG(1)),
                                            (const D3DXVECTOR4 *)(xrc_mem + DARG(2)));
        ret_std(c, 16);
        break;
    case D3D_SLOT(ID3DXConstantTableVtbl, SetMatrix):
        c->eax = (u32)ct->lpVtbl->SetMatrix(ct, dev, ct_handle_in(o, DARG(1)),
                                            (const D3DXMATRIX *)(xrc_mem + DARG(2)));
        ret_std(c, 16);
        break;
    default:
        fprintf(stderr, "runtime: ID3DXConstantTable slot %u not implemented\n", slot);
        fflush(stderr);
        fatal_exit(6);
    }
}

/* ---- DirectInput 8 ----
 * Input is not needed for a frame, but the game stops dead if the interface
 * cannot be created. The object exists and answers "no devices"; the call sites
 * are arity-correct so the guest stack stays balanced, which is the part that
 * matters while input stays unimplemented. */
static u32 g_vt_di8;
static unsigned g_vt_base_di8;
static const unsigned char di8_args[11] = {2,0,0,3,4,1,2,2,3,5,5};

/* IDirectInputDevice8, handed out by CreateDevice. Every slot below takes its
 * stack words with `this` included, because these are stdcall methods: the
 * call sites push the object as well (`push eax ; call [vtbl+N]`). The counts
 * are the pushes at the call sites that use 0x05BCF908:
 *   0x24 (9) GetDeviceState      3   0x2C (11) SetDataFormat      2
 *   0x34 (13) SetCooperativeLevel 3  0x1C (7) Acquire            1
 *   0x20 (8) Unacquire            1  0x08 (2) Release            1 */
static u32 g_vt_di8dev;
static unsigned g_vt_base_di8dev;

/* XRC_INPUT_TAP=<ms>: toggle a few confirm keys at that period. 0 disables. */
static int tap_on(void) {
    static int ms = -1;
    if (ms < 0) { const char *e = getenv("XRC_INPUT_TAP"); ms = e ? atoi(e) : 0; }
    if (ms <= 0) return 0;
    return ((GetTickCount() / (DWORD)ms) & 1u) != 0;
}

static void di8dev_method(XCtx *c) {
    unsigned slot = g_vtb_i - g_vt_base_di8dev;
    u32 self = arg_i(c, 0);
    switch (slot) {
    case 0: { u32 ppv = arg_i(c, 2); if (ppv) *(u32 *)(xrc_mem + ppv) = self; c->eax = 0; ret_std(c, 12); return; }
    case 1: c->eax = 1; ret_std(c, 4); return;
    case 2: c->eax = 0; ret_std(c, 4); return;
    case 7: case 8: c->eax = 0; ret_std(c, 4); return;
    case 9: { u32 cb = arg_i(c, 1), p = arg_i(c, 2);
              if (p) memset(xrc_mem + p, 0, cb > 0x100 ? 0x100 : cb);
              /* XRC_INPUT_TAP=<ms>: the runtime has no keyboard yet, so a
               * frontend that waits for a button never advances. Toggle
               * Enter/Space/Z/A at that period to give it edges. */
              if (p && cb >= 0x100 && tap_on()) {
                  static const unsigned char dik[] = { 0x1c, 0x39, 0x2c, 0x1e };
                  for (unsigned k = 0; k < sizeof dik; k++) xrc_mem[p + dik[k]] = 0x80u;
              }
              c->eax = 0; ret_std(c, 12); return; }
    case 11: c->eax = 0; ret_std(c, 8); return;
    case 13: c->eax = 0; ret_std(c, 12); return;
    default:
        fprintf(stderr, "runtime: IDirectInputDevice8 slot %u not handled (self %08x)\n", slot, self);
        fatal_exit(6);
    }
}

static void di8_method(XCtx *c) {
    unsigned slot = g_vtb_i - g_vt_base_di8;
    u32 self = arg_i(c, 0);
    if (getenv("XRC_IMPDBG"))
        fprintf(stderr, "runtime: di8 slot %u self %08x (base %u i %u)\n", slot, self, g_vt_base_di8, g_vtb_i);
    switch (slot) {
    case 0: { u32 ppv = arg_i(c, 2); if (ppv) *(u32 *)(xrc_mem + ppv) = self; c->eax = 0; ret_std(c, 12); return; }
    case 1: c->eax = 1; ret_std(c, 4); return;
    case 2: c->eax = 0; ret_std(c, 4); return;
    case 3: { u32 ppdev = arg_i(c, 2);
              u32 d = (u32)((u8 *)galloc(8) - xrc_mem);
              memset(xrc_mem + d, 0, 8);
              *(u32 *)(xrc_mem + d) = g_vt_di8dev;
              if (ppdev) *(u32 *)(xrc_mem + ppdev) = d;
              if (getenv("XRC_IMPDBG"))
                  fprintf(stderr, "runtime: IDirectInput8::CreateDevice -> %08x (ppdev %08x)\n", d, ppdev);
              c->eax = 0; ret_std(c, 16); return; }
    default:
        if (slot < sizeof di8_args) { c->eax = 0x80004005u; ret_std(c, 4 * (1 + di8_args[slot])); return; }
        fprintf(stderr, "runtime: IDirectInput8 slot %u out of range\n", slot);
        fatal_exit(6);
    }
}

static void imp_DirectInput8Create(XCtx *c) {
    u32 ppv = arg_i(c, 3);
    u32 g = (u32)((u8 *)galloc(8) - xrc_mem);
    memset(xrc_mem + g, 0, 8);
    *(u32 *)(xrc_mem + g) = g_vt_di8;
    if (ppv) *(u32 *)(xrc_mem + ppv) = g;
    if (getenv("XRC_IMPDBG"))
        fprintf(stderr, "runtime: DirectInput8Create ppv %08x -> %08x vt %08x [3]=%08x\n",
                ppv, g, g_vt_di8, g_vt_di8 ? *(u32 *)(xrc_mem + g_vt_di8 + 12) : 0);
    c->eax = 0;
    ret_std(c, 20);
}
/* ---- fake Steam interfaces ----
 * SteamClient, SteamUser, SteamUtils and friends have different signatures at
 * the same slot index, so one shared table cannot serve them: slot 0x2c takes
 * three arguments from SteamClient and one from the interface SteamUser-ish
 * object. Each requested interface therefore gets its own table.
 *
 * Arity per slot, as read from the call sites in the binary:
 *   0x14 ( 5) 3 args   0x20 ( 8) 1 arg    0x24 ( 9) 2 args
 *   0x28 (10) 3 args   0x2c (11) 3 args   0x34 (13) 3 args
 *   0x3c (15) 3 args
 * A slot with no entry answers zero and pops nothing; that is only safe where
 * the call site pushes nothing. */
static const unsigned char steam_args[40] = {
    0,0,0,0,0, 3,0,0, 1, 2, 3, 3, 0, 3, 0, 3,   /* 0..15 */
    0,0,0,0,0, 0,0,0, 0, 0, 0, 0, 0, 0, 0, 0
};

static u32 g_vt_steam_iface;
static unsigned g_vt_base_steam;

static void steam_method(XCtx *c) {
    unsigned slot = g_vtb_i - g_vt_base_steam;
    u32 self = arg_i(c, 0);           /* not a stack this, but harmless: unused */
    (void)self;
    if (slot < 40) { c->eax = 0; c->edx = 0; ret_std(c, 4 * steam_args[slot]); return; }
    fatal_exit(6);
}

/* one object per requested interface name */
static u32 steam_iface_object(const char *name) {
    static struct { u32 guest; char name[32]; } known[16];
    static unsigned n;
    for (unsigned i = 0; i < n; i++)
        if (name && !strncmp(known[i].name, name, sizeof known[i].name)) return known[i].guest;
    u32 g = (u32)((u8 *)galloc(8) - xrc_mem);
    memset(xrc_mem + g, 0, 8);
    *(u32 *)(xrc_mem + g) = g_vt_steam_iface;
    if (n < 16) {
        known[n].guest = g;
        snprintf(known[n].name, sizeof known[n].name, "%s", name ? name : "");
        n++;
    }
    return g;
}
static void build_d3d_vtables(void) {
    g_vt_base_d3d9 = vtb_n;
    g_vt_d3d9 = (u32)((u8 *)galloc(D3D9_SLOT_COUNT * 4) - xrc_mem);
    for (unsigned i = 0; i < D3D9_SLOT_COUNT; i++)
        *(u32 *)(xrc_mem + g_vt_d3d9 + i * 4) = vtb_add(d3d9_method);

    g_vt_base_dev = vtb_n;
    g_vt_device = (u32)((u8 *)galloc(DEV_SLOT_COUNT * 4) - xrc_mem);
    for (unsigned i = 0; i < DEV_SLOT_COUNT; i++)
        *(u32 *)(xrc_mem + g_vt_device + i * 4) = vtb_add(dev_method);

    g_vt_base_query = vtb_n;
    g_vt_query = (u32)((u8 *)galloc(QUERY_SLOT_COUNT * 4) - xrc_mem);
    for (unsigned i = 0; i < QUERY_SLOT_COUNT; i++)
        *(u32 *)(xrc_mem + g_vt_query + i * 4) = vtb_add(query_method);

    g_vt_base_steam = vtb_n;
    g_vt_steam_iface = (u32)((u8 *)galloc(40 * 4) - xrc_mem);
    for (int i = 0; i < 40; i++) *(u32 *)(xrc_mem + g_vt_steam_iface + i * 4) = vtb_add(steam_method);
    g_vt_base_di8 = vtb_n;
    g_vt_di8 = (u32)((u8 *)galloc(11 * 4) - xrc_mem);
    for (int i = 0; i < 11; i++) *(u32 *)(xrc_mem + g_vt_di8 + i * 4) = vtb_add(di8_method);
    g_vt_base_di8dev = vtb_n;
    g_vt_di8dev = (u32)((u8 *)galloc(32 * 4) - xrc_mem);
    for (int i = 0; i < 32; i++) *(u32 *)(xrc_mem + g_vt_di8dev + i * 4) = vtb_add(di8dev_method);
    g_vt_base_ct = vtb_n;
    g_vt_ct = (u32)((u8 *)galloc(64 * 4) - xrc_mem);
    for (int i = 0; i < 64; i++) *(u32 *)(xrc_mem + g_vt_ct + i * 4) = vtb_add(ct_method);    g_vt_base_buffer = vtb_n;
    g_vt_buffer = (u32)((u8 *)galloc(5 * 4) - xrc_mem);
    for (int i = 0; i < 5; i++)
        *(u32 *)(xrc_mem + g_vt_buffer + i * 4) = vtb_add(buffer_method);

    for (unsigned r = 0; r < D3D_RES_COUNT; r++) {
        g_res_base[r] = vtb_n;
        g_res_vt[r] = (u32)((u8 *)galloc(d3d_res[r].count * 4) - xrc_mem);
        for (unsigned i = 0; i < d3d_res[r].count; i++)
            *(u32 *)(xrc_mem + g_res_vt[r] + i * 4) = vtb_add(res_method);
    }
}
/* The device call, logged and refused for now: we need to know whether the
 * game reaches it before building a DXVK-backed implementation. */
/* Load the d3d9 the project targets, not whichever one Windows would pick.
 * DXVK ships as d3d9.dll; loading it by full path from beside this executable
 * keeps the system DLL out of it, and the module actually loaded is logged so
 * this never has to be guessed again. */
static HMODULE d3d9_load(void) {
    char self[MAX_PATH] = "";
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(0, self, sizeof self);
    if (n) {
        char *slash = strrchr(self, '\\');
        if (slash) *slash = 0;
    }
    HMODULE m = 0;
    const char *env = getenv("XRC_D3D9_PATH");
    if (env && *env) m = LoadLibraryA(env);
    if (!m && self[0]) {
        snprintf(path, sizeof path, "%s\\dxvk\\x64\\d3d9.dll", self);
        m = LoadLibraryA(path);
        if (!m) fprintf(stderr, "runtime: no d3d9 at %s (%lu)\n", path, (unsigned long)GetLastError());
    }
    if (!m) {
        m = LoadLibraryA("d3d9.dll");
        fprintf(stderr, "runtime: falling back to the system d3d9.dll\n");
    }
    if (m) {
        char mod[MAX_PATH] = "";
        GetModuleFileNameA(m, mod, sizeof mod);
        fprintf(stderr, "runtime: d3d9 loaded from %s\n", mod);
    }
    return m;
}
static void imp_Direct3DCreate9Ex(XCtx *c) {
    u32 pp = arg_i(c, 1);
    if (!g_d3d9) {
        if (!g_d3d9_mod) g_d3d9_mod = d3d9_load();
        if (g_d3d9_mod) {
            HRESULT (WINAPI *create)(UINT, IDirect3D9Ex **) =
                (HRESULT (WINAPI *)(UINT, IDirect3D9Ex **))(void *)GetProcAddress(g_d3d9_mod, "Direct3DCreate9Ex");
            if (create) create((UINT)arg_i(c, 0), &g_d3d9);
        }
    }
    if (g_d3d9) {
        u32 g = d3d_wrap(D3DK_D3D9, g_d3d9, g_vt_d3d9);
        if (pp) *(u32 *)(xrc_mem + pp) = g;
        c->eax = 0;
        fprintf(stderr, "runtime: Direct3DCreate9Ex -> host %p, guest %08x\n", (void *)g_d3d9, g);
    } else {
        if (pp) *(u32 *)(xrc_mem + pp) = 0;
        c->eax = 0x8876086cu; /* D3DERR_INVALIDCALL */
        fprintf(stderr, "runtime: Direct3DCreate9Ex failed: no host d3d9.dll\n");
    }
    ret_std(c, 8);
}
static void imp_D3DPERF_BeginEvent(XCtx *c) {
    g_watch = 1;
    static unsigned n;
    if (n++ < 12) {
        u32 sp = c->esp + 4, np = arg_i(c, 1);
        char name[64] = "";
        if (np) for (int i = 0; i < 40; i++) {
            u16 ch = *(u16 *)(xrc_mem + np + 2 * i);
            if (!ch) break;
            name[i] = (char)(ch < 0x80 ? ch : '?');
        }
        fprintf(stderr, "runtime: D3DPERF block \"%s\" from %08x\n", name, *(u32 *)(xrc_mem + sp - 4));
    }
    c->eax = 0; ret_std(c, 8);
}
static void imp_D3DPERF_EndEvent(XCtx *c) { c->eax = 0; ret_std(c, 0); }
static void imp_D3DPERF_SetMarker(XCtx *c) { ret_std(c, 8); }
/* COM has to be initialized for real, on the guest thread's own host thread:
 * saying "yes" without doing it leaves an apartment that does not exist, and a
 * component that then uses COM gets a failure it cannot see coming. */
static void imp_CoInitializeEx(XCtx *c) {
    HRESULT hr = CoInitializeEx(0, (DWORD)arg_i(c, 1));
    if (SUCCEEDED(hr)) g_co_init = 1;
    c->eax = (u32)hr;
    ret_std(c, 8);
}
static void imp_CoInitialize(XCtx *c) { HRESULT hr = CoInitializeEx(0, COINIT_APARTMENTTHREADED); if (SUCCEEDED(hr)) g_co_init = 1; c->eax = (u32)hr; ret_std(c, 4); }
static void imp_OleInitialize(XCtx *c) { HRESULT hr = OleInitialize(0); if (SUCCEEDED(hr)) g_co_init = 1; c->eax = (u32)hr; ret_std(c, 4); }
static void imp_CoUninitialize(XCtx *c) { CoUninitialize(); g_co_init = 0; ret_std(c, 0); }
static void imp_CoCreateInstance(XCtx *c) {
    u32 ppv = arg_i(c, 4);
    if (ppv) *(u32 *)(xrc_mem + ppv) = 0;
    if (dbg()) {
        static unsigned n;
        if (n++ < 8) {
            const u32 *cl = (const u32 *)(xrc_mem + arg_i(c, 0));
            const u32 *ri = (const u32 *)(xrc_mem + arg_i(c, 3));
            fprintf(stderr, "runtime: CoCreateInstance clsid %08x-%04x-%04x-%02x%02x%02x%02x%02x%02x%02x%02x riid %08x\n",
                    cl[0], cl[1] >> 16, cl[1] & 0xffffu,
                    cl[2] >> 24, (cl[2] >> 16) & 0xff, (cl[2] >> 8) & 0xff, cl[2] & 0xff,
                    cl[3] >> 24, (cl[3] >> 16) & 0xff, (cl[3] >> 8) & 0xff, cl[3] & 0xff, ri[0]);
        }
    }
    c->eax = 0x80004005u; /* E_FAIL: nothing is registered */
    ret_std(c, 20);
}
static void imp_CoTaskMemAlloc(XCtx *c) {
    void *p = galloc(arg_i(c, 0) ? arg_i(c, 0) : 1);
    c->eax = (u32)((u8 *)p - xrc_mem);
    ret_std(c, 4);
}
static void imp_CoTaskMemFree(XCtx *c) { ret_std(c, 4); }
static void imp_SetWindowPos(XCtx *c) { c->eax = 1; ret_std(c, 28); }
static void imp_ShowWindow(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_UpdateWindow(XCtx *c) { c->eax = 1; ret_std(c, 4); }
static void imp_CreateWindowExA(XCtx *c) { fprintf(stderr, "runtime: instrumented entries so far: %u\n", g_enters); ensure_window(); fprintf(stderr, "runtime: CreateWindowExA -> host %p, guest %08x\n", (void *)g_hwnd, g_hwnd ? g_guest_hwnd : 0); c->eax = g_hwnd ? g_guest_hwnd : 0; ret_std(c, 48); }
static u32 g_wndproc;
static void imp_RegisterClassExA(XCtx *c) { u32 p = arg_i(c, 0); if (p) g_wndproc = *(u32 *)(xrc_mem + p + 8); c->eax = 1; ret_std(c, 4); }
/* MONITORINFO is four dwords and two RECTs: byte-identical on both sides, so
 * the host fills it and the guest buffer takes the copy the caller sized. */
/* D3DX's shader compiler lives in the redistributable d3dx9_43.dll, separate
 * from d3d9 and available in both widths on this host. The source, entry point
 * and profile are guest strings, which are host-readable as they stand; the
 * defines are not, because D3DXMACRO carries two pointers and the guest's are
 * 32-bit. */
static HMODULE g_d3dx;

/* ---- D3DX texture creation ----
 * The game's texture loader is D3DX, not raw surfaces, so this is where the
 * frame's textures actually come from. Every one of these takes the device (an
 * interface to translate), a pointer to source bytes in guest memory (to
 * rebase), and hands back an interface (to wrap). */
static void *d3dx_proc(const char *name) {
    if (!g_d3dx) g_d3dx = LoadLibraryA("d3dx9_43.dll");
    return g_d3dx ? (void *)GetProcAddress(g_d3dx, name) : 0;
}

/* D3DX takes the device like any other argument, and the game passes its own
 * wrapper object rather than the one this runtime handed it - the same thing it
 * does for vtable calls, which is why those fall back to the live device too. */
static IDirect3DDevice9 *dx_dev(XCtx *c, int i) {
    IDirect3DDevice9 *d = (IDirect3DDevice9 *)d3d_host_of(arg_i(c, i));
    if (!d) {
        D3DEntry *e = d3d_any(D3DK_DEV);
        d = e ? (IDirect3DDevice9 *)e->host : 0;
    }
    return d;
}

static void imp_D3DXCreateTexture(XCtx *c) {
    typedef HRESULT (WINAPI *fn_t)(IDirect3DDevice9 *, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9 **);
    static fn_t fn;
    if (!fn) fn = (fn_t)d3dx_proc("D3DXCreateTexture");
    IDirect3DTexture9 *t = 0;
    HRESULT hr = fn ? fn(dx_dev(c, 0), (UINT)arg_i(c, 1), (UINT)arg_i(c, 2), (UINT)arg_i(c, 3),
                        (DWORD)arg_i(c, 4), (D3DFORMAT)arg_i(c, 5), (D3DPOOL)arg_i(c, 6),
                        arg_i(c, 7) ? &t : 0) : E_FAIL;
    if (SUCCEEDED(hr) && arg_i(c, 7)) WRAP_OUT(arg_i(c, 7), t, IF_TEX);
    c->eax = (u32)hr;
    ret_std(c, 32);
}

static void imp_D3DXCreateCubeTexture(XCtx *c) {
    typedef HRESULT (WINAPI *fn_t)(IDirect3DDevice9 *, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DCubeTexture9 **);
    static fn_t fn;
    if (!fn) fn = (fn_t)d3dx_proc("D3DXCreateCubeTexture");
    IDirect3DCubeTexture9 *t = 0;
    HRESULT hr = fn ? fn(dx_dev(c, 0), (UINT)arg_i(c, 1), (UINT)arg_i(c, 2), (DWORD)arg_i(c, 3),
                        (D3DFORMAT)arg_i(c, 4), (D3DPOOL)arg_i(c, 5), arg_i(c, 6) ? &t : 0) : E_FAIL;
    if (SUCCEEDED(hr) && arg_i(c, 6)) WRAP_OUT(arg_i(c, 6), t, IF_CUBE);
    c->eax = (u32)hr;
    ret_std(c, 28);
}

/* The real loader: an image already in memory, decoded by D3DX. */
static void imp_D3DXCreateTextureFromFileInMemoryEx(XCtx *c) {
    typedef HRESULT (WINAPI *fn_t)(IDirect3DDevice9 *, const void *, UINT, UINT, UINT, UINT, DWORD,
                                   D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, D3DXIMAGE_INFO *,
                                   PALETTEENTRY *, IDirect3DTexture9 **);
    static fn_t fn;
    if (!fn) fn = (fn_t)d3dx_proc("D3DXCreateTextureFromFileInMemoryEx");
    IDirect3DTexture9 *t = 0;
    HRESULT hr = E_FAIL;
    if (fn) {
        hr = fn(dx_dev(c, 0),
                arg_i(c, 1) ? (const void *)(xrc_mem + arg_i(c, 1)) : 0, (UINT)arg_i(c, 2),
                (UINT)arg_i(c, 3), (UINT)arg_i(c, 4), (UINT)arg_i(c, 5), (DWORD)arg_i(c, 6),
                (D3DFORMAT)arg_i(c, 7), (D3DPOOL)arg_i(c, 8), (DWORD)arg_i(c, 9), (DWORD)arg_i(c, 10),
                (D3DCOLOR)arg_i(c, 11),
                arg_i(c, 12) ? (D3DXIMAGE_INFO *)(xrc_mem + arg_i(c, 12)) : 0,
                arg_i(c, 13) ? (PALETTEENTRY *)(xrc_mem + arg_i(c, 13)) : 0,
                arg_i(c, 14) ? &t : 0);
    }
    static unsigned n;
    if (n++ < 6) fprintf(stderr, "runtime: D3DXCreateTextureFromFileInMemoryEx(%u bytes) -> %08x\n", arg_i(c, 2), (unsigned)hr);
    if (SUCCEEDED(hr) && t && getenv("XRC_DUMPTEX")) {
        static unsigned tn;
        char self[MAX_PATH], path[MAX_PATH];
        GetModuleFileNameA(0, self, sizeof self);
        char *sl = strrchr(self, '\\');
        if (sl) *sl = 0;
        /* Save the encoded source, not the texture: a DEFAULT-pool texture
         * cannot be read back by D3DXSaveTextureToFile. */
        u32 sp = arg_i(c, 1), sn = arg_i(c, 2);
        if (sp && sn) {
            snprintf(path, sizeof path, "%s\\src_%u.bin", self, tn);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(xrc_mem + sp, 1, sn, f); fclose(f); fprintf(stderr, "runtime: saved %s (%u bytes)\n", path, sn); }
        }
        typedef HRESULT (WINAPI *save_t)(const char *, D3DXIMAGE_FILEFORMAT, IDirect3DBaseTexture9 *, const PALETTEENTRY *);
        static save_t sf;
        if (!sf) sf = (save_t)d3dx_proc("D3DXSaveTextureToFileA");
        snprintf(path, sizeof path, "%s\\tex_%u.png", self, tn);
        if (sf) {
            HRESULT sr = sf(path, D3DXIFF_PNG, (IDirect3DBaseTexture9 *)t, 0);
            if (sr == 0) fprintf(stderr, "runtime: dumped %s\n", path);
        }
        tn++;
    }
    if (SUCCEEDED(hr) && arg_i(c, 14)) WRAP_OUT(arg_i(c, 14), t, IF_TEX);
    c->eax = (u32)hr;
    ret_std(c, 60);
}

static void imp_D3DXCreateCubeTextureFromFileInMemoryEx(XCtx *c) {
    typedef HRESULT (WINAPI *fn_t)(IDirect3DDevice9 *, const void *, UINT, UINT, UINT, DWORD,
                                   D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, D3DXIMAGE_INFO *,
                                   PALETTEENTRY *, IDirect3DCubeTexture9 **);
    static fn_t fn;
    if (!fn) fn = (fn_t)d3dx_proc("D3DXCreateCubeTextureFromFileInMemoryEx");
    IDirect3DCubeTexture9 *t = 0;
    HRESULT hr = E_FAIL;
    if (fn) {
        hr = fn(dx_dev(c, 0),
                arg_i(c, 1) ? (const void *)(xrc_mem + arg_i(c, 1)) : 0, (UINT)arg_i(c, 2),
                (UINT)arg_i(c, 3), (UINT)arg_i(c, 4), (DWORD)arg_i(c, 5),
                (D3DFORMAT)arg_i(c, 6), (D3DPOOL)arg_i(c, 7), (DWORD)arg_i(c, 8), (DWORD)arg_i(c, 9),
                (D3DCOLOR)arg_i(c, 10),
                arg_i(c, 11) ? (D3DXIMAGE_INFO *)(xrc_mem + arg_i(c, 11)) : 0,
                arg_i(c, 12) ? (PALETTEENTRY *)(xrc_mem + arg_i(c, 12)) : 0,
                arg_i(c, 13) ? &t : 0);
    }
    if (SUCCEEDED(hr) && arg_i(c, 13)) WRAP_OUT(arg_i(c, 13), t, IF_CUBE);
    c->eax = (u32)hr;
    ret_std(c, 56);
}

typedef HRESULT (WINAPI *D3DXCompile_t)(const char *, UINT, const D3DXMACRO *, ID3DXInclude *,
                                        const char *, const char *, DWORD,
                                        ID3DXBuffer **, ID3DXBuffer **, ID3DXConstantTable **);
static D3DXCompile_t g_d3dx_compile;

static HMODULE g_d3dx;
typedef HRESULT (WINAPI *D3DXGetCT_t)(const DWORD *, ID3DXConstantTable **);
static void imp_D3DXGetShaderConstantTable(XCtx *c) {
    if (!g_d3dx) g_d3dx = LoadLibraryA("d3dx9_43.dll");
    D3DXGetCT_t fn = g_d3dx ? (D3DXGetCT_t)(void *)GetProcAddress(g_d3dx, "D3DXGetShaderConstantTable") : 0;
    ID3DXConstantTable *ct = 0;
    HRESULT hr = E_FAIL;
    if (fn) hr = fn(arg_i(c, 0) ? (const DWORD *)(xrc_mem + arg_i(c, 0)) : 0, arg_i(c, 1) ? &ct : 0);
    static unsigned n;
    if (n++ < 4) fprintf(stderr, "runtime: D3DXGetShaderConstantTable -> %08x (%p)\n", (unsigned)hr, (void *)ct);
    if (SUCCEEDED(hr) && arg_i(c, 1)) *(u32 *)(xrc_mem + arg_i(c, 1)) = d3d_wrap(D3DK_CT, ct, g_vt_ct);
    c->eax = (u32)hr;
    ret_std(c, 8);
}
/* D3DXFloat32To16Array: vertex streams are converted to D3DXFLOAT16 on their
 * way to the device. The host D3DX does the exact conversion; only the two
 * guest buffers need marshalling. */
static u16 f32_to_f16(float f) {
    u32 x; memcpy(&x, &f, 4);
    u32 sign = (x >> 16) & 0x8000u;
    s32 e = (s32)((x >> 23) & 0xff) - 127 + 15;
    u32 m = x & 0x7fffffu;
    if (((x >> 23) & 0xff) == 0xff) return (u16)(sign | 0x7c00u | (m ? 0x200u : 0));
    if (e >= 0x1f) return (u16)(sign | 0x7c00u);
    if (e <= 0) {
        if (e < -10) return (u16)sign;
        m |= 0x800000u;
        int shift = 14 - e;
        u32 r = m >> shift;
        u32 rem = m & ((1u << shift) - 1);
        u32 half = 1u << (shift - 1);
        if (rem > half || (rem == half && (r & 1))) r++;
        return (u16)(sign | r);
    }
    u32 r = m >> 13, rem = m & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (r & 1))) r++;
    if (r == 0x400u) { r = 0; e++; if (e >= 0x1f) return (u16)(sign | 0x7c00u); }
    return (u16)(sign | ((u32)e << 10) | r);
}
static void imp_D3DXFloat32To16Array(XCtx *c) {
    u32 out = arg_i(c, 0), in = arg_i(c, 1), n = arg_i(c, 2);
    if (n && in && out) {
        float *src = (float *)malloc(n * sizeof(float));
        u16 *dst = (u16 *)malloc(n * sizeof(u16));
        if (src && dst) {
            memcpy(src, xrc_mem + in, n * sizeof(float));
            if (!g_d3dx) g_d3dx = LoadLibraryA("d3dx9_43.dll");
            void (*fn)(void *, const void *, unsigned) = 0;
            if (g_d3dx) fn = (void (*)(void *, const void *, unsigned))(void *)GetProcAddress(g_d3dx, "D3DXFloat32To16Array");
            if (fn) fn(dst, src, n);
            else for (u32 i = 0; i < n; i++) dst[i] = f32_to_f16(src[i]);
            memcpy(xrc_mem + out, dst, n * sizeof(u16));
        }
        free(dst);
        free(src);
    }
    c->eax = out;
    ret_std(c, 12);
}
static void imp_D3DXCompileShader(XCtx *c) {
    const char *src = arg_i(c, 0) ? (const char *)(xrc_mem + arg_i(c, 0)) : 0;
    UINT len = arg_i(c, 1);
    u32 defs = arg_i(c, 2);
    const char *fn = arg_i(c, 4) ? (const char *)(xrc_mem + arg_i(c, 4)) : 0;
    const char *prof = arg_i(c, 5) ? (const char *)(xrc_mem + arg_i(c, 5)) : 0;
    DWORD flags = arg_i(c, 6);
    u32 ppShader = arg_i(c, 7), ppErr = arg_i(c, 8), ppTable = arg_i(c, 9);

    if (!g_d3dx_compile) {
        if (!g_d3dx) g_d3dx = LoadLibraryA("d3dx9_43.dll");
        if (g_d3dx) g_d3dx_compile = (D3DXCompile_t)(void *)GetProcAddress(g_d3dx, "D3DXCompileShader");
    }
    if (!g_d3dx_compile) {
        fprintf(stderr, "runtime: D3DXCompileShader: no host d3dx9_43.dll\n");
        c->eax = 0x88760b59u;
        ret_std(c, 40);
        return;
    }

    /* the guest's defines array, rebuilt with host-sized entries */
    D3DXMACRO *host_defs = 0;
    if (defs) {
        unsigned n = 0;
        while (*(u32 *)(xrc_mem + defs + n * 8) || *(u32 *)(xrc_mem + defs + n * 8 + 4)) n++;
        host_defs = (D3DXMACRO *)malloc((n + 1) * sizeof *host_defs);
        if (host_defs) {
            for (unsigned i = 0; i < n; i++) {
                u32 nm = *(u32 *)(xrc_mem + defs + i * 8);
                u32 df = *(u32 *)(xrc_mem + defs + i * 8 + 4);
                host_defs[i].Name = nm ? (const char *)(xrc_mem + nm) : 0;
                host_defs[i].Definition = df ? (const char *)(xrc_mem + df) : 0;
            }
            host_defs[n].Name = 0;
            host_defs[n].Definition = 0;
        }
    }

    ID3DXBuffer *shader = 0, *errs = 0;
    ID3DXConstantTable *table = 0;
    HRESULT hr = g_d3dx_compile(src, len, host_defs, 0, fn, prof, flags,
                                ppShader ? &shader : 0, ppErr ? &errs : 0, ppTable ? &table : 0);
    free(host_defs);

    fprintf(stderr, "runtime: D3DXCompileShader(%s, %s) -> %08x", fn ? fn : "?", prof ? prof : "?", (unsigned)hr);
    if (shader) fprintf(stderr, ", %u bytes", shader->lpVtbl->GetBufferSize(shader));
    if (errs) {
        const char *m = (const char *)errs->lpVtbl->GetBufferPointer(errs);
        if (m) fprintf(stderr, ": %.200s", m);
    }
    fprintf(stderr, "\n");

    if (ppShader) {
        u32 w = shader ? d3d_wrap(D3DK_BUF, shader, g_vt_buffer) : 0;
        *(u32 *)(xrc_mem + ppShader) = w;
        fprintf(stderr, "runtime:   ppShader %08x <- %08x, vtable %08x [3]=%08x, vt %08x\n",
                ppShader, w, w ? *(u32 *)(xrc_mem + w) : 0,
                w ? *(u32 *)(xrc_mem + *(u32 *)(xrc_mem + w) + 0xc) : 0, g_vt_buffer);
    }
    if (ppErr) *(u32 *)(xrc_mem + ppErr) = errs ? d3d_wrap(D3DK_BUF, errs, g_vt_buffer) : 0;
    if (ppTable) *(u32 *)(xrc_mem + ppTable) = 0; /* the constant table is not wrapped yet */
    c->eax = (u32)hr;
    ret_std(c, 40);
}
static void imp_GetMonitorInfoA(XCtx *c) {
    u32 g = arg_i(c, 0), p = arg_i(c, 1);
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    HMONITOR mon = (HMONITOR)(ULONG_PTR)g;
    if (!mon) mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoA(mon, &mi)) { c->eax = 0; ret_std(c, 8); return; }
    if (p) {
        u32 cb = *(u32 *)(xrc_mem + p);
        u32 n = cb && cb < sizeof mi ? cb : (u32)sizeof mi;
        memcpy(xrc_mem + p, &mi, n);
    }
    c->eax = 1;
    ret_std(c, 8);
}

static void imp_GetDC(XCtx *c) { c->eax = FAKE_HDC; ret_std(c, 4); }static void imp_ReleaseDC(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_SetWindowLongA(XCtx *c) { c->eax = 0; ret_std(c, 12); }
static void imp_GetWindowLongA(XCtx *c) { c->eax = 0; ret_std(c, 8); }
static void imp_SetWindowTextA(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_PeekMessageA(XCtx *c) {
    MSG m;
    ensure_window();
    /* A message queue belongs to the thread that owns the window. The guest's
     * audio thread also pumps messages (PeekMessage(&msg, NULL, ...)) while it
     * waits to be told to stop, and handing it the main window's queue made it
     * dispatch that window's traffic forever: the queue never drained, so it
     * never saw the shutdown flag and the main thread waited on it forever.
     * Only the thread that owns the window may see its messages. */
    u32 want = arg_i(c, 1);
    if (want && want != g_guest_hwnd) { c->eax = 0; ret_std(c, 20); return; }
    if (!want && g_main_tid && GetCurrentThreadId() != g_main_tid) { c->eax = 0; ret_std(c, 20); return; }
    if (g_hwnd && PeekMessageW(&m, g_hwnd, 0, 0, PM_REMOVE)) {
        /* The swapchain paints this window; GDI never does. If the guest does
         * not validate a WM_PAINT it has taken (this game peeks and handles
         * messages inline), Windows re-posts it on every pass and PeekMessage
         * can never return zero. Validate on dequeue so the queue can drain;
         * the guest still sees the message in its MSG. */
        if (m.message == 0x000F) ValidateRect(g_hwnd, 0);
        if (dbg()) {
            static unsigned nm;
            if (nm++ < 80) fprintf(stderr, "runtime: msg %04x wp %08x lp %08x\n",
                                   m.message, (u32)m.wParam, (u32)m.lParam);
        }
        u32 *p = (u32 *)arg_p(c, 0);
        p[0] = g_guest_hwnd;   /* hwnd */
        p[1] = m.message;
        p[2] = (u32)m.wParam;
        p[3] = (u32)m.lParam;
        p[4] = (u32)m.time;
        p[5] = 0; p[6] = 0;    /* pt */
        c->eax = 1;
    } else {
        c->eax = 0;
    }
    ret_std(c, 20);
}
static void imp_TranslateMessage(XCtx *c) { c->eax = 1; ret_std(c, 4); }
/* Hand the message to the game's own window procedure: four cdecl arguments
 * and a return address of 0, then restore the caller's stack. */
static void imp_DispatchMessageA(XCtx *c) {
    if (!g_wndproc) { c->eax = 0; ret_std(c, 4); return; }
    u32 mp = arg_i(c, 0);
    u32 hwnd = *(u32 *)(xrc_mem + mp);
    u32 msg = *(u32 *)(xrc_mem + mp + 4);
    u32 wp = *(u32 *)(xrc_mem + mp + 8);
    u32 lp = *(u32 *)(xrc_mem + mp + 12);
    u32 saved = c->esp;
    c->esp = saved;
    *(u32 *)(xrc_mem + (c->esp -= 4)) = lp;
    *(u32 *)(xrc_mem + (c->esp -= 4)) = wp;
    *(u32 *)(xrc_mem + (c->esp -= 4)) = msg;
    *(u32 *)(xrc_mem + (c->esp -= 4)) = hwnd;
    *(u32 *)(xrc_mem + (c->esp -= 4)) = 0;
    xrc_dispatch(c, g_wndproc);
    c->esp = saved;
    /* The window is painted by the swapchain, not by GDI, so the guest has no
     * reason to call BeginPaint. Leaving the update region set makes Windows
     * post WM_PAINT again for every pass, and a loop that only renders when
     * there is no message never reaches Present. */
    if (msg == 0x000F && g_hwnd) ValidateRect(g_hwnd, 0);
    c->eax = 0;
    ret_std(c, 4);
}
static void imp_PostQuitMessage(XCtx *c) { ret_std(c, 4); }
static void imp_LoadCursorA(XCtx *c) { c->eax = 0; ret_std(c, 8); }
static void imp_SetCursor(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_ShowCursor(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_GetSystemMetrics2(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_AdjustWindowRect(XCtx *c) { s32 *r = (s32 *)arg_p(c, 0); r[2] += 8; r[3] += 31; c->eax = 1; ret_std(c, 12); }

static void imp_LoadCursorFromFileA(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_ClipCursor(XCtx *c) { c->eax = 1; ret_std(c, 4); }
static void imp_GetCursorPos(XCtx *c) { u32 *p = (u32 *)arg_p(c, 0); p[0] = 0; p[1] = 0; c->eax = 1; ret_std(c, 4); }
static void imp_SetCursorPos(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_ClientToScreen(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_ScreenToClient(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_GetWindowTextA(XCtx *c) { c->eax = 0; ret_std(c, 12); }
/* The game asks for the display name of a virtual key while building its key
 * binding table. Returning an empty name is correct for a device with no
 * layout-specific names; the buffer is left as the empty string. */
static void imp_GetKeyNameTextW(XCtx *c) {
    u32 buf = arg_i(c, 1), cch = arg_i(c, 2);
    if (buf && cch) *(u16 *)(xrc_mem + buf) = 0;
    c->eax = 0;
    ret_std(c, 12);
}
static void imp_GetKeyNameTextA(XCtx *c) {
    u32 buf = arg_i(c, 1), cch = arg_i(c, 2);
    if (buf && cch) *(u8 *)(xrc_mem + buf) = 0;
    c->eax = 0;
    ret_std(c, 12);
}
static void imp_LoadIconA(XCtx *c) { c->eax = 0; ret_std(c, 8); }
static void imp_UnregisterClassA(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_SetClassLongA(XCtx *c) { c->eax = 0; ret_std(c, 12); }
static void imp_SendMessageA(XCtx *c) { c->eax = 0; ret_std(c, 16); }
static void imp_DefWindowProcA(XCtx *c) { c->eax = 0; ret_std(c, 16); }
static void imp_GetFocus(XCtx *c) { c->eax = g_hwnd ? g_guest_hwnd : 0; ret_std(c, 0); }
static void imp_SetForegroundWindow(XCtx *c) { c->eax = 1; ret_std(c, 4); }
static void imp_GetActiveWindow(XCtx *c) { c->eax = g_hwnd ? g_guest_hwnd : 0; ret_std(c, 0); }
static void imp_IsIconic(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_SetActiveWindow(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_DestroyWindow(XCtx *c) { c->eax = 1; ret_std(c, 4); }

static void imp_FindWindowA(XCtx *c) { c->eax = 0; ret_std(c, 8); }

static void imp_GetWindowRect(XCtx *c) {
    s32 *r = (s32 *)arg_p(c, 1);
    r[0] = 0; r[1] = 0; r[2] = 1280; r[3] = 720;
    c->eax = 1;
    ret_std(c, 8);
}

static void imp_GetClientRect(XCtx *c) {
    s32 *r = (s32 *)arg_p(c, 1);
    r[0] = 0; r[1] = 0; r[2] = 1280; r[3] = 720;
    c->eax = 1;
    ret_std(c, 8);
}

static void imp_GetSystemMetrics(XCtx *c) {
    u32 i = arg_i(c, 0);
    c->eax = (i == 0) ? 1920u : (i == 1) ? 1080u : 0u;
    ret_std(c, 4);
}
static void imp_SetCriticalSectionSpinCount(XCtx *c) { c->eax = 0; ret_std(c, 8); }

static void imp_SetUnhandledExceptionFilter(XCtx *c) { c->eax = 0; ret_std(c, 4); }

/* There is no SEH in this runtime, so an exception cannot be dispatched to a
 * handler. The one the game actually raises is 0x406D1388, MSVC's thread-naming
 * signal: no handler is meant to act on it and execution simply continues, so
 * returning is the faithful result. Anything else is reported and also returns,
 * rather than aborting a run that might be entirely healthy. */
static void imp_RaiseException(XCtx *c) {
    u32 code = arg_i(c, 0);
    static unsigned n;
    if (n++ < 8 || code != 0x406D1388u)
        fprintf(stderr, "runtime: RaiseException(%08x, flags %u, %u args)\n", code, arg_i(c, 1), arg_i(c, 2));
    ret_std(c, 16);
}
static void imp_UnhandledExceptionFilter(XCtx *c) { c->eax = 1; ret_std(c, 4); }

static void imp_InterlockedIncrement(XCtx *c) {
    u32 a = arg_i(c, 0);
    c->eax = __atomic_add_fetch((u32 *)(xrc_mem + a), 1, __ATOMIC_SEQ_CST);
    ret_std(c, 4);
}

static void imp_InterlockedDecrement(XCtx *c) {
    u32 a = arg_i(c, 0);
    c->eax = __atomic_sub_fetch((u32 *)(xrc_mem + a), 1, __ATOMIC_SEQ_CST);
    ret_std(c, 4);
}

static void imp_InterlockedExchange(XCtx *c) {
    u32 a = arg_i(c, 0), v = arg_i(c, 1);
    c->eax = __atomic_exchange_n((u32 *)(xrc_mem + a), v, __ATOMIC_SEQ_CST);
    ret_std(c, 8);
}

static void imp_InterlockedCompareExchange(XCtx *c) {
    u32 a = arg_i(c, 0), v = arg_i(c, 1), cmp = arg_i(c, 2);
    c->eax = __atomic_load_n((u32 *)(xrc_mem + a), __ATOMIC_SEQ_CST);
    if (c->eax == cmp) __atomic_store_n((u32 *)(xrc_mem + a), v, __ATOMIC_SEQ_CST);
    ret_std(c, 12);
}

static void imp_InterlockedExchangeAdd(XCtx *c) {
    u32 a = arg_i(c, 0), v = arg_i(c, 1);
    c->eax = __atomic_fetch_add((u32 *)(xrc_mem + a), v, __ATOMIC_SEQ_CST);
    ret_std(c, 8);
}

static void imp_OutputDebugStringA(XCtx *c) { ret_std(c, 4); }

static void imp_HeapSetInformation(XCtx *c) { c->eax = 1; ret_std(c, 16); }
static void imp_GetProcessHeap(XCtx *c) { c->eax = 0x00b00000u; ret_std(c, 0); }
static void imp_GetCurrentProcess(XCtx *c) { c->eax = 0xffffffffu; ret_std(c, 0); }

/* SYSTEM_INFO is 36 bytes in the guest and 48 on the host: a host-sized write
 * ran 28 bytes past the caller's struct and zeroed its saved ebp and return
 * address, which is how a CRT function came to return to 0. Fields are written
 * at the guest offsets, and the address fields are guest addresses. */
static void imp_GetSystemInfo(XCtx *c) {
    u8 *p = (u8 *)arg_p(c, 0);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    memset(p, 0, 36);
    *(u16 *)(p + 0x00) = (u16)si.wProcessorArchitecture;
    *(u32 *)(p + 0x04) = si.dwPageSize;
    *(u32 *)(p + 0x08) = 0x00010000u;              /* lpMinimumApplicationAddress */
    *(u32 *)(p + 0x0c) = 0x7ffeffffu;              /* lpMaximumApplicationAddress */
    *(u32 *)(p + 0x10) = (u32)si.dwActiveProcessorMask;
    *(u32 *)(p + 0x14) = si.dwNumberOfProcessors;
    *(u32 *)(p + 0x18) = si.dwProcessorType;
    *(u32 *)(p + 0x1c) = si.dwAllocationGranularity;
    *(u16 *)(p + 0x20) = si.wProcessorLevel;
    *(u16 *)(p + 0x22) = si.wProcessorRevision;
    ret_std(c, 4);
}

static void imp_GetSystemTime(XCtx *c) { memset(arg_p(c, 0), 0, 16); ret_std(c, 4); }
static void imp_GetLocalTime(XCtx *c) { memset(arg_p(c, 0), 0, 16); ret_std(c, 4); }

static void imp_QueryPerformanceFrequency(XCtx *c) {
    LARGE_INTEGER v;
    QueryPerformanceFrequency(&v);
    *(u64 *)arg_p(c, 0) = (u64)v.QuadPart;
    c->eax = 1;
    ret_std(c, 4);
}

static void imp_GetACP(XCtx *c) { c->eax = 1252; ret_std(c, 0); }
static void imp_GetOEMCP(XCtx *c) { c->eax = 437; ret_std(c, 0); }
static void imp_GetCPInfo(XCtx *c) { memset(arg_p(c, 1), 0, 20); c->eax = 1; ret_std(c, 8); }
static void imp_GetLocaleInfoA(XCtx *c) { c->eax = 0; ret_std(c, 16); }
static void imp_GetLocaleInfoW(XCtx *c) { c->eax = 0; ret_std(c, 16); }
static void imp_LCMapStringW(XCtx *c) { c->eax = 0; ret_std(c, 24); }
static void imp_GetStringTypeW(XCtx *c) { c->eax = 0; ret_std(c, 16); }
static void imp_GetTimeZoneInformation(XCtx *c) { memset(arg_p(c, 0), 0, 172); c->eax = 0; ret_std(c, 4); }

static void imp_EncodePointer(XCtx *c) { c->eax = arg_i(c, 0); ret_std(c, 4); }
static void imp_DecodePointer(XCtx *c) { c->eax = arg_i(c, 0); ret_std(c, 4); }

/* The guest believes it is Bayonetta.exe, and everything it derives from its
 * own path (working directory, data folder, save folder) depends on that being
 * true. Reporting a bare filename sends all of it to the wrong directory. */
static char g_exe_path[1024];

static void imp_GetModuleFileNameA(XCtx *c) {
    const char *p = g_exe_path[0] ? g_exe_path : "Bayonetta.exe";
    u32 len = (u32)strlen(p), cap = arg_i(c, 2);
    if (!cap) { c->eax = 0; ret_std(c, 12); return; }
    if (cap <= len) {
        /* Windows truncates, NUL-terminates and returns the buffer size. */
        memcpy(arg_p(c, 1), p, cap - 1);
        ((char *)arg_p(c, 1))[cap - 1] = 0;
        g_last_error = 122;                     /* ERROR_INSUFFICIENT_BUFFER */
        c->eax = cap;
    } else {
        memcpy(arg_p(c, 1), p, len + 1);
        c->eax = len;                           /* excludes the NUL */
    }
    ret_std(c, 12);
}

/* Code page conversion over guest buffers. ASCII widening is enough for the
 * paths and identifiers the runtime needs; the game's own text stays in the
 * translated code. */
static void imp_MultiByteToWideChar(XCtx *c) {
    u32 src = arg_i(c, 2), len = arg_i(c, 3), dst = arg_i(c, 4), dlen = arg_i(c, 5);
    const char *s = (const char *)(xrc_mem + src);
    int n = (int)len;
    if ((int)len < 0) n = (int)strlen(s) + 1;
    if (!dst || !dlen) { c->eax = (u32)n; ret_std(c, 24); return; }
    u16 *d = (u16 *)(xrc_mem + dst);
    int k = 0;
    for (; k < n && k < (int)dlen; k++) d[k] = (u16)(u8)s[k];
    c->eax = (u32)k;
    ret_std(c, 24);
}

static void imp_WideCharToMultiByte(XCtx *c) {
    u32 src = arg_i(c, 2), len = arg_i(c, 3), dst = arg_i(c, 4), dlen = arg_i(c, 5);
    const u16 *s = (const u16 *)(xrc_mem + src);
    int n = (int)len;
    if ((int)len < 0) { n = 0; while (s[n]) n++; n++; }
    if (!dst || !dlen) { c->eax = (u32)n; ret_std(c, 32); return; }
    char *d = (char *)(xrc_mem + dst);
    int k = 0;
    for (; k < n && k < (int)dlen; k++) d[k] = (char)s[k];
    c->eax = (u32)k;
    ret_std(c, 32);
}


/* ---- the guest TEB ----
 * xrc.h resolves fs: through xrc_teb, so the guest needs a real TEB block:
 * the SEH chain at fs:[0], the stack bounds at fs:[4] and fs:[8], the self
 * pointers, and the TLS array at fs:[0x2c] that the CRT indexes directly. With
 * xrc_teb = 0 those reads landed on the bottom of the image instead. */
static u32 g_teb, g_tls_array;
static u32 g_tls_used;

static void setup_teb(void) {
    g_teb = (u32)((u8 *)galloc(0x1000) - xrc_mem);
    memset(xrc_mem + g_teb, 0, 0x1000);
    g_tls_array = (u32)((u8 *)galloc(64 * 4) - xrc_mem);
    memset(xrc_mem + g_tls_array, 0, 64 * 4);

    *(u32 *)(xrc_mem + g_teb + 0x00) = 0xffffffffu; /* SEH chain: end */
    *(u32 *)(xrc_mem + g_teb + 0x04) = 0x00f00000u; /* stack base (top) */
    *(u32 *)(xrc_mem + g_teb + 0x08) = 0x00100000u; /* stack limit */
    *(u32 *)(xrc_mem + g_teb + 0x0c) = g_teb;       /* self */
    *(u32 *)(xrc_mem + g_teb + 0x18) = g_teb;       /* self */
    *(u32 *)(xrc_mem + g_teb + 0x20) = 1;           /* process id */
    *(u32 *)(xrc_mem + g_teb + 0x24) = 1;           /* thread id */
    *(u32 *)(xrc_mem + g_teb + 0x2c) = g_tls_array; /* thread-local storage */

    xrc_seg_fs = g_teb;
    xrc_tls()->teb = g_teb;
}

static void imp_TlsAlloc(XCtx *c) {
    for (u32 i = 0; i < 64; i++) {
        if (!(g_tls_used & (1u << i))) { g_tls_used |= 1u << i; c->eax = i; ret_std(c, 0); return; }
    }
    c->eax = 0xffffffffu;
    ret_std(c, 0);
}

static void imp_TlsFree(XCtx *c) {
    u32 i = arg_i(c, 0);
    if (i < 64) { g_tls_used &= ~(1u << i); c->eax = 1; } else c->eax = 0;
    ret_std(c, 4);
}

static void imp_TlsSetValue(XCtx *c) {
    u32 i = arg_i(c, 0);
    if (i >= 64) { c->eax = 0; ret_std(c, 8); return; }
    *(u32 *)(xrc_mem + g_tls_array + i * 4) = arg_i(c, 1);
    c->eax = 1;
    ret_std(c, 8);
}

static void imp_TlsGetValue(XCtx *c) {
    u32 i = arg_i(c, 0);
    c->eax = i < 64 ? *(u32 *)(xrc_mem + g_tls_array + i * 4) : 0;
    ret_std(c, 4);
}

/* ---- CRT: a bump allocator and the byte routines ---- */

static void imp_malloc(XCtx *c) { c->eax = (u32)((u8 *)galloc(arg_i(c, 0) ? arg_i(c, 0) : 1) - xrc_mem); ret_cdecl(c); }
static void imp_calloc(XCtx *c) {
    u32 n = arg_i(c, 0) * arg_i(c, 1);
    void *p = galloc(n ? n : 1);
    memset(p, 0, n);
    c->eax = (u32)((u8 *)p - xrc_mem);
    ret_cdecl(c);
}
/* _initterm: walk a table of guest function pointers and call each. The
 * callback returns into the dispatcher (its return address is 0), so the
 * caller's stack is restored afterwards. */
static int g_watched;
static void run_initterm(XCtx *c, u32 begin, u32 end) {
    u32 saved = c->esp;
    u32 called = 0;
    for (u32 p = begin; p + 4 <= end; p += 4) {
        u32 fn = *(u32 *)(xrc_mem + p);
        if (!fn) continue;
        if (getenv("XRC_TRACE")) fprintf(stderr, "  init %08x\n", fn);
        c->esp = saved - 4;
        *(u32 *)(xrc_mem + c->esp) = 0;
        xrc_dispatch(c, fn);
        called++;
        if (*(u32 *)(xrc_mem + 0x05a57944u) && !g_watched) { g_watched = 1; fprintf(stderr, "runtime: object 05a57944 initialised by initialiser at %08x\n", fn); }
    }
    c->esp = saved;
    if (getenv("XRC_TRACE")) fprintf(stderr, "runtime: _initterm %08x..%08x: %u entries\n", begin, end, called);
}

static void imp__initterm_e(XCtx *c) {
    run_initterm(c, arg_i(c, 0), arg_i(c, 1));
    c->eax = 0;
    ret_cdecl(c);
}

static void imp__initterm(XCtx *c) {
    run_initterm(c, arg_i(c, 0), arg_i(c, 1));
    ret_cdecl(c);
}

static void imp__ismbblead(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp__ismbbtrail(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp__ismbcdigit(XCtx *c) { u32 ch = arg_i(c, 0) & 0xff; c->eax = (ch >= '0' && ch <= '9'); ret_cdecl(c); }
static void imp__ismbcalnum(XCtx *c) { u32 ch = arg_i(c, 0) & 0xff; c->eax = ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')); ret_cdecl(c); }
static void imp__ismbcspace(XCtx *c) { u32 ch = arg_i(c, 0) & 0xff; c->eax = (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r'); ret_cdecl(c); }
static void imp__ismbclegal(XCtx *c) { c->eax = 1; ret_cdecl(c); }
static void imp_setlocale(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp__setlocale(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp__configthreadlocale(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp__getpid(XCtx *c) { c->eax = 1; ret_cdecl(c); }

static void imp_strncpy(XCtx *c) { strncpy((char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1)), arg_i(c, 2)); c->eax = arg_i(c, 0); ret_cdecl(c); }
static void imp_strncmp(XCtx *c) { c->eax = (u32)strncmp((const char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1)), arg_i(c, 2)); ret_cdecl(c); }
static void imp_strchr(XCtx *c) { const char *r = strchr((const char *)(xrc_mem + arg_i(c, 0)), (int)arg_i(c, 1)); c->eax = r ? (u32)(r - (const char *)xrc_mem) : 0; ret_cdecl(c); }

static void imp_IsDebuggerPresent(XCtx *c) { c->eax = 0; ret_std(c, 0); }
static void imp_GetCurrentThread(XCtx *c) { c->eax = 0xfffffffeu; ret_std(c, 0); }
static void imp_TerminateProcess(XCtx *c) { ExitProcess(arg_i(c, 1)); }
static void imp_GetExitCodeProcess(XCtx *c) { *(u32 *)arg_p(c, 1) = 0; c->eax = 1; ret_std(c, 8); }
static void imp_SetErrorMode(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_GetSystemDirectoryA(XCtx *c) { c->eax = 0; ret_std(c, 8); }
static void imp_GetWindowsDirectoryA(XCtx *c) { c->eax = 0; ret_std(c, 8); }
static void imp_GetDriveTypeA(XCtx *c) { c->eax = 3; ret_std(c, 4); }
static void imp_GetVolumeInformationA(XCtx *c) { c->eax = 0; ret_std(c, 32); }

/* ---- the file layer ----
 * The guest's paths are the host's: it believes it is Bayonetta.exe in the
 * install directory (GetModuleFileNameA says so), so a relative open resolves
 * exactly as it would for the original. Guest pointers are valid host pointers
 * into guest memory, so a read lands in the guest buffer directly. */
typedef struct { u32 guest; HANDLE host; } FileObj;
static unsigned long long g_read_bytes;
static FileObj g_files[256];
static unsigned g_files_n;

static u32 fh_add(HANDLE h) {
    if (!h || h == INVALID_HANDLE_VALUE) { g_last_error = 2; return 0xffffffffu; }
    EnterCriticalSection(&g_cs_lock);
    u32 g = 0;
    if (g_files_n < 256) {
        g = 0x00050001u + g_files_n;
        g_files[g_files_n].guest = g;
        g_files[g_files_n].host = h;
        g_files_n++;
    } else {
        CloseHandle(h);
        g_last_error = 8;
    }
    LeaveCriticalSection(&g_cs_lock);
    return g ? g : 0xffffffffu;
}

static HANDLE fh_get(u32 g) {
    EnterCriticalSection(&g_cs_lock);
    HANDLE h = 0;
    for (unsigned i = 0; i < g_files_n; i++)
        if (g_files[i].guest == g) { h = g_files[i].host; break; }
    LeaveCriticalSection(&g_cs_lock);
    return h;
}

/* Removes the entry and returns its host handle, so a close really closes. */
static HANDLE fh_take(u32 g) {    EnterCriticalSection(&g_cs_lock);
    HANDLE h = 0;
    for (unsigned i = 0; i < g_files_n; i++)
        if (g_files[i].guest == g) { h = g_files[i].host; memmove(&g_files[i], &g_files[i + 1], (g_files_n - i - 1) * sizeof g_files[0]); g_files_n--; break; }
    LeaveCriticalSection(&g_cs_lock);
    return h;
}

static const char *gp(XCtx *c, int i) { return (const char *)(xrc_mem + arg_i(c, i)); }

static HANDLE g_movie_h;                    /* the .sfd file the player has open */

static void imp_CreateFileA(XCtx *c) {
    const char *path = gp(c, 0);
    HANDLE h = CreateFileA(path, arg_i(c, 1), arg_i(c, 2), 0, arg_i(c, 4), arg_i(c, 5), 0);
    static unsigned n;
    if (dbg() && n++ < 24) fprintf(stderr, "runtime: CreateFileA \"%s\" want %08x share %08x disp %u -> %s (%lu)\n",
        path, arg_i(c, 1), arg_i(c, 2), arg_i(c, 4), h == INVALID_HANDLE_VALUE ? "fail" : "ok",
        h == INVALID_HANDLE_VALUE ? (unsigned long)GetLastError() : 0UL);
    /* save-data probes are the interesting ones when the game sits on a black
     * screen; log every one, not just the first 24 file opens. */
    if (strstr(path, "system_data") || strstr(path, "data99"))
        fprintf(stderr, "runtime: save probe \"%s\" want %08x disp %u -> %s (%lu)\n",
                path, arg_i(c, 1), arg_i(c, 4), h == INVALID_HANDLE_VALUE ? "fail" : "ok",
                h == INVALID_HANDLE_VALUE ? (unsigned long)GetLastError() : 0UL);
    /* A movie is the difference between the title screen and a black window. */
    {
        const char *sfd = path;
        while (*sfd) {
            if (sfd[0] == '.' && (sfd[1] | 0x20) == 's' && (sfd[2] | 0x20) == 'f' && (sfd[3] | 0x20) == 'd') {
                fprintf(stderr, "runtime: movie open \"%s\" -> %s (%lu)\n", path,
                        h == INVALID_HANDLE_VALUE ? "fail" : "ok",
                        h == INVALID_HANDLE_VALUE ? (unsigned long)GetLastError() : 0UL);
                if (h != INVALID_HANDLE_VALUE) g_movie_h = h;
                break;
            }
            sfd++;
        }
    }
    if (h == INVALID_HANDLE_VALUE) g_last_error = (u32)GetLastError();
    /* A load that stalls is often a file that is not there. Report every
     * distinct failed open once, uncapped. */
    if (h == INVALID_HANDLE_VALUE) {
        static char seen[64][128];
        static unsigned nseen;
        unsigned k;
        for (k = 0; k < nseen; k++) if (!strcmp(seen[k], path)) break;
        if (k == nseen && nseen < 64) {
            snprintf(seen[nseen++], sizeof seen[0], "%s", path);
            fprintf(stderr, "runtime: open failed \"%s\" err %lu\n", path, (unsigned long)GetLastError());
        }
    }
    if (arg_i(c, 5) & 0x40000000u) {
        static unsigned an;
        if (an++ < 8) fprintf(stderr, "runtime: async file \"%s\" flags %08x\n", path, arg_i(c, 5));
    }
    c->eax = fh_add(h);
    ret_std(c, 28);
}

static void imp_ReadFile(XCtx *c) {
    HANDLE h = fh_get(arg_i(c, 0));
    DWORD got = 0;
    u32 buf = arg_i(c, 1), n = arg_i(c, 2), pgot = arg_i(c, 3), ov = arg_i(c, 4);
    if (!h) { c->eax = 0; if (pgot) *(u32 *)(xrc_mem + pgot) = 0; g_last_error = 6; ret_std(c, 20); return; }
    if (g_movie_h && h == g_movie_h) {
        static unsigned mn;
        if (mn < 60 || (mn % 200) == 0)
            fprintf(stderr, "runtime: movie read %u len %u pos %lu\n", mn, n,
                    (unsigned long)SetFilePointer(h, 0, 0, FILE_CURRENT));
        mn++;
    }
    if (ov) {
        static unsigned on;
        if (on++ < 8) fprintf(stderr, "runtime: overlapped ReadFile ov %08x off %llu len %u (ignored)\n",
                              ov, (unsigned long long)*(u64 *)(xrc_mem + ov + 8), n);
    }
    c->eax = ReadFile(h, xrc_mem + buf, n, &got, 0) ? 1 : 0;
    if (!c->eax) g_last_error = (u32)GetLastError();
    if (pgot) *(u32 *)(xrc_mem + pgot) = got;
    g_read_bytes += got;
    static unsigned rb;
    if (dbg() && rb++ < 8) {
        /* Walk to the state machine at 0x00CD291D and take its stream pointer
         * from the frame of its caller, 0x00CD2C03 (param_1 at [ebp+8]). */
        u32 f = c->ebp;
        for (int i = 0; i < 4 && f; i++) f = *(u32 *)(xrc_mem + f);
        u32 s = f ? *(u32 *)(xrc_mem + f + 8) : 0;
        fprintf(stderr, "runtime: read %u: stream %08x", rb, s);
        if (s) {
            for (int o = 0x10; o <= 0x20; o += 4) fprintf(stderr, " +%02x=%08x", o, *(u32 *)(xrc_mem + s + o));
            for (int o = 0x40; o <= 0x64; o += 4) fprintf(stderr, " +%02x=%08x", o, *(u32 *)(xrc_mem + s + o));
            fprintf(stderr, " 67=%02x 6a=%02x", *(u8 *)(xrc_mem + s + 0x67), *(u8 *)(xrc_mem + s + 0x6a));
            u32 fl = *(u32 *)(xrc_mem + s + 4);
            fprintf(stderr, " file %08x +10=%08x +14=%08x", fl, fl ? *(u32 *)(xrc_mem + fl + 0x10) : 0, fl ? *(u32 *)(xrc_mem + fl + 0x14) : 0);
        }
        fprintf(stderr, " buf %08x len %u got %u\n", buf, n, got);
    }
    ret_std(c, 20);
}

static void imp_WriteFile(XCtx *c) {
    HANDLE h = fh_get(arg_i(c, 0));
    DWORD put = 0;
    u32 buf = arg_i(c, 1), n = arg_i(c, 2), pput = arg_i(c, 3);
    if (!h) { c->eax = 0; if (pput) *(u32 *)(xrc_mem + pput) = 0; g_last_error = 6; ret_std(c, 20); return; }
    c->eax = WriteFile(h, xrc_mem + buf, n, &put, 0) ? 1 : 0;
    if (!c->eax) g_last_error = (u32)GetLastError();
    if (pput) *(u32 *)(xrc_mem + pput) = put;
    ret_std(c, 20);
}

/* SetFilePointer returns only the low half; the high half comes back through
 * the caller's pointer, which is also how a 64-bit position is asked for. */
static void imp_SetFilePointer(XCtx *c) {
    HANDLE h = fh_get(arg_i(c, 0));
    u32 plo = arg_i(c, 1), phi = arg_i(c, 2);
    LARGE_INTEGER d, np;
    d.QuadPart = plo;
    if (phi) d.HighPart = (LONG)*(u32 *)(xrc_mem + phi);
    if (!h) { c->eax = 0xffffffffu; g_last_error = 6; ret_std(c, 16); return; }
    if (!SetFilePointerEx(h, d, &np, arg_i(c, 3))) {
        g_last_error = (u32)GetLastError();
        c->eax = 0xffffffffu;
    } else {
        if (phi) *(u32 *)(xrc_mem + phi) = (u32)np.HighPart;
        c->eax = (u32)np.LowPart;
    }
    ret_std(c, 16);
}

static void imp_GetFileSize(XCtx *c) {
    HANDLE h = fh_get(arg_i(c, 0));
    u32 phi = arg_i(c, 1);
    DWORD hi = 0, lo;
    if (!h) { c->eax = 0xffffffffu; g_last_error = 6; ret_std(c, 8); return; }
    lo = GetFileSize(h, &hi);
    if (lo == 0xffffffffu && GetLastError()) g_last_error = (u32)GetLastError();
    if (phi) *(u32 *)(xrc_mem + phi) = hi;
    c->eax = lo;
    ret_std(c, 8);
}

static void imp_GetFileType(XCtx *c) {
    HANDLE h = fh_get(arg_i(c, 0));
    c->eax = h ? GetFileType(h) : 0;
    ret_std(c, 4);
}

static void imp_FlushFileBuffers(XCtx *c) {
    HANDLE h = fh_get(arg_i(c, 0));
    c->eax = h ? (u32)FlushFileBuffers(h) : 0;
    if (!c->eax) g_last_error = (u32)GetLastError();
    ret_std(c, 4);
}

static void imp_DeleteFileA(XCtx *c) {
    const char *path = gp(c, 0);
    c->eax = (u32)DeleteFileA(path);
    if (!c->eax) g_last_error = (u32)GetLastError();
    ret_std(c, 4);
}

static void imp_MoveFileA(XCtx *c) {
    c->eax = (u32)MoveFileA(gp(c, 0), gp(c, 1));
    if (!c->eax) g_last_error = (u32)GetLastError();
    ret_std(c, 8);
}

static void imp_SetCurrentDirectoryA(XCtx *c) {
    c->eax = (u32)SetCurrentDirectoryA(gp(c, 0));
    if (!c->eax) g_last_error = (u32)GetLastError();
    static unsigned n; if (dbg() && n++ < 4) fprintf(stderr, "runtime: cwd -> \"%s\" (%s)\n", gp(c, 0), c->eax ? "ok" : "fail");
    ret_std(c, 4);
}

static void imp_GetCurrentDirectoryA(XCtx *c) {
    char buf[1024];
    DWORD n = GetCurrentDirectoryA(sizeof buf, buf);
    u32 cap = arg_i(c, 0);
    if (!n) { c->eax = 0; g_last_error = (u32)GetLastError(); ret_std(c, 8); return; }
    if (cap > n + 1) cap = n + 1;
    memcpy(arg_p(c, 1), buf, cap);
    c->eax = n;
    ret_std(c, 8);
}

static void imp_CreateDirectoryA(XCtx *c) {
    c->eax = (u32)CreateDirectoryA(gp(c, 0), 0);
    if (!c->eax) g_last_error = (u32)GetLastError();
    ret_std(c, 8);
}

static void imp_GetFileAttributesA(XCtx *c) {
    const char *path = gp(c, 0);
    DWORD a = GetFileAttributesA(path);
    static unsigned n; if (dbg() && n++ < 29) fprintf(stderr, "runtime: GetFileAttributesA \"%s\" -> %08x\n", path, a);
    c->eax = a;
    if (a == INVALID_FILE_ATTRIBUTES) g_last_error = (u32)GetLastError();
    ret_std(c, 4);
}

/* FindFirstFileA hands back a whole WIN32_FIND_DATAA; the guest struct is the
 * same bytes as the host's (no pointers inside), so one copy does it. */
typedef struct { u32 guest; HANDLE host; } FindObj;
static FindObj g_finds[32];
static unsigned g_finds_n;

static void imp_FindFirstFileA(XCtx *c) {
    const char *pat = gp(c, 0);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    static unsigned n; if (dbg() && n++ < 29) fprintf(stderr, "runtime: FindFirstFileA \"%s\" (thread %08x) -> %s\n", pat, g_self_thread ? g_self_thread->start : 0, h == INVALID_HANDLE_VALUE ? "fail" : fd.cFileName);
    if (h == INVALID_HANDLE_VALUE) { g_last_error = (u32)GetLastError(); c->eax = 0xffffffffu; ret_std(c, 8); return; }
    memcpy(arg_p(c, 1), &fd, sizeof fd);
    u32 g = 0;
    if (g_finds_n < 32) { g = 0x00060001u + g_finds_n; g_finds[g_finds_n].guest = g; g_finds[g_finds_n].host = h; g_finds_n++; }
    c->eax = g;
    ret_std(c, 8);
}

static void imp_FindNextFileA(XCtx *c) {
    u32 g = arg_i(c, 0);
    HANDLE h = 0;
    for (unsigned i = 0; i < g_finds_n; i++) if (g_finds[i].guest == g) h = g_finds[i].host;
    WIN32_FIND_DATAA fd;
    if (!h) { g_last_error = 6; c->eax = 0; ret_std(c, 8); return; }
    c->eax = (u32)FindNextFileA(h, &fd);
    static unsigned nn; if (dbg() && nn++ < 40) fprintf(stderr, "runtime: FindNextFile -> %s\n", c->eax ? fd.cFileName : "(end)");
    if (c->eax) memcpy(arg_p(c, 1), &fd, sizeof fd);
    else g_last_error = (u32)GetLastError();
    ret_std(c, 8);
}

static void imp_FindClose(XCtx *c) {
    u32 g = arg_i(c, 0);
    for (unsigned i = 0; i < g_finds_n; i++)
        if (g_finds[i].guest == g) { FindClose(g_finds[i].host); memmove(&g_finds[i], &g_finds[i + 1], (g_finds_n - i - 1) * sizeof g_finds[0]); g_finds_n--; c->eax = 1; ret_std(c, 4); return; }
    c->eax = 0;
    ret_std(c, 4);
}

/* A handle can be a file now, so a close has to actually release it. */
static void imp_CloseHandle(XCtx *c) {
    u32 g = arg_i(c, 0);
    HANDLE h = fh_take(g);
    if (h) { CloseHandle(h); c->eax = 1; ret_std(c, 4); return; }
    GThread *t = thread_by_handle(g);
    if (t && t->h) { CloseHandle(t->h); t->h = 0; c->eax = 1; ret_std(c, 4); return; }
    h = kobj_take(g);
    if (h) { CloseHandle(h); c->eax = 1; ret_std(c, 4); return; }
    c->eax = 1;
    ret_std(c, 4);
}

/* ---- the guest formatter ----
 * The CRT's printf family with its arguments on the guest stack. The format
 * string is guest memory, so it is parsed here and each conversion is handed to
 * the host's snprintf with one already-read value; that keeps the host's own
 * printf from walking our stack. */
static u64 rd64(const void *p) { u64 v; memcpy(&v, p, 8); return v; }

static int fmt_guest(char *out, u32 cap, const char *fmt, u32 argbase, int *slots) {
    u32 k = 0;
    u32 n = 0;
    const char *f = fmt;

    while (*f) {
        if (*f != '%') {
            if (n + 1 < cap) out[n] = *f;
            n++;
            f++;
            continue;
        }
        if (f[1] == '%') {
            if (n + 1 < cap) out[n] = '%';
            n++;
            f += 2;
            continue;
        }

        /* rebuild the conversion without MSVC's length modifiers */
        char spec[32];
        unsigned sp = 0;
        spec[sp++] = '%';
        f++;
        while (*f && strchr("-+ #0", *f)) spec[sp++] = *f++;
        while (*f >= '0' && *f <= '9') spec[sp++] = *f++;
        if (*f == '.') {
            spec[sp++] = *f++;
            while (*f >= '0' && *f <= '9') spec[sp++] = *f++;
        }

        int wide = 0, big = 0;
        if (f[0] == 'I' && f[1] == '6' && f[2] == '4') { big = 1; f += 3; }
        else if (f[0] == 'I' && f[1] == '3' && f[2] == '2') { f += 3; }
        else if (f[0] == 'l' && f[1] == 'l') { big = 1; f += 2; }
        else if (f[0] == 'l') { big = 1; f++; }
        else if (f[0] == 'h' && f[1] == 'h') { f += 2; }
        else if (f[0] == 'h') { f++; }
        else if (f[0] == 'w') { f++; }

        char conv = *f ? *f++ : 0;
        char tmp[512];
        int wrote = 0;

        switch (conv) {
        case 's': {
            u32 p = *(u32 *)(xrc_mem + argbase + 4 * k);
            k += 1;
            const char *s = p ? (const char *)(xrc_mem + p) : "(null)";
            spec[sp++] = 's';
            spec[sp] = 0;
            wrote = snprintf(tmp, sizeof tmp, spec, s);
            break;
        }
        case 'S': {
            u32 p = *(u32 *)(xrc_mem + argbase + 4 * k);
            k += 1;
            static char narrow[512];
            const u16 *w = p ? (const u16 *)(xrc_mem + p) : 0;
            unsigned i = 0;
            if (w) for (; w[i] && i < sizeof narrow - 1; i++) narrow[i] = (char)w[i];
            narrow[i] = 0;
            spec[sp++] = 's';
            spec[sp] = 0;
            wrote = snprintf(tmp, sizeof tmp, spec, w ? narrow : "(null)");
            break;
        }
        case 'c': {
            int v = (int)*(u32 *)(xrc_mem + argbase + 4 * k);
            k += 1;
            spec[sp++] = 'c';
            spec[sp] = 0;
            wrote = snprintf(tmp, sizeof tmp, spec, v);
            break;
        }
        case 'd': case 'i': {
            spec[sp++] = 'l'; spec[sp++] = 'l'; spec[sp++] = 'd'; spec[sp] = 0;
            if (big) { s64 v = (s64)rd64(xrc_mem + argbase + 4 * k); k += 2; wrote = snprintf(tmp, sizeof tmp, spec, (long long)v); }
            else { s32 v = (s32)*(u32 *)(xrc_mem + argbase + 4 * k); k += 1; wrote = snprintf(tmp, sizeof tmp, spec, (long long)v); }
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            char nc = conv;
            spec[sp++] = 'l'; spec[sp++] = 'l'; spec[sp++] = nc; spec[sp] = 0;
            if (big) { u64 v = rd64(xrc_mem + argbase + 4 * k); k += 2; wrote = snprintf(tmp, sizeof tmp, spec, (unsigned long long)v); }
            else { u32 v = *(u32 *)(xrc_mem + argbase + 4 * k); k += 1; wrote = snprintf(tmp, sizeof tmp, spec, (unsigned long long)v); }
            break;
        }
        case 'p': {
            u32 v = *(u32 *)(xrc_mem + argbase + 4 * k);
            k += 1;
            spec[sp++] = 's'; spec[sp] = 0;
            wrote = snprintf(tmp, sizeof tmp, spec, "");
            wrote = snprintf(tmp, sizeof tmp, "%08x", v);
            break;
        }
        case 'f': case 'e': case 'E': case 'g': case 'G': {
            spec[sp++] = conv; spec[sp] = 0;
            double v = (double)rd64(xrc_mem + argbase + 4 * k);
            k += 2;
            wrote = snprintf(tmp, sizeof tmp, spec, v);
            break;
        }
        case 0:
            k = k;
            goto done;
        default: {
            spec[sp++] = conv; spec[sp] = 0;
            wrote = snprintf(tmp, sizeof tmp, spec);
            break;
        }
        }

        if (wrote < 0) wrote = 0;
        if (wrote > (int)sizeof tmp - 1) wrote = (int)sizeof tmp - 1;
        for (int i = 0; i < wrote; i++) {
            if (n + 1 < cap) out[n] = tmp[i];
            n++;
        }
    }

done:
    if (cap) out[n < cap ? n : cap - 1] = 0;
    *slots = (int)k;
    return (int)n;
}

static void imp_sprintf_s(XCtx *c) {
    u32 buf = arg_i(c, 0), cap = arg_i(c, 1), f = arg_i(c, 2);
    int used = 0;
    int n = fmt_guest((char *)(xrc_mem + buf), cap, (const char *)(xrc_mem + f), c->esp + 4 + 12, &used);
    c->eax = (u32)n;
    ret_cdecl(c);
    (void)used;
}

static void imp__snprintf(XCtx *c) {
    u32 buf = arg_i(c, 0), cap = arg_i(c, 1), f = arg_i(c, 2);
    int used = 0;
    int n = fmt_guest((char *)(xrc_mem + buf), cap, (const char *)(xrc_mem + f), c->esp + 4 + 12, &used);
    c->eax = (u32)n;
    ret_cdecl(c);
    (void)used;
}

static void imp_sprintf(XCtx *c) {
    u32 buf = arg_i(c, 0), f = arg_i(c, 1);
    int used = 0;
    int n = fmt_guest((char *)(xrc_mem + buf), 0x7fffffffu, (const char *)(xrc_mem + f), c->esp + 4 + 8, &used);
    c->eax = (u32)n;
    ret_cdecl(c);
    (void)used;
}

/* vsprintf_s(buf, cap, fmt, va_list): the guest's va_list is already a pointer
 * to the argument words, which is exactly what fmt_guest walks. */
static void imp_vsprintf_s(XCtx *c) {
    u32 buf = arg_i(c, 0), cap = arg_i(c, 1), f = arg_i(c, 2), ap = arg_i(c, 3);
    if (!buf || cap == 0 || !f) { c->eax = 0xffffffffu; ret_cdecl(c); return; }
    int used = 0;
    int n = fmt_guest((char *)(xrc_mem + buf), cap, (const char *)(xrc_mem + f), ap, &used);
    c->eax = (u32)n;
    ret_cdecl(c);
    (void)used;
}

/* vswprintf_s: format as narrow, then widen. The guest's wide strings are
 * UTF-16, and every format the game uses here is ASCII. */
static void imp_vswprintf_s(XCtx *c) {
    u32 buf = arg_i(c, 0), cap = arg_i(c, 1), f = arg_i(c, 2), ap = arg_i(c, 3);
    static char tmp[8192];
    if (!buf || cap == 0 || !f) { c->eax = 0xffffffffu; ret_cdecl(c); return; }
    int used = 0;
    int n = fmt_guest(tmp, sizeof tmp, (const char *)(xrc_mem + f), ap, &used);
    if (n < 0) n = 0;
    if ((u32)n > cap - 1) n = (int)(cap - 1);
    u16 *w = (u16 *)(xrc_mem + buf);
    for (int i = 0; i < n; i++) w[i] = (u8)tmp[i];
    w[n] = 0;
    c->eax = (u32)n;
    ret_cdecl(c);
    (void)used;
}

/* ---- wide strings (the CRT's wcs* family) ---- */
/* A thread that is created but never runs: the handle is valid and already
 * signalled, so a join returns immediately. Real guest threads come later. */
/* The thread is created but not started: running it inline here proved wrong -
 * it runs before its prerequisites exist and the first virtual call lands on
 * null. Real guest threads are the fix, not a synchronous call. */
/* The pool's workers are started by _beginthreadex, so the translated entry is
 * reached directly rather than through a function pointer the guest sets up. */
static u32 spawn_guest(u32 start, u32 argp, u32 ptid) {
    if (g_thread_count >= MAX_THREADS) return 0x00040001u;
    GThread *t = &g_threads[g_thread_count];
    t->start = start;
    t->arg = argp;
    t->handle = 0x00040001u + g_thread_count;
    t->h = CreateThread(0, 0, host_thread, t, CREATE_SUSPENDED, 0);
    t->tid = t->h ? (u32)GetThreadId(t->h) : 0;
    g_thread_count++;
    /* resumed by this thread's next dispatch; see g_pending_resume */
    if (t->h) {
        HANDLE old = g_pending_resume;
        g_pending_resume = t->h;
        if (old) ResumeThread(old);
    }
    /* The id out-parameter is the pool's join key: OpenThread looks a worker up
     * by it. Reporting one constant for all of them makes every join miss. */
    if (ptid) *(u32 *)(xrc_mem + ptid) = t->tid;
    fprintf(stderr, "runtime: thread %08x started at %08x, block %08x -> fn %08x arg %08x\n", t->handle, start, t->arg,*(u32 *)(xrc_mem + t->arg + 8),*(u32 *)(xrc_mem + t->arg + 0xc));
    if (*(u32 *)(xrc_mem + t->arg + 8) == 0xc6beb0u) {
        /* The pool worker's argument is its slot; the slot's first field is
         * the pool object the dispatcher sees in esi. */
        u32 e = *(u32 *)(xrc_mem + t->arg + 0xc);
        if (e) g_last_pool = *(u32 *)(xrc_mem + e);
        if (dbg()) {
            fprintf(stderr, "runtime:   pool entry %08x +10 %08x +14 %08x +18 %08x +1c %08x\n",
                    e, *(u32 *)(xrc_mem + e + 0x10), *(u32 *)(xrc_mem + e + 0x14),
                    *(u32 *)(xrc_mem + e + 0x18), *(u32 *)(xrc_mem + e + 0x1c));
        }
        if (e && g_pool_n < 16) {
            g_pool_sem[g_pool_n].entry = e;
            g_pool_sem[g_pool_n].sem = *(u32 *)(xrc_mem + e + 8);
            g_pool_n++;
        }
    }
    return t->handle;
}

static void imp__beginthreadex(XCtx *c) {
    c->eax = spawn_guest(arg_i(c, 2), arg_i(c, 3), arg_i(c, 5));
    ret_cdecl(c);
}

static void imp__beginthread(XCtx *c) {
    c->eax = spawn_guest(arg_i(c, 0), arg_i(c, 2), 0);
    ret_cdecl(c);
}

/* The worker's last act: the guest thread ends here, like the CRT does, so the
 * dispatch of this thread's context simply stops. */
static void imp__endthreadex(XCtx *c) {
    fprintf(stderr, "runtime: _endthreadex(%u) from %08x\n", arg_i(c, 0), *(u32 *)(xrc_mem + c->esp));
    if (g_self_thread) g_self_thread->alive = 0;
    ExitThread(arg_i(c, 0));
}
static void imp__endthread(XCtx *c) {
    fprintf(stderr, "runtime: _endthread from %08x (thread start %08x) flags %08x %08x %08x %08x\n",
            *(u32 *)(xrc_mem + c->esp), g_self_thread ? g_self_thread->start : 0,
            *(u32 *)(xrc_mem + 0x5bea8b8), *(u32 *)(xrc_mem + 0x5bea8bc),
            *(u32 *)(xrc_mem + 0x5bea8c0), *(u32 *)(xrc_mem + 0x5bea8c4));
    if (g_self_thread) g_self_thread->alive = 0;
    ExitThread(0);
}
static void imp_wcscpy_s(XCtx *c) { wcscpy((wchar_t *)(xrc_mem + arg_i(c, 0)), (const wchar_t *)(xrc_mem + arg_i(c, 2))); c->eax = 0; ret_cdecl(c); }
static void imp_wcsncpy_s(XCtx *c) { wcsncpy((wchar_t *)(xrc_mem + arg_i(c, 0)), (const wchar_t *)(xrc_mem + arg_i(c, 2)), arg_i(c, 3)); c->eax = 0; ret_cdecl(c); }
static void imp_wcscat_s(XCtx *c) { wcscat((wchar_t *)(xrc_mem + arg_i(c, 0)), (const wchar_t *)(xrc_mem + arg_i(c, 2))); c->eax = 0; ret_cdecl(c); }
static void imp_wcslen(XCtx *c) { c->eax = (u32)wcslen((const wchar_t *)(xrc_mem + arg_i(c, 0))); ret_cdecl(c); }
static void imp_wcscmp(XCtx *c) { c->eax = (u32)wcscmp((const wchar_t *)(xrc_mem + arg_i(c, 0)), (const wchar_t *)(xrc_mem + arg_i(c, 1))); ret_cdecl(c); }
static void imp_wcsncmp(XCtx *c) { c->eax = (u32)wcsncmp((const wchar_t *)(xrc_mem + arg_i(c, 0)), (const wchar_t *)(xrc_mem + arg_i(c, 1)), arg_i(c, 2)); ret_cdecl(c); }
static void imp_wcschr(XCtx *c) { const wchar_t *r = wcschr((const wchar_t *)(xrc_mem + arg_i(c, 0)), (wchar_t)arg_i(c, 1)); c->eax = r ? (u32)((const char *)r - (const char *)xrc_mem) : 0; ret_cdecl(c); }
static void imp_strcpy_s(XCtx *c) { strcpy((char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 2))); c->eax = 0; ret_cdecl(c); }
/* errno_t _strlwr_s(char *str, size_t size): lowercase in place. */
static void imp__strlwr_s(XCtx *c) {
    u32 p = arg_i(c, 0);
    if (!p || !arg_i(c, 1)) { c->eax = 22; ret_cdecl(c); return; }
    for (char *s = (char *)(xrc_mem + p); *s; s++)
        if (*s >= 'A' && *s <= 'Z') *s += 32;
    c->eax = 0;
    ret_cdecl(c);
}
static void imp_strncpy_s(XCtx *c) { strncpy((char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 2)), arg_i(c, 1)); c->eax = 0; ret_cdecl(c); }
static void imp_strncat_s(XCtx *c) {
    char *d = (char *)(xrc_mem + arg_i(c, 0));
    size_t cap = arg_i(c, 1), cnt = arg_i(c, 3);
    const char *s = (const char *)(xrc_mem + arg_i(c, 2));
    size_t dl = strlen(d), room = (cap && dl < cap) ? cap - 1 - dl : 0;
    size_t k = 0;
    if (cnt == 0xffffffffu) cnt = room;             /* _TRUNCATE */
    while (k < cnt && k < room && s[k]) { d[dl + k] = s[k]; k++; }
    if (cap) d[dl + k] = 0;
    c->eax = 0;
    ret_cdecl(c);
}
static void imp_strcat_s(XCtx *c) { strcat((char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 2))); c->eax = 0; ret_cdecl(c); }
static void imp_memcpy_s(XCtx *c) { memcpy(xrc_mem + arg_i(c, 0), xrc_mem + arg_i(c, 2), arg_i(c, 3)); c->eax = 0; ret_cdecl(c); }
static void imp_atoi(XCtx *c) { c->eax = (u32)atoi((const char *)(xrc_mem + arg_i(c, 0))); ret_cdecl(c); }
static void imp_strtol(XCtx *c) { c->eax = (u32)strtol((const char *)(xrc_mem + arg_i(c, 0)), 0, (int)arg_i(c, 2)); ret_cdecl(c); }
static void imp_strstr(XCtx *c) { const char *r = strstr((const char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1))); c->eax = r ? (u32)(r - (const char *)xrc_mem) : 0; ret_cdecl(c); }
static void imp_strrchr(XCtx *c) { const char *r = strrchr((const char *)(xrc_mem + arg_i(c, 0)), (int)arg_i(c, 1)); c->eax = r ? (u32)(r - (const char *)xrc_mem) : 0; ret_cdecl(c); }
static void imp_lstrlenA(XCtx *c) { c->eax = (u32)strlen((const char *)(xrc_mem + arg_i(c, 0))); ret_std(c, 4); }
static void imp_memchr(XCtx *c) { void *r = memchr(xrc_mem + arg_i(c, 0), (int)arg_i(c, 1), arg_i(c, 2)); c->eax = r ? (u32)((u8 *)r - xrc_mem) : 0; ret_cdecl(c); }
static void imp_strpbrk(XCtx *c) { const char *r = strpbrk((const char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1))); c->eax = r ? (u32)(r - (const char *)xrc_mem) : 0; ret_cdecl(c); }
static void imp_strtok(XCtx *c) { char *r = strtok(arg_i(c, 0) ? (char *)(xrc_mem + arg_i(c, 0)) : 0, (const char *)(xrc_mem + arg_i(c, 1))); c->eax = r ? (u32)(r - (const char *)xrc_mem) : 0; ret_cdecl(c); }
static void ret_d(XCtx *c, double v);
static void imp_strtod(XCtx *c) {
    const char *s = (const char *)(xrc_mem + arg_i(c, 0));
    u32 endp = arg_i(c, 1);
    char *end = 0;
    double d = strtod(s, endp ? &end : 0);
    if (endp) *(u32 *)(xrc_mem + endp) = end ? (u32)(end - (const char *)xrc_mem) : 0;
    ret_d(c, d);
}
static void imp_strtoul(XCtx *c) { c->eax = (u32)strtoul((const char *)(xrc_mem + arg_i(c, 0)), 0, (int)arg_i(c, 2)); ret_cdecl(c); }
static void imp__strtoi64(XCtx *c) { s64 v = (s64)strtoll((const char *)(xrc_mem + arg_i(c, 0)), 0, (int)arg_i(c, 2)); c->eax = (u32)v; c->edx = (u32)(v >> 32); ret_cdecl(c); }
static void imp_getenv(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp_srand(XCtx *c) { srand(arg_i(c, 0)); ret_cdecl(c); }
static void imp_rand(XCtx *c) { c->eax = (u32)rand(); ret_cdecl(c); }
static void imp_div(XCtx *c) { int a = (int)arg_i(c, 0), b = (int)arg_i(c, 1); c->eax = (u32)(a / b); c->edx = (u32)(a % b); ret_cdecl(c); }
static void imp_ldiv(XCtx *c) { s32 a = (s32)arg_i(c, 0), b = (s32)arg_i(c, 1); c->eax = (u32)(a / b); c->edx = (u32)(a % b); ret_cdecl(c); }
static void imp_isalpha(XCtx *c) { c->eax = isalpha((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_isdigit(XCtx *c) { c->eax = isdigit((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_isalnum(XCtx *c) { c->eax = isalnum((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_isupper(XCtx *c) { c->eax = isupper((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_islower(XCtx *c) { c->eax = islower((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_isprint(XCtx *c) { c->eax = isprint((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_isgraph(XCtx *c) { c->eax = isgraph((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_isspace(XCtx *c) { c->eax = isspace((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }
static void imp_isxdigit(XCtx *c) { c->eax = isxdigit((int)arg_i(c, 0)) ? 1 : 0; ret_cdecl(c); }

/* Global* and the few KERNEL32 odds the boot path asks for. */
static void imp_GlobalAlloc(XCtx *c) { c->eax = (u32)((u8 *)galloc(arg_i(c, 1) ? arg_i(c, 1) : 1) - xrc_mem); ret_std(c, 8); }
static void imp_GlobalFree(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_GlobalSize(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_GetStdHandle(XCtx *c) { c->eax = 0x00080001u + arg_i(c, 0); ret_std(c, 4); }
static void imp_ExpandEnvironmentStringsA(XCtx *c) {
    u32 src = arg_i(c, 0), dst = arg_i(c, 1), n = arg_i(c, 2);
    const char *s = (const char *)(xrc_mem + src);
    u32 len = (u32)strlen(s);
    if (dst && n) { u32 k = len < n - 1 ? len : n - 1; memcpy(xrc_mem + dst, s, k); *(u8 *)(xrc_mem + dst + k) = 0; }
    c->eax = len + 1; ret_std(c, 12);
}
static void imp_LoadLibraryA(XCtx *c) { c->eax = 0; ret_std(c, 4); }
static void imp_LoadLibraryExA(XCtx *c) { c->eax = 0; ret_std(c, 12); }
static void imp_FreeLibrary(XCtx *c) { c->eax = 1; ret_std(c, 4); }
static void imp_SuspendThread(XCtx *c) { c->eax = 1; ret_std(c, 4); }
static void imp_TerminateThread(XCtx *c) { c->eax = 1; ret_std(c, 8); }
static void imp_SleepEx(XCtx *c) { Sleep(arg_i(c, 0)); c->eax = 0; ret_std(c, 8); }
static void imp_SetEndOfFile(XCtx *c) { c->eax = 1; ret_std(c, 4); }
static void imp_FormatMessageA(XCtx *c) { c->eax = 0; ret_std(c, 28); }
static void imp_PeekNamedPipe(XCtx *c) { c->eax = 0; ret_std(c, 24); }
static void imp__iob_func(XCtx *c) {
    static u32 io;
    if (!io) { io = (u32)((u8 *)galloc(3 * 0x40) - xrc_mem); memset(xrc_mem + io, 0, 3 * 0x40); }
    c->eax = io; ret_cdecl(c);
}
static void imp__stricmp(XCtx *c) { c->eax = (u32)_stricmp((const char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1))); ret_cdecl(c); }
static void imp__strnicmp(XCtx *c) { c->eax = (u32)_strnicmp((const char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1)), arg_i(c, 2)); ret_cdecl(c); }
/* ---- C runtime math ----
 * Doubles are passed on the cdecl stack and returned in st(0), which the call
 * site reads back into its x87 local. The _CI* helpers are the compiler's
 * single-precision intrinsics: their arguments arrive in st(0)/st(1), which the
 * call site marshals into fa[], and the result is a float. */
static double darg(XCtx *c, int i) { double d; memcpy(&d, xrc_mem + c->esp + 4 + 8 * (unsigned)i, 8); return d; }
static void ret_d(XCtx *c, double v) { c->st0 = v; ret_cdecl(c); }

static void imp_pow(XCtx *c) { ret_d(c, pow(darg(c, 0), darg(c, 1))); }
static void imp_atan2(XCtx *c) { ret_d(c, atan2(darg(c, 0), darg(c, 1))); }
static void imp_sin(XCtx *c) { ret_d(c, sin(darg(c, 0))); }
static void imp_cos(XCtx *c) { ret_d(c, cos(darg(c, 0))); }
static void imp_tan(XCtx *c) { ret_d(c, tan(darg(c, 0))); }
static void imp_acos(XCtx *c) { ret_d(c, acos(darg(c, 0))); }
static void imp_log(XCtx *c) { ret_d(c, log(darg(c, 0))); }
static void imp_log10(XCtx *c) { ret_d(c, log10(darg(c, 0))); }
static void imp_exp(XCtx *c) { ret_d(c, exp(darg(c, 0))); }
static void imp_sqrt(XCtx *c) { ret_d(c, sqrt(darg(c, 0))); }
static void imp_ceil(XCtx *c) { ret_d(c, ceil(darg(c, 0))); }

static void imp_CIpow(XCtx *c) { c->st0 = (double)(float)pow(c->fa[0], c->fa[1]); ret_cdecl(c); }
static void imp_CIcos(XCtx *c) { c->st0 = (double)(float)cos(c->fa[0]); ret_cdecl(c); }
static void imp_CIfmod(XCtx *c) { c->st0 = (double)(float)fmod(c->fa[0], c->fa[1]); ret_cdecl(c); }

/* ---- the SSE2 libm helpers ----
 * VS2010 emits these for float/double math: arguments in xmm0 (and xmm1 for
 * the two-argument forms), result back in xmm0. The call sites marshal the
 * guest's xmm registers through c->x (XCALLM), so these read and write it
 * directly. They are cdecl: nothing is popped from the guest stack. */
static void imp_libm_sinf(XCtx *c)   { c->x[0].f[0] = sinf(c->x[0].f[0]); ret_cdecl(c); }
static void imp_libm_cosf(XCtx *c)   { c->x[0].f[0] = cosf(c->x[0].f[0]); ret_cdecl(c); }
static void imp_libm_tanf(XCtx *c)   { c->x[0].f[0] = tanf(c->x[0].f[0]); ret_cdecl(c); }
static void imp_libm_asinf(XCtx *c)  { c->x[0].f[0] = asinf(c->x[0].f[0]); ret_cdecl(c); }
static void imp_libm_acosf(XCtx *c)  { c->x[0].f[0] = acosf(c->x[0].f[0]); ret_cdecl(c); }
static void imp_libm_log10f(XCtx *c) { c->x[0].f[0] = log10f(c->x[0].f[0]); ret_cdecl(c); }
static void imp_libm_powf(XCtx *c)   { c->x[0].f[0] = powf(c->x[0].f[0], c->x[1].f[0]); ret_cdecl(c); }
static void imp_libm_cos(XCtx *c)    { c->x[0].d[0] = cos(c->x[0].d[0]); ret_cdecl(c); }
static void imp_libm_pow(XCtx *c)    { c->x[0].d[0] = pow(c->x[0].d[0], c->x[1].d[0]); ret_cdecl(c); }
/* atan2(y, x): xmm0 = y, xmm1 = x */
static void imp_libm_atan2(XCtx *c)  { c->x[0].d[0] = atan2(c->x[0].d[0], c->x[1].d[0]); ret_cdecl(c); }
static void imp_toupper(XCtx *c) { unsigned ch = arg_i(c, 0); c->eax = (ch >= 'a' && ch <= 'z') ? ch - 32 : ch; ret_cdecl(c); }
static void imp_tolower(XCtx *c) { unsigned ch = arg_i(c, 0); c->eax = (ch >= 'A' && ch <= 'Z') ? ch + 32 : ch; ret_cdecl(c); }

/* _splitpath_s: drive, directory, name, extension, into caller-sized buffers. */
static void copy_cap(u32 dst, u32 cap, const char *s, unsigned len) {
    if (!dst || !cap) return;
    unsigned n = len < cap - 1 ? len : cap - 1;
    memcpy(xrc_mem + dst, s, n);
    *(char *)(xrc_mem + dst + n) = 0;
}

static void imp__splitpath_s(XCtx *c) {
    const char *p = (const char *)(xrc_mem + arg_i(c, 0));
    char dr[8] = {0}, di[512] = {0}, fn[512] = {0}, ex[64] = {0};
    const char *name = p;

    if (p[0] && p[1] == ':') { dr[0] = p[0]; dr[1] = ':'; name = p + 2; }

    const char *last = name;
    for (const char *q = name; *q; q++) if (*q == '/' || *q == '\\') last = q + 1;
    unsigned dl = (unsigned)(last - name);
    if (dl > sizeof di - 1) dl = sizeof di - 1;
    memcpy(di, name, dl);
    di[dl] = 0;
    name = last;

    const char *dot = strrchr(name, '.');
    if (dot) {
        unsigned nl = (unsigned)(dot - name);
        if (nl > sizeof fn - 1) nl = sizeof fn - 1;
        memcpy(fn, name, nl);
        fn[nl] = 0;
        strncpy(ex, dot, sizeof ex - 1);
    } else {
        strncpy(fn, name, sizeof fn - 1);
    }

    copy_cap(arg_i(c, 1), arg_i(c, 2), dr, (unsigned)strlen(dr));
    copy_cap(arg_i(c, 3), arg_i(c, 4), di, (unsigned)strlen(di));
    copy_cap(arg_i(c, 5), arg_i(c, 6), fn, (unsigned)strlen(fn));
    copy_cap(arg_i(c, 7), arg_i(c, 8), ex, (unsigned)strlen(ex));
    c->eax = 0;
    ret_cdecl(c);
}

/* ---- the CRT's startup entry points ---- */
static u32 g_fmode, g_commode;

static void imp___set_app_type(XCtx *c) { ret_cdecl(c); }
static void imp___setusermatherr(XCtx *c) { ret_cdecl(c); }
static void imp__set_fmode(XCtx *c) { if (g_fmode) *(u32 *)(xrc_mem + g_fmode) = arg_i(c, 0); c->eax = 0; ret_cdecl(c); }
static void imp__set_new_mode(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp__set_error_mode(XCtx *c) { c->eax = 0; ret_cdecl(c); }
static void imp___p__fmode(XCtx *c) { if (!g_fmode) g_fmode = (u32)((u8 *)galloc(4) - xrc_mem); c->eax = g_fmode; ret_cdecl(c); }
static void imp___p__commode(XCtx *c) { if (!g_commode) g_commode = (u32)((u8 *)galloc(4) - xrc_mem); c->eax = g_commode; ret_cdecl(c); }
static void imp__lock(XCtx *c) { ret_cdecl(c); }
static void imp__unlock(XCtx *c) { ret_cdecl(c); }
static void imp__amsg_exit(XCtx *c) { ExitProcess(255); }
static void imp__cexit(XCtx *c) { ExitProcess(0); }

static void imp___getmainargs(XCtx *c) {
    u32 pargc = arg_i(c, 0), pargv = arg_i(c, 1), penvp = arg_i(c, 2);
    u32 argv = (u32)((u8 *)galloc(8) - xrc_mem);
    u32 env = (u32)((u8 *)galloc(4) - xrc_mem);
    *(u32 *)(xrc_mem + argv) = g_cmd_a;
    *(u32 *)(xrc_mem + argv + 4) = 0;
    *(u32 *)(xrc_mem + env) = g_env_w;
    if (pargc) *(u32 *)(xrc_mem + pargc) = 1;
    if (pargv) *(u32 *)(xrc_mem + pargv) = argv;
    if (penvp) *(u32 *)(xrc_mem + penvp) = env;
    c->eax = 0;
    ret_cdecl(c);
}

static void imp__controlfp_s(XCtx *c) {
    u32 pn = arg_i(c, 0), unNew = arg_i(c, 1), mask = arg_i(c, 2);
    u32 cw = c->fcw;
    cw = (cw & ~mask) | (unNew & mask);
    c->fcw = cw;
    if (pn) *(u32 *)(xrc_mem + pn) = cw;
    c->eax = 0;
    ret_cdecl(c);
}

static void imp__controlfp(XCtx *c) {
    u32 unNew = arg_i(c, 0), mask = arg_i(c, 1);
    c->fcw = (c->fcw & ~mask) | (unNew & mask);
    c->eax = c->fcw;
    ret_cdecl(c);
}

static void imp__onexit(XCtx *c) { c->eax = arg_i(c, 0); ret_cdecl(c); }
static void imp__atexit(XCtx *c) { c->eax = arg_i(c, 0) ? 0 : 0; ret_cdecl(c); }

/* ---- steam_api: the flat C API, cdecl ---- */
/* CCallbackBase::Run(void *pvParam) is a thiscall: push the parameter, then a
 * return address, and dispatch with `this` in ecx. */
static void invoke_guest_callback(XCtx *c, u32 cb_va, u32 param_va) {
    u32 vt = cb_va ? *(u32 *)(xrc_mem + cb_va) : 0;
    u32 run = vt ? *(u32 *)(xrc_mem + vt) : 0;
    if (!run) return;
    u32 saved_esp = c->esp, saved_ecx = c->ecx;
    *(u32 *)(xrc_mem + (c->esp -= 4)) = param_va;
    *(u32 *)(xrc_mem + (c->esp -= 4)) = 0;
    c->ecx = cb_va;
    xrc_dispatch(c, run);
    c->esp = saved_esp;
    c->ecx = saved_ecx;
}
static void imp_SteamAPI_RegisterCallback(XCtx *c) {
    u32 cb = arg_i(c, 0);
    int id = (int)arg_i(c, 1);
    if (cb) {
        *(u8 *)(xrc_mem + cb + 4) |= 1;          /* k_ECallbackFlagsRegistered */
        if (g_steam_cbn < 32) {
            g_steam_cb[g_steam_cbn].cb = cb;
            g_steam_cb[g_steam_cbn].id = id;
            g_steam_cbn++;
        }
        if (dbg()) fprintf(stderr, "runtime: SteamAPI_RegisterCallback(cb %08x, id %d)\n", cb, id);
    }
    ret_cdecl(c);
}
static void imp_SteamAPI_UnregisterCallback(XCtx *c) {
    u32 cb = arg_i(c, 0);
    if (cb) {
        *(u8 *)(xrc_mem + cb + 4) &= ~1;
        for (unsigned i = 0; i < g_steam_cbn; i++)
            if (g_steam_cb[i].cb == cb) { g_steam_cb[i] = g_steam_cb[--g_steam_cbn]; break; }
    }
    ret_cdecl(c);
}
static void imp_SteamAPI_RegisterCallResult(XCtx *c) { ret_cdecl(c); }
static void imp_SteamAPI_UnregisterCallResult(XCtx *c) { ret_cdecl(c); }
static void imp_SteamAPI_RunCallbacks(XCtx *c) {
    static unsigned rn;
    if (dbg() && rn++ < 8) fprintf(stderr, "runtime: RunCallbacks #%u pending %d delivered %d cbs %u\n",
                                     rn, g_stats_pending, g_stats_delivered, g_steam_cbn);
    if (g_stats_pending) {
        g_stats_pending = 0;
        g_stats_delivered = 1;
        if (!g_stats_payload) g_stats_payload = (u32)((u8 *)galloc(24) - xrc_mem);
        *(u64 *)(xrc_mem + g_stats_payload + 0) = 460790ull;    /* m_nGameID */
        *(u32 *)(xrc_mem + g_stats_payload + 8) = 1;            /* k_EResultOK */
        *(u32 *)(xrc_mem + g_stats_payload + 12) = 0;
        *(u64 *)(xrc_mem + g_stats_payload + 16) = g_steamid;   /* m_steamIDUser */
        unsigned n = 0;
        for (unsigned i = 0; i < g_steam_cbn; i++)
            if (g_steam_cb[i].id == STEAM_CB_USER_STATS) {
                invoke_guest_callback(c, g_steam_cb[i].cb, g_stats_payload);
                n++;
            }
        if (dbg()) fprintf(stderr, "runtime: UserStatsReceived -> %u callback(s)\n", n);
    }
    ret_cdecl(c);
}
static void imp_SteamAPI_Init(XCtx *c) { c->eax = 1; ret_cdecl(c); } /* the game aborts when this fails */
static void imp_SteamAPI_Shutdown(XCtx *c) { ret_cdecl(c); }
static void imp_SteamAPI_GetHSteamPipe(XCtx *c) { c->eax = 1; ret_cdecl(c); }
static void imp_SteamAPI_GetHSteamUser(XCtx *c) { c->eax = 1; ret_cdecl(c); }
static void imp_SteamAPI_RestartAppIfNecessary(XCtx *c) { c->eax = 0; ret_cdecl(c); }
/* Per-interface objects were tried and reverted: returning a fresh object here
 * left the client pointer the game keeps at 0x05B6BE6C null, because the client
 * is not obtained through this call. Until that is understood, every interface
 * keeps using the one shared client object. */
static void imp_SteamInternal_CreateInterface(XCtx *c) { c->eax = g_steam_client; ret_cdecl(c); }

static void fill_tm(u32 dst, const struct tm *t) {
    s32 *p = (s32 *)(xrc_mem + dst);
    p[0] = t->tm_sec; p[1] = t->tm_min; p[2] = t->tm_hour;
    p[3] = t->tm_mday; p[4] = t->tm_mon; p[5] = t->tm_year;
    p[6] = t->tm_wday; p[7] = t->tm_yday; p[8] = t->tm_isdst;
}

static void imp_strftime(XCtx *c) {
    u32 dst = arg_i(c, 0), max = arg_i(c, 1), fmt = arg_i(c, 2), ptm = arg_i(c, 3);
    struct tm t;
    s32 *p = (s32 *)(xrc_mem + ptm);
    memset(&t, 0, sizeof t);
    t.tm_sec = p[0]; t.tm_min = p[1]; t.tm_hour = p[2];
    t.tm_mday = p[3]; t.tm_mon = p[4]; t.tm_year = p[5];
    t.tm_wday = p[6]; t.tm_yday = p[7]; t.tm_isdst = p[8];
    c->eax = (u32)strftime((char *)(xrc_mem + dst), max, (const char *)(xrc_mem + fmt), &t);
    ret_cdecl(c);
}
static void imp__gmtime64_s(XCtx *c) {
    u32 ptm = arg_i(c, 1), pt = arg_i(c, 2);
    time_t t = (time_t)*(s64 *)(xrc_mem + pt);
    struct tm *g = gmtime(&t);
    if (ptm && g) fill_tm(ptm, g);
    c->eax = 0;
    ret_cdecl(c);
}

static void imp__localtime64_s(XCtx *c) {
    u32 ptm = arg_i(c, 1), pt = arg_i(c, 2);
    time_t t = (time_t)*(s64 *)(xrc_mem + pt);
    struct tm *g = localtime(&t);
    if (ptm && g) fill_tm(ptm, g);
    c->eax = 0;
    ret_cdecl(c);
}
static void imp__time64(XCtx *c) { s64 t = (s64)time(0); u32 p = arg_i(c, 0); if (p) *(s64 *)(xrc_mem + p) = t; c->eax = (u32)t; c->edx = (u32)(t >> 32); ret_cdecl(c); }

/* size_t wcstombs(char *dest, const wchar_t *src, size_t n): the key-name
 * conversion path reaches this. UTF-8 is a superset for the ASCII key names
 * this produces; anything else becomes '?'. */
static void imp_wcstombs(XCtx *c) {
    u32 dst = arg_i(c, 0), src = arg_i(c, 1), n = arg_i(c, 2);
    const u16 *s = src ? (const u16 *)(xrc_mem + src) : 0;
    u8 *d = dst ? (u8 *)(xrc_mem + dst) : 0;
    u32 i = 0;
    if (!s) { c->eax = 0; ret_cdecl(c); return; }
    while (n && s[i] && i + 1 < n) {
        u32 w = s[i];
        if (w < 0x80) d[i] = (u8)w;
        else if (w < 0x800) { if (i + 2 >= n) break; d[i] = (u8)(0xC0 | (w >> 6)); d[i + 1] = (u8)(0x80 | (w & 0x3F)); i++; }
        else { if (i + 3 >= n) break; d[i] = (u8)(0xE0 | (w >> 12)); d[i + 1] = (u8)(0x80 | ((w >> 6) & 0x3F)); d[i + 2] = (u8)(0x80 | (w & 0x3F)); i += 2; }
        i++;
    }
    if (n) d[i < n ? i : n - 1] = 0;
    c->eax = i;
    ret_cdecl(c);
}

/* The startup story: the import tail, plus (under XRC_DEBUG) the first-call
 * order and the exact interleaving. Dumped on a clean exit and on a null call,
 * because an early shutdown and a shutdown crash are the same story. */
static void dump_startup(void) {
    static volatile LONG dumping;
    if (InterlockedExchange(&dumping, 1)) return;
    unsigned top = imp_ring_n;
    unsigned have = top < 40u ? top : 40u;
    fprintf(stderr, "runtime: last imports (%u of %u):\n", have, top);
    for (unsigned i = top - have; i < top; i++)
        fprintf(stderr, "runtime:   %s -> %08x\n", imp_name[imp_ring[i % 4096].idx], imp_ring[i % 4096].ret);
    if (!dbg()) return;
    fprintf(stderr, "runtime: first-call order (%u distinct):\n", imp_nfirst);
    for (unsigned i = 0; i < imp_nfirst; i++)
        fprintf(stderr, "runtime:   %3u %s\n", i, imp_name[imp_first[i]]);
    /* The tail of the ring in exact order: where the boot stopped and the
     * shutdown began, without the thousands of static-initialiser registrations. */
    unsigned from = top > 200 ? top - 200 : 0;
    fprintf(stderr, "runtime: import sequence %u..%u:\n", from, top);
    for (unsigned i = from; i < top; i++)
        fprintf(stderr, "runtime:   %4u %s -> %08x\n", i,
                imp_name[imp_ring[i % 4096].idx], imp_ring[i % 4096].ret);
}

static void imp_exit(XCtx *c) {
    fprintf(stderr, "runtime: exit(%d) called from %08x\n", (int)arg_i(c, 0), *(u32 *)(xrc_mem + c->esp));
    dump_startup();
    fatal_exit(arg_i(c, 0));
}
static void imp_free(XCtx *c) { ret_cdecl(c); }

/* XRC_POOL: the job pool as the guest sees it. Each slot owns a "go" and a
 * "done" semaphore; FUN_00c6be40 posts every go, then waits on every done in
 * order. A slot whose done count stays 0 while the main thread waits on its
 * handle is the job that stalls the frame loop, and the slot's thread id names
 * the worker that should have signalled it. */
static void dump_pool(void) {
    /* Every pool the workers belong to: a slot's first field is its pool. */
    u32 pools[8];
    unsigned np = 0;
    for (unsigned k = 0; k < g_thread_count && np < 8; k++) {
        u32 blk = g_threads[k].arg;
        if (!blk || *(u32 *)(xrc_mem + blk + 8) != 0xc6beb0u) continue;
        u32 slot = *(u32 *)(xrc_mem + blk + 0xc);
        u32 pool = slot ? *(u32 *)(xrc_mem + slot) : 0;
        if (!pool) continue;
        unsigned j;
        for (j = 0; j < np; j++) if (pools[j] == pool) break;
        if (j == np) pools[np++] = pool;
    }
    for (unsigned p = 0; p < np; p++) {
        u32 pool = pools[p];
        u32 base = *(u32 *)(xrc_mem + pool);
        u32 cap = *(u32 *)(xrc_mem + pool + 4);
        u32 act = *(u32 *)(xrc_mem + pool + 0xc);
        fprintf(stderr, "runtime: pool %08x base %08x cap %u active %u\n", pool, base, cap, act);
        for (unsigned i = 0; i < cap && i < 24; i++) {
            u32 slot = base + i * 0x20;
            u32 go = *(u32 *)(xrc_mem + slot + 8);
            u32 dn = *(u32 *)(xrc_mem + slot + 0xc);
            KObj *a = kobj_by_guest(go), *b = kobj_by_guest(dn);
            GThread *t = 0;
            for (unsigned k = 0; k < g_thread_count; k++) {
                u32 blk = g_threads[k].arg;
                if (blk && *(u32 *)(xrc_mem + blk + 8) == 0xc6beb0u &&
                    *(u32 *)(xrc_mem + blk + 0xc) == slot) { t = &g_threads[k]; break; }
            }
            const char *ln = "?";
            if (t && t->last_t >= IMP_BASE && t->last_t < IMP_BASE + IMP_MAX * IMP_STRIDE) {
                unsigned k = (t->last_t - IMP_BASE) / IMP_STRIDE;
                if (k < imp_count) ln = imp_name[k];
            }
            fprintf(stderr, "runtime:   slot %2u %s go %08x(%ld) done %08x(%ld) worker %08x last %s\n",
                    i, i < act ? "*" : " ", go, a ? a->count : -1L, dn, b ? b->count : -1L,
                    t ? t->tid : 0, ln);
            if (t && t->last_esp) {
                fprintf(stderr, "runtime:      wait %08x chain:", t->last_wait);
                unsigned shown = 0;
                for (u32 sp = t->last_esp; sp < t->last_esp + 0x80 && shown < 8; sp += 4) {
                    u32 v = *(u32 *)(xrc_mem + sp);
                    if (v >= 0x00401000u && v < 0x00d9b900u) {
                        fprintf(stderr, " %08x", fn_start_of(v));
                        shown++;
                    }
                }
                fprintf(stderr, "\n");
            }
        }
    }
    /* The stage threads: the semaphores above 0x30018 belong to the job
     * objects, and each partner should answer the job's wait. */
    for (unsigned k = 0; k < g_thread_count; k++) {
        GThread *t = &g_threads[k];
        if (!t->alive || t->last_wait < 0x00030019u || t->last_wait > 0x0003002eu) continue;
        fprintf(stderr, "runtime: stage thread %08x wait %08x chain:", t->tid, t->last_wait);
        unsigned shown = 0;
        for (u32 sp = t->last_esp; sp < t->last_esp + 0x100 && shown < 8; sp += 4) {
            u32 v = *(u32 *)(xrc_mem + sp);
            if (v >= 0x00401000u && v < 0x00d9b900u) {
                fprintf(stderr, " %08x", fn_start_of(v));
                shown++;
            }
        }
        fprintf(stderr, "\n");
        unsigned n16 = t->imp_n16 < 16 ? t->imp_n16 : 16, end = t->imp_n16;
        fprintf(stderr, "runtime:       imports:");
        for (unsigned j = 0; j < n16; j++) {
            unsigned ix = t->imp_h16[(end - n16 + j) % 16];
            fprintf(stderr, " %s", ix < imp_count ? imp_name[ix] : "?");
        }
        fprintf(stderr, "\n");
    }
}

/* Game-state landmarks, addresses verified by the Scarborough project
 * (GPL-3.0): the scene manager and its state, the options state machine, the
 * system flag word and the save-manager busy flag. Read-only probes. */
static void dump_state(void) {
    u32 sm_vt = *(u32 *)(xrc_mem + 0x00ef5a50u);
    u32 sm_state = *(u32 *)(xrc_mem + 0x00ef5a70u);  /* [scene + 0x20], 3 = running */
    u32 opt = *(u32 *)(xrc_mem + 0x00f3e88cu);
    u32 sys = *(u32 *)(xrc_mem + 0x0051ade24u);
    u32 busy = *(u32 *)(xrc_mem + 0x005bb1ac8u);
    fprintf(stderr, "runtime: state scene vt %08x state %u options %u sys %08x savebusy %u btn %08x dir %08x\n",
            sm_vt, sm_state, opt, sys, busy,
            *(u32 *)(xrc_mem + 0x005acbfccu), *(u32 *)(xrc_mem + 0x005acbfd4u));
}

/* ---- progress watchdog (XRC_WATCH=1) ----
 * Guest code that spins never reaches an import, and the translated functions
 * do not report an eip, so the order in which imports were first reached is the
 * cheapest honest answer to "how far did startup get?". */
static DWORD WINAPI watchdog(LPVOID p) {
    (void)p;
    static u32 prev[IMP_MAX];
    unsigned last = 0;
    for (;;) {
        Sleep(3000);
        fprintf(stderr, "runtime: --- imports %u, distinct %u (window %u), %llu bytes read ---\n", imp_ring_n, imp_nfirst, imp_ring_n - last, g_read_bytes);
        last = imp_ring_n;
        for (unsigned i = 0; i < imp_nfirst; i++)
            fprintf(stderr, "runtime:   %3u %s\n", i, imp_name[imp_first[i]]);
        {
            unsigned shown = 0;
            for (unsigned k = 0; k < 12; k++) {
                unsigned best = 0, bestn = 0;
                for (unsigned i = 0; i < imp_count; i++) {
                    u32 d = imp_hist[i] - prev[i];
                    if (d > bestn) { bestn = d; best = i; }
                }
                if (!bestn) break;
                fprintf(stderr, "runtime:   hot %6u %s\n", bestn, imp_name[best]);
                prev[best] = imp_hist[best];
                shown++;
            }
            (void)shown;
            for (unsigned i = 0; i < imp_count; i++) prev[i] = imp_hist[i];
        }
        if (g_main_ctx) {
            XCtx *c = (XCtx *)g_main_ctx;
            fprintf(stderr, "runtime:   main eip %08x esp %08x eax %08x  flags %08x %08x %08x %08x\n",
                    c->eip, c->esp, c->eax,
                    *(u32 *)(xrc_mem + 0x5bea8b8), *(u32 *)(xrc_mem + 0x5bea8bc),
                    *(u32 *)(xrc_mem + 0x5bea8c0), *(u32 *)(xrc_mem + 0x5bea8c4));
            {
                static u32 prev_dev[DEV_SLOT_COUNT];
                unsigned shown = 0;
                for (unsigned k = 0; k < 12; k++) {
                    unsigned best = 0, bestn = 0;
                    for (unsigned s = 0; s < DEV_SLOT_COUNT; s++) {
                        u32 d = g_dev_slot_n[s] - prev_dev[s];
                        if (d > bestn) { bestn = d; best = s; }
                    }
                    if (!bestn) break;
                    fprintf(stderr, "runtime:   device %6u %s\n", bestn, dev_names[best]);
                    prev_dev[best] = g_dev_slot_n[best];
                    shown++;
                }
                (void)shown;
                for (unsigned s = 0; s < DEV_SLOT_COUNT; s++) prev_dev[s] = g_dev_slot_n[s];
                for (unsigned s = 0; s < DEV_SLOT_COUNT; s++) {
                    const char *nm = dev_names[s];
                    if (!strcmp(nm, "Present") || !strcmp(nm, "PresentEx") || !strcmp(nm, "EndScene") ||
                        !strcmp(nm, "BeginScene") || !strcmp(nm, "DrawIndexedPrimitive") ||
                        !strcmp(nm, "DrawPrimitive") || !strcmp(nm, "DrawIndexedPrimitiveUP") ||
                        !strcmp(nm, "DrawPrimitiveUP") || !strcmp(nm, "CreateTexture") ||
                        !strcmp(nm, "SetTexture") || !strcmp(nm, "SetStreamSource") ||
                        !strcmp(nm, "SetIndices") || !strcmp(nm, "SetFVF") ||
                        !strcmp(nm, "SetVertexDeclaration") || !strcmp(nm, "Clear"))
                        fprintf(stderr, "runtime:   total %-22s %u\n", nm, g_dev_slot_n[s]);
                }
            }
            if (g_main_hi) {
                /* Snapshot the counter: the main thread keeps dispatching while
                 * this prints, and chasing a moving bound makes one tick run for
                 * as long as the guest is busy. */
                unsigned end = g_main_hi;
                unsigned start = end > 12 ? end - 12 : 0;
                fprintf(stderr, "runtime:   main calls:");
                for (unsigned k = start; k < end; k++) {
                    u32 t = g_main_hist[k % 32];
                    if (t >= IMP_BASE && t < IMP_BASE + IMP_MAX * IMP_STRIDE) {
                        unsigned ix = (t - IMP_BASE) / IMP_STRIDE;
                        fprintf(stderr, " %s", ix < imp_count ? imp_name[ix] : "?");
                    } else fprintf(stderr, " %08x", t);
                }
                fprintf(stderr, "\n");
            }
            unsigned shown = 0;
            for (u32 sp = c->esp; sp < c->esp + 0x200 && shown < 8; sp += 4) {
                u32 v = *(u32 *)(xrc_mem + sp);
                if (v >= 0x00401000u && v < 0x00d9b900u) {
                    fprintf(stderr, "runtime:     stack %08x: %08x in %08x\n", sp, v, fn_start_of(v));
                    shown++;
                }
            }
            for (unsigned i = 0; i < g_thread_count; i++) {
                GThread *g = &g_threads[i];
                const char *ln = "?";
                u32 ra = 0;
                if (g->last_t >= IMP_BASE && g->last_t < IMP_BASE + IMP_MAX * IMP_STRIDE) {
                    unsigned k = (g->last_t - IMP_BASE) / IMP_STRIDE;
                    if (k < imp_count) ln = imp_name[k];
                    ra = *(u32 *)(xrc_mem + g->last_esp);
                }
                fprintf(stderr, "runtime:   thread %08x start %08x alive %d last %08x (%s, ret %08x) esp %08x wait %08x\n",
                        g->tid, g->start, g->alive, g->last_t, ln, ra, g->last_esp, g->last_wait);
            }
        }
        if (getenv("XRC_POOL")) dump_pool();
        dump_state();
        fflush(stderr);
    }
    return 0;
}
static void imp_realloc(XCtx *c) {
    u32 old = arg_i(c, 0), n = arg_i(c, 1);
    void *p = galloc(n ? n : 1);
    if (old) memcpy(p, xrc_mem + old, n);
    c->eax = (u32)((u8 *)p - xrc_mem);
    ret_cdecl(c);
}
static void imp_memset(XCtx *c) { memset(xrc_mem + arg_i(c, 0), (int)arg_i(c, 1), arg_i(c, 2)); c->eax = arg_i(c, 0); ret_cdecl(c); }
static void imp_memcpy(XCtx *c) { memcpy(xrc_mem + arg_i(c, 0), xrc_mem + arg_i(c, 1), arg_i(c, 2)); c->eax = arg_i(c, 0); ret_cdecl(c); }
static void imp_memmove(XCtx *c) { memmove(xrc_mem + arg_i(c, 0), xrc_mem + arg_i(c, 1), arg_i(c, 2)); c->eax = arg_i(c, 0); ret_cdecl(c); }
static void imp_memcmp(XCtx *c) { c->eax = (u32)memcmp(xrc_mem + arg_i(c, 0), xrc_mem + arg_i(c, 1), arg_i(c, 2)); ret_cdecl(c); }
static void imp_strlen(XCtx *c) { c->eax = (u32)strlen((const char *)(xrc_mem + arg_i(c, 0))); ret_cdecl(c); }
static void imp_strcmp(XCtx *c) { c->eax = (u32)strcmp((const char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1))); ret_cdecl(c); }
static void imp_strcpy(XCtx *c) { strcpy((char *)(xrc_mem + arg_i(c, 0)), (const char *)(xrc_mem + arg_i(c, 1))); c->eax = arg_i(c, 0); ret_cdecl(c); }

/* ---- registry ----
 * The game only opens/creates its settings key and reads values; a fresh
 * install has none of them, so open/create succeed with a fresh handle and
 * every query reports ERROR_FILE_NOT_FOUND. That is the state a first run
 * starts from, and the game then uses its defaults. */
static u32 g_reg_next = 0x00050001u;

static void imp_RegOpenKeyExA(XCtx *c) {
    u32 phk = arg_i(c, 4);
    if (phk) *(u32 *)(xrc_mem + phk) = g_reg_next++;
    c->eax = 0;                                  /* ERROR_SUCCESS */
    ret_std(c, 20);
}
static void imp_RegCreateKeyExA(XCtx *c) {
    u32 phk = arg_i(c, 7), disp = arg_i(c, 8);
    if (phk) *(u32 *)(xrc_mem + phk) = g_reg_next++;
    if (disp) *(u32 *)(xrc_mem + disp) = 1;      /* REG_CREATED_NEW_KEY */
    c->eax = 0;
    ret_std(c, 36);
}
static void imp_RegQueryValueExA(XCtx *c) {
    u32 type = arg_i(c, 3), cb = arg_i(c, 5);
    if (type) *(u32 *)(xrc_mem + type) = 0;
    if (cb) *(u32 *)(xrc_mem + cb) = 0;
    c->eax = 2;                                  /* ERROR_FILE_NOT_FOUND */
    ret_std(c, 24);
}

/* XInput ordinal 2 is XInputGetState, 3 is XInputSetState. There is no pad, so
 * both report ERROR_DEVICE_NOT_CONNECTED and the game keeps using DirectInput. */
static void imp_XInputGetState(XCtx *c) { c->eax = 1167; ret_std(c, 8); }
static void imp_XInputSetState(XCtx *c) { c->eax = 1167; ret_std(c, 8); }

/* ---- D3DX math ----
 * Pure functions over guest memory, so they need no host D3DX at all. All of
 * them are WINAPI (stdcall): the callee pops every stack argument, which is
 * what the `call thunk` sites expect (they add nothing to esp afterwards).
 * Matrices are row-major the way d3dx9math.h defines D3DXMATRIX: m[0..3] is
 * row 0, translation lives in m[12..14], and vectors multiply as row vectors. */
static float *fv3(u32 p) { return (float *)(xrc_mem + p); }
static float *fm4(u32 p) { return (float *)(xrc_mem + p); }

static void mat_identity(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1.0f; }

static void imp_D3DXVec3TransformNormal(XCtx *c) {
    u32 o = arg_i(c, 0), v = arg_i(c, 1), mp = arg_i(c, 2);
    if (o && v && mp) {
        float *p = fv3(o), *q = fv3(v), *m = fm4(mp);
        float x = q[0], y = q[1], z = q[2];
        p[0] = x * m[0] + y * m[4] + z * m[8];
        p[1] = x * m[1] + y * m[5] + z * m[9];
        p[2] = x * m[2] + y * m[6] + z * m[10];
    }
    c->eax = o; ret_std(c, 12);
}
static void imp_D3DXVec3TransformCoord(XCtx *c) {
    u32 o = arg_i(c, 0), v = arg_i(c, 1), mp = arg_i(c, 2);
    if (o && v && mp) {
        float *p = fv3(o), *q = fv3(v), *m = fm4(mp);
        float x = q[0], y = q[1], z = q[2];
        float w = x * m[3] + y * m[7] + z * m[11] + m[15];
        if (w == 0.0f) w = 1.0f;
        p[0] = (x * m[0] + y * m[4] + z * m[8] + m[12]) / w;
        p[1] = (x * m[1] + y * m[5] + z * m[9] + m[13]) / w;
        p[2] = (x * m[2] + y * m[6] + z * m[10] + m[14]) / w;
    }
    c->eax = o; ret_std(c, 12);
}
static void imp_D3DXVec3Normalize(XCtx *c) {
    u32 o = arg_i(c, 0), v = arg_i(c, 1);
    if (o && v) {
        float *p = fv3(o), *q = fv3(v);
        float len = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
        if (len > 0.0f) { p[0] = q[0] / len; p[1] = q[1] / len; p[2] = q[2] / len; }
        else { p[0] = p[1] = p[2] = 0.0f; }
    }
    c->eax = o; ret_std(c, 8);
}
static void imp_D3DXVec3Project(XCtx *c) {
    u32 o = arg_i(c, 0), vp = arg_i(c, 1), proj = arg_i(c, 3), view = arg_i(c, 4), world = arg_i(c, 5);
    if (o && vp) {
        float *q = fv3(o);
        float v[4] = { q[0], q[1], q[2], 1.0f }, t[4];
        if (world) { float *m = fm4(world);
            t[0] = v[0]*m[0]+v[1]*m[4]+v[2]*m[8]+v[3]*m[12];
            t[1] = v[0]*m[1]+v[1]*m[5]+v[2]*m[9]+v[3]*m[13];
            t[2] = v[0]*m[2]+v[1]*m[6]+v[2]*m[10]+v[3]*m[14];
            t[3] = v[0]*m[3]+v[1]*m[7]+v[2]*m[11]+v[3]*m[15];
            memcpy(v, t, sizeof v); }
        if (view) { float *m = fm4(view);
            t[0] = v[0]*m[0]+v[1]*m[4]+v[2]*m[8]+v[3]*m[12];
            t[1] = v[0]*m[1]+v[1]*m[5]+v[2]*m[9]+v[3]*m[13];
            t[2] = v[0]*m[2]+v[1]*m[6]+v[2]*m[10]+v[3]*m[14];
            t[3] = v[0]*m[3]+v[1]*m[7]+v[2]*m[11]+v[3]*m[15];
            memcpy(v, t, sizeof v); }
        if (proj) { float *m = fm4(proj);
            t[0] = v[0]*m[0]+v[1]*m[4]+v[2]*m[8]+v[3]*m[12];
            t[1] = v[0]*m[1]+v[1]*m[5]+v[2]*m[9]+v[3]*m[13];
            t[2] = v[0]*m[2]+v[1]*m[6]+v[2]*m[10]+v[3]*m[14];
            t[3] = v[0]*m[3]+v[1]*m[7]+v[2]*m[11]+v[3]*m[15];
            memcpy(v, t, sizeof v); }
        if (v[3] != 0.0f) { v[0] /= v[3]; v[1] /= v[3]; v[2] /= v[3]; }
        q[0] = (v[0] + 1.0f) * 0.5f * (float)*(u32 *)(xrc_mem + vp + 8) + (float)*(u32 *)(xrc_mem + vp);
        q[1] = (1.0f - v[1]) * 0.5f * (float)*(u32 *)(xrc_mem + vp + 12) + (float)*(u32 *)(xrc_mem + vp + 4);
        q[2] = v[2] * (*(float *)(xrc_mem + vp + 20) - *(float *)(xrc_mem + vp + 16)) + *(float *)(xrc_mem + vp + 16);
    }
    c->eax = o; ret_std(c, 24);
}
static void imp_D3DXMatrixIdentity(XCtx *c) { if (arg_i(c, 0)) mat_identity(fm4(arg_i(c, 0))); c->eax = arg_i(c, 0); ret_std(c, 4); }
static void imp_D3DXMatrixTranslation(XCtx *c) {
    u32 o = arg_i(c, 0);
    if (o) { float *m = fm4(o); mat_identity(m); m[12] = *(float *)(xrc_mem + c->esp + 4 + 4); m[13] = *(float *)(xrc_mem + c->esp + 4 + 8); m[14] = *(float *)(xrc_mem + c->esp + 4 + 12); }
    c->eax = o; ret_std(c, 16);
}
static void imp_D3DXMatrixScaling(XCtx *c) {
    u32 o = arg_i(c, 0);
    if (o) { float *m = fm4(o); mat_identity(m); m[0] = *(float *)(xrc_mem + c->esp + 4 + 4); m[5] = *(float *)(xrc_mem + c->esp + 4 + 8); m[10] = *(float *)(xrc_mem + c->esp + 4 + 12); }
    c->eax = o; ret_std(c, 16);
}
static void imp_D3DXMatrixRotationX(XCtx *c) {
    u32 o = arg_i(c, 0);
    if (o) { float a = *(float *)(xrc_mem + c->esp + 8); float s = sinf(a), co = cosf(a); float *m = fm4(o);
             mat_identity(m); m[5] = co; m[6] = s; m[9] = -s; m[10] = co; }
    c->eax = o; ret_std(c, 8);
}
static void imp_D3DXMatrixRotationY(XCtx *c) {
    u32 o = arg_i(c, 0);
    if (o) { float a = *(float *)(xrc_mem + c->esp + 8); float s = sinf(a), co = cosf(a); float *m = fm4(o);
             mat_identity(m); m[0] = co; m[2] = -s; m[8] = s; m[10] = co; }
    c->eax = o; ret_std(c, 8);
}
static void imp_D3DXMatrixRotationZ(XCtx *c) {
    u32 o = arg_i(c, 0);
    if (o) { float a = *(float *)(xrc_mem + c->esp + 8); float s = sinf(a), co = cosf(a); float *m = fm4(o);
             mat_identity(m); m[0] = co; m[1] = s; m[4] = -s; m[5] = co; }
    c->eax = o; ret_std(c, 8);
}
static void imp_D3DXMatrixTranspose(XCtx *c) {
    u32 o = arg_i(c, 0), a = arg_i(c, 1);
    if (o && a) { float *p = fm4(o), *m = fm4(a);
        p[0]=m[0]; p[1]=m[4]; p[2]=m[8];  p[3]=m[12];
        p[4]=m[1]; p[5]=m[5]; p[6]=m[9];  p[7]=m[13];
        p[8]=m[2]; p[9]=m[6]; p[10]=m[10]; p[11]=m[14];
        p[12]=m[3]; p[13]=m[7]; p[14]=m[11]; p[15]=m[15]; }
    c->eax = o; ret_std(c, 8);
}
static void imp_D3DXMatrixMultiply(XCtx *c) {
    u32 o = arg_i(c, 0), ap = arg_i(c, 1), bp = arg_i(c, 2);
    if (o && ap && bp) {
        float *p = fm4(o), *a = fm4(ap), *b = fm4(bp), t[16];
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                t[i*4+j] = a[i*4+0]*b[0*4+j] + a[i*4+1]*b[1*4+j] + a[i*4+2]*b[2*4+j] + a[i*4+3]*b[3*4+j];
        memcpy(p, t, sizeof t);
    }
    c->eax = o; ret_std(c, 12);
}
static void imp_D3DXMatrixInverse(XCtx *c) {
    u32 o = arg_i(c, 0), dp = arg_i(c, 1), mp = arg_i(c, 2);
    double det = 0.0;
    if (mp) {
        const float *m = fm4(mp);
        double inv[16];
        inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
        inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
        inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
        inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
        inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
        inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
        inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
        inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
        inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
        inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
        inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
        inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
        inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
        inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
        inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
        inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
        det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
        if (dp) *(float *)(xrc_mem + dp) = (float)det;
        if (o && det != 0.0) { float *p = fm4(o); for (int i = 0; i < 16; i++) p[i] = (float)(inv[i] / det); }
    }
    c->eax = o; ret_std(c, 12);
}
static void imp_D3DXMatrixRotationAxis(XCtx *c) {
    u32 o = arg_i(c, 0), ap = arg_i(c, 1);
    float a = *(float *)(xrc_mem + c->esp + 4 + 8);
    if (o && ap) {
        float *p = fm4(o), *v = fv3(ap);
        float len = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
        float x = len ? v[0]/len : 0, y = len ? v[1]/len : 0, z = len ? v[2]/len : 0;
        float s = sinf(a), co = cosf(a), t = 1.0f - co;
        mat_identity(p);
        p[0] = t*x*x + co;   p[1] = t*x*y + s*z;  p[2] = t*x*z - s*y;
        p[4] = t*x*y - s*z;  p[5] = t*y*y + co;   p[6] = t*y*z + s*x;
        p[8] = t*x*z + s*y;  p[9] = t*y*z - s*x;  p[10] = t*z*z + co;
    }
    c->eax = o; ret_std(c, 12);
}
static void imp_D3DXMatrixRotationQuaternion(XCtx *c) {
    u32 o = arg_i(c, 0), qp = arg_i(c, 1);
    if (o && qp) {
        float *q = fm4(qp), *p = fm4(o);
        float x = q[0], y = q[1], z = q[2], w = q[3];
        float xx = x*x, yy = y*y, zz = z*z, xy = x*y, xz = x*z, yz = y*z, wx = w*x, wy = w*y, wz = w*z;
        mat_identity(p);
        p[0] = 1.0f - 2.0f*(yy + zz); p[1] = 2.0f*(xy + wz);       p[2] = 2.0f*(xz - wy);
        p[4] = 2.0f*(xy - wz);        p[5] = 1.0f - 2.0f*(xx + zz); p[6] = 2.0f*(yz + wx);
        p[8] = 2.0f*(xz + wy);        p[9] = 2.0f*(yz - wx);        p[10] = 1.0f - 2.0f*(xx + yy);
    }
    c->eax = o; ret_std(c, 8);
}
static void imp_D3DXQuaternionMultiply(XCtx *c) {
    u32 o = arg_i(c, 0), a = arg_i(c, 1), b = arg_i(c, 2);
    if (o && a && b) {
        float *p = fm4(o), *q = fm4(a), *r = fm4(b);
        float x = q[3]*r[0] + q[0]*r[3] + q[1]*r[2] - q[2]*r[1];
        float y = q[3]*r[1] - q[0]*r[2] + q[1]*r[3] + q[2]*r[0];
        float z = q[3]*r[2] + q[0]*r[1] - q[1]*r[0] + q[2]*r[3];
        float w = q[3]*r[3] - q[0]*r[0] - q[1]*r[1] - q[2]*r[2];
        p[0] = x; p[1] = y; p[2] = z; p[3] = w;
    }
    c->eax = o; ret_std(c, 12);
}
static void imp_D3DXQuaternionNormalize(XCtx *c) {
    u32 o = arg_i(c, 0), qp = arg_i(c, 1);
    if (o && qp) {
        float *p = fm4(o), *q = fm4(qp);
        float len = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
        if (len > 0.0f) { p[0] = q[0]/len; p[1] = q[1]/len; p[2] = q[2]/len; p[3] = q[3]/len; }
        else { p[0] = p[1] = p[2] = 0.0f; p[3] = 1.0f; }
    }
    c->eax = o; ret_std(c, 8);
}
static void imp_D3DXQuaternionRotationAxis(XCtx *c) {
    u32 o = arg_i(c, 0), ap = arg_i(c, 1);
    float a = *(float *)(xrc_mem + c->esp + 4 + 8);
    if (o && ap) {
        float *p = fm4(o), *v = fv3(ap);
        float len = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
        float s = sinf(a * 0.5f);
        if (len == 0.0f) len = 1.0f;
        p[0] = v[0]/len*s; p[1] = v[1]/len*s; p[2] = v[2]/len*s; p[3] = cosf(a * 0.5f);
    }
    c->eax = o; ret_std(c, 12);
}
static void imp_D3DXQuaternionSlerp(XCtx *c) {
    u32 o = arg_i(c, 0), ap = arg_i(c, 1), bp = arg_i(c, 2);
    float t = *(float *)(xrc_mem + c->esp + 4 + 12);
    if (o && ap && bp) {
        float *p = fm4(o), *a = fm4(ap), *b = fm4(bp);
        double ax = a[0], ay = a[1], az = a[2], aw = a[3];
        double bx = b[0], by = b[1], bz = b[2], bw = b[3];
        double dot = ax*bx + ay*by + az*bz + aw*bw;
        if (dot < 0.0) { bx = -bx; by = -by; bz = -bz; bw = -bw; dot = -dot; }
        double s0, s1;
        if (dot > 0.9995) { s0 = 1.0 - t; s1 = t; }
        else { double th = acos(dot), sn = sin(th); s0 = sin((1.0 - t) * th) / sn; s1 = sin(t * th) / sn; }
        p[0] = (float)(ax*s0 + bx*s1); p[1] = (float)(ay*s0 + by*s1);
        p[2] = (float)(az*s0 + bz*s1); p[3] = (float)(aw*s0 + bw*s1);
    }
    c->eax = o; ret_std(c, 16);
}

typedef struct { const char *name; void (*fn)(XCtx *); } ImpEntry;

static const ImpEntry imp_table[] = {
    {"KERNEL32.dll!GetSystemTimeAsFileTime", imp_GetSystemTimeAsFileTime},
    {"KERNEL32.dll!GetCurrentProcessId", imp_GetCurrentProcessId},
    {"KERNEL32.dll!GetCurrentThreadId", imp_GetCurrentThreadId},
    {"KERNEL32.dll!IsDebuggerPresent", imp_IsDebuggerPresent},
    {"KERNEL32.dll!GetCurrentThread", imp_GetCurrentThread},
    {"KERNEL32.dll!TerminateProcess", imp_TerminateProcess},
    {"KERNEL32.dll!GetExitCodeProcess", imp_GetExitCodeProcess},
    {"KERNEL32.dll!SetErrorMode", imp_SetErrorMode},
    {"KERNEL32.dll!GetSystemDirectoryA", imp_GetSystemDirectoryA},
    {"KERNEL32.dll!GetWindowsDirectoryA", imp_GetWindowsDirectoryA},
    {"KERNEL32.dll!GetDriveTypeA", imp_GetDriveTypeA},
    {"KERNEL32.dll!GetVolumeInformationA", imp_GetVolumeInformationA},
    {"KERNEL32.dll!SetCurrentDirectoryA", imp_SetCurrentDirectoryA},
    {"KERNEL32.dll!GetCurrentDirectoryA", imp_GetCurrentDirectoryA},
    {"KERNEL32.dll!CreateDirectoryA", imp_CreateDirectoryA},
    {"KERNEL32.dll!CreateFileA", imp_CreateFileA},
    {"KERNEL32.dll!ReadFile", imp_ReadFile},
    {"KERNEL32.dll!WriteFile", imp_WriteFile},
    {"KERNEL32.dll!SetFilePointer", imp_SetFilePointer},
    {"KERNEL32.dll!GetFileSize", imp_GetFileSize},
    {"KERNEL32.dll!GetFileType", imp_GetFileType},
    {"KERNEL32.dll!FlushFileBuffers", imp_FlushFileBuffers},
    {"KERNEL32.dll!MoveFileA", imp_MoveFileA},
    {"KERNEL32.dll!GetFileAttributesA", imp_GetFileAttributesA},
    {"KERNEL32.dll!DeleteFileA", imp_DeleteFileA},
    {"KERNEL32.dll!GetTickCount", imp_GetTickCount},
    {"KERNEL32.dll!QueryPerformanceCounter", imp_QueryPerformanceCounter},
    {"KERNEL32.dll!GetVersion", imp_GetVersion},
    {"KERNEL32.dll!IsProcessorFeaturePresent", imp_IsProcessorFeaturePresent},
    {"KERNEL32.dll!GetStartupInfoA", imp_GetStartupInfoA},
    {"KERNEL32.dll!GetStartupInfoW", imp_GetStartupInfoW},
    {"KERNEL32.dll!GetCommandLineA", imp_GetCommandLineA},
    {"KERNEL32.dll!GetCommandLineW", imp_GetCommandLineW},
    {"KERNEL32.dll!GetEnvironmentStringsW", imp_GetEnvironmentStringsW},
    {"KERNEL32.dll!FreeEnvironmentStringsW", imp_FreeEnvironmentStringsW},
    {"KERNEL32.dll!GetModuleHandleA", imp_GetModuleHandleA},
    {"KERNEL32.dll!GetModuleHandleW", imp_GetModuleHandleW},
    {"KERNEL32.dll!GetProcAddress", imp_GetProcAddress},
    {"KERNEL32.dll!GetLastError", imp_GetLastError},
    {"KERNEL32.dll!SetLastError", imp_SetLastError},
    {"KERNEL32.dll!VirtualAlloc", imp_VirtualAlloc},
    {"KERNEL32.dll!VirtualFree", imp_VirtualFree},
    {"KERNEL32.dll!VirtualProtect", imp_VirtualProtect},
    {"KERNEL32.dll!VirtualQuery", imp_VirtualQuery},
    {"KERNEL32.dll!HeapCreate", imp_HeapCreate},
    {"KERNEL32.dll!HeapDestroy", imp_HeapDestroy},
    {"KERNEL32.dll!HeapAlloc", imp_HeapAlloc},
    {"KERNEL32.dll!HeapFree", imp_HeapFree},
    {"KERNEL32.dll!HeapReAlloc", imp_HeapReAlloc},
    {"KERNEL32.dll!HeapSize", imp_HeapSize},
    {"KERNEL32.dll!InitializeCriticalSectionAndSpinCount", imp_InitializeCriticalSectionAndSpinCount},
    {"KERNEL32.dll!InitializeCriticalSection", imp_InitializeCriticalSection},
    {"KERNEL32.dll!EnterCriticalSection", imp_EnterCriticalSection},
    {"KERNEL32.dll!LeaveCriticalSection", imp_LeaveCriticalSection},
    {"KERNEL32.dll!DeleteCriticalSection", imp_DeleteCriticalSection},
    {"KERNEL32.dll!Sleep", imp_Sleep},
    {"KERNEL32.dll!SetCriticalSectionSpinCount", imp_SetCriticalSectionSpinCount},
    {"d3d9.dll!Direct3DCreate9Ex", imp_Direct3DCreate9Ex},
    {"DINPUT8.dll!DirectInput8Create", imp_DirectInput8Create},
    {"d3dx9_43.dll!D3DXCreateTexture", imp_D3DXCreateTexture},
    {"d3dx9_43.dll!D3DXCreateCubeTexture", imp_D3DXCreateCubeTexture},
    {"d3dx9_43.dll!D3DXCreateTextureFromFileInMemoryEx", imp_D3DXCreateTextureFromFileInMemoryEx},
    {"d3dx9_43.dll!D3DXCreateCubeTextureFromFileInMemoryEx", imp_D3DXCreateCubeTextureFromFileInMemoryEx},    {"d3dx9_43.dll!D3DXCompileShader", imp_D3DXCompileShader},
    {"d3dx9_43.dll!D3DXGetShaderConstantTable", imp_D3DXGetShaderConstantTable},
    {"d3dx9_43.dll!D3DXFloat32To16Array", imp_D3DXFloat32To16Array},
    {"d3dx9_43.dll!D3DXVec3TransformNormal", imp_D3DXVec3TransformNormal},
    {"d3dx9_43.dll!D3DXVec3TransformCoord", imp_D3DXVec3TransformCoord},
    {"d3dx9_43.dll!D3DXVec3Normalize", imp_D3DXVec3Normalize},
    {"d3dx9_43.dll!D3DXVec3Project", imp_D3DXVec3Project},
    {"d3dx9_43.dll!D3DXMatrixIdentity", imp_D3DXMatrixIdentity},
    {"d3dx9_43.dll!D3DXMatrixTranslation", imp_D3DXMatrixTranslation},
    {"d3dx9_43.dll!D3DXMatrixScaling", imp_D3DXMatrixScaling},
    {"d3dx9_43.dll!D3DXMatrixRotationX", imp_D3DXMatrixRotationX},
    {"d3dx9_43.dll!D3DXMatrixRotationY", imp_D3DXMatrixRotationY},
    {"d3dx9_43.dll!D3DXMatrixRotationZ", imp_D3DXMatrixRotationZ},
    {"d3dx9_43.dll!D3DXMatrixRotationAxis", imp_D3DXMatrixRotationAxis},
    {"d3dx9_43.dll!D3DXMatrixRotationQuaternion", imp_D3DXMatrixRotationQuaternion},
    {"d3dx9_43.dll!D3DXMatrixTranspose", imp_D3DXMatrixTranspose},
    {"d3dx9_43.dll!D3DXMatrixMultiply", imp_D3DXMatrixMultiply},
    {"d3dx9_43.dll!D3DXMatrixInverse", imp_D3DXMatrixInverse},
    {"d3dx9_43.dll!D3DXQuaternionMultiply", imp_D3DXQuaternionMultiply},
    {"d3dx9_43.dll!D3DXQuaternionNormalize", imp_D3DXQuaternionNormalize},
    {"d3dx9_43.dll!D3DXQuaternionRotationAxis", imp_D3DXQuaternionRotationAxis},
    {"d3dx9_43.dll!D3DXQuaternionSlerp", imp_D3DXQuaternionSlerp},
    {"ADVAPI32.dll!RegOpenKeyExA", imp_RegOpenKeyExA},
    {"ADVAPI32.dll!RegCreateKeyExA", imp_RegCreateKeyExA},
    {"ADVAPI32.dll!RegQueryValueExA", imp_RegQueryValueExA},
    {"XINPUT1_3.dll!#2", imp_XInputGetState},
    {"XINPUT1_3.dll!#3", imp_XInputSetState},
    {"d3d9.dll!D3DPERF_BeginEvent", imp_D3DPERF_BeginEvent},
    {"d3d9.dll!D3DPERF_EndEvent", imp_D3DPERF_EndEvent},
    {"d3d9.dll!D3DPERF_SetMarker", imp_D3DPERF_SetMarker},
    {"ole32.dll!CoInitializeEx", imp_CoInitializeEx},
    {"ole32.dll!CoInitialize", imp_CoInitialize},
    {"ole32.dll!OleInitialize", imp_OleInitialize},
    {"ole32.dll!CoUninitialize", imp_CoUninitialize},
    {"ole32.dll!CoCreateInstance", imp_CoCreateInstance},
    {"ole32.dll!CoTaskMemAlloc", imp_CoTaskMemAlloc},
    {"ole32.dll!CoTaskMemFree", imp_CoTaskMemFree},
    {"USER32.dll!SetWindowPos", imp_SetWindowPos},
    {"USER32.dll!ShowWindow", imp_ShowWindow},
    {"USER32.dll!UpdateWindow", imp_UpdateWindow},
    {"USER32.dll!CreateWindowExA", imp_CreateWindowExA},
    {"USER32.dll!RegisterClassExA", imp_RegisterClassExA},
    {"USER32.dll!GetDC", imp_GetDC},
    {"USER32.dll!GetMonitorInfoA", imp_GetMonitorInfoA},
    {"USER32.dll!ReleaseDC", imp_ReleaseDC},
    {"USER32.dll!SetWindowLongA", imp_SetWindowLongA},
    {"USER32.dll!GetWindowLongA", imp_GetWindowLongA},
    {"USER32.dll!SetWindowTextA", imp_SetWindowTextA},
    {"USER32.dll!PeekMessageA", imp_PeekMessageA},
    {"USER32.dll!TranslateMessage", imp_TranslateMessage},
    {"USER32.dll!DispatchMessageA", imp_DispatchMessageA},
    {"USER32.dll!PostQuitMessage", imp_PostQuitMessage},
    {"USER32.dll!LoadCursorA", imp_LoadCursorA},
    {"USER32.dll!SetCursor", imp_SetCursor},
    {"USER32.dll!ShowCursor", imp_ShowCursor},
    {"SHELL32.dll!SHGetSpecialFolderPathA", imp_SHGetSpecialFolderPathA},
    {"KERNEL32.dll!FindFirstFileA", imp_FindFirstFileA},
    {"KERNEL32.dll!FindNextFileA", imp_FindNextFileA},
    {"KERNEL32.dll!FindClose", imp_FindClose},
    {"KERNEL32.dll!OpenThread", imp_OpenThread},
    {"KERNEL32.dll!SetThreadPriorityBoost", imp_SetThreadPriorityBoost},
    {"KERNEL32.dll!SetThreadPriority", imp_SetThreadPriority},
    {"KERNEL32.dll!GetThreadPriority", imp_GetThreadPriority},
    {"KERNEL32.dll!GetProcessAffinityMask", imp_GetProcessAffinityMask},
    {"KERNEL32.dll!SetThreadAffinityMask", imp_SetThreadAffinityMask},
    {"KERNEL32.dll!CloseHandle", imp_CloseHandle},
    {"KERNEL32.dll!GetExitCodeThread", imp_GetExitCodeThread},
    {"KERNEL32.dll!ResumeThread", imp_ResumeThread},
    {"KERNEL32.dll!CreateSemaphoreA", imp_CreateSemaphoreA},
    {"KERNEL32.dll!ReleaseSemaphore", imp_ReleaseSemaphore},
    {"KERNEL32.dll!WaitForSingleObject", imp_WaitForSingleObject},
    {"KERNEL32.dll!CreateEventA", imp_CreateEventA},
    {"KERNEL32.dll!SetEvent", imp_SetEvent},
    {"KERNEL32.dll!ResetEvent", imp_ResetEvent},
    {"KERNEL32.dll!WaitForMultipleObjects", imp_WaitForMultipleObjects},
    {"WINMM.dll!timeBeginPeriod", imp_timeBeginPeriod},
    {"WINMM.dll!timeEndPeriod", imp_timeEndPeriod},
    {"WINMM.dll!timeGetTime", imp_timeGetTime},
    {"USER32.dll!AdjustWindowRect", imp_AdjustWindowRect},
    {"USER32.dll!LoadCursorFromFileA", imp_LoadCursorFromFileA},
    {"USER32.dll!ClipCursor", imp_ClipCursor},
    {"USER32.dll!GetCursorPos", imp_GetCursorPos},
    {"USER32.dll!SetCursorPos", imp_SetCursorPos},
    {"USER32.dll!ClientToScreen", imp_ClientToScreen},
    {"USER32.dll!ScreenToClient", imp_ScreenToClient},
    {"USER32.dll!GetWindowTextA", imp_GetWindowTextA},
    {"USER32.dll!GetKeyNameTextW", imp_GetKeyNameTextW},
    {"USER32.dll!GetKeyNameTextA", imp_GetKeyNameTextA},
    {"USER32.dll!LoadIconA", imp_LoadIconA},
    {"USER32.dll!UnregisterClassA", imp_UnregisterClassA},
    {"USER32.dll!SetClassLongA", imp_SetClassLongA},
    {"USER32.dll!SendMessageA", imp_SendMessageA},
    {"USER32.dll!DefWindowProcA", imp_DefWindowProcA},
    {"USER32.dll!GetFocus", imp_GetFocus},
    {"USER32.dll!SetForegroundWindow", imp_SetForegroundWindow},
    {"USER32.dll!GetActiveWindow", imp_GetActiveWindow},
    {"USER32.dll!IsIconic", imp_IsIconic},
    {"USER32.dll!SetActiveWindow", imp_SetActiveWindow},
    {"USER32.dll!DestroyWindow", imp_DestroyWindow},
    {"USER32.dll!FindWindowA", imp_FindWindowA},
    {"USER32.dll!GetWindowRect", imp_GetWindowRect},
    {"USER32.dll!GetClientRect", imp_GetClientRect},
    {"USER32.dll!GetSystemMetrics", imp_GetSystemMetrics},
    {"KERNEL32.dll!SetUnhandledExceptionFilter", imp_SetUnhandledExceptionFilter},
    {"KERNEL32.dll!RaiseException", imp_RaiseException},
    {"KERNEL32.dll!UnhandledExceptionFilter", imp_UnhandledExceptionFilter},
    {"KERNEL32.dll!InterlockedIncrement", imp_InterlockedIncrement},
    {"KERNEL32.dll!InterlockedDecrement", imp_InterlockedDecrement},
    {"KERNEL32.dll!InterlockedExchange", imp_InterlockedExchange},
    {"KERNEL32.dll!InterlockedCompareExchange", imp_InterlockedCompareExchange},
    {"KERNEL32.dll!InterlockedExchangeAdd", imp_InterlockedExchangeAdd},
    {"KERNEL32.dll!OutputDebugStringA", imp_OutputDebugStringA},
    {"KERNEL32.dll!HeapSetInformation", imp_HeapSetInformation},
    {"KERNEL32.dll!GetProcessHeap", imp_GetProcessHeap},
    {"KERNEL32.dll!GetCurrentProcess", imp_GetCurrentProcess},
    {"KERNEL32.dll!GetSystemInfo", imp_GetSystemInfo},
    {"KERNEL32.dll!GetSystemTime", imp_GetSystemTime},
    {"KERNEL32.dll!GetLocalTime", imp_GetLocalTime},
    {"KERNEL32.dll!QueryPerformanceFrequency", imp_QueryPerformanceFrequency},
    {"KERNEL32.dll!GetACP", imp_GetACP},
    {"KERNEL32.dll!GetOEMCP", imp_GetOEMCP},
    {"KERNEL32.dll!GetCPInfo", imp_GetCPInfo},
    {"KERNEL32.dll!GetLocaleInfoA", imp_GetLocaleInfoA},
    {"KERNEL32.dll!GetLocaleInfoW", imp_GetLocaleInfoW},
    {"KERNEL32.dll!LCMapStringW", imp_LCMapStringW},
    {"KERNEL32.dll!GetStringTypeW", imp_GetStringTypeW},
    {"KERNEL32.dll!GetTimeZoneInformation", imp_GetTimeZoneInformation},
    {"KERNEL32.dll!EncodePointer", imp_EncodePointer},
    {"KERNEL32.dll!DecodePointer", imp_DecodePointer},
    {"KERNEL32.dll!GetModuleFileNameA", imp_GetModuleFileNameA},
    {"KERNEL32.dll!MultiByteToWideChar", imp_MultiByteToWideChar},
    {"KERNEL32.dll!WideCharToMultiByte", imp_WideCharToMultiByte},
    {"KERNEL32.dll!TlsAlloc", imp_TlsAlloc},
    {"KERNEL32.dll!TlsFree", imp_TlsFree},
    {"KERNEL32.dll!TlsSetValue", imp_TlsSetValue},
    {"KERNEL32.dll!TlsGetValue", imp_TlsGetValue},
    {"steam_api.dll!SteamAPI_RegisterCallback", imp_SteamAPI_RegisterCallback},
    {"steam_api.dll!SteamAPI_UnregisterCallback", imp_SteamAPI_UnregisterCallback},
    {"steam_api.dll!SteamAPI_RegisterCallResult", imp_SteamAPI_RegisterCallResult},
    {"steam_api.dll!SteamAPI_UnregisterCallResult", imp_SteamAPI_UnregisterCallResult},
    {"steam_api.dll!SteamAPI_RunCallbacks", imp_SteamAPI_RunCallbacks},
    {"steam_api.dll!SteamAPI_Init", imp_SteamAPI_Init},
    {"steam_api.dll!SteamAPI_Shutdown", imp_SteamAPI_Shutdown},
    {"steam_api.dll!SteamAPI_GetHSteamPipe", imp_SteamAPI_GetHSteamPipe},
    {"steam_api.dll!SteamAPI_GetHSteamUser", imp_SteamAPI_GetHSteamUser},
    {"steam_api.dll!SteamAPI_RestartAppIfNecessary", imp_SteamAPI_RestartAppIfNecessary},
    {"steam_api.dll!SteamInternal_CreateInterface", imp_SteamInternal_CreateInterface},
    {"MSVCR100.dll!malloc", imp_malloc},
    {"MSVCR100.dll!exit", imp_exit},
    {"MSVCR100.dll!sprintf_s", imp_sprintf_s},
    {"MSVCR100.dll!vsprintf_s", imp_vsprintf_s},
    {"MSVCR100.dll!vswprintf_s", imp_vswprintf_s},
    {"MSVCR100.dll!__set_app_type", imp___set_app_type},
    {"MSVCR100.dll!__setusermatherr", imp___setusermatherr},
    {"MSVCR100.dll!_set_fmode", imp__set_fmode},
    {"MSVCR100.dll!_set_new_mode", imp__set_new_mode},
    {"MSVCR100.dll!_set_error_mode", imp__set_error_mode},
    {"MSVCR100.dll!__p__fmode", imp___p__fmode},
    {"MSVCR100.dll!__p__commode", imp___p__commode},
    {"MSVCR100.dll!_lock", imp__lock},
    {"MSVCR100.dll!_unlock", imp__unlock},
    {"MSVCR100.dll!_amsg_exit", imp__amsg_exit},
    {"MSVCR100.dll!_cexit", imp__cexit},
    {"MSVCR100.dll!__getmainargs", imp___getmainargs},
    {"MSVCR100.dll!_controlfp_s", imp__controlfp_s},
    {"MSVCR100.dll!_controlfp", imp__controlfp},
    {"MSVCR100.dll!strftime", imp_strftime},
    {"MSVCR100.dll!wcstombs", imp_wcstombs},
    {"MSVCR100.dll!_gmtime64_s", imp__gmtime64_s},
    {"MSVCR100.dll!_localtime64_s", imp__localtime64_s},
    {"MSVCR100.dll!_time64", imp__time64},
    {"MSVCR100.dll!_onexit", imp__onexit},
    {"MSVCR100.dll!_atexit", imp__atexit},
    {"MSVCR100.dll!_splitpath_s", imp__splitpath_s},
    {"MSVCP100.dll!?_Orphan_all@_Container_base0@std@@QAEXXZ", imp_msvcp_orphan_all},
    {"MSVCR100.dll!pow", imp_pow},
    {"MSVCR100.dll!atan2", imp_atan2},
    {"MSVCR100.dll!sin", imp_sin},
    {"MSVCR100.dll!cos", imp_cos},
    {"MSVCR100.dll!tan", imp_tan},
    {"MSVCR100.dll!acos", imp_acos},
    {"MSVCR100.dll!log", imp_log},
    {"MSVCR100.dll!log10", imp_log10},
    {"MSVCR100.dll!exp", imp_exp},
    {"MSVCR100.dll!sqrt", imp_sqrt},
    {"MSVCR100.dll!ceil", imp_ceil},
    {"MSVCR100.dll!_CIpow", imp_CIpow},
    {"MSVCR100.dll!_CIcos", imp_CIcos},
    {"MSVCR100.dll!_CIfmod", imp_CIfmod},
    {"MSVCR100.dll!__libm_sse2_sinf", imp_libm_sinf},
    {"MSVCR100.dll!__libm_sse2_cosf", imp_libm_cosf},
    {"MSVCR100.dll!__libm_sse2_tanf", imp_libm_tanf},
    {"MSVCR100.dll!__libm_sse2_asinf", imp_libm_asinf},
    {"MSVCR100.dll!__libm_sse2_acosf", imp_libm_acosf},
    {"MSVCR100.dll!__libm_sse2_log10f", imp_libm_log10f},
    {"MSVCR100.dll!__libm_sse2_powf", imp_libm_powf},
    {"MSVCR100.dll!__libm_sse2_cos", imp_libm_cos},
    {"MSVCR100.dll!__libm_sse2_pow", imp_libm_pow},
    {"MSVCR100.dll!__libm_sse2_atan2", imp_libm_atan2},
    {"MSVCR100.dll!_beginthreadex", imp__beginthreadex},
    {"MSVCR100.dll!_beginthread", imp__beginthread},
    {"MSVCR100.dll!_endthreadex", imp__endthreadex},
    {"MSVCR100.dll!_endthread", imp__endthread},
    {"MSVCR100.dll!wcscpy_s", imp_wcscpy_s},
    {"MSVCR100.dll!wcsncpy_s", imp_wcsncpy_s},
    {"MSVCR100.dll!wcscat_s", imp_wcscat_s},
    {"MSVCR100.dll!wcslen", imp_wcslen},
    {"MSVCR100.dll!wcscmp", imp_wcscmp},
    {"MSVCR100.dll!wcsncmp", imp_wcsncmp},
    {"MSVCR100.dll!wcschr", imp_wcschr},
    {"MSVCR100.dll!strcpy_s", imp_strcpy_s},
    {"MSVCR100.dll!strncpy_s", imp_strncpy_s},
    {"MSVCR100.dll!_strlwr_s", imp__strlwr_s},
    {"MSVCR100.dll!strcat_s", imp_strcat_s},
    {"MSVCR100.dll!strncat_s", imp_strncat_s},
    {"MSVCR100.dll!memcpy_s", imp_memcpy_s},
    {"MSVCR100.dll!atoi", imp_atoi},
    {"MSVCR100.dll!strtol", imp_strtol},
    {"MSVCR100.dll!strstr", imp_strstr},
    {"MSVCR100.dll!strrchr", imp_strrchr},
    {"MSVCR100.dll!memchr", imp_memchr},
    {"MSVCR100.dll!strpbrk", imp_strpbrk},
    {"MSVCR100.dll!strtok", imp_strtok},
    {"MSVCR100.dll!strtod", imp_strtod},
    {"MSVCR100.dll!strtoul", imp_strtoul},
    {"MSVCR100.dll!_strtoi64", imp__strtoi64},
    {"MSVCR100.dll!getenv", imp_getenv},
    {"MSVCR100.dll!srand", imp_srand},
    {"MSVCR100.dll!rand", imp_rand},
    {"MSVCR100.dll!div", imp_div},
    {"MSVCR100.dll!ldiv", imp_ldiv},
    {"MSVCR100.dll!isalpha", imp_isalpha},
    {"MSVCR100.dll!isdigit", imp_isdigit},
    {"MSVCR100.dll!isalnum", imp_isalnum},
    {"MSVCR100.dll!isupper", imp_isupper},
    {"MSVCR100.dll!islower", imp_islower},
    {"MSVCR100.dll!isprint", imp_isprint},
    {"MSVCR100.dll!isgraph", imp_isgraph},
    {"MSVCR100.dll!isspace", imp_isspace},
    {"MSVCR100.dll!isxdigit", imp_isxdigit},
    {"MSVCR100.dll!__iob_func", imp__iob_func},
    {"KERNEL32.dll!lstrlenA", imp_lstrlenA},
    {"KERNEL32.dll!GlobalAlloc", imp_GlobalAlloc},
    {"KERNEL32.dll!GlobalFree", imp_GlobalFree},
    {"KERNEL32.dll!GlobalSize", imp_GlobalSize},
    {"KERNEL32.dll!GetStdHandle", imp_GetStdHandle},
    {"KERNEL32.dll!ExpandEnvironmentStringsA", imp_ExpandEnvironmentStringsA},
    {"KERNEL32.dll!LoadLibraryA", imp_LoadLibraryA},
    {"KERNEL32.dll!LoadLibraryExA", imp_LoadLibraryExA},
    {"KERNEL32.dll!FreeLibrary", imp_FreeLibrary},
    {"KERNEL32.dll!SuspendThread", imp_SuspendThread},
    {"KERNEL32.dll!TerminateThread", imp_TerminateThread},
    {"KERNEL32.dll!SleepEx", imp_SleepEx},
    {"KERNEL32.dll!SetEndOfFile", imp_SetEndOfFile},
    {"KERNEL32.dll!FormatMessageA", imp_FormatMessageA},
    {"KERNEL32.dll!PeekNamedPipe", imp_PeekNamedPipe},
    {"MSVCR100.dll!_stricmp", imp__stricmp},
    {"MSVCR100.dll!_strnicmp", imp__strnicmp},
    {"MSVCR100.dll!toupper", imp_toupper},
    {"MSVCR100.dll!tolower", imp_tolower},    {"MSVCR100.dll!_snprintf", imp__snprintf},
    {"MSVCR100.dll!sprintf", imp_sprintf},
    {"MSVCR100.dll!_initterm_e", imp__initterm_e},
    {"MSVCR100.dll!_initterm", imp__initterm},    {"MSVCR100.dll!calloc", imp_calloc},
    {"MSVCR100.dll!free", imp_free},
    {"MSVCR100.dll!realloc", imp_realloc},
    {"MSVCR100.dll!memset", imp_memset},
    {"MSVCR100.dll!memcpy", imp_memcpy},
    {"MSVCR100.dll!memmove", imp_memmove},
    {"MSVCR100.dll!memcmp", imp_memcmp},
    {"MSVCR100.dll!strlen", imp_strlen},
    {"MSVCR100.dll!strcmp", imp_strcmp},
    {"MSVCR100.dll!strcpy", imp_strcpy},
    {"MSVCR100.dll!strncpy", imp_strncpy},
    {"MSVCR100.dll!strncmp", imp_strncmp},
    {"MSVCR100.dll!strchr", imp_strchr},
    {"MSVCR100.dll!_ismbblead", imp__ismbblead},
    {"MSVCR100.dll!_ismbbtrail", imp__ismbbtrail},
    {"MSVCR100.dll!_ismbcdigit", imp__ismbcdigit},
    {"MSVCR100.dll!_ismbcalnum", imp__ismbcalnum},
    {"MSVCR100.dll!_ismbcspace", imp__ismbcspace},
    {"MSVCR100.dll!_ismbclegal", imp__ismbclegal},
    {"MSVCR100.dll!setlocale", imp_setlocale},
    {"MSVCR100.dll!_setlocale", imp__setlocale},
    {"MSVCR100.dll!_configthreadlocale", imp__configthreadlocale},
    {"MSVCR100.dll!_getpid", imp__getpid},
};

static void (*lookup_import(const char *name))(XCtx *) {
    for (unsigned i = 0; i < sizeof imp_table / sizeof imp_table[0]; i++) {
        if (strcmp(imp_table[i].name, name) == 0) return imp_table[i].fn;
    }

    /* The C++ standard library is deliberately *not* matched here yet: these
     * objects are polymorphic, their vtables arrive as data imports from
     * msvcp100.dll, and zeroing the object (the obvious stub) destroys the
     * dispatch the game then performs. The layout extracted from the DLL is in
     * docs/msvcp-vtables.md; until the vtables are synthesised, let the run
     * stop on the name. */
    (void)imp_ios_ctor;
    return 0;
}


/* ---- hand-written replacements ----
 * xrc can leave a function untranslated and let the runtime supply it. Logging
 * is the first candidate: building the game's std::ostream needs MSVC's whole
 * iostream object model, and nothing else in startup depends on the log. */
/* Window-class registration, supplied natively. The host window already exists
 * with the runtime's own class; the game only needs its side effect: the
 * module handle the class was registered with, at 0x05BB961C. */
static void manual_register_class(XCtx *c) {
    *(u32 *)(xrc_mem + 0x05bb961cu) = 0x00400000u;
    c->eax = 1;
    c->eip = *(u32 *)(xrc_mem + c->esp);
    c->esp += 4;
}
/* Time init, supplied natively: xrc inlined 0x00C78090 into its caller and the
 * inlined copy left an argument on the guest stack. The globals are the ones
 * the decompilation names: 0x05BCFC08 (done), 0x05BCFC00 (frequency),
 * 0x05BCFBF8 (counter). */
static void manual_time_init(XCtx *c) {
    if (*(u32 *)(xrc_mem + 0x05bcfc08u)) {
        c->eax = 0;
    } else {
        LARGE_INTEGER freq, now;
        timeBeginPeriod(1);
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&now);
        *(u32 *)(xrc_mem + 0x05bcfc08u) = 1;
        *(u64 *)(xrc_mem + 0x05bcfc00u) = (u64)freq.QuadPart;
        *(u64 *)(xrc_mem + 0x05bcfbf8u) = (u64)now.QuadPart;
        c->eax = 1;
    }
    c->eip = *(u32 *)(xrc_mem + c->esp);
    c->esp += 4;
}
static void manual_ok(XCtx *c) {
    c->eax = 1;
    c->eip = *(u32 *)(xrc_mem + c->esp);
    c->esp += 4;
}

static void manual_skip_log(XCtx *c) {
    c->eip = *(u32 *)(xrc_mem + c->esp);
    c->esp += 4;
}

/* __ftol2_sse: pop x87 st(0), truncate to int, return it in eax. VC9 emits this
 * for every float-to-int conversion and Ghidra never made it a function, so the
 * call arrived at the dispatcher with nothing to run. The call sites marshal the
 * x87 value into fa[0]. */
static void manual_ftol2(XCtx *c) {
    c->eax = (u32)(s32)c->fa[0];
    c->eip = *(u32 *)(xrc_mem + c->esp);
    c->esp += 4;
}

/* The same helper's slow path, called directly where the compiler emits the
 * full int64 conversion: the result comes back in edx:eax. */
static void manual_ftol2_64(XCtx *c) {
    s64 v = (s64)c->fa[0];
    c->eax = (u32)v;
    c->edx = (u32)((u64)v >> 32);
    c->eip = *(u32 *)(xrc_mem + c->esp);
    c->esp += 4;
}

static const struct { u32 addr; void (*fn)(XCtx *); const char *why; } manual_fns[] = {
    {0x00413750u, manual_skip_log, "logging setup (std::ostream) skipped"},
    {0x00c77fd0u, manual_ok, "Steam init replaced: no Steamworks yet"},
    {0x00c78090u, manual_time_init, "time init supplied natively"},
    {0x00c57040u, manual_register_class, "window class registration supplied natively"},
    {0x00d77e30u, manual_ftol2, "__ftol2: x87 st(0) -> int, a compiler helper Ghidra never promoted"},
    {0x00d77e66u, manual_ftol2_64, "__ftol2 slow path: x87 st(0) -> int64 in edx:eax"},
};
static unsigned trace_n;
static int trace_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("XRC_TRACE") != 0;
    return on;
}

/* Every dispatch records (target, esp). A stack drift shows up as a jump in the
 * esp column, and the target that caused it is named on the same line. */
static struct { u32 t, esp, ea; } g_etrace[8192];
static unsigned g_en;
void xrc_dispatch(XCtx *c, u32 t) {
    if (g_pending_resume) {
        HANDLE h = g_pending_resume;
        g_pending_resume = 0;
        ResumeThread(h);
    }
    if (g_main_ctx && c == (XCtx *)g_main_ctx) g_main_hist[g_main_hi++ % 32] = t;
    {
        static int fl = -1; static u32 last_bc, last_c0;
        if (fl < 0) fl = getenv("XRC_WATCH") != 0;
        if (fl) {
            u32 bc = *(u32 *)(xrc_mem + 0x5bea8bc), c0 = *(u32 *)(xrc_mem + 0x5bea8c0);
            if (bc != last_bc || c0 != last_c0) {
                fprintf(stderr, "runtime: flags bc %u->%u c0 %u->%u at %08x (ret %08x, thread %08x)\n",
                        last_bc, bc, last_c0, c0, t, *(u32 *)(xrc_mem + c->esp),
                        g_self_thread ? g_self_thread->start : 0);
                last_bc = bc; last_c0 = c0;
            }
        }
    }
    if (g_self_thread) {
        g_self_thread->last_t = t; g_self_thread->last_esp = c->esp;
        /* a short trace of the XAudio2 worker, so a startup check that fails
         * names itself instead of leaving the main thread waiting forever */
        if (getenv("XRC_WATCH") && g_self_thread->start == 0xc7bb20u && g_self_thread->trace_n < 120) {
            const char *nm = "?";
            if (t >= IMP_BASE && t < IMP_BASE + IMP_MAX * IMP_STRIDE) {
                unsigned k = (t - IMP_BASE) / IMP_STRIDE;
                if (k < imp_count) nm = imp_name[k];
            }
            fprintf(stderr, "runtime:   audio %3u call %08x %s (ret %08x)\n",
                    g_self_thread->trace_n, t, nm, *(u32 *)(xrc_mem + c->esp));
            g_self_thread->trace_n++;
        }
    }
    g_etrace[g_en % 8192].t = t; g_etrace[g_en % 8192].esp = c->esp; g_etrace[g_en % 8192].ea = *(u32 *)(xrc_mem + c->esp); g_en++;
    if (trace_on() && trace_n < 20000) {
        if (t >= IMP_BASE && t < IMP_BASE + IMP_MAX * IMP_STRIDE) { unsigned i = (t - IMP_BASE) / IMP_STRIDE; fprintf(stderr, "  [%u] import %s <- eip %08x\n", trace_n, i < imp_count ? imp_name[i] : "?", c->eip); } else fprintf(stderr, "  [%u] call %08x from %08x (esp %08x)\n", trace_n, t, *(u32 *)(xrc_mem + c->esp), c->esp);
        trace_n++;
    }
    if (t >= VTB_BASE && t < VTB_BASE + VTB_MAX * VTB_STRIDE) {
        unsigned i = (t - VTB_BASE) / VTB_STRIDE;
        if (i < vtb_n && vtb_fn[i]) { g_vtb_i = i; vtb_fn[i](c); return; }
    }

    if (t == 0x0049e870u) {
        fprintf(stderr, "runtime: WinMain enter (esp %08x)\n", c->esp);
        XFn wf = translation_of(t);
        if (wf) wf(c);
        fprintf(stderr, "runtime: WinMain returned, eax %08x\n", c->eax);
        return;
    }

    for (unsigned i = 0; i < sizeof manual_fns / sizeof manual_fns[0]; i++) {
        if (manual_fns[i].addr == t) {
            static u32 once;
            if (!once || getenv("XRC_TRACE")) fprintf(stderr, "runtime: %s (%08x)\n", manual_fns[i].why, t);
            once = 1;
            manual_fns[i].fn(c);
            return;
        }
    }

    XFn f = translation_of(t);
    if (f) { f(c); return; }

    /* An import thunk that Ghidra never promoted to a function: the bytes are
     * `jmp dword ptr [iat]`, so the call is really a call to the import bound in
     * that slot. */
    if (*(u8 *)(xrc_mem + t) == 0xff && *(u8 *)(xrc_mem + t + 1) == 0x25) {
        u32 iat = *(u32 *)(xrc_mem + t + 2);
        u32 v = iat ? *(u32 *)(xrc_mem + iat) : 0;
        if (v >= IMP_BASE && v < IMP_BASE + IMP_MAX * IMP_STRIDE) t = v;
    }

    if (t >= IMP_BASE && t < IMP_BASE + IMP_MAX * IMP_STRIDE) {
        unsigned i = (t - IMP_BASE) / IMP_STRIDE;
        if (i < imp_count && imp_fn[i]) {
            /* XRC_STACKGUARD=1: an import that writes past the arguments the
             * guest pushed corrupts its caller's frame, and the damage only
             * shows up later as a return to nonsense. Snapshot the words above
             * the return address and name the handler that changes them. */
            static int guard = -1;
            if (guard < 0) guard = getenv("XRC_STACKGUARD") ? 1 : 0;
            u32 sp = c->esp, snap[10];
            if (guard) for (int k = 0; k < 10; k++) snap[k] = *(u32 *)(xrc_mem + sp + 4 + 4 * k);
            imp_fn[i](c);
            if (guard) {
                for (int k = 0; k < 10; k++) {
                    u32 now = *(u32 *)(xrc_mem + sp + 4 + 4 * k);
                    if (now != snap[k]) {
                        fprintf(stderr, "runtime: %s overwrote caller frame: word %d at %08x %08x -> %08x (ret %08x)\n",
                                imp_name[i], k, sp + 4 + 4 * k, snap[k], now, *(u32 *)(xrc_mem + sp));
                        fflush(stderr);
                        fatal_exit(8);
                    }
                }
            }
            imp_ring[imp_ring_n % 4096].idx = i; imp_ring[imp_ring_n % 4096].ret = c->eax; imp_ring_n++;
            if (i < IMP_MAX) imp_hist[i]++;
            if (!imp_seen[i]) { imp_seen[i] = 1; imp_first[imp_nfirst++] = i; }
            if (g_self_thread) {
                g_self_thread->imp_h16[g_self_thread->imp_n16++ % 16] = i;
            }
            return;
        }
        if (i < imp_count) {
            fprintf(stderr, "runtime: import not implemented: %s (eip %08x)\n", imp_name[i], c->eip);
        } else {
            fprintf(stderr, "runtime: import slot %u out of range (eip %08x)\n", i, c->eip);
        }
        fflush(stderr);
        ExitProcess(3);
    }

    fprintf(stderr, "runtime: a call to %08x: no function there (eip %08x, esp %08x, return %08x)\n", t, c->eip, c->esp, *(u32 *)(xrc_mem + c->esp));
        { u32 obj = c->esi, vt = *(u32 *)(xrc_mem + obj); fprintf(stderr, "  object %08x vtable %08x: %08x %08x %08x %08x %08x %08x\n", obj, vt, *(u32 *)(xrc_mem + vt), *(u32 *)(xrc_mem + vt + 4), *(u32 *)(xrc_mem + vt + 8), *(u32 *)(xrc_mem + vt + 12), *(u32 *)(xrc_mem + vt + 16), *(u32 *)(xrc_mem + vt + 20)); }
    /* eip is only the last address a callee returned to, so name the calls that
     * actually ran instead of guessing: the entry's `ea` is the return address
     * pushed for it, which is the call site's own address + 5 or so. */
    { unsigned shown = 0;
      fprintf(stderr, "runtime: main-thread dispatch trace:\n");
      for (unsigned i = g_en; i-- > 0 && shown < 16; ) {
          u32 e = g_etrace[i % 8192].esp;
          if (e < 0x00e00000u || e >= 0x00f00000u) continue;
          fprintf(stderr, "runtime:   target %08x esp %08x return %08x\n",
                  g_etrace[i % 8192].t, e, g_etrace[i % 8192].ea);
          shown++;
      }
    }
    dump_startup();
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

void xrc_bad_return(XCtx *c, u32 t) {
    fprintf(stderr, "runtime: call to %08x returned to %08x, expected %08x (esp %08x)\n", t, c->eip, *(u32 *)(xrc_mem + c->esp), c->esp);
    /* The usual cause is an import whose pop count does not match its calling
     * convention, so name the imports that ran last. */
    /* The caller is what we need: walk up the guest stack for words that look
     * like code, which are the enclosing frames' return addresses. */
    {
        /* only the main thread's stack range: the trace is global and a worker
         * thread's hot loop otherwise fills it */
        fprintf(stderr, "runtime: main-thread dispatch trace:\n");
        unsigned shown = 0;
        for (unsigned i = g_en; i-- > 0 && shown < 24; ) {
            u32 e = g_etrace[i % 8192].esp;
            if (e < 0x00e00000u || e >= 0x00f00000u) continue;
            fprintf(stderr, "runtime:   %08x esp %08x from %08x\n",
                    g_etrace[i % 8192].t, e, g_etrace[i % 8192].ea);
            shown++;
        }
    }
    fprintf(stderr, "runtime: stack:\n");
    { u32 sp = c->esp; int shown = 0;
      for (int i = 0; i < 64 && shown < 8; i++, sp += 4) {
          u32 v = *(u32 *)(xrc_mem + sp);
          if (v >= 0x00401000u && v < 0x00d9b900u) { fprintf(stderr, "runtime:   %08x: %08x\n", sp, v); shown++; }
      } }
    /* Snapshot the count: imp_ring_n is live, and other guest threads keep
     * incrementing it, so a loop against it never terminates. That is what made
     * every recent "hang" a hang. */
    unsigned top = imp_ring_n;
    unsigned have = top < 12u ? top : 12u;
    fprintf(stderr, "runtime: last imports before that:\n");
    for (unsigned i = top - have; i < top; i++)
        fprintf(stderr, "runtime:   %s -> %08x\n", imp_name[imp_ring[i % 4096].idx], imp_ring[i % 4096].ret);
    fatal_exit(4);
}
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
    fatal_exit(4);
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
        /* Section VirtualAddress is an RVA; the game addresses everything as
         * image base + RVA, so the copy belongs there too. Without the base,
         * .rdata lands 4 MB below where every reference points and the CRT's
         * initialiser table reads as zero. */
        memcpy(xrc_mem + base + va, d + rawptr, rawsize < vsize ? rawsize : vsize);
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
                imp_fn[imp_count] = lookup_import(imp_name[imp_count]);
                imp_count++;
            }
        }
    }
    return entry;
}

/* A host fault in a 32/64 boundary layer is usually a bad pointer that a
 * guest could never produce, so name the faulting address and module. */
static LONG WINAPI fault_filter(EXCEPTION_POINTERS *ep) {
    void *a = ep->ExceptionRecord->ExceptionAddress;
    char path[MAX_PATH] = "";
    HMODULE m = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m))
        GetModuleFileNameA(m, path, sizeof path);
    /* ExceptionInformation[1] is the address that was accessed: this is what
     * separates "null base" from "truncated host pointer". */
    if (ep->ExceptionRecord->NumberParameters > 1)
        fprintf(stderr, "runtime: fault touched %p\n", (void *)ep->ExceptionRecord->ExceptionInformation[1]);
    fprintf(stderr, "runtime: fault %08x at %p in %s (base %p, rva %08llx)\n", (unsigned)ep->ExceptionRecord->ExceptionCode, a,
            path[0] ? path : "?", (void *)m, (unsigned long long)((uintptr_t)a - (uintptr_t)m));
    CONTEXT *ctx = ep->ContextRecord;
    if (ctx) {
        fprintf(stderr, "runtime:   rax %p rbx %p rcx %p rdx %p\n", (void *)ctx->Rax, (void *)ctx->Rbx, (void *)ctx->Rcx, (void *)ctx->Rdx);
        fprintf(stderr, "runtime:   rsi %p rdi %p rsp %p rbp %p\n", (void *)ctx->Rsi, (void *)ctx->Rdi, (void *)ctx->Rsp, (void *)ctx->Rbp);
        fprintf(stderr, "runtime:   r8 %p r9 %p r10 %p r11 %p r12 %p r13 %p r14 %p r15 %p\n",
                (void *)ctx->R8, (void *)ctx->R9, (void *)ctx->R10, (void *)ctx->R11,
                (void *)ctx->R12, (void *)ctx->R13, (void *)ctx->R14, (void *)ctx->R15);
    }
    void *frames[20];
    USHORT nf = CaptureStackBackTrace(1, 20, frames, 0);
    for (USHORT i = 0; i < nf; i++) {
        HMODULE m2 = 0;
        char p2[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &m2))
            GetModuleFileNameA(m2, p2, sizeof p2);
        const char *base = strrchr(p2, 92);
        fprintf(stderr, "runtime:   #%u %s+%llx\n", i, base ? base + 1 : p2,
                (unsigned long long)((uintptr_t)frames[i] - (uintptr_t)m2));
    }
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char **argv) {
    AddVectoredExceptionHandler(1, fault_filter);
    {
        char self[MAX_PATH] = "", dir[MAX_PATH];
        if (GetModuleFileNameA(0, self, sizeof self)) {
            char *slash = strrchr(self, '\\');
            if (slash) *slash = 0;
            snprintf(dir, sizeof dir, "%s\\dxvk\\logs", self);
            CreateDirectoryA(dir, 0);
            if (!getenv("DXVK_LOG_PATH")) SetEnvironmentVariableA("DXVK_LOG_PATH", dir);
            snprintf(dir, sizeof dir, "%s\\dxvk\\cache", self);
            CreateDirectoryA(dir, 0);
            if (!getenv("DXVK_STATE_CACHE_PATH")) SetEnvironmentVariableA("DXVK_STATE_CACHE_PATH", dir);
        }
        if (!getenv("DXVK_LOG_LEVEL")) SetEnvironmentVariableA("DXVK_LOG_LEVEL", "info");
    }
    if (argc < 2) {
        fprintf(stderr, "usage: %s <unmodified Bayonetta.exe>\n", argv[0]);
        return 2;
    }

    /* The path the guest sees as its own: the executable it was asked to run,
     * resolved. Every directory the game derives comes from this. */
    {
        char full[1024];
        DWORD n = GetFullPathNameA(argv[1], sizeof full, full, 0);
        if (n && n < sizeof full) memcpy(g_exe_path, full, n + 1);
        else snprintf(g_exe_path, sizeof g_exe_path, "%s", argv[1]);
        /* save root: work/save next to this executable, plus the Bayonetta
         * subdirectory the game appends on its own. Derived from our own module,
         * never from the guest exe path: the install is read-only. */
        char dir[1024] = "";
        char self[1024];
        DWORD sn = GetModuleFileNameA(0, self, sizeof self);
        if (sn) {
            snprintf(dir, sizeof dir, "%s", self);
            char *slash = strrchr(dir, '\\');
            if (slash) *slash = 0; else dir[0] = 0;
        }
        snprintf(g_save_root, sizeof g_save_root, "%s\\save", dir);
        CreateDirectoryA(g_save_root, 0);
        char sub[MAX_PATH];
        snprintf(sub, sizeof sub, "%s\\Bayonetta", g_save_root);
        CreateDirectoryA(sub, 0);
        fprintf(stderr, "runtime: save root %s\n", g_save_root);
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
    InitializeCriticalSection(&g_heap_lock);
    InitializeCriticalSection(&g_cs_lock);
    InitializeCriticalSection(&g_gcs_meta);
    setup_teb();
    build_fn_index();
    build_vtables();
    build_d3d_vtables();
    fprintf(stderr, "runtime: %u imports bound, entry %08x\n", imp_count, entry);

    /* Guest copies of the command line and environment. */
    {
        const char *cmd = "BayonettaRecomp.exe";
        u32 n = (u32)strlen(cmd) + 1;
        g_cmd_a = (u32)((u8 *)galloc(n) - xrc_mem);
        memcpy(xrc_mem + g_cmd_a, cmd, n);
        g_cmd_w = (u32)((u8 *)galloc(2 * n) - xrc_mem);
        for (u32 i = 0; i < n; i++) ((u16 *)(xrc_mem + g_cmd_w))[i] = (u16)cmd[i];
        g_env_w = (u32)((u8 *)galloc(8) - xrc_mem);
        memset(xrc_mem + g_env_w, 0, 8);
    }

    static XCtx c;
    memset(&c, 0, sizeof c);
    g_main_tid = GetCurrentThreadId();
    c.esp = 0x00f00000u;
    *(u32 *)(((u8 *)(unsigned long long)XRC_FIXED_BASE) + c.esp) = 0; /* return address: nothing has it */
    c.fcw = 0x37f;
    c.mxcsr = 0x1f80;
    c.eflags_sys = 0x202;

    XFn f = translation_of(entry);
    if (!f) die("no translation of the entry point %08x", entry);
    if (getenv("XRC_WATCH") || getenv("XRC_POOL")) CreateThread(0, 0, watchdog, 0, 0, 0);
    g_main_ctx = &c;
    if (getenv("XRC_STUBINFO")) {
        unsigned i = (0xfe000370u - VTB_BASE) / VTB_STRIDE;
        fprintf(stderr, "runtime: stub 0xfe000370 = index %u, handler %s\n", i,
                vtb_fn[i] == vtb_iface2 ? "iface2 (pops 12)" :
                vtb_fn[i] == vtb_iface3 ? "iface3 (pops 16)" :
                vtb_fn[i] == vtb_zero0 ? "zero0 (pops 4)" : "other");
        fprintf(stderr, "runtime: vtable bases: streambuf %u ios %u user %u iface %u client %u\n",
                (unsigned)((*(u32 *)(xrc_mem + g_vt_streambuf) - VTB_BASE) / VTB_STRIDE),
                (unsigned)((*(u32 *)(xrc_mem + g_vt_ios) - VTB_BASE) / VTB_STRIDE),
                (unsigned)((*(u32 *)(xrc_mem + *(u32 *)(xrc_mem + g_steam_user)) - VTB_BASE) / VTB_STRIDE),
                (unsigned)((*(u32 *)(xrc_mem + *(u32 *)(xrc_mem + g_fake_iface)) - VTB_BASE) / VTB_STRIDE),
                (unsigned)((*(u32 *)(xrc_mem + *(u32 *)(xrc_mem + g_steam_client)) - VTB_BASE) / VTB_STRIDE));
    }
    if (getenv("XRC_IMPNAMES")) for (unsigned i = 236; i < 248 && i < imp_count; i++) fprintf(stderr, "runtime: imp[%u] = %s\n", i, imp_name[i]);
    fprintf(stderr, "step: calling entry\
"); fflush(stderr);
    f(&c);

    fprintf(stderr, "runtime: the entry returned to %08x\n", c.eip);
    return 0;
}