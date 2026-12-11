/* xrc_rt.h - the runtime side of XRC's interface.
 *
 * xrc_table.c and every generated page include xrc.h; xrc_table.c also includes
 * this header for the dispatch types, and the generated pages rely on the
 * macros defined here.
 */
#ifndef XRC_RT_H
#define XRC_RT_H

#include "xrc.h"

typedef struct XrcFn { u32 addr; XFn fn; } XrcFn;                 /* a translation: guest address -> xf_<addr> */
typedef struct XrcOverride { u32 addr; const char *why; } XrcOverride; /* a function not translated, and why */
typedef struct XrcRange { u32 addr, len; } XrcRange;              /* a data range the table's hash covers */

extern const XrcFn xrc_fns[];
extern const unsigned xrc_nfns;
extern const XrcOverride xrc_overrides[];
extern const unsigned xrc_noverrides;
extern const unsigned xrc_entry;

/* XRC_DWRAP(addr, stack_bytes): present on a function whose body is reached
 * through its xd_ wrapper instead of directly. This runtime runs the body
 * directly, so it is empty. Turning it into a stack switch is a later step, and
 * only needed for guest threads that switch stacks mid-call. */
#ifndef XRC_DWRAP
#define XRC_DWRAP(addr, n)
#endif

/* XRC_UNL: "unlikely" hint on the slow path of a copy run. XRC_COPYN copies
 * bytes at once (the destination is known not to overlap the source there);
 * xrc_copy_dw copies dwords one by one, in the original order. */
#define XRC_UNL(x) (x)
#define XRC_COPYN(d, s, n) __builtin_memcpy(XM + (u32)(d), XM + (u32)(s), (n))

static inline void xrc_copy_dw(u32 d, u32 s, u32 n) {
    for (u32 i = 0; i < n; i++) {
        u32 v = M32(s + 4u * i);
        M32(d + 4u * i) = v;
    }
}

/* The "_S" call variants carry the callee's xmm mask (XRC_XMASK). This runtime
 * does not track xmm liveness across calls, so the mask is ignored and they are
 * the plain variants. */
#define XCALLMDS(t, fn, mask) XCALLMD(t, fn)
#define XCALLMDKS(t, fn, m, mask) XCALLMDK(t, fn, m)
#define XCALLMRDKS(t, fn, m, mask) XCALLMD(t, fn)
#define XCALLXMDS(t, kin, kout, fn, mask) XCALLXMD(t, kin, kout, fn)
#define XCALLXMDKS(t, kin, kout, fn, m, mask) XCALLXMDK(t, kin, kout, fn, m)

/* The "_D" variants mark a function body that the dispatcher normally reaches
 * through a stack-switching wrapper (dabi). This runtime runs the body
 * directly, so they are the ordinary macros. */
#define XRC_PROLOGUE_D XRC_PROLOGUE
#define XRC_RETURN_D(n) XRC_RETURN(n)
#define XRC_RETURNXD(n) XRC_RETURNX(n)

/* a debug marker a hand-instrumented page can call (see docs/state.md) */
void xrc_mark(int n);
void xrc_probe(u32 a);
void xrc_ret(u32 v);

#endif
