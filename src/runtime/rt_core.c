/* Guest memory, the exe loader, the guest heap and call dispatch. */
#include "rt.h"
#include <stdarg.h>
#include <pthread.h>
#include <unistd.h>
#include "host.h"
#ifdef __SWITCH__
#include <switch.h>
#include <netinet/in.h>  /* __nxlink_host */
#endif

/* ---- register file and runtime globals the generated code links against ---- */
#ifndef RECOMP_MMX_DEFINED  /* recomp_types.h only declares it for generated code */
#define RECOMP_MMX_DEFINED
typedef union RecompMmx { int8_t b[8]; uint8_t ub[8]; int16_t w[4]; uint16_t uw[4];
                          int32_t d[2]; uint32_t ud[2]; uint64_t q; } RecompMmx;
#endif
ptrdiff_t g_xbox_mem_offset;
uint32_t g_xbox_code_lo, g_xbox_code_hi;
int g_force_return;
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
RECOMP_TLS uint32_t g_fs_base, g_seh_ebp;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top, g_fp_cmp, g_df;
RECOMP_TLS uint16_t g_fp_control_word = 0x027F, g_fp_cc;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7;
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;
volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE];
volatile uint32_t g_icall_trace_idx;
volatile uint64_t g_icall_count;

int rt_trace;
char rt_game_dir[512] = ".";

#ifdef __SWITCH__
/* Off unless launched by nxlink or asked for with log=1 in sh4.ini: writing sh4.log costs an SD card write
 * per line (crashes still go to sh4-crash.log). */
static int log_on;
#endif

void rt_log(const char *fmt, ...) {
#ifdef __SWITCH__
    if (!log_on) return;
#endif
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
#if defined(__SWITCH__) || defined(__PS3__)
    static FILE *log;  /* 真机无控制台输出：在游戏目录写入 sh4.log 便于排查问题 */
    static int log_tried;
    if (!log_tried) {
        log_tried = 1;
#ifdef __PS3__
        log = fopen("/dev_hdd0/game/SH4PS3001/USRDIR/sh4.log", "w");
        if (!log) log = fopen("sh4.log", "w");
#else
        log = fopen("sh4.log", "w");
#endif
    }
    if (log) {
        va_start(ap, fmt);
        vfprintf(log, fmt, ap);
        va_end(ap);
        fputc('\n', log);
        fflush(log);
    }
#endif
}

