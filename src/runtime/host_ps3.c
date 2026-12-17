/* PS3 (PSL1GHT) 平台层实现：PPU 线程、条件变量挂起/恢复、分段 32 位访客内存映射。 */
#ifdef __PS3__
#include "host.h"
#include "rt.h"
#include <sys/memory.h>
#include <sys/thread.h>
#include <sys/mutex.h>
#include <sys/cond.h>
#include <malloc.h>
#include <string.h>

struct HostThread {
    void (*fn)(void *);
    void *arg;
    sys_ppu_thread_t thr;
    sys_mutex_t m;
    sys_cond_t cv;
    int wakes, stopped;
};

static __thread HostThread *self;
HostThread *host_thread_self(void) { return self; }

static void thread_entry(void *p) {
    self = (HostThread *)p;
    self->fn(self->arg);
    sysThreadExit(0);
}

void host_use_single_core(int core) {
    /* Cell PPU 仅有一个物理核心（2 SMT 线程），无需绑核。 */
    (void)core;
}

HostThread *host_thread_start(void (*fn)(void *), void *arg, size_t stack) {
    HostThread *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("host_thread_start: OOM");
    t->fn = fn;
    t->arg = arg;
    sys_mutex_attr_t mattr;
    sysMutexAttrInitialize(mattr);
    sysMutexCreate(&t->m, &mattr);
    sys_cond_attr_t cattr;
    sysCondAttrInitialize(cattr);
    sysCondCreate(&t->cv, t->m, &cattr);

    static int tid_seq = 0;
    char name[28];
    snprintf(name, sizeof name, "sh4_thr_%d", tid_seq++);
    if (stack < 65536) stack = 65536;
    s32 rc = sysThreadCreate(&t->thr, thread_entry, t, 1000, (u64)stack, 0, name);
    if (rc != 0) rt_fatal("sysThreadCreate failed: 0x%x", (unsigned)rc);
    return t;
}

HostThread *host_thread_adopt(void) {
    self = calloc(1, sizeof *self);
    if (!self) rt_fatal("host_thread_adopt: OOM");
    sys_mutex_attr_t mattr;
    sysMutexAttrInitialize(mattr);
    sysMutexCreate(&self->m, &mattr);
    sys_cond_attr_t cattr;
    sysCondAttrInitialize(cattr);
    sysCondCreate(&self->cv, self->m, &cattr);
    return self;
}

void host_thread_exit(void) {
    sysThreadExit(0);
    __builtin_unreachable();
}

void host_thread_pause(HostThread *t) {
    if (!t) return;
    sysMutexLock(t->m, 0);
    if (t->wakes) {
        t->wakes--;
    } else {
        t->stopped = 1;
        while (t->stopped) sysCondWait(t->cv, 0);
    }
    sysMutexUnlock(t->m);
}

void host_thread_resume(HostThread *t) {
    if (!t) return;
    sysMutexLock(t->m, 0);
    if (t->stopped) {
        t->stopped = 0;
        sysCondSignal(t->cv);
    } else {
        t->wakes++;
    }
    sysMutexUnlock(t->m);
}

void host_thread_signal(HostThread *t, int sig) { (void)t; (void)sig; }

/* ---- 分段访客地址空间（每段 1 MB，共 4096 段 = 32 KB 查找表） ----
 * 镜像区 (0x00400000..0x01400000, 16 MB) 与 堆区 (0x10000000..0x15000000, 80 MB) 各自连续分配，
 * 确保跨 1 MB 边界的 memcpy/memset 不会越界踩坏宿主机堆。 */
uintptr_t g_ps3_seg_offset[4096];
static uint8_t *img_arena, *vars_arena, *heap_arena;
#define IMG_SEG_LO   0x004u
#define IMG_SEG_HI   0x014u  /* 16 MB 镜像区（sh4.exe SizeOfImage=0x13E3000） */
#define VARS_SEG     0x0ECu
#define HEAP_SEG_LO  0x100u
#define HEAP_SEG_MAX 0x1B8u  /* 最高尝试 184 MB 访客堆区 */
#define HEAP_SEG_MIN 0x18Au  /* 最低保底 138 MB */