static void dump_icall_trace(FILE *f) {
    fprintf(f, "last indirect calls:");
    for (int i = 0; i < ICALL_TRACE_SIZE; i++)
        fprintf(f, " %08X", g_icall_trace[(g_icall_trace_idx + i) & (ICALL_TRACE_SIZE - 1)]);
    fprintf(f, "\nregs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X esp=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp);
}

/* Guest return addresses on the guest stack: the nearest thing to a guest backtrace. */
static void dump_guest_stack(FILE *f) {
    if (!g_esp) return;
    fprintf(f, "guest stack code addresses:");
    for (uint32_t a = g_esp, n = 0; n < 24 && a < g_esp + 0x2000; a += 4) {
        uint32_t v = MEM32(a);
        if (v >= g_xbox_code_lo && v < g_xbox_code_hi) { fprintf(f, " %08X", v); n++; }
    }
    fputc('\n', f);
}

/* Where this thread is, guest and host side: for hangs (SH4_DUMP_AFTER) and fatal errors. */
void rt_dump_thread(void) {
    dump_icall_trace(stderr);
    dump_guest_stack(stderr);
    host_backtrace(2);
}

/* Fatal errors go to stderr and to sh4-crash.log in the game folder (the Switch has no console). */
_Noreturn void rt_fatal(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    FILE *log = fopen("sh4-crash.log", "a");  /* appends to what an exception handler wrote first */
    FILE *outs[2] = {stderr, log};
    for (int i = 0; i < 2 && outs[i]; i++) {
        fprintf(outs[i], "FATAL: %s\n", msg);
        dump_icall_trace(outs[i]);
        dump_guest_stack(outs[i]);
        fflush(outs[i]);
        host_backtrace(fileno(outs[i]));
    }
    if (log) fclose(log);
    _exit(1);
}

static void on_crash(uintptr_t a) {
    uintptr_t base = (uintptr_t)g_xbox_mem_offset;
    if (a >= base && a - base < 0x100000000ull) rt_fatal("crash at guest address %08X", (uint32_t)(a - base));
    rt_fatal("crash at host address %p", (void *)a);
}

/* ---- guest address space: one 4 GB arena, guest VA = offset into it ---- */
#define GUEST_LOW_GUARD 0x10000u     /* null pointer reads fault */
#ifdef __PS3__
extern uint32_t g_ps3_heap_hi;
extern uint32_t g_ps3_heap_split;
#define HEAP_LO 0x10000000u
#define HEAP_HI g_ps3_heap_hi  /* 动态探测到的 PS3 最大可用访客堆上限 */
#else
#define HEAP_LO 0x10000000u
#define HEAP_HI 0xF0000000u
#endif
#define HOSTFN_BASE 0xFE000000u      /* synthetic call targets, never dereferenced */
#define HOSTFN_STRIDE 16u

/* Only the exe image and the heap are backed; anything else the guest touches faults, on Linux
 * as on the Switch. */
static void arena_init(void) { g_xbox_mem_offset = (ptrdiff_t)host_arena_reserve(); }
static uint32_t image_lo, image_hi;  /* the loaded exe */

#ifdef __PS3__
/* ---- PS3 compact coalescing allocator (16-byte aligned, 1 MB quarantine) ----
 * Replaces the power-of-two + 64 MB quarantine allocator so guest heap fits comfortably in 256 MB XDR RAM. */
typedef struct Ps3Blk {
    uint32_t size;   /* total block size in bytes, bit 0 = used */
    uint32_t prev;   /* previous physical block size (0 if first) */
    uint32_t magic;  /* BLOCK_MAGIC when live */
    uint32_t req;    /* requested payload size */
} Ps3Blk;
#define BLOCK_MAGIC 0x53483248u
#define BLK_USED 1u
#define BLK_SIZE(b) ((b)->size & ~15u)
#define BLK_IS_USED(b) ((b)->size & BLK_USED)

static uint32_t heap_top = HEAP_LO, heap_committed = HEAP_LO;
static uint32_t heap_used_bytes;
static uint32_t last_blk_va;
#define HEAP_COMMIT_STEP (1u << 20)
static pthread_mutex_t heap_mx = PTHREAD_MUTEX_INITIALIZER;

/* Simple singly-linked free list of free blocks (stored in payload[0..3]). */
static uint32_t free_list_head;
#define FREE_NEXT(va) (*(uint32_t *)((uint8_t *)GPTR(va) + sizeof(Ps3Blk)))

#define QUARANTINE_BYTES (1u << 20)
#define QUARANTINE_SLOTS 256
static uint32_t quarantine[QUARANTINE_SLOTS], q_head, q_count, q_bytes;

static void ps3_free_list_remove(uint32_t blk) {
    uint32_t prev = 0, cur = free_list_head;
    while (cur) {
        if (cur == blk) {
            if (prev) FREE_NEXT(prev) = FREE_NEXT(cur);
            else free_list_head = FREE_NEXT(cur);
            return;
        }
        prev = cur;
        cur = FREE_NEXT(cur);
    }
}

static void release_block(uint32_t blk) {
    Ps3Blk *b = GPTR(blk);
    uint32_t sz = BLK_SIZE(b);
    b->size = sz;  /* mark free */
    heap_used_bytes -= sz;

    /* Coalesce with next physical block if free. */
    if (blk + sz < heap_top) {
        Ps3Blk *nxt = GPTR(blk + sz);
        if (!BLK_IS_USED(nxt)) {
            ps3_free_list_remove(blk + sz);
            sz += BLK_SIZE(nxt);
            b->size = sz;
        }
    }
    /* Coalesce with previous physical block if free. */
    if (b->prev) {
        uint32_t pva = blk - b->prev;
        Ps3Blk *prv = GPTR(pva);
        if (!BLK_IS_USED(prv)) {
            ps3_free_list_remove(pva);
            sz += BLK_SIZE(prv);
            prv->size = sz;
            blk = pva;
            b = prv;
        }
    }
    /* If this is the final physical block in the current segment, shrink heap_top directly. */
    if (blk + sz == heap_top && !(g_ps3_heap_split && blk < g_ps3_heap_split && heap_top >= g_ps3_heap_split)) {
        heap_top = blk;
        last_blk_va = b->prev ? (blk - b->prev) : 0;
        return;
    }
    /* Update next block's prev pointer, or last_blk_va if this is the final physical block. */
    if (blk + sz < heap_top) {
        Ps3Blk *nxt = GPTR(blk + sz);
        nxt->prev = sz;
    } else {
        last_blk_va = blk;
    }
    FREE_NEXT(blk) = free_list_head;
    free_list_head = blk;
}

static void ps3_drain_quarantine(void) {
    while (q_count) {
        uint32_t old = quarantine[q_head];
        q_head = (q_head + 1) % QUARANTINE_SLOTS;
        q_count--;
        q_bytes -= BLK_SIZE((Ps3Blk *)GPTR(old));
        release_block(old);
    }
}

/* Best-fit scan on free_list_head to avoid splitting large contiguous holes for small allocations. */
static uint32_t ps3_alloc_from_freelist(uint32_t need, uint32_t size) {
    uint32_t best = 0, best_prev = 0, best_sz = 0xFFFFFFFFu;
    uint32_t prev = 0, cur = free_list_head;
    while (cur) {
        Ps3Blk *b = GPTR(cur);
        uint32_t bsz = BLK_SIZE(b);
        if (bsz >= need && bsz < best_sz) {
            best = cur;
            best_prev = prev;
            best_sz = bsz;
            if (bsz == need) break;
        }
        prev = cur;
        cur = FREE_NEXT(cur);
    }
    if (!best) return 0;
    if (best_prev) FREE_NEXT(best_prev) = FREE_NEXT(best);
    else free_list_head = FREE_NEXT(best);
    Ps3Blk *b = GPTR(best);
    if (best_sz - need >= 32u) {
        uint32_t rem_va = best + need;
        uint32_t rem_sz = best_sz - need;
        Ps3Blk *rem = GPTR(rem_va);
        rem->size = rem_sz;
        rem->prev = need;
        rem->magic = 0;
        rem->req = 0;
        if (rem_va + rem_sz < heap_top) {
            ((Ps3Blk *)GPTR(rem_va + rem_sz))->prev = rem_sz;
        } else {
            last_blk_va = rem_va;
        }
        FREE_NEXT(rem_va) = free_list_head;
        free_list_head = rem_va;
        b->size = need | BLK_USED;
        heap_used_bytes += need;
    } else {
        b->size = best_sz | BLK_USED;
        heap_used_bytes += best_sz;
    }
    b->magic = BLOCK_MAGIC;
    b->req = size;
    return best;
}

static uint32_t galloc_internal(uint32_t size, int fatal_on_oom) {
    uint32_t need = ((size + 15u) & ~15u) + (uint32_t)sizeof(Ps3Blk);
    if (need < 32u) need = 32u;
    pthread_mutex_lock(&heap_mx);

    uint32_t blk = ps3_alloc_from_freelist(need, size);
    if (blk) {
        pthread_mutex_unlock(&heap_mx);
        memset((uint8_t *)GPTR(blk) + sizeof(Ps3Blk), 0, size);
        return blk + (uint32_t)sizeof(Ps3Blk);
    }

    if (size >= (256u << 10)) rt_log("galloc(%u): heap_top=%08X (used=%u MB)", size, heap_top, heap_used_bytes >> 20);
    if (g_ps3_heap_split && heap_top < g_ps3_heap_split && (uint64_t)heap_top + need > g_ps3_heap_split) {
        uint32_t gap = g_ps3_heap_split - heap_top;
        if (gap >= (uint32_t)sizeof(Ps3Blk)) {
            Ps3Blk *pad = GPTR(heap_top);
            pad->size = gap | BLK_USED;
            pad->prev = last_blk_va ? BLK_SIZE((Ps3Blk *)GPTR(last_blk_va)) : 0;
            pad->magic = 0;
            pad->req = 0;
        }
        heap_top = g_ps3_heap_split;
        last_blk_va = 0;
    }
    if ((uint64_t)heap_top + need > HEAP_HI) {
        /* Drain quarantine and retry free list / top shrink before failing. */
        if (q_count) {
            ps3_drain_quarantine();
            blk = ps3_alloc_from_freelist(need, size);
            if (blk) {
                pthread_mutex_unlock(&heap_mx);
                memset((uint8_t *)GPTR(blk) + sizeof(Ps3Blk), 0, size);
                return blk + (uint32_t)sizeof(Ps3Blk);
            }
        }
    }
    if ((uint64_t)heap_top + need > HEAP_HI) {
        uint32_t top_snap = heap_top, used_snap = heap_used_bytes;
        pthread_mutex_unlock(&heap_mx);
        if (fatal_on_oom)
            rt_fatal("guest heap exhausted (%u bytes, top=%08X, used=%u)", size, top_snap, used_snap);
        return 0;
    }
    blk = heap_top;
    uint32_t prev_sz = 0;
    if (last_blk_va) prev_sz = BLK_SIZE((Ps3Blk *)GPTR(last_blk_va));
    heap_top += need;
    if (heap_top > heap_committed) {
        uint32_t to = (heap_top + HEAP_COMMIT_STEP - 1) & ~(HEAP_COMMIT_STEP - 1);
        if (to > HEAP_HI) to = HEAP_HI;
        host_arena_commit(heap_committed, to - heap_committed);
        heap_committed = to;
    }
    last_blk_va = blk;
    Ps3Blk *b = GPTR(blk);
    b->size = need | BLK_USED;
    b->prev = prev_sz;
    b->magic = BLOCK_MAGIC;
    b->req = size;
    heap_used_bytes += need;
    pthread_mutex_unlock(&heap_mx);
    memset((uint8_t *)b + sizeof(Ps3Blk), 0, size);
    return blk + (uint32_t)sizeof(Ps3Blk);
}

uint32_t galloc(uint32_t size) { return galloc_internal(size, 1); }
uint32_t galloc_try(uint32_t size) { return galloc_internal(size, 0); }

static Ps3Blk *hdr(uint32_t va) {
    Ps3Blk *h = GPTR(va - (uint32_t)sizeof(Ps3Blk));
    if (va < HEAP_LO || h->magic != BLOCK_MAGIC) rt_fatal("bad guest heap pointer %08X", va);
    return h;
}

void gfree(uint32_t va) {
    if (!va) return;
    Ps3Blk *h = hdr(va);
    uint32_t blk = va - (uint32_t)sizeof(Ps3Blk);
    uint32_t sz = BLK_SIZE(h);
    pthread_mutex_lock(&heap_mx);
    h->magic = 0;
    if (q_count == QUARANTINE_SLOTS || q_bytes + sz > QUARANTINE_BYTES) {
        while (q_count && (q_count == QUARANTINE_SLOTS || q_bytes + sz > QUARANTINE_BYTES)) {
            uint32_t old = quarantine[q_head];
            q_head = (q_head + 1) % QUARANTINE_SLOTS;
            q_count--;
            q_bytes -= BLK_SIZE((Ps3Blk *)GPTR(old));
            release_block(old);
        }
    }
    if (sz > QUARANTINE_BYTES) release_block(blk);
    else {
        quarantine[(q_head + q_count++) % QUARANTINE_SLOTS] = blk;
        q_bytes += sz;
    }
    pthread_mutex_unlock(&heap_mx);
}

uint32_t gsize(uint32_t va) { return hdr(va)->req; }
uint32_t rt_heap_used(void) { return heap_used_bytes; }

uint32_t grealloc(uint32_t va, uint32_t size) {
    if (!va) return galloc(size);
    Ps3Blk *h = hdr(va);
    if ((uint64_t)size + sizeof(Ps3Blk) <= BLK_SIZE(h)) {
        if (size > h->req) memset((uint8_t *)GPTR(va) + h->req, 0, size - h->req);
        h->req = size;
        return va;
    }
    uint32_t n = galloc(size);
    memcpy(GPTR(n), GPTR(va), h->req);
    gfree(va);
    return n;
}
#else
#define HEAP_LO 0x10000000u
#define HEAP_HI 0xF0000000u
#define HOSTFN_BASE 0xFE000000u      /* synthetic call targets, never dereferenced */
#define HOSTFN_STRIDE 16u

/* Only the exe image and the heap are backed; anything else the guest touches faults, on Linux
 * as on the Switch. */
static void arena_init(void) { g_xbox_mem_offset = (ptrdiff_t)host_arena_reserve(); }
static uint32_t image_lo, image_hi;  /* the loaded exe */

/* ---- guest heap ----
 * ponytail: power-of-two size classes with per-class free lists, never returned to the
 * system. Wastes up to half of each block; swap for a real allocator if Switch RAM runs out. */
typedef struct { uint32_t cls, req, magic, pad; } BlockHdr;
#define BLOCK_MAGIC 0x53483248u
static uint32_t heap_top = HEAP_LO, heap_committed = HEAP_LO, free_head[33];
#define HEAP_COMMIT_STEP (8u << 20)
static pthread_mutex_t heap_mx = PTHREAD_MUTEX_INITIALIZER;

uint32_t galloc(uint32_t size) {
    uint32_t cls = 5;
    while ((1ull << cls) < (uint64_t)size + sizeof(BlockHdr)) cls++;
    pthread_mutex_lock(&heap_mx);
    uint32_t blk = free_head[cls];
    if (blk) free_head[cls] = ((BlockHdr *)GPTR(blk))->pad;  /* the free list links through the header */
    else {
        if ((uint64_t)heap_top + (1ull << cls) > HEAP_HI) rt_fatal("guest heap exhausted (%u bytes)", size);
        blk = heap_top;
        heap_top += 1u << cls;
        if (heap_top > heap_committed) {
            uint32_t to = (heap_top + HEAP_COMMIT_STEP - 1) & ~(HEAP_COMMIT_STEP - 1);
            host_arena_commit(heap_committed, to - heap_committed);
            heap_committed = to;
        }
    }
    pthread_mutex_unlock(&heap_mx);
    BlockHdr *h = GPTR(blk);
    *h = (BlockHdr){cls, size, BLOCK_MAGIC, 0};
    memset(h + 1, 0, size);
    return blk + sizeof(BlockHdr);
}

uint32_t galloc_try(uint32_t size) { return galloc(size); }

static BlockHdr *hdr(uint32_t va) {
    BlockHdr *h = GPTR(va - sizeof(BlockHdr));
    if (va < HEAP_LO || h->magic != BLOCK_MAGIC) rt_fatal("bad guest heap pointer %08X", va);
    return h;
}

/* Freed blocks wait in a quarantine before they are reused, and their contents stay intact: the game
 * (written for Windows' heap, which does not hand a block back at once) still reads a block just after
 * freeing it, and an immediate LIFO reuse turned that into a crash at some resolutions (the screen-sized
 * image surface and the Konami logo texture share a size class at 1280x720). */
#define QUARANTINE_BYTES (64u << 20)
#define QUARANTINE_SLOTS 4096
static uint32_t quarantine[QUARANTINE_SLOTS], q_head, q_count, q_bytes;

static void release_block(uint32_t blk) {
    BlockHdr *h = GPTR(blk);
    h->pad = free_head[h->cls];
    free_head[h->cls] = blk;
}

void gfree(uint32_t va) {
    if (!va) return;
    BlockHdr *h = hdr(va);
    pthread_mutex_lock(&heap_mx);
    h->magic = 0;
    if (q_count == QUARANTINE_SLOTS || q_bytes + (1u << h->cls) > QUARANTINE_BYTES) {
        while (q_count && (q_count == QUARANTINE_SLOTS || q_bytes + (1u << h->cls) > QUARANTINE_BYTES)) {
            uint32_t old = quarantine[q_head];
            q_head = (q_head + 1) % QUARANTINE_SLOTS;
            q_count--;
            q_bytes -= 1u << ((BlockHdr *)GPTR(old))->cls;
            release_block(old);
        }
    }
    if (q_bytes + (1u << h->cls) > QUARANTINE_BYTES) release_block(va - sizeof(BlockHdr));  /* bigger than the quarantine */
    else {
        quarantine[(q_head + q_count++) % QUARANTINE_SLOTS] = va - sizeof(BlockHdr);
        q_bytes += 1u << h->cls;
    }
    pthread_mutex_unlock(&heap_mx);
}

uint32_t gsize(uint32_t va) { return hdr(va)->req; }
uint32_t rt_heap_used(void) { return heap_top - HEAP_LO; }

uint32_t grealloc(uint32_t va, uint32_t size) {
    if (!va) return galloc(size);
    BlockHdr *h = hdr(va);
    if ((uint64_t)size + sizeof(BlockHdr) <= (1ull << h->cls)) {
        if (size > h->req) memset((uint8_t *)GPTR(va) + h->req, 0, size - h->req);
        h->req = size;
        return va;
    }
    uint32_t n = galloc(size);
    memcpy(GPTR(n), GPTR(va), h->req);
    gfree(va);
    return n;
}
#endif

uint32_t gstrdup(const char *s) {
    uint32_t va = galloc(strlen(s) + 1);
    strcpy(GPTR(va), s);
    return va;
}

/* ---- host functions callable from the guest ---- */
typedef struct { const char *name; void (*fn)(void); } HostFn;
static HostFn hostfn[8192];
static uint32_t n_hostfn;

uint32_t rt_host_fn(const char *name, void (*fn)(void)) {
    if (n_hostfn == sizeof hostfn / sizeof *hostfn) rt_fatal("host function table full");
    hostfn[n_hostfn] = (HostFn){name, fn};
    return HOSTFN_BASE + HOSTFN_STRIDE * n_hostfn++;
}

uint32_t com_vtable(const ComEntry *e, int n) {
    uint32_t vt = galloc(4 * n);
    for (int i = 0; i < n; i++) MEM32_W(vt + 4 * i, rt_host_fn(e[i].name, e[i].fn));
    return vt;
}

uint32_t com_new(uint32_t vtable, uint32_t size) {
    uint32_t o = galloc(size);
    MEM32_W(o, vtable);
    return o;
}

static void trace_and_call(uint32_t i) {
    rt_log("[%x] %s(%08X, %08X, %08X, %08X) <- %08X", MEM32(g_fs_base + 0x24), hostfn[i].name,
           MEM32(g_esp + 4), MEM32(g_esp + 8), MEM32(g_esp + 12), MEM32(g_esp + 16), MEM32(g_esp));
}

/* ---- oracle snapshots (SH4_ORACLE=<hex va>[,<nth call>]): with the function built with
 * --trace-functions, its entry and exit state go to oracle_in.snap / oracle_out.snap, together with
 * what every bridged call returned in between. tools/oracle.py replays it on the original x86. ---- */
static uint32_t oracle_va, oracle_nth;
static __thread int oracle_depth, oracle_armed;
static __thread recomp_func_t oracle_pending;
static __thread FILE *oracle_calls;

static void snap_write(const char *path) {
    FILE *f = fopen(path, "wb");
    uint32_t regs[10] = {g_eax, g_ecx, g_edx, g_ebx, g_esp, g_seh_ebp, g_esi, g_edi, g_fs_base, (uint32_t)g_fp_top};
    fwrite(regs, 4, 10, f);
    fwrite(g_fp_stack, 8, 8, f);
    uint32_t ranges[3][2] = {{image_lo, image_hi}, {HEAP_LO, heap_top}, {0, 0}};
    for (int r = 0; ranges[r][1]; r++) {
        uint32_t lo = ranges[r][0], n = ranges[r][1] - lo;
        fwrite(&lo, 4, 1, f);
        fwrite(&n, 4, 1, f);
        fwrite(GPTR(lo), 1, n, f);
    }
    fclose(f);
}

/* SH4_COVER=frame (trace build): logs each function the first time it runs at or after that frame, with
 * the guest stack, to find what code an in-game event runs. SH4_COVER=-frame logs every function that runs
 * from that frame on, once, whether or not it ran before: what the game is doing in a given state. */
int rt_frame;
static int cover_from = -1, cover_all;
static uint8_t *cover;

void recomp_trace_enter(const char *name, uint32_t va) {
    (void)name;
    if (cover && va - g_xbox_code_lo < g_xbox_code_hi - g_xbox_code_lo && (!cover_all || rt_frame >= cover_from)) {
        uint32_t i = va - g_xbox_code_lo;
        if (!(cover[i >> 3] & (1 << (i & 7)))) {
            cover[i >> 3] |= 1 << (i & 7);
            if (rt_frame >= cover_from) { rt_log("cover frame %d: %08X", rt_frame, va); dump_guest_stack(stderr); }
        }
    }
    if (va != oracle_va) return;
    if (oracle_armed) { oracle_depth++; return; }
    if (oracle_nth--) return;
    rt_log("oracle: entering %08X, writing oracle_in.snap", va);
    snap_write("oracle_in.snap");
    oracle_calls = fopen("oracle_calls.txt", "w");
    oracle_armed = 1;
}

void recomp_trace_exit(const char *name, uint32_t va) {
    (void)name;
    if (va != oracle_va || !oracle_armed) return;
    if (oracle_depth) { oracle_depth--; return; }
    snap_write("oracle_out.snap");
    fclose(oracle_calls);
    rt_log("oracle: wrote oracle_out.snap, stopping");
    _exit(0);
}

void recomp_trace_esp(const char *name, const char *tag) { (void)name; (void)tag; }

static void oracle_record(void) {
    recomp_func_t fn = oracle_pending;
    uint32_t target = MEM32(g_esp);  /* the return address identifies the call site */
    fn();
    fprintf(oracle_calls, "%08X %08X %08X\n", target, g_eax, g_edx);
}

static void guest_bare_ret(void) { g_esp += 4; }
static void guest_xor_eax_ret(void) { g_eax = 0; g_esp += 4; }

/* Follow untranslated x86 jump thunks (jmp rel32 / jmp rel8) and trivial return stubs in .text. */
static recomp_func_t recomp_lookup_thunk(uint32_t va) {
    uint32_t cur = va;
    for (int hop = 0; hop < 4 && cur >= g_xbox_code_lo && cur < g_xbox_code_hi; hop++) {
        uint8_t op = MEM8(cur);
        uint32_t tgt;
        if (op == 0xE9 && cur + 5u <= g_xbox_code_hi) {
            tgt = cur + 5u + MEM32(cur + 1u);
        } else if (op == 0xEB && cur + 2u <= g_xbox_code_hi) {
            tgt = cur + 2u + (uint32_t)(int32_t)(int8_t)MEM8(cur + 1u);
        } else if (op == 0xC3) {
            return guest_bare_ret;
        } else if ((op == 0x33 || op == 0x31) && cur + 3u <= g_xbox_code_hi &&
                   MEM8(cur + 1u) == 0xC0 && MEM8(cur + 2u) == 0xC3) {
            return guest_xor_eax_ret;
        } else {
            return NULL;
        }
        recomp_func_t fn = recomp_lookup_manual(tgt);
        if (!fn) fn = recomp_lookup(tgt);
        if (fn) return fn;
        cur = tgt;
    }
    return NULL;
}

recomp_func_t recomp_lookup_kernel(uint32_t va) {
    if (va < HOSTFN_BASE) return recomp_lookup_thunk(va);
    uint32_t i = (va - HOSTFN_BASE) / HOSTFN_STRIDE;
    if (i >= n_hostfn) return NULL;
    if (!hostfn[i].fn) rt_fatal("unimplemented import %s", hostfn[i].name);
    if (rt_trace) trace_and_call(i);
    if (oracle_armed) { oracle_pending = hostfn[i].fn; return oracle_record; }
    return hostfn[i].fn;
}


recomp_func_t rt_resolve(uint32_t va) {
    recomp_func_t fn = recomp_lookup_manual(va);
    if (!fn) fn = recomp_lookup(va);
    if (!fn) fn = recomp_lookup_kernel(va);
    if (!fn) rt_fatal("no code at guest address %08X", va);
    return fn;
}

uint32_t guest_call(uint32_t va, int nargs, const uint32_t *args, int stdcall) {
    recomp_func_t fn = rt_resolve(va);
    for (int i = nargs - 1; i >= 0; i--) PUSH32(g_esp, args[i]);
    PUSH32(g_esp, 0xFFFFFFF0u);  /* return address: guest code may read it, never jumps to it */
    fn();
    if (!stdcall) g_esp += 4 * nargs;
    return g_eax;
}

/* ---- non-local jumps: each guest jmp_buf is paired with a native one taken at the setjmp call
 * site (see recomp_types.h); a guest longjmp restores registers and jumps natively. ---- */
#define JMP_SLOTS 32
static __thread struct { uint32_t buf_va; jmp_buf native; } jmp_slot[JMP_SLOTS];
static __thread int jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va) {
    for (int i = 0; i < jmp_used; i++)
        if (jmp_slot[i].buf_va == buf_va) { jmp_used = i + 1; return &jmp_slot[i].native; }
    if (jmp_used == JMP_SLOTS) jmp_used--;
    jmp_slot[jmp_used].buf_va = buf_va;
    return &jmp_slot[jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value) {
    for (int i = jmp_used - 1; i >= 0; i--) {
        if (jmp_slot[i].buf_va != buf_va) continue;
        g_ebx = MEM32(buf_va + 4);
        g_edi = MEM32(buf_va + 8);
        g_esi = MEM32(buf_va + 12);
        g_esp = MEM32(buf_va + 16) + 4;
        g_seh_ebp = g_ebp = MEM32(buf_va);
        MEM32_W(g_fs_base, MEM32(buf_va + 24));  /* SEH chain as it was at setjmp */
        jmp_used = i + 1;
        longjmp(jmp_slot[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* -DRECOMP_ABI_CHECK: a call that came back with ebx/esi/edi changed or esp unpopped. */
void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0, uint32_t edi0, uint32_t esp0) {
    static uint32_t seen[256];
    for (int i = 0; i < 256; i++) {
        if (seen[i] == va) return;
        if (!seen[i]) { seen[i] = va; break; }
    }
    rt_log("ABI: call to %08X changed ebx %08X->%08X esi %08X->%08X edi %08X->%08X esp %08X->%08X",
           va, ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
}

void recomp_icall_fail_log(uint32_t va) { rt_fatal("indirect call to untranslated address %08X", va); }
void recomp_icall_not_code_log(uint32_t va) { rt_fatal("indirect call to non-code address %08X", va); }

void recomp_unimpl(const char *text, uint32_t va) {
    static int n;
    if (n++ < 64) rt_log("unimplemented instruction %s at %08X", text, va);
}

/* The guest sees a Pentium III without MMX/SSE/3DNow!, so it takes its plain x87 paths. */
void recomp_cpuid(void) {
    uint32_t leaf = g_eax;
    g_eax = g_ebx = g_ecx = g_edx = 0;
    if (leaf == 0) { g_eax = 1; g_ebx = 0x756E6547; g_edx = 0x49656E69; g_ecx = 0x6C65746E; }  /* GenuineIntel */
    else if (leaf == 1) { g_eax = 0x683; g_edx = 0x1 | 0x10 | 0x100 | 0x8000; }            /* FPU TSC CX8 CMOV */
    else if (leaf == 0x80000000u) g_eax = 0x80000000u;                                       /* no extended leaves */
}

/* ---- loading sh4.exe at its own addresses ---- */
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

extern const Bridge __start_game_bridges[], __stop_game_bridges[];

static recomp_func_t find_bridge(const char *name) {
    for (const Bridge *b = __start_game_bridges; b < __stop_game_bridges; b++)
        if (!strcmp(b->name, name)) return b->fn;
    return NULL;
}

static uint32_t load_exe(const char *path) {
    char full[1024];
    snprintf(full, sizeof full, "%s/%s", rt_game_dir, path);
    FILE *f = fopen(full, "rb");
    if (!f) rt_fatal("cannot open %s", full);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    uint8_t *d = malloc(n);
    if (!d) rt_fatal("OOM loading %s (%ld bytes)", path, n);
    fseek(f, 0, SEEK_SET);
    if (fread(d, 1, n, f) != (size_t)n) rt_fatal("cannot read %s", path);
    fclose(f);

    const uint8_t *pe = d + rd32(d + 0x3C), *opt = pe + 24;
    uint32_t base = rd32(opt + 28), entry = base + rd32(opt + 16);
    image_lo = base;
    image_hi = base + rd32(opt + 56);  /* SizeOfImage */
    host_arena_commit(base, image_hi - base);
    memcpy(GPTR(base), d, 0x1000);  /* PE headers: the CRT checks its own MZ/PE signature */
    unsigned nsec = pe[6] | pe[7] << 8;
    const uint8_t *sec = opt + (pe[20] | pe[21] << 8);
    for (unsigned i = 0; i < nsec; i++, sec += 40) {
        uint32_t vs = rd32(sec + 8), va = base + rd32(sec + 12), rs = rd32(sec + 16), ro = rd32(sec + 20);
        memcpy(GPTR(va), d + ro, rs < vs ? rs : vs);
        if (!memcmp(sec, ".text", 6)) { g_xbox_code_lo = va; g_xbox_code_hi = va + vs; }
    }
    free(d);

    /* Point every IAT slot at its bridge. */
    unsigned missing = 0;
    for (uint32_t desc = base + MEM32(base + MEM32(base + 0x3C) + 24 + 104); MEM32(desc + 12); desc += 20) {
        const char *dll = GSTR(base + MEM32(desc + 12));
        uint32_t ilt = base + (MEM32(desc) ? MEM32(desc) : MEM32(desc + 16)), iat = base + MEM32(desc + 16);
        for (; MEM32(ilt); ilt += 4, iat += 4) {
            uint32_t e = MEM32(ilt);
            char name[128];
            if (e & 0x80000000u) snprintf(name, sizeof name, "%.*s#%u", (int)strcspn(dll, "."), dll, e & 0xFFFF);
            else snprintf(name, sizeof name, "%s", GSTR(base + e + 2));
            recomp_func_t fn = find_bridge(name);
            if (!fn) { missing++; if (rt_trace) rt_log("no bridge for %s!%s", dll, name); }
            MEM32_W(iat, rt_host_fn(strdup(name), fn));
        }
    }
    rt_log("loaded %s: entry %08X, %u imports without a bridge", path, entry, missing);
    return entry;
}

extern void xbe_entry_point(void);
void game_init(void);  /* src/game/sh4.c */

/* sh4.ini in the game folder: resolution=WxH (default 1280x720), cores=1 to keep the guest threads on one
 * core, trace=1 to log every bridged call, log=1 to write sh4.log on the Switch. */
uint32_t rt_res_w = 1280, rt_res_h = 720;
static void read_ini(void) {
    char inipath[1024];
    snprintf(inipath, sizeof inipath, "%s/sh4.ini", rt_game_dir);
    FILE *ini = fopen(inipath, "r");
    char line[128];
    unsigned a, b, cores = 3;
    while (ini && fgets(line, sizeof line, ini)) {
        if (sscanf(line, " resolution = %ux%u", &a, &b) == 2 && a >= 320 && b >= 240 && a <= 1920 && b <= 1440)
            rt_res_w = a, rt_res_h = b;
        if (sscanf(line, " cores = %u", &a) == 1) cores = a;
        if (sscanf(line, " trace = %u", &a) == 1) rt_trace = a;
#ifdef __SWITCH__
        if (sscanf(line, " log = %u", &a) == 1) log_on = a;
#endif
    }
    if (ini) fclose(ini);
    host_use_single_core(cores >= 3 ? -1 : 0);
}

/* The game runs on a thread of its own: lifted code recurses as deep as the guest and the main
 * thread's stack is not ours to size on every platform. */
static void game_thread(void *unused) {
    (void)unused;
    rt_thread_init_main(1u << 20);
    xbe_entry_point();
    rt_log("entry point returned");
    exit(0);
}

int main(int argc, char **argv) {
#ifdef __PS3__
    char dir_buf[512];
    const char *dir = "/dev_hdd0/game/SH4PS3001/USRDIR";
    if (argc > 0 && argv[0] && strchr(argv[0], '/')) {
        snprintf(dir_buf, sizeof dir_buf, "%s", argv[0]);
        char *sl = strrchr(dir_buf, '/');
        if (sl) {
            *sl = 0;
            /* 若启动目录（如 /app_home）不含 sh4.exe，则回退到内置游戏目录 */
            char probe[600];
            snprintf(probe, sizeof probe, "%s/sh4.exe", dir_buf);
            FILE *pf = fopen(probe, "rb");
            if (pf) { fclose(pf); dir = dir_buf; }
        }
    }
#elif defined(__SWITCH__)
    const char *dir = "sdmc:/switch/sh4-nx";
    (void)argc; (void)argv;
    if (__nxlink_host.s_addr) {  /* launched by nxlink: stdout/stderr and the log go back to the PC */
        socketInitializeDefault();
        if (nxlinkStdio() >= 0) log_on = 1;
        else socketExit();
    }
#else
    const char *dir = argc > 1 ? argv[1] : getenv("SH4_DIR");
#endif
    if (dir) snprintf(rt_game_dir, sizeof rt_game_dir, "%s", dir);
    if (chdir(rt_game_dir)) rt_fatal("cannot enter %s", rt_game_dir);
    rt_trace = getenv("SH4_TRACE") != NULL;
    read_ini();
    if (getenv("SH4_COVER")) cover_from = abs(atoi(getenv("SH4_COVER"))), cover_all = atoi(getenv("SH4_COVER")) < 0;
    if (getenv("SH4_ORACLE")) sscanf(getenv("SH4_ORACLE"), "%x,%u", &oracle_va, &oracle_nth);

    host_crash_handlers(on_crash);
    arena_init();
#ifndef __PS3__
    /* PS3 上 g_flat_table 需占用约 13.7 MB 连续 C 堆，会耗尽预留给 load_exe 与 pl_mpeg 的内存余量；
     * 未初始化平坦表时 recomp_lookup 会自动回退到二分查找（9850 项）。 */
    recomp_dispatch_init();
#endif
    load_exe("sh4.exe");
    game_init();
    if (cover_from >= 0) cover = calloc((g_xbox_code_hi - g_xbox_code_lo) / 8 + 1, 1);
#ifdef __PS3__
    host_thread_start(game_thread, NULL, 2u << 20);
#else
    host_thread_start(game_thread, NULL, 16u << 20);
#endif
    for (;;) sleep(1000);
}