uint32_t g_ps3_heap_hi = HEAP_SEG_MIN << 20;

/* 将外部连续内存（如 RSX 显存池）映射到访客地址段 [seg_lo, seg_lo + mb)，供大尺寸表面使用 */
void ps3_map_extra_segs(uint32_t seg_lo, uint32_t mb, uint8_t *base) {
    for (uint32_t i = 0; i < mb && seg_lo + i < 4096; i++) {
        uint8_t *p = base + (i << 20);
        g_ps3_seg_offset[seg_lo + i] = (uintptr_t)p - ((uintptr_t)(seg_lo + i) << 20);
    }
}

static void map_range(uint32_t seg_lo, uint32_t seg_hi, uint8_t *base) {
    for (uint32_t seg = seg_lo; seg < seg_hi; seg++) {
        uint8_t *p = base + ((seg - seg_lo) << 20);
        g_ps3_seg_offset[seg] = (uintptr_t)p - ((uintptr_t)seg << 20);
    }
}

void *host_arena_reserve(void) {
    for (uint32_t seg = 0; seg < 4096; seg++) {
        g_ps3_seg_offset[seg] = (uintptr_t)0 - ((uintptr_t)seg << 20);
    }
    img_arena  = calloc(1, (IMG_SEG_HI - IMG_SEG_LO) << 20);
    vars_arena = calloc(1, 1u << 20);
    sys_mem_addr_t heap_addr = 0;
    uint32_t seg_hi = HEAP_SEG_MAX;
    for (; seg_hi >= HEAP_SEG_MIN; seg_hi -= 2) {
        if (sysMemoryAllocate((seg_hi - HEAP_SEG_LO) << 20, SYS_MEMORY_PAGE_SIZE_1M, &heap_addr) == 0) {
            /* 为后续 host_io(1 MB)、load_exe(3 MB) 与 C 堆（pl_mpeg 等）预留 12 MB 系统余量 */
            if (seg_hi - 12 >= HEAP_SEG_MIN) {
                sysMemoryFree(heap_addr);
                seg_hi -= 12;
                if (sysMemoryAllocate((seg_hi - HEAP_SEG_LO) << 20, SYS_MEMORY_PAGE_SIZE_1M, &heap_addr) == 0)
                    heap_arena = (uint8_t *)(uintptr_t)heap_addr;
            } else {
                heap_arena = (uint8_t *)(uintptr_t)heap_addr;
            }
            break;
        }
    }
    if (!img_arena || !vars_arena || !heap_arena)
        rt_fatal("out of PS3 RAM allocating guest arenas");
    g_ps3_heap_hi = seg_hi << 20;
    rt_log("PS3 guest heap: %u MB (%08X..%08X)", seg_hi - HEAP_SEG_LO, HEAP_SEG_LO << 20, g_ps3_heap_hi);
    map_range(IMG_SEG_LO, IMG_SEG_HI, img_arena);
    map_range(VARS_SEG, VARS_SEG + 1, vars_arena);
    map_range(HEAP_SEG_LO, seg_hi, heap_arena);
    return NULL;
}

void host_arena_commit(uint32_t va, uint32_t len) {
    (void)va; (void)len;
}

uint32_t ps3_host_to_gva(const void *p) {
    uintptr_t up = (uintptr_t)p;
    if (up >= (uintptr_t)img_arena && up < (uintptr_t)img_arena + ((IMG_SEG_HI - IMG_SEG_LO) << 20))
        return (IMG_SEG_LO << 20) + (uint32_t)(up - (uintptr_t)img_arena);
    if (up >= (uintptr_t)heap_arena && up < (uintptr_t)heap_arena + (g_ps3_heap_hi - (HEAP_SEG_LO << 20)))
        return (HEAP_SEG_LO << 20) + (uint32_t)(up - (uintptr_t)heap_arena);
    if (up >= (uintptr_t)vars_arena && up < (uintptr_t)vars_arena + (1u << 20))
        return (VARS_SEG << 20) + (uint32_t)(up - (uintptr_t)vars_arena);
    return 0;
}

void host_crash_handlers(void (*on_crash)(uintptr_t addr)) { (void)on_crash; }
void host_backtrace(int fd) { (void)fd; }
#endif
