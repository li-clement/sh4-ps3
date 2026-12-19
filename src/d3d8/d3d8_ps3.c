/* Direct3D 8 on PS3 RSX (libgcm): 实现 D3D8 COM 接口、GDDR3 纹理上传（含原生 DXT1/3/5）与基础渲染管线。 */
#ifdef __PS3__
#include "../runtime/rt.h"
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>
#include <sysutil/video.h>
#include <malloc.h>
#include <math.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

/* 编译链接进 ELF 的 NV40 着色器二进制（由 cgcomp + bin2s 生成） */
extern const u8 sh4_vp_vpo[];
extern const u32 sh4_vp_vpo_size;
extern const u8 sh4_fp_fpo[];
extern const u32 sh4_fp_fpo_size;
extern const u8 sh4_fp2x_fpo[];
extern const u32 sh4_fp2x_fpo_size;
extern const u8 sh4_fp4x_fpo[];
extern const u32 sh4_fp4x_fpo_size;

/* 离线翻译并由 cgcomp 编译的 210 个 SH4 vs_1_1 硬件顶点程序查表（build_ps3/sh4_hw_vs.c） */
typedef struct {
    uint32_t va;
    const uint8_t *vpo;
    uint32_t size;
} Ps3HwVsEntry;
extern const Ps3HwVsEntry ps3_hw_vs_table[];
extern const int ps3_hw_vs_count;

/* D3DFORMAT */
enum {
    FMT_R8G8B8 = 20, FMT_A8R8G8B8 = 21, FMT_X8R8G8B8 = 22, FMT_R5G6B5 = 23, FMT_X1R5G5B5 = 24,
    FMT_A1R5G5B5 = 25, FMT_A4R4G4B4 = 26, FMT_A8 = 28, FMT_X4R4G4B4 = 30, FMT_P8 = 41, FMT_L8 = 50,
    FMT_A8L8 = 51, FMT_A4L4 = 52, FMT_V8U8 = 60, FMT_D16_LOCKABLE = 70, FMT_D32 = 71, FMT_D15S1 = 73,
    FMT_D24S8 = 75, FMT_D24X8 = 77, FMT_D24X4S4 = 79, FMT_D16 = 80, FMT_VERTEXDATA = 100, FMT_INDEX16 = 101,
    FMT_INDEX32 = 102,
    FMT_DXT1 = 0x31545844, FMT_DXT2 = 0x32545844, FMT_DXT3 = 0x33545844, FMT_DXT4 = 0x34545844,
    FMT_DXT5 = 0x35545844,
};
#define D3DERR_INVALIDCALL 0x8876086Cu
#define E_NOINTERFACE 0x80004002u

enum { RES_TEXTURE = 1, RES_CUBE, RES_SURFACE, RES_VB, RES_IB };
#define RS_COUNT 256
#define TSS_COUNT 32
#define MAX_STAGES 8

typedef struct Ps3Res {
    int kind;
    uint32_t obj, refs;
    uint32_t fmt, usage, pool, w, h, levels;
    uint32_t surf[6][14];
    struct Ps3Res *parent;
    int level, face;
    uint32_t mem, size, pitch;  /* 访客影子内存 */
    int mem_shared;
    int dirty;
    uint32_t pal_gen;
    uint32_t last_used_frame;
    int is_depth, is_rt;
    void *vram;                 /* RSX GDDR3 显存指针 */
    u32 vram_off;
    u32 vram_size;
    u8 gcm_fmt;
    u32 gcm_pitch;
} Ps3Res;

/* 纯标量 Vec4：避免 Cell PPU 上 VMX 与 FPU 混用产生 40-50 周期的 Load-Hit-Store (LHS) 停顿 */
typedef struct {
    float f[4];
} __attribute__((aligned(16))) Vec4;

typedef struct {
    float vsc[96][4] __attribute__((aligned(16)));
    float psc[8][4] __attribute__((aligned(16)));
    uint32_t obj;
    uint32_t rs[RS_COUNT];
    uint32_t tss[MAX_STAGES][TSS_COUNT];
    float world[4][16], view[16], proj[16], texm[MAX_STAGES][16];
    float vp_x, vp_y, vp_w, vp_h, vp_minz, vp_maxz;
    uint32_t tex[MAX_STAGES];
    uint32_t stream[16], stride[16];
    uint32_t ib, base_vertex;
    uint32_t vs, ps;
    uint32_t rt, ds, backbuffer, autodepth;
    uint32_t bb_w, bb_h;
    uint32_t palette[256][256];
    uint32_t cur_palette;
    uint32_t pal_gen;
} Ps3Dev;

static Ps3Dev *dev;
static Ps3Res *res_table[1 << 16];
static Ps3Res *video_texs[8];

void d3d8_mark_video_textures_dirty(void) {
    for (int i = 0; i < 8; i++)
        if (video_texs[i]) video_texs[i]->dirty = 1;
}
typedef struct {
    int stream, off, type;
} Ps3VsIn;

typedef struct {
    uint8_t op, n_src, dst_slot, dst_mask; /* dst_slot: 0..11=r, 12=oPos, 13=oD0, 14=oT0, 15=a0 */
    uint8_t src_type[3], src_swz[3], src_mode[3], src_rel[3];
    uint16_t src_idx[3];
} Ps3VsInst;

typedef struct {
    int used, has_func, has_consts;
    Ps3VsIn in[16];
    uint8_t active_regs[16];
    int n_active_in;
    int max_r;
    int max_c;
    const rsxVertexProgram *hw_vp;
    void *hw_vp_ucode;
    float consts[96][4];
    uint8_t const_set[96];
    Ps3VsInst *insts;
    int n_insts;
    int pos_off, pos_type;  /* 非着色器声明（FFP decl）回退偏移 */
    int diff_off;           /* -1 若无 */
    int tex_off;            /* -1 若无 */
} Ps3VS;
static Ps3VS vs_table[1024];
#define VS_BASE 0xF0000001u

static Ps3VS *vs_of(uint32_t h) {
    return (h >= VS_BASE && h - VS_BASE < 1024 && vs_table[h - VS_BASE].used) ? &vs_table[h - VS_BASE] : NULL;
}

static uint32_t next_slot = 1;
static uint32_t max_res_slot = 1;
static uint32_t vt_tex, vt_cube, vt_surf, vt_vb, vt_ib;

/* ---- RSX 全局状态 ---- */
static gcmContextData *gcm_ctx;
static void *host_io;
static void *disp_buf[2];
static u32 disp_off[2], disp_pitch;
static void *depth_buf;
static u32 depth_off, depth_pitch;
static u32 cur_fb;
static u32 disp_w = 1280, disp_h = 720;
static u32 cur_rt_w = 1280, cur_rt_h = 720;
static u32 *cmd_ring_begin;
static u32 cmd_ring_off;

/* 双缓冲顶点/索引环形缓冲（2 × 6 MB = 12 MB，按 cur_fb 奇偶帧切换，避免每 2 帧触发 rsxFinish 停顿） */
#define RSX_SCRATCH_HALF (6u << 20)
static u8 *scratch_ptr[2];
static u32 scratch_off[2];
static u32 scratch_pos;

static const rsxVertexProgram *vp;
static void *vp_ucode;
static const rsxFragmentProgram *fp, *fp2x, *fp4x;
static void *fp_ucode, *fp2x_ucode, *fp4x_ucode;
static u32 fp_off, fp2x_off, fp4x_off;
static u32 *white_tex_vram;
static u32 white_tex_off;
static uint16_t gamma_ramp[3][256];
static float gamma_boost = 0.0f;  /* 启用完整 vs_1_1 光照后默认不额外拉亮，由 SetGammaRamp 驱动 */
static int rsx_tex_cache_dirty = 1;
static int rsx_vtx_cache_dirty = 1;
static const rsxVertexProgram *rsx_cur_vp = NULL;
static uint16_t rsx_bound_vattr_mask = 0;
static float rsx_vsc_cache[100][4];
static uint8_t rsx_vsc_valid[100];
static u32 rsx_cur_fp_off = 0;

/* RSX 硬件状态缓存：避免在每帧 300+ draw calls 中重复写入相同 FIFO 命令导致命令缓冲回绕与 rsxFinish 停顿 */
typedef struct {
    uint8_t vp_valid, cmask_valid, alpha_valid, depth_valid, cull_valid, blend_valid, tex_valid, mvp_valid;
    u16 vpx, vpy, vpw, vph;
    float zmin, zmax;
    u32 cmask;
    uint8_t alpha_en; u32 afn, aref;
    uint8_t depth_test, depth_write; u32 zfn;
    uint8_t cull_en; u32 cull_face;
    uint8_t blend_en; u16 sb, db, bop;
    u32 tex_off, tex_remap, tex_pitch; u16 tex_w, tex_h; u8 tex_fmt, wrap_u, wrap_v;
    float mvp_t[16];
} RsxStateCache;
static RsxStateCache rsx_cache;
static inline void rsx_cache_invalidate(void) { memset(&rsx_cache, 0, sizeof rsx_cache); }

static int frame_draws;
static uint32_t frame_vs_verts, frame_hw_vs_verts, frame_tex_uploads, frame_vram_evicts, frame_scratch_wraps;
static uint64_t frame_vs_insts;

/* 两帧延迟释放显存队列：避免 RSX FIFO 仍在引用纹理时立即 rsxFree 导致显存复用花屏 */
#define VRAM_FREE_CAP 256
static void *pending_vram_free[2][VRAM_FREE_CAP];
static int pending_vram_free_n[2];

static void drain_vram_free_slot(u32 slot) {
    slot &= 1u;
    int n = pending_vram_free_n[slot];
    for (int i = 0; i < n; i++) {
        if (pending_vram_free[slot][i]) rsxFree(pending_vram_free[slot][i]);
    }
    pending_vram_free_n[slot] = 0;
}

static void defer_vram_free(void *p) {
    if (!p) return;
    u32 slot = cur_fb & 1u;
    if (pending_vram_free_n[slot] >= VRAM_FREE_CAP) {
        static u32 df_ref = 0x5400;
        rsxFinish(gcm_ctx, df_ref++);
        drain_vram_free_slot(0);
        drain_vram_free_slot(1);
    }
    pending_vram_free[slot][pending_vram_free_n[slot]++] = p;
}

static void rsx_init_once(void) {
    if (gcm_ctx) return;
    /* 512 KB 命令缓冲 + 1 MB IO 映射（动态顶点/索引已迁至 RSX 显存） */
    host_io = memalign(1024 * 1024, 1024 * 1024);
    if (!host_io) rt_fatal("rsx: OOM host_io");
    s32 rrc = rsxInit(&gcm_ctx, 512 * 1024, 1024 * 1024, host_io);
    cmd_ring_begin = gcm_ctx->begin;
    rsxAddressToOffset(cmd_ring_begin, &cmd_ring_off);
    /* 将软上限设为 480 KB，由 dev_Present 统一在 448 KB 处安全回绕，避免 librsx 32 KB 分段回调失步 */
    gcm_ctx->end = (u32 *)((u8 *)cmd_ring_begin + 480 * 1024);
    rt_log("rsxInit rc=%d ctx=%p begin=%p(%x) cur=%p end=%p", (int)rrc, (void *)gcm_ctx,
           (void *)cmd_ring_begin, cmd_ring_off, (void *)gcm_ctx->current, (void *)gcm_ctx->end);

    videoState state;
    videoGetState(0, 0, &state);
    u8 chosen_res = state.displayMode.resolution;
    /* 优先切换至 720p：1080p 双缓冲+深度缓冲会多占 13.8 MB GDDR3 显存，挤占游戏 128 MB 纹理池并导致缩放异常 */
    if (videoGetResolutionAvailability(0, VIDEO_RESOLUTION_720, VIDEO_ASPECT_AUTO, 0) > 0) {
        chosen_res = VIDEO_RESOLUTION_720;
    }
    videoResolution res;
    videoGetResolution(chosen_res, &res);
    disp_w = res.width ? res.width : 1280;
    disp_h = res.height ? res.height : 720;
    rt_log("rsx video: xmb_res=%u chosen_res=%u -> %ux%u",
           (unsigned)state.displayMode.resolution, (unsigned)chosen_res, (unsigned)disp_w, (unsigned)disp_h);

    videoConfiguration vcfg;
    memset(&vcfg, 0, sizeof vcfg);
    vcfg.resolution = chosen_res;
    vcfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    vcfg.aspect = VIDEO_ASPECT_AUTO;
    vcfg.pitch = disp_w * 4;
    videoConfigure(0, &vcfg, NULL, 1);
    gcmSetFlipMode(GCM_FLIP_VSYNC);

    disp_pitch = disp_w * 4;
    /* 预留 1 MB 显存顶部保护区，防止硬件清屏/对齐读取越过 0xcf900000 边界 */
    (void)rsxMemalign(64 * 1024, 1024 * 1024);
    for (int i = 0; i < 2; i++) {
        disp_buf[i] = rsxMemalign(64 * 1024, disp_pitch * disp_h);
        rsxAddressToOffset(disp_buf[i], &disp_off[i]);
        gcmSetDisplayBuffer(i, disp_off[i], disp_pitch, disp_w, disp_h);
    }
    depth_pitch = disp_w * 4;
    depth_buf = rsxMemalign(64 * 1024, depth_pitch * disp_h);
    if (depth_buf) memset(depth_buf, 0, depth_pitch * disp_h);
    rsxAddressToOffset(depth_buf, &depth_off);

    u8 *sb = (u8 *)rsxMemalign(128, RSX_SCRATCH_HALF * 2);
    u32 sb_off = 0;
    rsxAddressToOffset(sb, &sb_off);
    scratch_ptr[0] = sb;
    scratch_off[0] = sb_off;
    scratch_ptr[1] = sb + RSX_SCRATCH_HALF;
    scratch_off[1] = sb_off + RSX_SCRATCH_HALF;
    scratch_pos = 0;

    vp = (const rsxVertexProgram *)sh4_vp_vpo;
    u32 vp_sz = 0;
    rsxVertexProgramGetUCode(vp, &vp_ucode, &vp_sz);

    fp = (const rsxFragmentProgram *)sh4_fp_fpo;
    u32 fp_sz = 0;
    void *fp_src = NULL;
    rsxFragmentProgramGetUCode(fp, &fp_src, &fp_sz);
    fp_ucode = rsxMemalign(64, fp_sz);
    memcpy(fp_ucode, fp_src, fp_sz);
    rsxAddressToOffset(fp_ucode, &fp_off);

    fp2x = (const rsxFragmentProgram *)sh4_fp2x_fpo;
    rsxFragmentProgramGetUCode(fp2x, &fp_src, &fp_sz);
    fp2x_ucode = rsxMemalign(64, fp_sz);
    memcpy(fp2x_ucode, fp_src, fp_sz);
    rsxAddressToOffset(fp2x_ucode, &fp2x_off);

    fp4x = (const rsxFragmentProgram *)sh4_fp4x_fpo;
    rsxFragmentProgramGetUCode(fp4x, &fp_src, &fp_sz);
    fp4x_ucode = rsxMemalign(64, fp_sz);
    memcpy(fp4x_ucode, fp_src, fp_sz);
    rsxAddressToOffset(fp4x_ucode, &fp4x_off);

    white_tex_vram = rsxMemalign(128, 128);
    white_tex_vram[0] = 0xFFFFFFFFu;
    rsxAddressToOffset(white_tex_vram, &white_tex_off);

    for (int i = 0; i < 256; i++) {
        uint16_t v = (uint16_t)(i * 257);
        gamma_ramp[0][i] = gamma_ramp[1][i] = gamma_ramp[2][i] = v;
    }

    gcmResetFlipStatus();
    rt_log("RSX initialized: %ux%u disp0=%p(%x) disp1=%p(%x) depth=%p(%x) fp=%p(%x) scratch=%p(%x)",
           disp_w, disp_h, disp_buf[0], disp_off[0], disp_buf[1], disp_off[1],
           depth_buf, depth_off, fp_ucode, fp_off, scratch_ptr[0], scratch_off[0]);
}

static Ps3Res *res_of(uint32_t obj);

static void rsx_fifo_wrap_now(void) {
    if (!gcm_ctx || !cmd_ring_begin) return;
    if (gcm_ctx->current == cmd_ring_begin) {
        gcm_ctx->begin = cmd_ring_begin;
        gcm_ctx->end = (u32 *)((u8 *)cmd_ring_begin + 480 * 1024);
        return;
    }
    static u32 fifo_ref = 0x2000;
    static int wrap_log;
    u32 used_kb = (u32)((u8 *)gcm_ctx->current - (u8 *)cmd_ring_begin) >> 10;
    /* 临时放宽 end，防止 rsxFinish 写标签命令时触发 libgcm_sys 默认回调死锁 */
    gcm_ctx->end = (u32 *)((u8 *)cmd_ring_begin + 504 * 1024);
    rsxFinish(gcm_ctx, fifo_ref++);
    *gcm_ctx->current = 0x20000000u | (cmd_ring_off & 0x1FFFFFFCu);
    __asm__ volatile("sync" ::: "memory");
    gcm_ctx->begin = cmd_ring_begin;
    gcm_ctx->current = cmd_ring_begin;
    gcm_ctx->end = (u32 *)((u8 *)cmd_ring_begin + 480 * 1024);
    gcmGetControlRegister()->put = cmd_ring_off;
    if (wrap_log < 10) {
        rt_log("RSX FIFO wrap[%d] at f=%d used=%uKB", wrap_log++, rt_frame, used_kb);
    }
}

static inline void rsx_fifo_ensure(u32 need_bytes) {
    if (gcm_ctx && cmd_ring_begin &&
        (u8 *)gcm_ctx->current + need_bytes >= (u8 *)cmd_ring_begin + 448 * 1024) {
        rsx_fifo_wrap_now();
    }
}

static void rsx_bind_targets(void) {
    rsx_fifo_ensure(4 * 1024);
    Ps3Res *rt = dev ? res_of(dev->rt) : NULL;
    Ps3Res *rtp = (rt && rt->parent && rt->parent->vram) ? rt->parent : NULL;
    u32 c_off = rtp ? rtp->vram_off : disp_off[cur_fb];
    u32 c_pitch = rtp ? rtp->gcm_pitch : disp_pitch;
    u32 c_w = rtp ? rtp->w : disp_w;
    u32 c_h = rtp ? rtp->h : disp_h;

    gcmSurface sf;
    memset(&sf, 0, sizeof sf);
    sf.type = GCM_SURFACE_TYPE_LINEAR;
    sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.colorFormat = GCM_SURFACE_A8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX;
    sf.colorOffset[0] = c_off;
    sf.colorPitch[0] = c_pitch;
    for (int i = 1; i < 4; i++) {
        sf.colorLocation[i] = GCM_LOCATION_RSX;
        sf.colorOffset[i] = c_off;
        sf.colorPitch[i] = 64;
    }
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    sf.depthLocation = GCM_LOCATION_RSX;
    sf.depthOffset = depth_off;
    sf.depthPitch = depth_pitch;
    sf.width = c_w;
    sf.height = c_h;
    sf.x = 0;
    sf.y = 0;
    cur_rt_w = c_w;
    cur_rt_h = c_h;
    rsxSetSurface(gcm_ctx, &sf);
    rsxSetViewportClip(gcm_ctx, 0, c_w, c_h);
    rsxSetStencilTestEnable(gcm_ctx, GCM_FALSE);
    rsxSetZMinMaxControl(gcm_ctx, GCM_FALSE, GCM_FALSE, GCM_TRUE);
    rsxSetUserClipPlaneControl(gcm_ctx, 0, 0, 0, 0, 0, 0);
    rsxSetShadeModel(gcm_ctx, GCM_SHADE_MODEL_SMOOTH);
    rsxSetFrontFace(gcm_ctx, GCM_FRONTFACE_CW);
    rsx_tex_cache_dirty = 1;
    rsx_cache_invalidate();
}

static void rsx_scratch_reserve(u32 bytes) {
    bytes = (bytes + 15u) & ~15u;
    if (scratch_pos + bytes > RSX_SCRATCH_HALF) {
        static u32 s_finish_ref = 0x1000;
        rsxFinish(gcm_ctx, s_finish_ref++);
        scratch_pos = 0;
        rsx_vtx_cache_dirty = 1;
        frame_scratch_wraps++;
    }
}

static void *rsx_scratch_alloc(u32 bytes, u32 *out_off) {
    bytes = (bytes + 15u) & ~15u;
    rsx_scratch_reserve(bytes);
    u32 bank = cur_fb & 1u;
    void *p = scratch_ptr[bank] + scratch_pos;
    *out_off = scratch_off[bank] + scratch_pos;
    scratch_pos += bytes;
    return p;
}

/* ---- 格式与资源辅助 ---- */
typedef struct { uint32_t fmt; int bpp, block; u8 gcm_fmt; } Ps3Fmt;
static const Ps3Fmt ps3_fmts[] = {
    {FMT_A8R8G8B8, 4, 0, GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN},
    {FMT_X8R8G8B8, 4, 0, GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN},
    {FMT_R5G6B5,   2, 0, GCM_TEXTURE_FORMAT_R5G6B5   | GCM_TEXTURE_FORMAT_LIN},
    {FMT_A1R5G5B5, 2, 0, GCM_TEXTURE_FORMAT_A1R5G5B5 | GCM_TEXTURE_FORMAT_LIN},
    {FMT_X1R5G5B5, 2, 0, GCM_TEXTURE_FORMAT_A1R5G5B5 | GCM_TEXTURE_FORMAT_LIN},
    {FMT_A4R4G4B4, 2, 0, GCM_TEXTURE_FORMAT_A4R4G4B4 | GCM_TEXTURE_FORMAT_LIN},
    {FMT_X4R4G4B4, 2, 0, GCM_TEXTURE_FORMAT_A4R4G4B4 | GCM_TEXTURE_FORMAT_LIN},
    {FMT_A8,       1, 0, GCM_TEXTURE_FORMAT_B8       | GCM_TEXTURE_FORMAT_LIN},
    {FMT_L8,       1, 0, GCM_TEXTURE_FORMAT_B8       | GCM_TEXTURE_FORMAT_LIN},
    {FMT_A8L8,     2, 0, GCM_TEXTURE_FORMAT_G8B8     | GCM_TEXTURE_FORMAT_LIN},
    {FMT_P8,       1, 0, GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN},
    {FMT_DXT1,     0, 8,  GCM_TEXTURE_FORMAT_DXT1    | GCM_TEXTURE_FORMAT_LIN},
    {FMT_DXT2,     0, 16, GCM_TEXTURE_FORMAT_DXT23   | GCM_TEXTURE_FORMAT_LIN},
    {FMT_DXT3,     0, 16, GCM_TEXTURE_FORMAT_DXT23   | GCM_TEXTURE_FORMAT_LIN},
    {FMT_DXT4,     0, 16, GCM_TEXTURE_FORMAT_DXT45   | GCM_TEXTURE_FORMAT_LIN},
    {FMT_DXT5,     0, 16, GCM_TEXTURE_FORMAT_DXT45   | GCM_TEXTURE_FORMAT_LIN},
};

static const Ps3Fmt *fmt_info(uint32_t f) {
    for (size_t i = 0; i < sizeof ps3_fmts / sizeof *ps3_fmts; i++)
        if (ps3_fmts[i].fmt == f) return &ps3_fmts[i];
    return &ps3_fmts[0];
}

static void level_size(const Ps3Fmt *f, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *size) {
    if (f->block) {
        *pitch = ((w + 3) / 4) * f->block;
        *size = *pitch * ((h + 3) / 4);
    } else {
        *pitch = w * f->bpp;
        *size = *pitch * h;
    }
}

static Ps3Res *res_of(uint32_t obj) {
    if (!obj) return NULL;
    uint32_t slot = MEM32(obj + 4);
    Ps3Res *r = slot < (1u << 16) ? res_table[slot] : NULL;
    return (r && r->obj == obj) ? r : NULL;
}

static Ps3Res *new_res(int kind, uint32_t vtable) {
    uint32_t slot = 0;
    for (uint32_t i = 0; i < (1u << 16) && !slot; i++) {
        uint32_t s = (next_slot + i) & 0xFFFF;
        if (s && !res_table[s]) slot = s;
    }
    if (!slot) rt_fatal("too many D3D resources");
    next_slot = slot + 1;
    if (slot > max_res_slot) max_res_slot = slot;
    Ps3Res *r = calloc(1, sizeof *r);
    r->kind = kind;
    r->refs = 1;
    r->obj = com_new(vtable, 16);
    MEM32_W(r->obj + 4, slot);
    res_table[slot] = r;
    return r;
}

extern void ps3_map_extra_segs(uint32_t seg_lo, uint32_t mb, uint8_t *base);
static uint8_t *surf_vram_pool;
static u32 surf_vram_size;
#define VRAM_BLK_CAP 512
typedef struct { u32 off, size; int used; } VramBlk;
static VramBlk vram_blks[VRAM_BLK_CAP];
static int vram_n_blks;

static void vram_pool_ensure(void) {
    if (surf_vram_pool) return;
    /* 2 张 4096x4096 ImageSurface 共需 128 MB，从 136 MB 起自适应向 RSX 显存申请 */
    for (u32 mb = 136; mb >= 64; mb -= 8) {
        surf_vram_pool = (uint8_t *)rsxMemalign(1u << 20, mb << 20);
        if (surf_vram_pool) { surf_vram_size = mb << 20; break; }
    }
    if (surf_vram_pool) {
        ps3_map_extra_segs(0x200u, surf_vram_size >> 20, surf_vram_pool);
        vram_blks[0] = (VramBlk){0, surf_vram_size, 0};
        vram_n_blks = 1;
        rt_log("RSX surface pool: %u MB mapped at 0x20000000", surf_vram_size >> 20);
    }
}

static void vram_guest_free(uint32_t va) {
    if (!surf_vram_pool || va < 0x20000000u) return;
    u32 off = va - 0x20000000u;
    for (int i = 0; i < vram_n_blks; i++) {
        if (vram_blks[i].used && vram_blks[i].off == off) {
            vram_blks[i].used = 0;
            if (i + 1 < vram_n_blks && !vram_blks[i + 1].used) {
                vram_blks[i].size += vram_blks[i + 1].size;
                memmove(&vram_blks[i + 1], &vram_blks[i + 2], (size_t)(vram_n_blks - i - 2) * sizeof(VramBlk));
                vram_n_blks--;
            }
            if (i > 0 && !vram_blks[i - 1].used) {
                vram_blks[i - 1].size += vram_blks[i].size;
                memmove(&vram_blks[i], &vram_blks[i + 1], (size_t)(vram_n_blks - i - 1) * sizeof(VramBlk));
                vram_n_blks--;
            }
            return;
        }
    }
}

static uint32_t vram_guest_alloc(uint32_t size) {
    vram_pool_ensure();
    uint32_t need = (size + 4095u) & ~4095u;
    if (!need) need = 4096u;
    if (surf_vram_pool) {
        for (int i = 0; i < vram_n_blks; i++) {
            if (!vram_blks[i].used && vram_blks[i].size >= need) {
                u32 off = vram_blks[i].off;
                if (vram_blks[i].size > need && vram_n_blks < VRAM_BLK_CAP) {
                    memmove(&vram_blks[i + 2], &vram_blks[i + 1], (size_t)(vram_n_blks - i - 1) * sizeof(VramBlk));
                    vram_blks[i + 1] = (VramBlk){off + need, vram_blks[i].size - need, 0};
                    vram_blks[i].size = need;
                    vram_n_blks++;
                }
                vram_blks[i].used = 1;
                memset(surf_vram_pool + off, 0, need);
                return 0x20000000u + off;
            }
        }
    }
    return galloc(size);
}

/* 从 RSX 表面池高地址端反向分配，避免主存堆满时溢出的中小纹理/缓冲碎片化低端 64 MB 大块连续区 */
static uint32_t vram_guest_alloc_high(uint32_t size) {
    vram_pool_ensure();
    uint32_t need = (size + 4095u) & ~4095u;
    if (!need) need = 4096u;
    if (surf_vram_pool) {
        for (int i = vram_n_blks - 1; i >= 0; i--) {
            if (!vram_blks[i].used && vram_blks[i].size >= need) {
                u32 off;
                if (vram_blks[i].size > need && vram_n_blks < VRAM_BLK_CAP) {
                    u32 rem = vram_blks[i].size - need;
                    off = vram_blks[i].off + rem;
                    memmove(&vram_blks[i + 2], &vram_blks[i + 1], (size_t)(vram_n_blks - i - 1) * sizeof(VramBlk));
                    vram_blks[i].size = rem;
                    vram_blks[i + 1] = (VramBlk){off, need, 1};
                    vram_n_blks++;
                } else {
                    off = vram_blks[i].off;
                    vram_blks[i].used = 1;
                }
                memset(surf_vram_pool + off, 0, need);
                static int ovf_log;
                if (ovf_log < 10) {
                    rt_log("RSX VRAM overflow alloc[%d]: size=%u -> %08X (blks=%d)",
                           ovf_log++, size, 0x20000000u + off, vram_n_blks);
                }
                return 0x20000000u + off;
            }
        }
    }
    return 0;
}

static uint32_t d3d_guest_alloc(uint32_t size) {
    if (size >= (4u << 20)) return vram_guest_alloc(size);
    uint32_t va = galloc_try(size);
    if (va) return va;
    va = vram_guest_alloc_high(size);
    if (va) return va;
    return galloc(size);
}

static void free_res(Ps3Res *r) {
    if (!r) return;
    for (int f = 0; f < 6; f++)
        for (int l = 0; l < 14; l++)
            if (r->surf[f][l]) {
                Ps3Res *s = res_of(r->surf[f][l]);
                r->surf[f][l] = 0;
                if (s) free_res(s);
            }
    if (r->mem && !r->mem_shared) {
        if (r->mem >= 0x20000000u) vram_guest_free(r->mem);
        else gfree(r->mem);
    }
    if (r->vram && !r->parent) defer_vram_free(r->vram);
    for (int i = 0; i < 8; i++)
        if (video_texs[i] == r) video_texs[i] = NULL;
    res_table[MEM32(r->obj + 4)] = NULL;
    gfree(r->obj);
    free(r);
}

static void res_addref(uint32_t obj) {
    Ps3Res *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;
    r->refs++;
}

static void res_release(uint32_t obj) {
    Ps3Res *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;
    if (--r->refs > 0) return;
    free_res(r);
}

static uint32_t res_surface(uint32_t w, uint32_t h, uint32_t fmt, int is_rt, int is_depth) {
    Ps3Res *r = new_res(RES_SURFACE, vt_surf);
    r->w = w; r->h = h; r->fmt = fmt; r->is_rt = is_rt; r->is_depth = is_depth;
    if (!is_rt && !is_depth) {
        const Ps3Fmt *fi = fmt_info(fmt);
        level_size(fi, w, h, &r->pitch, &r->size);
        /* >= 4 MB 的大表面放入 RSX 显存池低端；中小表面优先 XDR 主存，满时自动溢出到 RSX 显存池高端 */
        r->mem = d3d_guest_alloc(r->size);
    }
    return r->obj;
}

static uint32_t res_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, int cube) {
    if (!levels) {
        uint32_t max = 1;
        while ((w >> max) || (h >> max)) max++;
        levels = max;
    }
    if (levels > 14) levels = 14;
    Ps3Res *r = new_res(cube ? RES_CUBE : RES_TEXTURE, cube ? vt_cube : vt_tex);
    r->w = w; r->h = h; r->levels = levels; r->usage = usage; r->fmt = fmt; r->pool = pool;
    if (!(usage & 3)) {
        const Ps3Fmt *fi = fmt_info(fmt);
        level_size(fi, w, h, &r->pitch, &r->size);
        r->mem = d3d_guest_alloc(r->size);
        if (w == 640 && h == 480 && (fmt == FMT_X8R8G8B8 || fmt == FMT_A8R8G8B8)) {
            for (int i = 0; i < 8; i++) {
                if (!video_texs[i]) { video_texs[i] = r; break; }
            }
        }
    } else if (usage & 1) {
        /* 离屏渲染目标纹理：直接在 GDDR3 显存分配线性 A8R8G8B8 表面 */
        r->gcm_fmt = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
        r->gcm_pitch = w * 4;
        r->size = r->gcm_pitch * h;
        r->vram = rsxMemalign(64 * 1024, r->size ? r->size : 64 * 1024);
        if (r->vram) {
            memset(r->vram, 0, r->size);
            rsxAddressToOffset(r->vram, &r->vram_off);
        }
    }
    return r->obj;
}

static uint32_t res_buffer(int kind, uint32_t size, uint32_t usage, uint32_t fmt, uint32_t pool) {
    Ps3Res *r = new_res(kind, kind == RES_VB ? vt_vb : vt_ib);
    r->size = size; r->usage = usage; r->fmt = fmt; r->pool = pool;
    r->mem = d3d_guest_alloc(size);
    return r->obj;
}

static int is_pow2(u32 v) { return v && (v & (v - 1)) == 0; }

/* NV40/RSX 2D Morton (Z-order) swizzle 查表：支持矩形 2 的幂次纹理（最大 2048x2048） */
static void build_morton_luts(u32 w, u32 h, u32 *xlut, u32 *ylut) {
    u32 lw = 0, lh = 0;
    while ((1u << lw) < w) lw++;
    while ((1u << lh) < h) lh++;
    u32 m = lw < lh ? lw : lh;
    for (u32 x = 0; x < w; x++) {
        u32 r = 0;
        for (u32 b = 0; b < m; b++) r |= ((x >> b) & 1u) << (2u * b);
        if (lw > m) r |= (x >> m) << (2u * m);
        xlut[x] = r;
    }
    for (u32 y = 0; y < h; y++) {
        u32 r = 0;
        for (u32 b = 0; b < m; b++) r |= ((y >> b) & 1u) << (2u * b + 1u);
        if (lh > m) r |= (y >> m) << (2u * m);
        ylut[y] = r;
    }
}

static int is_bound_tex(const Ps3Res *r) {
    if (!dev || !r) return 0;
    for (int i = 0; i < MAX_STAGES; i++)
        if (dev->tex[i] == r->obj) return 1;
    return 0;
}

/* RSX GDDR3 显存不足时按 LRU 淘汰非渲染目标纹理的显存缓存（保留 CPU 影子副本，后续需要时自动重新上传） */
static void *rsx_alloc_tex_vram(u32 alloc_sz, Ps3Res *keep) {
    void *p = rsxMemalign(128, alloc_sz);
    if (p) return p;
    static u32 evict_ref = 0x5000;
    static int evict_log;
    rsxFinish(gcm_ctx, evict_ref++);
    drain_vram_free_slot(0);
    drain_vram_free_slot(1);
    p = rsxMemalign(128, alloc_sz);
    if (p) return p;
    u32 freed = 0, evicted = 0;
    u32 target = alloc_sz < (4u << 20) ? (4u << 20) : alloc_sz;
    for (int pass = 0; pass < 2 && !p; pass++) {
        while (!p) {
            Ps3Res *victim = NULL;
            for (uint32_t s = 1; s <= max_res_slot; s++) {
                Ps3Res *r = res_table[s];
                if (!r || r == keep || !r->vram || !r->mem || (r->usage & 1)) continue;
                if (r->kind != RES_TEXTURE && r->kind != RES_CUBE) continue;
                if (pass == 0 && (r->last_used_frame >= (uint32_t)rt_frame || is_bound_tex(r))) continue;
                if (pass == 1 && is_bound_tex(r)) continue;
                if (!victim || r->last_used_frame < victim->last_used_frame) victim = r;
            }
            if (!victim) break;
            rsxFree(victim->vram);
            freed += victim->vram_size;
            victim->vram = NULL;
            victim->vram_off = 0;
            victim->vram_size = 0;
            victim->dirty = 1;
            evicted++;
            if (freed >= target) {
                p = rsxMemalign(128, alloc_sz);
                if (!p) target += (4u << 20);
            }
        }
        if (!p) p = rsxMemalign(128, alloc_sz);
    }
    frame_vram_evicts += evicted;
    rsx_tex_cache_dirty = 1;
    rsx_cache.tex_valid = 0;
    if (evict_log < 10 || !p) {
        rt_log("RSX VRAM evict[f=%d]: need=%u evicted=%u freed=%uKB -> %s",
               rt_frame, alloc_sz, evicted, freed >> 10, p ? "ok" : "OOM");
        evict_log++;
    }
    return p;
}

static int tex_upload_if_dirty(Ps3Res *t) {
    if (!t || !t->mem) return 0;
    if (t->vram && !t->dirty && !(t->fmt == FMT_P8 && t->pal_gen != dev->pal_gen)) return 0;
    const Ps3Fmt *fi = fmt_info(t->fmt);
    u32 dst_pitch = (t->fmt == FMT_P8) ? t->w * 4 : t->pitch;
    u32 dst_size = (t->fmt == FMT_P8) ? dst_pitch * t->h : t->size;
    /* RSX 线性纹理 (LIN) 不支持 REPEAT/MIRRORED_REPEAT，2 的幂次贴图需用 SZ 模式 */
    int use_sz = !(t->usage & 1) && is_pow2(t->w) && is_pow2(t->h) && t->w <= 2048 && t->h <= 2048;
    u8 base_fmt = fi->gcm_fmt & (u8)(~GCM_TEXTURE_FORMAT_LIN);
    int reused_vram = (t->vram != NULL);
    if (!t->vram) {
        u32 alloc_sz = dst_size ? dst_size : 128;
        t->vram = rsx_alloc_tex_vram(alloc_sz, t);
        if (!t->vram) return 0;
        t->vram_size = alloc_sz;
        rsxAddressToOffset(t->vram, &t->vram_off);
    } else if (t->last_used_frame + 1u >= (uint32_t)rt_frame) {
        /* 原地覆写近两帧内用过的贴图前先等 RSX 消费完毕，防止 GPU 正在采样时被 CPU 写坏 */
        static u32 tex_ovw_ref = 0x5800;
        rsxFinish(gcm_ctx, tex_ovw_ref++);
    }
    frame_tex_uploads++;
    t->dirty = 0;
    t->pal_gen = dev->pal_gen;
    t->gcm_fmt = base_fmt | (use_sz ? GCM_TEXTURE_FORMAT_SWZ : GCM_TEXTURE_FORMAT_LIN);
    t->gcm_pitch = use_sz ? 0 : dst_pitch;

    const u8 *src = (const u8 *)GPTR(t->mem);
    if (fi->block) {
        /* RSX 上 DXT1/DXT3/DXT5 即使在 SZ 模式下 4x4 块也保持线性排布，无需 Morton 混淆 */
        memcpy(t->vram, src, t->size);
    } else if (use_sz || t->fmt == FMT_P8 || t->fmt == FMT_A8R8G8B8 || t->fmt == FMT_X8R8G8B8 || fi->bpp == 2) {
        /* 先在可缓存主机内存中完成 Morton 混淆/字节序转换，再单次顺序 memcpy 到未缓存 GDDR3 显存 */
        static u8 *swz_tmp;
        static u32 swz_tmp_cap;
        u8 *stage = (u8 *)t->vram;
        int staged = 0;
        if (dst_size > 0) {
            if (dst_size > swz_tmp_cap) {
                u8 *nb = (u8 *)realloc(swz_tmp, dst_size);
                if (nb) { swz_tmp = nb; swz_tmp_cap = dst_size; }
            }
            if (swz_tmp && swz_tmp_cap >= dst_size) { stage = swz_tmp; staged = 1; }
        }
        if (use_sz) {
            static u32 xlut[2048], ylut[2048];
            build_morton_luts(t->w, t->h, xlut, ylut);
            u32 w = t->w, h = t->h;
            if (t->fmt == FMT_P8) {
                u32 *dst = (u32 *)stage;
                const uint32_t *pal = dev->palette[dev->cur_palette & 0xFF];
                for (u32 y = 0; y < h; y++) {
                    u32 yb = ylut[y];
                    const u8 *row = src + y * t->pitch;
                    for (u32 x = 0; x < w; x++) {
                        uint32_t c = pal[row[x]];
                        dst[xlut[x] | yb] = 0xFF000000u | ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
                    }
                }
            } else if (t->fmt == FMT_A8R8G8B8 || t->fmt == FMT_X8R8G8B8) {
                u32 *dst = (u32 *)stage;
                for (u32 y = 0; y < h; y++) {
                    u32 yb = ylut[y];
                    const u32 *row = (const u32 *)(src + y * t->pitch);
                    for (u32 x = 0; x < w; x++) dst[xlut[x] | yb] = __builtin_bswap32(row[x]);
                }
            } else if (fi->bpp == 2) {
                u16 *dst = (u16 *)stage;
                for (u32 y = 0; y < h; y++) {
                    u32 yb = ylut[y];
                    const u16 *row = (const u16 *)(src + y * t->pitch);
                    for (u32 x = 0; x < w; x++) dst[xlut[x] | yb] = __builtin_bswap16(row[x]);
                }
            } else {
                u8 *dst = stage;
                for (u32 y = 0; y < h; y++) {
                    u32 yb = ylut[y];
                    const u8 *row = src + y * t->pitch;
                    for (u32 x = 0; x < w; x++) dst[xlut[x] | yb] = row[x];
                }
            }
        } else if (t->fmt == FMT_P8) {
            u32 *dst = (u32 *)stage;
            const uint32_t *pal = dev->palette[dev->cur_palette & 0xFF];
            for (u32 i = 0; i < t->w * t->h; i++) {
                uint32_t c = pal[src[i]];
                dst[i] = 0xFF000000u | ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
            }
        } else if (t->fmt == FMT_A8R8G8B8 || t->fmt == FMT_X8R8G8B8) {
            /* 访客内存为小端 BGRA 字节序，RSX A8R8G8B8 为大端 ARGB 字节序：32-bit bswap32 即可。 */
            const u32 *s32 = (const u32 *)src;
            u32 *d32 = (u32 *)stage;
            u32 cnt = t->size / 4;
            for (u32 i = 0; i < cnt; i++) d32[i] = __builtin_bswap32(s32[i]);
        } else {
            const u16 *s16 = (const u16 *)src;
            u16 *d16 = (u16 *)stage;
            u32 cnt = t->size / 2;
            for (u32 i = 0; i < cnt; i++) d16[i] = __builtin_bswap16(s16[i]);
        }
        if (staged) memcpy(t->vram, stage, dst_size);
    } else {
        memcpy(t->vram, src, t->size);
    }
    /* 确保 CPU 对未缓存显存的所有写入在 RSX FIFO 采样前完全可见 */
    __asm__ volatile("eieio" ::: "memory");
    (void)reused_vram;
    return 1;
}

/* ---- 资源 COM 方法 ---- */
#define RES res_of(THIS)
METHOD(r_QueryInterface, 3) { MEM32_W(ARG(2), THIS); return 0; }
METHOD(r_AddRef, 1) {
    Ps3Res *r = RES;
    if (!r) return 0;
    if (r->parent) r = r->parent;
    return ++r->refs;
}
METHOD(r_Release, 1) {
    Ps3Res *r = RES;
    if (!r) return 0;
    if (r->parent) r = r->parent;
    uint32_t n = r->refs - 1;
    res_release(THIS);
    return n;
}
METHOD(r_GetDevice, 2) { MEM32_W(ARG(1), dev->obj); return 0; }
METHOD(r_SetPrivateData, 5) { return 0; }
METHOD(r_GetPrivateData, 4) { return D3DERR_INVALIDCALL; }
METHOD(r_FreePrivateData, 2) { return 0; }
METHOD(r_SetPriority, 2) { return 0; }
METHOD(r_GetPriority, 1) { return 0; }
METHOD(r_PreLoad, 1) { return 0; }
METHOD(r_GetType, 1) { Ps3Res *r = RES; return r ? r->kind : 0; }

METHOD(t_SetLOD, 2) { return 0; }
METHOD(t_GetLOD, 1) { return 0; }
METHOD(t_GetLevelCount, 1) { return RES ? RES->levels : 0; }
METHOD(t_GetLevelDesc, 3) {
    Ps3Res *t = RES;
    if (!t) return D3DERR_INVALIDCALL;
    uint32_t l = ARG(1), w = t->w >> l, h = t->h >> l;
    if (!w) w = 1; if (!h) h = 1;
    uint32_t p = 0, sz = 0;
    level_size(fmt_info(t->fmt), w, h, &p, &sz);
    uint32_t d[8] = {t->fmt, RES_SURFACE, t->usage, t->pool, sz, 0, w, h};
    for (int i = 0; i < 8; i++) MEM32_W(ARG(2) + 4 * i, d[i]);
    return 0;
}
static Ps3Res *tex_level_surf(Ps3Res *t, uint32_t face, uint32_t l) {
    if (!t || face >= 6 || l >= 14) return NULL;
    if (!t->surf[face][l]) {
        uint32_t lw = t->w >> l; if (!lw) lw = 1;
        uint32_t lh = t->h >> l; if (!lh) lh = 1;
        Ps3Res *sr;
        if (face == 0 && l == 0 && !(t->usage & 1)) {
            /* Level 0 表面直接共享父纹理的影子内存，避免 CopyRects/LockRect 写入孤立副本 */
            sr = new_res(RES_SURFACE, vt_surf);
            sr->w = t->w; sr->h = t->h; sr->fmt = t->fmt;
            sr->pitch = t->pitch; sr->size = t->size; sr->mem = t->mem;
            sr->mem_shared = 1;
        } else {
            uint32_t s = res_surface(lw, lh, t->fmt, t->usage & 1, 0);
            sr = res_of(s);
        }
        sr->parent = t; sr->face = (int)face; sr->level = (int)l;
        t->surf[face][l] = sr->obj;
    }
    return res_of(t->surf[face][l]);
}
METHOD(t_GetSurfaceLevel, 3) {
    Ps3Res *sr = tex_level_surf(RES, 0, ARG(1));
    if (!sr) return D3DERR_INVALIDCALL;
    res_addref(sr->obj);
    MEM32_W(ARG(2), sr->obj);
    return 0;
}
static uint32_t rect_mem_off(const Ps3Res *r, uint32_t rect_va) {
    if (!rect_va) return 0;
    int32_t rx = (int32_t)MEM32(rect_va);
    int32_t ry = (int32_t)MEM32(rect_va + 4);
    if (rx < 0) rx = 0;
    if (ry < 0) ry = 0;
    const Ps3Fmt *fi = fmt_info(r->fmt);
    return fi->block ? ((uint32_t)(ry / 4) * r->pitch + (uint32_t)(rx / 4) * (uint32_t)fi->block)
                     : ((uint32_t)ry * r->pitch + (uint32_t)rx * (uint32_t)fi->bpp);
}
METHOD(t_LockRect, 5) {
    Ps3Res *t = RES;
    uint32_t l = ARG(1);
    Ps3Res *s = tex_level_surf(t, 0, l);
    if (!s || !s->mem) return D3DERR_INVALIDCALL;
    MEM32_W(ARG(2), s->pitch);
    MEM32_W(ARG(2) + 4, s->mem + rect_mem_off(s, ARG(3)));
    s->dirty = 1;
    if (l == 0) t->dirty = 1;
    return 0;
}
METHOD(t_UnlockRect, 2) { Ps3Res *t = RES; if (t && ARG(1) == 0) t->dirty = 1; return 0; }
METHOD(t_AddDirtyRect, 2) { if (RES) RES->dirty = 1; return 0; }

METHOD(c_GetCubeMapSurface, 4) {
    Ps3Res *sr = tex_level_surf(RES, ARG(1), ARG(2));
    if (!sr) return D3DERR_INVALIDCALL;
    res_addref(sr->obj);
    MEM32_W(ARG(3), sr->obj);
    return 0;
}
METHOD(c_LockRect, 6) {
    Ps3Res *t = RES;
    uint32_t f = ARG(1), l = ARG(2);
    Ps3Res *s = tex_level_surf(t, f, l);
    if (!s || !s->mem) return D3DERR_INVALIDCALL;
    MEM32_W(ARG(3), s->pitch);
    MEM32_W(ARG(3) + 4, s->mem + rect_mem_off(s, ARG(4)));
    s->dirty = 1;
    if (f == 0 && l == 0) t->dirty = 1;
    return 0;
}
METHOD(c_UnlockRect, 3) { Ps3Res *t = RES; if (t && ARG(1) == 0 && ARG(2) == 0) t->dirty = 1; return 0; }
METHOD(c_AddDirtyRect, 3) { if (RES) RES->dirty = 1; return 0; }

METHOD(s_GetContainer, 3) {
    Ps3Res *s = RES;
    if (!s || !s->parent) return E_NOINTERFACE;
    res_addref(s->parent->obj);
    MEM32_W(ARG(2), s->parent->obj);
    return 0;
}
METHOD(s_GetDesc, 2) {
    Ps3Res *s = RES;
    if (!s) return D3DERR_INVALIDCALL;
    uint32_t d[8] = {s->fmt, RES_SURFACE, s->usage, s->pool, s->size, 0, s->w, s->h};
    for (int i = 0; i < 8; i++) MEM32_W(ARG(1) + 4 * i, d[i]);
    return 0;
}
METHOD(s_LockRect, 4) {
    Ps3Res *s = RES;
    if (!s || !s->mem) return D3DERR_INVALIDCALL;
    MEM32_W(ARG(1), s->pitch);
    MEM32_W(ARG(1) + 4, s->mem + rect_mem_off(s, ARG(2)));
    s->dirty = 1;
    if (s->parent && s->face == 0 && s->level == 0) s->parent->dirty = 1;
    return 0;
}
METHOD(s_UnlockRect, 1) {
    Ps3Res *s = RES;
    if (s) { s->dirty = 1; if (s->parent && s->face == 0 && s->level == 0) s->parent->dirty = 1; }
    return 0;
}

METHOD(b_Lock, 5) {
    Ps3Res *b = RES;
    if (!b) return D3DERR_INVALIDCALL;
    MEM32_W(ARG(3), b->mem + (ARG(1) < b->size ? ARG(1) : 0));
    return 0;
}
METHOD(b_Unlock, 1) { return 0; }
METHOD(vb_GetDesc, 2) {
    Ps3Res *b = RES;
    uint32_t v[6] = {b->fmt, 6, b->usage, b->pool, b->size, b->fmt};
    for (int i = 0; i < 6; i++) MEM32_W(ARG(1) + 4 * i, v[i]);
    return 0;
}
METHOD(ib_GetDesc, 2) {
    Ps3Res *b = RES;
    uint32_t v[5] = {b->fmt, 7, b->usage, b->pool, b->size};
    for (int i = 0; i < 5; i++) MEM32_W(ARG(1) + 4 * i, v[i]);
    return 0;
}

#define RESOURCE(i) \
    {i "::QueryInterface", r_QueryInterface}, {i "::AddRef", r_AddRef}, {i "::Release", r_Release}, \
    {i "::GetDevice", r_GetDevice}, {i "::SetPrivateData", r_SetPrivateData}, {i "::GetPrivateData", r_GetPrivateData}, \
    {i "::FreePrivateData", r_FreePrivateData}, {i "::SetPriority", r_SetPriority}, {i "::GetPriority", r_GetPriority}, \
    {i "::PreLoad", r_PreLoad}, {i "::GetType", r_GetType}

static const ComEntry tex_vt[] = {
    RESOURCE("IDirect3DTexture8"), {"IDirect3DTexture8::SetLOD", t_SetLOD}, {"IDirect3DTexture8::GetLOD", t_GetLOD},
    {"IDirect3DTexture8::GetLevelCount", t_GetLevelCount}, {"IDirect3DTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DTexture8::GetSurfaceLevel", t_GetSurfaceLevel}, {"IDirect3DTexture8::LockRect", t_LockRect},
    {"IDirect3DTexture8::UnlockRect", t_UnlockRect}, {"IDirect3DTexture8::AddDirtyRect", t_AddDirtyRect},
};
static const ComEntry cube_vt[] = {
    RESOURCE("IDirect3DCubeTexture8"), {"IDirect3DCubeTexture8::SetLOD", t_SetLOD},
    {"IDirect3DCubeTexture8::GetLOD", t_GetLOD}, {"IDirect3DCubeTexture8::GetLevelCount", t_GetLevelCount},
    {"IDirect3DCubeTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DCubeTexture8::GetCubeMapSurface", c_GetCubeMapSurface},
    {"IDirect3DCubeTexture8::LockRect", c_LockRect}, {"IDirect3DCubeTexture8::UnlockRect", c_UnlockRect},
    {"IDirect3DCubeTexture8::AddDirtyRect", c_AddDirtyRect},
};
static const ComEntry surf_vt[] = {
    {"IDirect3DSurface8::QueryInterface", r_QueryInterface}, {"IDirect3DSurface8::AddRef", r_AddRef},
    {"IDirect3DSurface8::Release", r_Release}, {"IDirect3DSurface8::GetDevice", r_GetDevice},
    {"IDirect3DSurface8::SetPrivateData", r_SetPrivateData}, {"IDirect3DSurface8::GetPrivateData", r_GetPrivateData},
    {"IDirect3DSurface8::FreePrivateData", r_FreePrivateData}, {"IDirect3DSurface8::GetContainer", s_GetContainer},
    {"IDirect3DSurface8::GetDesc", s_GetDesc}, {"IDirect3DSurface8::LockRect", s_LockRect},
    {"IDirect3DSurface8::UnlockRect", s_UnlockRect},
};
static const ComEntry vb_vt[] = {
    RESOURCE("IDirect3DVertexBuffer8"), {"IDirect3DVertexBuffer8::Lock", b_Lock},
    {"IDirect3DVertexBuffer8::Unlock", b_Unlock}, {"IDirect3DVertexBuffer8::GetDesc", vb_GetDesc},
};
static const ComEntry ib_vt[] = {
    RESOURCE("IDirect3DIndexBuffer8"), {"IDirect3DIndexBuffer8::Lock", b_Lock},
    {"IDirect3DIndexBuffer8::Unlock", b_Unlock}, {"IDirect3DIndexBuffer8::GetDesc", ib_GetDesc},
};

/* ---- 矩阵与 RSX 绘制辅助 ---- */
static void mat_ident(float *m) {
    memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}
static void mat_mul(float *out, const float *a, const float *b) {
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] +
                         a[i * 4 + 2] * b[2 * 4 + j] + a[i * 4 + 3] * b[3 * 4 + j];
    memcpy(out, r, 64);
}
static void mat_transpose(float *out, const float *m) {
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            out[i * 4 + j] = m[j * 4 + i];
}

static u16 gcm_blend(uint32_t b) {
    switch (b) {
    case 1: return GCM_ZERO;
    case 2: return GCM_ONE;
    case 3: return GCM_SRC_COLOR;
    case 4: return GCM_ONE_MINUS_SRC_COLOR;
    case 5: return GCM_SRC_ALPHA;
    case 6: return GCM_ONE_MINUS_SRC_ALPHA;
    case 7: return GCM_DST_ALPHA;
    case 8: return GCM_ONE_MINUS_DST_ALPHA;
    case 9: return GCM_DST_COLOR;
    case 10: return GCM_ONE_MINUS_DST_COLOR;
    case 11: return GCM_SRC_ALPHA_SATURATE;
    case 12: return GCM_SRC_ALPHA;
    case 13: return GCM_ONE_MINUS_SRC_ALPHA;
    default: return GCM_ONE;
    }
}

static u16 gcm_blend_op(uint32_t op) {
    switch (op) {
    case 2: return GCM_FUNC_SUBTRACT;
    case 3: return GCM_FUNC_REVERSE_SUBTRACT;
    case 4: return GCM_FUNC_MIN;
    case 5: return GCM_FUNC_MAX;
    default: return GCM_FUNC_ADD;
    }
}

static u8 gcm_prim(uint32_t pt) {
    switch (pt) {
    case 1: return GCM_TYPE_POINTS;
    case 2: return GCM_TYPE_LINES;
    case 3: return GCM_TYPE_LINE_STRIP;
    case 4: return GCM_TYPE_TRIANGLES;
    case 5: return GCM_TYPE_TRIANGLE_STRIP;
    case 6: return GCM_TYPE_TRIANGLE_FAN;
    default: return GCM_TYPE_TRIANGLES;
    }
}

static uint32_t prim_verts(uint32_t pt, uint32_t count) {
    switch (pt) {
    case 1: return count;
    case 2: return count * 2;
    case 3: return count + 1;
    case 4: return count * 3;
    case 5: case 6: return count + 2;
    default: return count * 3;
    }
}

typedef struct {
    float x, y, z, w;
    float r, g, b, a;
    float u, v, s, t;
} Ps3Vtx;

/* 直接写入 NV4097_SET_TRANSFORM_CONSTANT_LOAD (0x1EFC) FIFO 命令，绕过 librsx 中的 fctidz 截断 bug */
static void rsx_set_vp_consts4f(gcmContextData *c, u32 start, u32 count4, const f32 *data) {
    u32 words = count4 * 6;
    if (c->current + words > c->end) rsx_fifo_wrap_now();
    u32 *p = c->current;
    for (u32 i = 0; i < count4; i++) {
        const u32 *d = (const u32 *)(data + i * 4);
        p[0] = (5u << 18) | 0x1EFCu;
        p[1] = start + i;
        p[2] = d[0];
        p[3] = d[1];
        p[4] = d[2];
        p[5] = d[3];
        p += 6;
    }
    c->current = p;
}

static void rsx_unbind_stale_vattrs(uint16_t new_mask) {
    uint16_t stale = rsx_bound_vattr_mask & (uint16_t)(~new_mask);
    if (stale) {
        for (u8 a = 0; a < 16; a++) {
            if (stale & (1u << a))
                rsxBindVertexArrayAttrib(gcm_ctx, a, 0, 0, 0, 0, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        }
    }
    rsx_bound_vattr_mask = new_mask;
}

static void rsx_upload_vp_consts(int base, int count, const float (*src)[4]) {
    int run_start = -1;
    for (int i = 0; i < count; i++) {
        int k = base + i;
        int dirty = !rsx_vsc_valid[k] || memcmp(rsx_vsc_cache[k], src[i], 16) != 0;
        if (dirty) {
            if (run_start < 0) run_start = k;
            memcpy(rsx_vsc_cache[k], src[i], 16);
            rsx_vsc_valid[k] = 1;
            if (k < 4) rsx_cache.mvp_valid = 0;
        } else if (run_start >= 0) {
            rsx_set_vp_consts4f(gcm_ctx, (u32)run_start, (u32)(k - run_start), &rsx_vsc_cache[run_start][0]);
            run_start = -1;
        }
    }
    if (run_start >= 0) {
        rsx_set_vp_consts4f(gcm_ctx, (u32)run_start, (u32)(base + count - run_start), &rsx_vsc_cache[run_start][0]);
    }
}


static float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

static inline uint16_t rd_u16le(const uint8_t *p) {
    uint16_t v; memcpy(&v, p, 2);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap16(v);
#endif
    return v;
}
static inline uint32_t rd_u32le(const uint8_t *p) {
    uint32_t v; memcpy(&v, p, 4);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap32(v);
#endif
    return v;
}
static inline float rd_f32le(const uint8_t *p) {
    uint32_t u = rd_u32le(p);
    float f; memcpy(&f, &u, 4);
    return f;
}

/* 直接从宿主指针读取单个 D3D8 顶点属性寄存器 v[0..15]，避免逐字节 XBOX_PTR 查表 */
static inline void read_vs_attr_ptr(const uint8_t *p, int type, float out[4]) {
    switch (type & 7) {
    case 0: /* FLOAT1 */
        out[0] = rd_f32le(p); out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 1: /* FLOAT2 */
        out[0] = rd_f32le(p); out[1] = rd_f32le(p + 4); out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 2: /* FLOAT3 */
        out[0] = rd_f32le(p); out[1] = rd_f32le(p + 4); out[2] = rd_f32le(p + 8); out[3] = 1.0f;
        break;
    case 3: /* FLOAT4 */
        out[0] = rd_f32le(p); out[1] = rd_f32le(p + 4); out[2] = rd_f32le(p + 8); out[3] = rd_f32le(p + 12);
        break;
    case 4: { /* D3DCOLOR (BGRA 小端 32-bit -> RGBA [0..1]) */
        uint32_t c = rd_u32le(p);
        out[0] = ((c >> 16) & 0xFF) * (1.0f / 255.0f);
        out[1] = ((c >> 8) & 0xFF) * (1.0f / 255.0f);
        out[2] = (c & 0xFF) * (1.0f / 255.0f);
        out[3] = ((c >> 24) & 0xFF) * (1.0f / 255.0f);
        break;
    }
    case 5: { /* UBYTE4 */
        uint32_t c = rd_u32le(p);
        out[0] = (float)(c & 0xFF);
        out[1] = (float)((c >> 8) & 0xFF);
        out[2] = (float)((c >> 16) & 0xFF);
        out[3] = (float)((c >> 24) & 0xFF);
        break;
    }
    case 6: /* SHORT2 */
        out[0] = (float)(int16_t)rd_u16le(p);
        out[1] = (float)(int16_t)rd_u16le(p + 2);
        out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 7: /* SHORT4 */
        out[0] = (float)(int16_t)rd_u16le(p);
        out[1] = (float)(int16_t)rd_u16le(p + 2);
        out[2] = (float)(int16_t)rd_u16le(p + 4);
        out[3] = (float)(int16_t)rd_u16le(p + 6);
        break;
    }
}

/* 内联快速平方根倒数（2 次牛顿迭代可达完整 IEEE-754 float32 精度，避免 libm sqrtf 调用） */
static inline float fast_rsq(float x) {
    if (x <= 0.0f) return 3.0e38f;
    float xhalf = 0.5f * x;
    uint32_t i;
    memcpy(&i, &x, 4);
    i = 0x5f3759dfu - (i >> 1);
    float y;
    memcpy(&y, &i, 4);
    y = y * (1.5f - xhalf * y * y);
    y = y * (1.5f - xhalf * y * y);
    return y;
}

static inline int fast_round_a0(float x) {
    return (x >= 0.0f) ? (int)(x + 0.5f) : (int)(x - 0.5f);
}

/* 零拷贝源操作数读取：mode==0（最常见直通）直接返回寄存器指针，避免每次 16 字节值拷贝 */
static inline const float *vs_src_ptr(uint8_t type, uint16_t n, uint8_t sw, uint8_t mode, uint8_t rel,
                                      const Vec4 regs[15], const Vec4 vin[16],
                                      const Vec4 c[96], int a0, float tmp[4]) {
    static const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float *b = zero4;
    if (type == 0) b = regs[n].f;
    else if (type == 1) b = vin[n].f;
    else if (type == 2) {
        int idx = rel ? (a0 + (int)n) : (int)n;
        if ((unsigned)idx < 96u) b = c[idx].f;
    }
    if (mode == 0) return b;
    if (mode == 2) {
        float x = b[sw & 3];
        tmp[0] = x; tmp[1] = x; tmp[2] = x; tmp[3] = x;
        return tmp;
    }
    if (mode == 1) {
        tmp[0] = -b[0]; tmp[1] = -b[1]; tmp[2] = -b[2]; tmp[3] = -b[3];
        return tmp;
    }
    if (mode == 3) {
        float x = -b[sw & 3];
        tmp[0] = x; tmp[1] = x; tmp[2] = x; tmp[3] = x;
        return tmp;
    }
    if (mode == 4) {
        tmp[0] = b[sw & 3]; tmp[1] = b[(sw >> 2) & 3];
        tmp[2] = b[(sw >> 4) & 3]; tmp[3] = b[(sw >> 6) & 3];
        return tmp;
    }
    tmp[0] = -b[sw & 3]; tmp[1] = -b[(sw >> 2) & 3];
    tmp[2] = -b[(sw >> 4) & 3]; tmp[3] = -b[(sw >> 6) & 3];
    return tmp;
}

/* 在 PPU CPU 上逐顶点执行预解码的 D3D8 vs_1_1 指令（零拷贝指针直读 + 展开矩阵乘 + 内联 a0 取整 + 快速 rsq） */
static void eval_vs_1_1(const Ps3VS *vs, const Vec4 vin[16], const Vec4 c[96],
                        Vec4 *oPos_out, Vec4 *oD0_out, Vec4 *oT0_out) {
    Vec4 regs[15];
    int max_r = vs->max_r;
    for (int k = 0; k <= max_r; k++) {
        regs[k].f[0] = 0.0f; regs[k].f[1] = 0.0f; regs[k].f[2] = 0.0f; regs[k].f[3] = 0.0f;
    }
    regs[12].f[0] = 0.0f; regs[12].f[1] = 0.0f; regs[12].f[2] = 0.0f; regs[12].f[3] = 1.0f; /* oPos */
    regs[13].f[0] = 1.0f; regs[13].f[1] = 1.0f; regs[13].f[2] = 1.0f; regs[13].f[3] = 1.0f; /* oD0 */
    regs[14].f[0] = 0.0f; regs[14].f[1] = 0.0f; regs[14].f[2] = 0.0f; regs[14].f[3] = 1.0f; /* oT0 */
    int a0 = 0;

    const Ps3VsInst *insts = vs->insts;
    int n_insts = vs->n_insts;
    for (int i = 0; i < n_insts; i++) {
        const Ps3VsInst *ins = &insts[i];
        float t0[4], t1[4], t2[4];
        const float *p0 = NULL, *p1 = NULL, *p2 = NULL;
        if (ins->n_src >= 1)
            p0 = vs_src_ptr(ins->src_type[0], ins->src_idx[0], ins->src_swz[0], ins->src_mode[0], ins->src_rel[0], regs, vin, c, a0, t0);
        if (ins->n_src >= 2 && (ins->op < 20 || ins->op > 24))
            p1 = vs_src_ptr(ins->src_type[1], ins->src_idx[1], ins->src_swz[1], ins->src_mode[1], ins->src_rel[1], regs, vin, c, a0, t1);
        if (ins->n_src >= 3)
            p2 = vs_src_ptr(ins->src_type[2], ins->src_idx[2], ins->src_swz[2], ins->src_mode[2], ins->src_rel[2], regs, vin, c, a0, t2);

        uint8_t dslot = ins->dst_slot;
        uint8_t mask = ins->dst_mask;
        float r0, r1, r2, r3;

        switch (ins->op) {
        case 1: /* mov */
            if (dslot == 15) { a0 = fast_round_a0(p0[0]); continue; }
            r0 = p0[0]; r1 = p0[1]; r2 = p0[2]; r3 = p0[3];
            break;
        case 2: /* add */
            r0 = p0[0] + p1[0]; r1 = p0[1] + p1[1];
            r2 = p0[2] + p1[2]; r3 = p0[3] + p1[3];
            break;
        case 3: /* sub */
            r0 = p0[0] - p1[0]; r1 = p0[1] - p1[1];
            r2 = p0[2] - p1[2]; r3 = p0[3] - p1[3];
            break;
        case 4: /* mad */
            r0 = p0[0] * p1[0] + p2[0]; r1 = p0[1] * p1[1] + p2[1];
            r2 = p0[2] * p1[2] + p2[2]; r3 = p0[3] * p1[3] + p2[3];
            break;
        case 5: /* mul */
            r0 = p0[0] * p1[0]; r1 = p0[1] * p1[1];
            r2 = p0[2] * p1[2]; r3 = p0[3] * p1[3];
            break;
        case 6: { /* rcp */
            float v = (p0[3] == 0.0f) ? 3.0e38f : (1.0f / p0[3]);
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 7: { /* rsq */
            float v = fast_rsq(fabsf(p0[3]));
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 8: { /* dp3 */
            float d = p0[0] * p1[0] + p0[1] * p1[1] + p0[2] * p1[2];
            if (dslot < 15) {
                float *df = regs[dslot].f;
                if (mask == 1) df[0] = d;
                else if (mask == 2) df[1] = d;
                else if (mask == 4) df[2] = d;
                else if (mask == 8) df[3] = d;
                else if (mask == 0xFu) { df[0] = d; df[1] = d; df[2] = d; df[3] = d; }
                else {
                    if (mask & 1) df[0] = d;
                    if (mask & 2) df[1] = d;
                    if (mask & 4) df[2] = d;
                    if (mask & 8) df[3] = d;
                }
            } else {
                a0 = fast_round_a0(d);
            }
            continue;
        }
        case 9: { /* dp4 */
            float d = p0[0] * p1[0] + p0[1] * p1[1] + p0[2] * p1[2] + p0[3] * p1[3];
            if (dslot < 15) {
                float *df = regs[dslot].f;
                if (mask == 1) df[0] = d;
                else if (mask == 2) df[1] = d;
                else if (mask == 4) df[2] = d;
                else if (mask == 8) df[3] = d;
                else if (mask == 0xFu) { df[0] = d; df[1] = d; df[2] = d; df[3] = d; }
                else {
                    if (mask & 1) df[0] = d;
                    if (mask & 2) df[1] = d;
                    if (mask & 4) df[2] = d;
                    if (mask & 8) df[3] = d;
                }
            } else {
                a0 = fast_round_a0(d);
            }
            continue;
        }
        case 10: /* min */
            r0 = p0[0] < p1[0] ? p0[0] : p1[0];
            r1 = p0[1] < p1[1] ? p0[1] : p1[1];
            r2 = p0[2] < p1[2] ? p0[2] : p1[2];
            r3 = p0[3] < p1[3] ? p0[3] : p1[3];
            break;
        case 11: /* max */
            r0 = p0[0] > p1[0] ? p0[0] : p1[0];
            r1 = p0[1] > p1[1] ? p0[1] : p1[1];
            r2 = p0[2] > p1[2] ? p0[2] : p1[2];
            r3 = p0[3] > p1[3] ? p0[3] : p1[3];
            break;
        case 12: /* slt */
            r0 = p0[0] < p1[0] ? 1.0f : 0.0f;
            r1 = p0[1] < p1[1] ? 1.0f : 0.0f;
            r2 = p0[2] < p1[2] ? 1.0f : 0.0f;
            r3 = p0[3] < p1[3] ? 1.0f : 0.0f;
            break;
        case 13: /* sge */
            r0 = p0[0] >= p1[0] ? 1.0f : 0.0f;
            r1 = p0[1] >= p1[1] ? 1.0f : 0.0f;
            r2 = p0[2] >= p1[2] ? 1.0f : 0.0f;
            r3 = p0[3] >= p1[3] ? 1.0f : 0.0f;
            break;
        case 14: { /* exp */
            float v = exp2f(p0[3]);
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 15: case 79: { /* log / logp */
            float a = fabsf(p0[3]);
            float v = (a == 0.0f) ? -3.0e38f : log2f(a);
            r0 = v; r1 = v; r2 = v; r3 = v;
            break;
        }
        case 16: { /* lit */
            float d = p0[0] > 0.0f ? p0[0] : 0.0f;
            float p = p0[3] < -127.9961f ? -127.9961f : (p0[3] > 127.9961f ? 127.9961f : p0[3]);
            r0 = 1.0f; r1 = d;
            r2 = (p0[0] > 0.0f && p0[1] > 0.0f) ? powf(p0[1], p) : 0.0f;
            r3 = 1.0f;
            break;
        }
        case 17: /* dst */
            r0 = 1.0f; r1 = p0[1] * p1[1]; r2 = p0[2]; r3 = p1[3];
            break;
        case 19: /* frc */
            r0 = p0[0] - floorf(p0[0]);
            r1 = p0[1] - floorf(p0[1]);
            r2 = p0[2] - floorf(p0[2]);
            r3 = p0[3] - floorf(p0[3]);
            break;
        case 78: { /* expp */
            float f = floorf(p0[3]);
            r0 = exp2f(f); r1 = p0[3] - f; r2 = exp2f(p0[3]); r3 = 1.0f;
            break;
        }
        case 20: case 21: case 22: case 23: case 24: { /* m4x4, m4x3, m3x4, m3x3, m3x2 */
            uint8_t mtype = ins->src_type[1];
            int base_idx = (int)ins->src_idx[1] + (ins->src_rel[1] ? a0 : 0);
            const Vec4 *mb = NULL;
            int limit = 0;
            if (mtype == 2) { mb = c; limit = 96; }
            else if (mtype == 0) { mb = regs; limit = 12; }
            r0 = r1 = r2 = r3 = 0.0f;
            if (mb && (unsigned)base_idx < (unsigned)limit) {
                float x = p0[0], y = p0[1], z = p0[2], w = p0[3];
                if (ins->op == 20 && base_idx + 3 < limit) { /* m4x4 热点展开 */
                    const float *m0 = mb[base_idx + 0].f, *m1 = mb[base_idx + 1].f;
                    const float *m2 = mb[base_idx + 2].f, *m3 = mb[base_idx + 3].f;
                    r0 = x * m0[0] + y * m0[1] + z * m0[2] + w * m0[3];
                    r1 = x * m1[0] + y * m1[1] + z * m1[2] + w * m1[3];
                    r2 = x * m2[0] + y * m2[1] + z * m2[2] + w * m2[3];
                    r3 = x * m3[0] + y * m3[1] + z * m3[2] + w * m3[3];
                } else if (ins->op == 21 && base_idx + 2 < limit) { /* m4x3 蒙皮热点展开 */
                    const float *m0 = mb[base_idx + 0].f, *m1 = mb[base_idx + 1].f, *m2 = mb[base_idx + 2].f;
                    r0 = x * m0[0] + y * m0[1] + z * m0[2] + w * m0[3];
                    r1 = x * m1[0] + y * m1[1] + z * m1[2] + w * m1[3];
                    r2 = x * m2[0] + y * m2[1] + z * m2[2] + w * m2[3];
                } else if (ins->op == 23 && base_idx + 2 < limit) { /* m3x3 法线蒙皮热点展开 */
                    const float *m0 = mb[base_idx + 0].f, *m1 = mb[base_idx + 1].f, *m2 = mb[base_idx + 2].f;
                    r0 = x * m0[0] + y * m0[1] + z * m0[2];
                    r1 = x * m1[0] + y * m1[1] + z * m1[2];
                    r2 = x * m2[0] + y * m2[1] + z * m2[2];
                } else {
                    static const int rows[5] = {4, 3, 4, 3, 2};
                    static const int dims[5] = {4, 4, 3, 3, 3};
                    int nr = rows[ins->op - 20], dim = dims[ins->op - 20];
                    float out4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                    for (int row = 0; row < nr && base_idx + row < limit; row++) {
                        const float *mv = mb[base_idx + row].f;
                        float d = x * mv[0] + y * mv[1] + z * mv[2];
                        if (dim == 4) d += w * mv[3];
                        out4[row] = d;
                    }
                    r0 = out4[0]; r1 = out4[1]; r2 = out4[2]; r3 = out4[3];
                }
            }
            break;
        }
        default:
            continue;
        }

        if (dslot == 15) {
            a0 = fast_round_a0(r0);
        } else {
            float *dst = regs[dslot].f;
            if (mask == 0xFu) {
                dst[0] = r0; dst[1] = r1; dst[2] = r2; dst[3] = r3;
            } else {
                if (mask & 1) dst[0] = r0;
                if (mask & 2) dst[1] = r1;
                if (mask & 4) dst[2] = r2;
                if (mask & 8) dst[3] = r3;
            }
        }
    }
    *oPos_out = regs[12];
    *oD0_out = regs[13];
    *oT0_out = regs[14];
}

static u32 gcm_remap_for_fmt(uint32_t fmt) {
    u32 t_r = GCM_TEXTURE_REMAP_TYPE_REMAP, c_r = GCM_TEXTURE_REMAP_COLOR_R;
    u32 t_g = GCM_TEXTURE_REMAP_TYPE_REMAP, c_g = GCM_TEXTURE_REMAP_COLOR_G;
    u32 t_b = GCM_TEXTURE_REMAP_TYPE_REMAP, c_b = GCM_TEXTURE_REMAP_COLOR_B;
    u32 t_a = GCM_TEXTURE_REMAP_TYPE_REMAP, c_a = GCM_TEXTURE_REMAP_COLOR_A;
    switch (fmt) {
    case FMT_X8R8G8B8: case FMT_X1R5G5B5: case FMT_X4R4G4B4:
        t_a = GCM_TEXTURE_REMAP_TYPE_ONE;
        break;
    case FMT_L8:
        c_r = c_g = c_b = GCM_TEXTURE_REMAP_COLOR_B;
        t_a = GCM_TEXTURE_REMAP_TYPE_ONE;
        break;
    case FMT_A8:
        t_r = t_g = t_b = GCM_TEXTURE_REMAP_TYPE_ZERO;
        c_a = GCM_TEXTURE_REMAP_COLOR_B;
        break;
    case FMT_A8L8:
        c_r = c_g = c_b = GCM_TEXTURE_REMAP_COLOR_B;
        c_a = GCM_TEXTURE_REMAP_COLOR_G;
        break;
    default:
        break;
    }
    return ((t_b << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) | (t_g << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
            (t_r << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) | (t_a << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
            (c_b << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) | (c_g << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
            (c_r << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) | (c_a << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
}

/* 像素着色器分类（识别 SH4 玻璃/反光/窗口半透明覆盖层使用的 c0.w 常量透明着色器） */
enum { PS_DEFAULT = 0, PS_CONST_ALPHA = 1, PS_MUL_CONST_ALPHA = 2 };
static uint8_t ps_kind[256];

/* 索引绘制顶点压缩表：跳过未被索引引用的顶点，大幅减少过场中共享大 VB 的软解顶点数 */
static uint16_t vtx_gen[65536];
static uint16_t vtx_remap[65536];
static uint16_t vtx_src_list[65536];
static uint16_t remap_ib16[65536];
static uint16_t cur_vtx_gen;

static void rsx_draw_common(uint32_t pt, uint32_t n_verts, uint32_t stream_va, uint32_t stride,
                            uint32_t idx_va, int idx_32, uint32_t n_prims, uint32_t base_vtx, uint32_t min_vtx) {
    if (!n_verts || !n_prims || !stream_va) return;
    frame_draws++;

    Ps3VS *vs = vs_of(dev->vs);
    uint32_t fvf = dev->vs < 0xF0000000u ? dev->vs : 0;
    int rhw = fvf ? ((fvf & 0x0E) == 0x04) : (vs && !vs->has_func && vs->pos_type == 3);
    uint8_t psk = (dev->ps && dev->ps < 256) ? ps_kind[dev->ps] : PS_DEFAULT;
    float ps_a = clamp01(dev->psc[0][3]);

    uint32_t cop = dev->tss[0][1];    /* D3DTSS_COLOROP: 1=DISABLE, 2=SELECTARG1, 3=SELECTARG2, 4=MOD, 5=MOD2X, 6=MOD4X */
    uint32_t carg1_raw = dev->tss[0][2], carg1 = carg1_raw & 0xFu;
    uint32_t carg2_raw = dev->tss[0][3], carg2 = carg2_raw & 0xFu;
    uint32_t aop = dev->tss[0][4];    /* D3DTSS_ALPHAOP */
    uint32_t aarg1_raw = dev->tss[0][5], aarg1 = aarg1_raw & 0xFu;
    uint32_t aarg2_raw = dev->tss[0][6], aarg2 = aarg2_raw & 0xFu;
    uint32_t tf = dev->rs[60];        /* D3DRS_TEXTUREFACTOR */
    float tf_r = ((tf >> 16) & 0xFF) * (1.0f / 255.0f);
    float tf_g = ((tf >> 8) & 0xFF) * (1.0f / 255.0f);
    float tf_b = (tf & 0xFF) * (1.0f / 255.0f);
    float tf_a = ((tf >> 24) & 0xFF) * (1.0f / 255.0f);

    /* D3D8 规范：COLOROP == D3DTOP_DISABLE (1) 会关闭整个阶段 0（包括 ALPHAOP），颜色与透明度均直通顶点漫反射 */
    int stg0_on = (cop != 1);
    int col_uses_tex = stg0_on && ((cop == 2) ? (carg1 == 2) : (cop == 3) ? (carg2 == 2) : (carg1 == 2 || carg2 == 2));
    int alp_uses_tex = stg0_on && (aop != 1) && ((aop == 2) ? (aarg1 == 2) : (aop == 3) ? (aarg2 == 2) : (aarg1 == 2 || aarg2 == 2));
    int use_tex = (dev->ps != 0) || col_uses_tex || alp_uses_tex;
    int col_tex_only = (!dev->ps) && stg0_on && ((cop == 2 && carg1 == 2) || (cop == 3 && carg2 == 2));
    int col_tfactor = (!dev->ps) && stg0_on && (((cop == 2) && carg1 == 3) || ((cop == 3) && carg2 == 3) ||
                                                ((cop >= 4 && cop <= 6) && (carg1 == 3 || carg2 == 3)));
    int alp_tex_only = (!dev->ps) && stg0_on && ((aop == 2 && aarg1 == 2) || (aop == 3 && aarg2 == 2));
    int alp_tfactor = (!dev->ps) && stg0_on && (((aop == 2) && aarg1 == 3) || ((aop == 3) && aarg2 == 3) ||
                                                ((aop >= 4 && aop <= 6) && (aarg1 == 3 || aarg2 == 3)));
    int col_comp = (!dev->ps && stg0_on && !col_tex_only) && (
        (cop == 2 && (carg1_raw & 0x10u)) ||
        (cop == 3 && (carg2_raw & 0x10u)) ||
        (cop >= 4 && cop <= 6 && ((carg1 != 2 && (carg1_raw & 0x10u)) || (carg2 != 2 && (carg2_raw & 0x10u)))));
    int alp_comp = (!dev->ps && stg0_on && !alp_tex_only) && (
        (aop == 2 && (aarg1_raw & 0x10u)) ||
        (aop == 3 && (aarg2_raw & 0x10u)) ||
        (aop >= 4 && aop <= 6 && ((aarg1 != 2 && (aarg1_raw & 0x10u)) || (aarg2 != 2 && (aarg2_raw & 0x10u)))));

    /* 索引绘制先扫描实际引用范围/唯一顶点集合，避免对大 VB 中未引用的顶点执行 CPU 着色 */
    u32 n_idx = idx_va ? prim_verts(pt, n_prims) : 0;
    const uint8_t *ib_ptr = idx_va ? (const uint8_t *)GPTR(idx_va) : NULL;
    uint32_t vtx_lo = 0, shade_verts = n_verts;
    int use_remap = 0;
    int have_ib16_cache = 0;
    if (idx_va && n_idx > 0) {
        /* 单遍扫描索引并直接压缩唯一顶点集合（同时缓存重映射后的 16-bit 索引），彻底跳过未引用顶点并消除 2-3 次重复扫描 */
        if (n_verts > 32 && n_verts <= 65536 && n_idx <= 65536) {
            if (++cur_vtx_gen == 0) {
                memset(vtx_gen, 0, sizeof vtx_gen);
                cur_vtx_gen = 1;
            }
            uint32_t nu = 0;
            if (idx_32) {
                for (u32 k = 0; k < n_idx; k++) {
                    u32 idx = rd_u32le(ib_ptr + k * 4);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (vtx_gen[idx] != cur_vtx_gen) {
                        vtx_gen[idx] = cur_vtx_gen;
                        vtx_remap[idx] = (uint16_t)nu;
                        vtx_src_list[nu++] = (uint16_t)idx;
                    }
                }
            } else {
                for (u32 k = 0; k < n_idx; k++) {
                    u32 idx = rd_u16le(ib_ptr + k * 2);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (vtx_gen[idx] != cur_vtx_gen) {
                        vtx_gen[idx] = cur_vtx_gen;
                        vtx_remap[idx] = (uint16_t)nu;
                        vtx_src_list[nu++] = (uint16_t)idx;
                    }
                    remap_ib16[k] = vtx_remap[idx];
                }
                have_ib16_cache = 1;
            }
            use_remap = 1;
            shade_verts = nu;
        } else {
            uint32_t lo = n_verts - 1, hi = 0;
            if (idx_32) {
                for (u32 k = 0; k < n_idx; k++) {
                    u32 idx = rd_u32le(ib_ptr + k * 4);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (idx < lo) lo = idx;
                    if (idx > hi) hi = idx;
                }
            } else {
                for (u32 k = 0; k < n_idx; k++) {
                    u32 idx = rd_u16le(ib_ptr + k * 2);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    if (idx < lo) lo = idx;
                    if (idx > hi) hi = idx;
                }
            }
            vtx_lo = lo;
            shade_verts = hi - lo + 1;
        }
    }
    if (!shade_verts) return;

    int use_hw_vs = (vs && vs->has_func && vs->hw_vp != NULL && vs->n_active_in > 0);
    u32 hw_stride = use_hw_vs ? (u32)(vs->n_active_in * 16) : (u32)sizeof(Ps3Vtx);

    /* 提前确保单次绘制（含硬件 VP/常量上传）不会在帧中途撞上 480 KB FIFO 上限触发 cellGcmCallback 死锁 */
    rsx_fifo_ensure(32 * 1024);

    /* 提前同时预留顶点与索引缓冲，避免写入索引时触发回绕覆盖刚写入的顶点数据 */
    u32 vbytes = ((u32)(shade_verts * hw_stride) + 15u) & ~15u;
    u32 ibytes = idx_va ? (((n_idx * (idx_32 ? 4u : 2u)) + 15u) & ~15u) : 0;
    rsx_scratch_reserve(vbytes + ibytes);

    u32 vbuf_off = 0;
    u8 *vout_raw = (u8 *)rsx_scratch_alloc(shade_verts * hw_stride, &vbuf_off);
    Ps3Vtx *vout = (Ps3Vtx *)vout_raw;

    /* 在 L1 栈缓冲批量组装顶点再顺序拷贝至 RSX 显存，避免逐字段写未缓存显存 */
    Ps3Vtx vbatch[32];
    int n_act = 0;
    uint8_t act_reg[16];
    float hw_col_scale[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float hw_col_bias[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (vs && vs->has_func) {
        /* 合并顶点声明内嵌常量（D3DVSD_CONST）到设备常量槽 */
        if (vs->has_consts) {
            for (int k = 0; k < 96; k++)
                if (vs->const_set[k]) memcpy(dev->vsc[k], vs->consts[k], 16);
        }

        /* 预先解析各活跃输入属性的宿主基址、步长与类型，移出逐顶点内循环 */
        const uint8_t *st_ptr[16];
        uint32_t st_stride[16];
        st_ptr[0] = (const uint8_t *)GPTR(stream_va);
        st_stride[0] = stride;
        for (int s = 1; s < 16; s++) {
            Ps3Res *vb = res_of(dev->stream[s]);
            st_ptr[s] = vb ? (const uint8_t *)GPTR(vb->mem + (base_vtx + min_vtx) * dev->stride[s]) : NULL;
            st_stride[s] = dev->stride[s];
        }
        n_act = vs->n_active_in;
        const uint8_t *act_ptr[16];
        uint32_t act_stride[16];
        int act_type[16];
        for (int a = 0; a < n_act; a++) {
            uint8_t reg = vs->active_regs[a];
            int st = vs->in[reg].stream;
            act_reg[a] = reg;
            act_type[a] = vs->in[reg].type;
            if (st >= 0 && st < 16 && st_ptr[st]) {
                act_ptr[a] = st_ptr[st] + (uint32_t)vs->in[reg].off;
                act_stride[a] = st_stride[st];
            } else {
                act_ptr[a] = NULL;
                act_stride[a] = 0;
            }
        }

        int col_mode = col_tex_only ? 1 : (col_tfactor ? 2 : 0);
        int alp_mode = (psk == PS_CONST_ALPHA || psk == PS_MUL_CONST_ALPHA) ? 3 :
                       (alp_tex_only ? 1 : (alp_tfactor ? 2 : 0));

        if (use_hw_vs) {
            frame_hw_vs_verts += shade_verts;
            if (col_mode == 0) {
                float sc = col_comp ? -1.0f : 1.0f, bs = col_comp ? 1.0f : 0.0f;
                hw_col_scale[0] = hw_col_scale[1] = hw_col_scale[2] = sc;
                hw_col_bias[0] = hw_col_bias[1] = hw_col_bias[2] = bs;
            } else if (col_mode == 1) {
                float bs = col_comp ? 0.0f : 1.0f;
                hw_col_scale[0] = hw_col_scale[1] = hw_col_scale[2] = 0.0f;
                hw_col_bias[0] = hw_col_bias[1] = hw_col_bias[2] = bs;
            } else {
                hw_col_scale[0] = hw_col_scale[1] = hw_col_scale[2] = 0.0f;
                hw_col_bias[0] = col_comp ? (1.0f - tf_r) : tf_r;
                hw_col_bias[1] = col_comp ? (1.0f - tf_g) : tf_g;
                hw_col_bias[2] = col_comp ? (1.0f - tf_b) : tf_b;
            }
            if (alp_mode == 0) {
                hw_col_scale[3] = alp_comp ? -1.0f : 1.0f;
                hw_col_bias[3] = alp_comp ? 1.0f : 0.0f;
            } else {
                float av = (alp_mode == 3) ? ps_a : (alp_mode == 1 ? 1.0f : tf_a);
                hw_col_scale[3] = 0.0f;
                hw_col_bias[3] = alp_comp ? (1.0f - av) : av;
            }

            /* 仅打包着色器实际读取的 v[reg] 原始属性至 RSX 显存，由 NV40 硬件顶点单元执行 vs_1_1 */
            float hw_batch[16 * 16 * 4];
            int floats_per_vtx = n_act * 4;
            for (uint32_t base = 0; base < shade_verts; base += 16) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 16) cnt = 16;
                float *dst = hw_batch;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    for (int a = 0; a < n_act; a++) {
                        if (act_ptr[a]) {
                            read_vs_attr_ptr(act_ptr[a] + src_i * act_stride[a], act_type[a], dst);
                        } else {
                            dst[0] = 0.0f; dst[1] = 0.0f; dst[2] = 0.0f; dst[3] = 1.0f;
                        }
                        dst += 4;
                    }
                }
                memcpy(vout_raw + base * hw_stride, hw_batch, (size_t)cnt * (size_t)floats_per_vtx * 4u);
            }
        } else {
            frame_vs_verts += shade_verts;
            frame_vs_insts += (uint64_t)shade_verts * (uint64_t)vs->n_insts;
            const Vec4 *vsc_vec = (const Vec4 *)dev->vsc;
            for (uint32_t base = 0; base < shade_verts; base += 32) {
                uint32_t cnt = shade_verts - base;
                if (cnt > 32) cnt = 32;
                for (uint32_t b = 0; b < cnt; b++) {
                    uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                    Vec4 vin[16];
                    for (int a = 0; a < n_act; a++) {
                        uint8_t reg = act_reg[a];
                        if (act_ptr[a]) {
                            read_vs_attr_ptr(act_ptr[a] + src_i * act_stride[a], act_type[a], vin[reg].f);
                        } else {
                            vin[reg].f[0] = 0.0f; vin[reg].f[1] = 0.0f; vin[reg].f[2] = 0.0f; vin[reg].f[3] = 1.0f;
                        }
                    }
                    Vec4 oPos, oD0, oT0;
                    eval_vs_1_1(vs, vin, vsc_vec, &oPos, &oD0, &oT0);
                    Ps3Vtx *vo = &vbatch[b];
                    vo->x = oPos.f[0]; vo->y = oPos.f[1]; vo->z = oPos.f[2]; vo->w = oPos.f[3];
                    if (col_mode == 0) {
                        vo->r = clamp01(oD0.f[0]); vo->g = clamp01(oD0.f[1]); vo->b = clamp01(oD0.f[2]);
                    } else if (col_mode == 1) {
                        vo->r = 1.0f; vo->g = 1.0f; vo->b = 1.0f;
                    } else {
                        vo->r = tf_r; vo->g = tf_g; vo->b = tf_b;
                    }
                    if (col_comp) { vo->r = 1.0f - vo->r; vo->g = 1.0f - vo->g; vo->b = 1.0f - vo->b; }
                    vo->a = (alp_mode == 3) ? ps_a : ((alp_mode == 0) ? clamp01(oD0.f[3]) : (alp_mode == 1 ? 1.0f : tf_a));
                    if (alp_comp) vo->a = 1.0f - vo->a;
                    vo->u = oT0.f[0];
                    vo->v = oT0.f[1];
                    vo->s = 0.0f;
                    vo->t = 1.0f;
                }
                memcpy(vout + base, vbatch, cnt * sizeof(Ps3Vtx));
            }
        }
    } else {
        int has_normal = (fvf & 0x10) != 0;
        int has_diffuse = fvf ? ((fvf & 0x40) != 0) : (vs && vs->diff_off >= 0);
        int has_spec = (fvf & 0x80) != 0;
        int n_tex = fvf ? ((fvf >> 8) & 0xF) : (vs && vs->tex_off >= 0 ? 1 : 0);

        uint32_t pos_off = vs ? (uint32_t)vs->pos_off : 0;
        uint32_t pos_sz = rhw ? 16 : 12;
        uint32_t diff_off = vs ? (uint32_t)(vs->diff_off >= 0 ? vs->diff_off : 0) : (pos_sz + (has_normal ? 12 : 0));
        uint32_t tex_off = vs ? (uint32_t)(vs->tex_off >= 0 ? vs->tex_off : 0) : (diff_off + (has_diffuse ? 4 : 0) + (has_spec ? 4 : 0));
        const uint8_t *vb_ptr = (const uint8_t *)GPTR(stream_va);
        int read_diff = has_diffuse && diff_off + 4 <= stride;
        int read_tex = (n_tex > 0 || !fvf) && tex_off + 8 <= stride;

        for (uint32_t base = 0; base < shade_verts; base += 32) {
            uint32_t cnt = shade_verts - base;
            if (cnt > 32) cnt = 32;
            for (uint32_t b = 0; b < cnt; b++) {
                uint32_t src_i = use_remap ? (uint32_t)vtx_src_list[base + b] : (vtx_lo + base + b);
                const uint8_t *s = vb_ptr + src_i * stride;
                Ps3Vtx *vo = &vbatch[b];
                vo->x = rd_f32le(s + pos_off);
                vo->y = rd_f32le(s + pos_off + 4);
                vo->z = rd_f32le(s + pos_off + 8);
                vo->w = 1.0f;
                float r = 1.0f, g = 1.0f, bl = 1.0f, a = 1.0f;
                if (read_diff) {
                    uint32_t c = rd_u32le(s + diff_off);
                    a = ((c >> 24) & 0xFF) * (1.0f / 255.0f);
                    r = ((c >> 16) & 0xFF) * (1.0f / 255.0f);
                    g = ((c >> 8) & 0xFF) * (1.0f / 255.0f);
                    bl = (c & 0xFF) * (1.0f / 255.0f);
                }
                vo->r = col_tex_only ? 1.0f : (col_tfactor ? tf_r : r);
                vo->g = col_tex_only ? 1.0f : (col_tfactor ? tf_g : g);
                vo->b = col_tex_only ? 1.0f : (col_tfactor ? tf_b : bl);
                if (col_comp) { vo->r = 1.0f - vo->r; vo->g = 1.0f - vo->g; vo->b = 1.0f - vo->b; }
                vo->a = (psk == PS_CONST_ALPHA || psk == PS_MUL_CONST_ALPHA) ? ps_a :
                        (alp_tex_only ? 1.0f : (alp_tfactor ? tf_a : a));
                if (alp_comp) vo->a = 1.0f - vo->a;
                if (read_tex) {
                    vo->u = rd_f32le(s + tex_off);
                    vo->v = rd_f32le(s + tex_off + 4);
                } else {
                    vo->u = 0.0f;
                    vo->v = 0.0f;
                }
                vo->s = 0.0f;
                vo->t = 1.0f;
            }
            memcpy(vout + base, vbatch, cnt * sizeof(Ps3Vtx));
        }
    }

    float vpx = dev->vp_x >= 0.0f ? dev->vp_x : 0.0f;
    float vpy = dev->vp_y >= 0.0f ? dev->vp_y : 0.0f;
    float vpw = dev->vp_w > 0.0f ? dev->vp_w : (float)cur_rt_w;
    float vph = dev->vp_h > 0.0f ? dev->vp_h : (float)cur_rt_h;
    if (vpx + vpw > (float)cur_rt_w) vpw = (float)cur_rt_w - vpx;
    if (vpy + vph > (float)cur_rt_h) vph = (float)cur_rt_h - vpy;
    if (vpw < 1.0f) { vpx = 0.0f; vpw = (float)cur_rt_w; }
    if (vph < 1.0f) { vpy = 0.0f; vph = (float)cur_rt_h; }
    float zmin = dev->vp_minz, zmax = dev->vp_maxz;
    if (zmax <= zmin) { zmin = 0.0f; zmax = 1.0f; }

    float mvp[16], mv[16], mvp_t[16];
    if (!use_hw_vs) {
        if (vs && vs->has_func) {
            /* CPU 回退路径已将 oPos 变换到裁剪空间，GPU 顶点程序使用单位矩阵直通 */
            static const float ident16[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
            memcpy(mvp_t, ident16, 64);
        } else if (rhw) {
            memset(mvp, 0, sizeof mvp);
            mvp[0] = 2.0f / vpw;  mvp[3] = -1.0f - 2.0f * vpx / vpw;
            mvp[5] = -2.0f / vph; mvp[7] = 1.0f + 2.0f * vpy / vph;
            mvp[10] = 1.0f;
            mvp[15] = 1.0f;
            memcpy(mvp_t, mvp, 64);
        } else {
            mat_mul(mv, dev->world[0], dev->view);
            mat_mul(mvp, mv, dev->proj);
            mat_transpose(mvp_t, mvp);
        }
    }

    u16 uvpx = (u16)vpx, uvpy = (u16)vpy, uvpw = (u16)vpw, uvph = (u16)vph;
    if (!rsx_cache.vp_valid || rsx_cache.vpx != uvpx || rsx_cache.vpy != uvpy ||
        rsx_cache.vpw != uvpw || rsx_cache.vph != uvph ||
        rsx_cache.zmin != zmin || rsx_cache.zmax != zmax) {
        rsxSetViewport(gcm_ctx, uvpx, uvpy, uvpw, uvph, zmin, zmax,
                       (const f32[4]){vpw * 0.5f, vph * -0.5f, zmax - zmin, 0.0f},
                       (const f32[4]){vpx + vpw * 0.5f, vpy + vph * 0.5f, zmin, 0.0f});
        rsxSetScissor(gcm_ctx, uvpx, uvpy, uvpw, uvph);
        rsx_cache.vpx = uvpx; rsx_cache.vpy = uvpy; rsx_cache.vpw = uvpw; rsx_cache.vph = uvph;
        rsx_cache.zmin = zmin; rsx_cache.zmax = zmax;
        rsx_cache.vp_valid = 1;
    }

    uint32_t cwe = dev->rs[168];  /* D3DRS_COLORWRITEENABLE */
    u32 cmask = ((cwe & 1) ? GCM_COLOR_MASK_R : 0) | ((cwe & 2) ? GCM_COLOR_MASK_G : 0) |
                ((cwe & 4) ? GCM_COLOR_MASK_B : 0) | ((cwe & 8) ? GCM_COLOR_MASK_A : 0);
    if (!rsx_cache.cmask_valid || rsx_cache.cmask != cmask) {
        rsxSetColorMask(gcm_ctx, cmask);
        rsx_cache.cmask = cmask;
        rsx_cache.cmask_valid = 1;
    }

    uint8_t a_en = dev->rs[15] ? 1 : 0;
    u32 afn = a_en ? ((dev->rs[25] >= 1 && dev->rs[25] <= 8) ? (0x0200u + dev->rs[25] - 1) : GCM_ALWAYS) : 0;
    u32 aref = a_en ? (dev->rs[24] & 0xFF) : 0;
    if (!rsx_cache.alpha_valid || rsx_cache.alpha_en != a_en || (a_en && (rsx_cache.afn != afn || rsx_cache.aref != aref))) {
        rsxSetAlphaTestEnable(gcm_ctx, a_en ? GCM_TRUE : GCM_FALSE);
        if (a_en) rsxSetAlphaFunc(gcm_ctx, afn, aref);
        rsx_cache.alpha_en = a_en; rsx_cache.afn = afn; rsx_cache.aref = aref;
        rsx_cache.alpha_valid = 1;
    }

    uint8_t d_test = (dev->rs[7] && dev->ds) ? 1 : 0;
    uint8_t d_write = (dev->rs[14] && dev->ds) ? 1 : 0;
    u32 zfn = (dev->rs[23] >= 1 && dev->rs[23] <= 8) ? (0x0200u + dev->rs[23] - 1) : GCM_LEQUAL;
    if (!rsx_cache.depth_valid || rsx_cache.depth_test != d_test ||
        rsx_cache.depth_write != d_write || rsx_cache.zfn != zfn) {
        rsxSetDepthTestEnable(gcm_ctx, d_test ? GCM_TRUE : GCM_FALSE);
        rsxSetDepthWriteEnable(gcm_ctx, d_write ? GCM_TRUE : GCM_FALSE);
        rsxSetDepthFunc(gcm_ctx, zfn);
        rsx_cache.depth_test = d_test; rsx_cache.depth_write = d_write; rsx_cache.zfn = zfn;
        rsx_cache.depth_valid = 1;
    }

    uint8_t c_en = (dev->rs[22] != 1) ? 1 : 0;
    u32 c_face = (dev->rs[22] == 2) ? GCM_CULL_FRONT : GCM_CULL_BACK;
    if (!rsx_cache.cull_valid || rsx_cache.cull_en != c_en || (c_en && rsx_cache.cull_face != c_face)) {
        rsxSetCullFaceEnable(gcm_ctx, c_en ? GCM_TRUE : GCM_FALSE);
        if (c_en) rsxSetCullFace(gcm_ctx, c_face);
        rsx_cache.cull_en = c_en; rsx_cache.cull_face = c_face;
        rsx_cache.cull_valid = 1;
    }

    uint8_t b_en = dev->rs[27] ? 1 : 0;
    u16 sb = 0, db = 0, bop = 0;
    if (b_en) {
        if (dev->rs[19] == 12) { sb = GCM_SRC_ALPHA; db = GCM_ONE_MINUS_SRC_ALPHA; }
        else if (dev->rs[19] == 13) { sb = GCM_ONE_MINUS_SRC_ALPHA; db = GCM_SRC_ALPHA; }
        else { sb = gcm_blend(dev->rs[19]); db = gcm_blend(dev->rs[20]); }
        bop = gcm_blend_op(dev->rs[171]);
    }
    if (!rsx_cache.blend_valid || rsx_cache.blend_en != b_en ||
        (b_en && (rsx_cache.sb != sb || rsx_cache.db != db || rsx_cache.bop != bop))) {
        rsxSetBlendEnable(gcm_ctx, b_en ? GCM_TRUE : GCM_FALSE);
        if (b_en) {
            rsxSetBlendFunc(gcm_ctx, sb, db, sb, db);
            rsxSetBlendEquation(gcm_ctx, bop, bop);
        }
        rsx_cache.blend_en = b_en; rsx_cache.sb = sb; rsx_cache.db = db; rsx_cache.bop = bop;
        rsx_cache.blend_valid = 1;
    }

    Ps3Res *tex = use_tex ? res_of(dev->tex[0]) : NULL;
    if (tex) tex->last_used_frame = (uint32_t)rt_frame;
    if (tex && (tex->kind == RES_TEXTURE || tex->kind == RES_CUBE) && tex_upload_if_dirty(tex)) {
        rsx_tex_cache_dirty = 1;
        rsx_cache.tex_valid = 0;
    }
    int has_tex = (tex && tex->vram) ? 1 : 0;
    {
        u8 t_fmt = has_tex ? tex->gcm_fmt : (GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN);
        u32 t_remap = has_tex ? gcm_remap_for_fmt(tex->fmt) : gcm_remap_for_fmt(FMT_A8R8G8B8);
        if (psk == PS_CONST_ALPHA || (!dev->ps && !alp_uses_tex)) {
            t_remap = (t_remap & ~(3u << GCM_TEXTURE_REMAP_TYPE_A_SHIFT)) |
                      ((u32)GCM_TEXTURE_REMAP_TYPE_ONE << GCM_TEXTURE_REMAP_TYPE_A_SHIFT);
        }
        if (!dev->ps && !col_uses_tex) {
            t_remap = (t_remap & ~((3u << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                                   (3u << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                                   (3u << GCM_TEXTURE_REMAP_TYPE_B_SHIFT))) |
                      ((u32)GCM_TEXTURE_REMAP_TYPE_ONE << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                      ((u32)GCM_TEXTURE_REMAP_TYPE_ONE << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                      ((u32)GCM_TEXTURE_REMAP_TYPE_ONE << GCM_TEXTURE_REMAP_TYPE_B_SHIFT);
        }
        u16 t_w = (u16)(has_tex ? tex->w : 1);
        u16 t_h = (u16)(has_tex ? tex->h : 1);
        u32 t_pitch = has_tex ? tex->gcm_pitch : 4;
        u32 t_off = has_tex ? tex->vram_off : white_tex_off;
        int is_lin = (t_fmt & GCM_TEXTURE_FORMAT_LIN) != 0;
        u8 wrap_u = (is_lin || dev->tss[0][13] == 3) ? GCM_TEXTURE_CLAMP_TO_EDGE :
                    (dev->tss[0][13] == 2) ? GCM_TEXTURE_MIRRORED_REPEAT : GCM_TEXTURE_REPEAT;
        u8 wrap_v = (is_lin || dev->tss[0][14] == 3) ? GCM_TEXTURE_CLAMP_TO_EDGE :
                    (dev->tss[0][14] == 2) ? GCM_TEXTURE_MIRRORED_REPEAT : GCM_TEXTURE_REPEAT;
        if (rsx_tex_cache_dirty) {
            rsxInvalidateTextureCache(gcm_ctx, GCM_INVALIDATE_TEXTURE);
            rsx_tex_cache_dirty = 0;
            rsx_cache.tex_valid = 0;
        }
        if (!rsx_cache.tex_valid || rsx_cache.tex_off != t_off || rsx_cache.tex_fmt != t_fmt ||
            rsx_cache.tex_remap != t_remap || rsx_cache.tex_w != t_w || rsx_cache.tex_h != t_h ||
            rsx_cache.tex_pitch != t_pitch) {
            gcmTexture gt;
            memset(&gt, 0, sizeof gt);
            gt.format = t_fmt;
            gt.mipmap = 1;
            gt.dimension = GCM_TEXTURE_DIMS_2D;
            gt.cubemap = GCM_FALSE;
            gt.remap = t_remap;
            gt.width = t_w;
            gt.height = t_h;
            gt.depth = 1;
            gt.location = GCM_LOCATION_RSX;
            gt.pitch = t_pitch;
            gt.offset = t_off;
            rsxLoadTexture(gcm_ctx, 0, &gt);
            if (!rsx_cache.tex_valid) {
                rsxTextureControl(gcm_ctx, 0, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
                rsxTextureFilter(gcm_ctx, 0, 0, GCM_TEXTURE_LINEAR, GCM_TEXTURE_LINEAR, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
            }
            rsx_cache.tex_off = t_off; rsx_cache.tex_fmt = t_fmt; rsx_cache.tex_remap = t_remap;
            rsx_cache.tex_w = t_w; rsx_cache.tex_h = t_h; rsx_cache.tex_pitch = t_pitch;
        }
        if (!rsx_cache.tex_valid || rsx_cache.wrap_u != wrap_u || rsx_cache.wrap_v != wrap_v) {
            rsxTextureWrapMode(gcm_ctx, 0, wrap_u, wrap_v, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
            rsx_cache.wrap_u = wrap_u; rsx_cache.wrap_v = wrap_v;
        }
        rsx_cache.tex_valid = 1;
    }

    if (rsx_vtx_cache_dirty) {
        rsxInvalidateVertexCache(gcm_ctx);
        rsx_vtx_cache_dirty = 0;
    }
    const rsxFragmentProgram *use_fp = (!dev->ps && cop == 5) ? fp2x : (!dev->ps && cop == 6) ? fp4x : fp;
    u32 use_fp_off = (!dev->ps && cop == 5) ? fp2x_off : (!dev->ps && cop == 6) ? fp4x_off : fp_off;
    if (use_fp_off != rsx_cur_fp_off) {
        rsxLoadFragmentProgramLocation(gcm_ctx, use_fp, use_fp_off, GCM_LOCATION_RSX);
        rsx_cur_fp_off = use_fp_off;
    }

    if (use_hw_vs) {
        if (rsx_cur_vp != vs->hw_vp) {
            rsxLoadVertexProgram(gcm_ctx, vs->hw_vp, vs->hw_vp_ucode);
            rsxSetVertexAttribOutputMask(gcm_ctx, vs->hw_vp->output_mask);
            rsx_cur_vp = vs->hw_vp;
        }
        if (vs->max_c >= 0) {
            rsx_upload_vp_consts(0, vs->max_c + 1, dev->vsc);
        }
        float tail_c[4][4] = {
            { hw_col_scale[0], hw_col_scale[1], hw_col_scale[2], hw_col_scale[3] },
            { hw_col_bias[0],  hw_col_bias[1],  hw_col_bias[2],  hw_col_bias[3]  },
            { 0.0f, 0.5f, 0.0f, 1.0f },
            { 1.0f, 1.0f, 1.0f, 1.0f },
        };
        rsx_upload_vp_consts(96, 4, tail_c);
        uint16_t new_mask = 0;
        for (int a = 0; a < n_act; a++) {
            u8 reg = act_reg[a];
            rsxBindVertexArrayAttrib(gcm_ctx, reg, 0, vbuf_off + (u32)(a * 16), hw_stride, 4,
                                     GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
            new_mask |= (uint16_t)(1u << reg);
        }
        rsx_unbind_stale_vattrs(new_mask);
    } else {
        if (rsx_cur_vp != vp) {
            rsxLoadVertexProgram(gcm_ctx, vp, vp_ucode);
            rsxSetVertexAttribOutputMask(gcm_ctx, vp->output_mask);
            rsx_cur_vp = vp;
        }
        if (!rsx_cache.mvp_valid || memcmp(rsx_cache.mvp_t, mvp_t, 64) != 0) {
            rsx_set_vp_consts4f(gcm_ctx, 0, 4, mvp_t);
            memcpy(rsx_cache.mvp_t, mvp_t, 64);
            rsx_cache.mvp_valid = 1;
            rsx_vsc_valid[0] = rsx_vsc_valid[1] = rsx_vsc_valid[2] = rsx_vsc_valid[3] = 0;
        }
        rsxBindVertexArrayAttrib(gcm_ctx, 0, 0, vbuf_off, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(gcm_ctx, 3, 0, vbuf_off + 16, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(gcm_ctx, 8, 0, vbuf_off + 32, sizeof(Ps3Vtx), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsx_unbind_stale_vattrs((1u << 0) | (1u << 3) | (1u << 8));
    }

    if (idx_va) {
        u32 ib_off = 0;
        if (idx_32) {
            u32 *io = rsx_scratch_alloc(n_idx * 4, &ib_off);
            u32 ib32[64];
            for (u32 base = 0; base < n_idx; base += 64) {
                u32 cnt = n_idx - base; if (cnt > 64) cnt = 64;
                for (u32 k = 0; k < cnt; k++) {
                    u32 idx = rd_u32le(ib_ptr + (base + k) * 4);
                    idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                    if (idx >= n_verts) idx = n_verts - 1;
                    ib32[k] = use_remap ? (u32)vtx_remap[idx] : (idx - vtx_lo);
                }
                memcpy(io + base, ib32, cnt * 4);
            }
            __asm__ volatile("eieio" ::: "memory");
            rsxDrawIndexArray(gcm_ctx, gcm_prim(pt), ib_off, n_idx, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
        } else {
            u16 *io = rsx_scratch_alloc(n_idx * 2, &ib_off);
            if (have_ib16_cache) {
                memcpy(io, remap_ib16, n_idx * 2);
            } else {
                u16 ib16[128];
                for (u32 base = 0; base < n_idx; base += 128) {
                    u32 cnt = n_idx - base; if (cnt > 128) cnt = 128;
                    for (u32 k = 0; k < cnt; k++) {
                        u32 idx = rd_u16le(ib_ptr + (base + k) * 2);
                        idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                        if (idx >= n_verts) idx = n_verts - 1;
                        ib16[k] = use_remap ? vtx_remap[idx] : (u16)(idx - vtx_lo);
                    }
                    memcpy(io + base, ib16, cnt * 2);
                }
            }
            __asm__ volatile("eieio" ::: "memory");
            rsxDrawIndexArray(gcm_ctx, gcm_prim(pt), ib_off, n_idx, GCM_INDEX_TYPE_16B, GCM_LOCATION_RSX);
        }
    } else {
        __asm__ volatile("eieio" ::: "memory");
        rsxDrawVertexArray(gcm_ctx, gcm_prim(pt), 0, prim_verts(pt, n_prims));
    }
}

/* ---- IDirect3DDevice8 ---- */
METHOD(dev_QueryInterface, 3) { MEM32_W(ARG(2), THIS); return 0; }
METHOD(dev_AddRef, 1) { return 1; }
METHOD(dev_Release, 1) { return 0; }
METHOD(dev_TestCooperativeLevel, 1) { return 0; }
METHOD(dev_GetAvailableTextureMem, 1) { return 200u << 20; }
METHOD(dev_ResourceManagerDiscardBytes, 2) { return 0; }
static uint32_t d3d_obj;
METHOD(dev_GetDirect3D, 2) { MEM32_W(ARG(1), d3d_obj); return 0; }
static void fill_caps(uint32_t out);
METHOD(dev_GetDeviceCaps, 2) { fill_caps(ARG(1)); return 0; }
METHOD(dev_GetDisplayMode, 2) {
    uint32_t m = ARG(1);
    MEM32_W(m, dev->bb_w); MEM32_W(m + 4, dev->bb_h); MEM32_W(m + 8, 60); MEM32_W(m + 12, FMT_X8R8G8B8);
    return 0;
}
METHOD(dev_GetCreationParameters, 2) { memset(GPTR(ARG(1)), 0, 16); MEM32_W(ARG(1) + 4, 1); return 0; }
METHOD(dev_SetCursorProperties, 4) { return 0; }
METHOD(dev_SetCursorPosition, 4) { return 0; }
METHOD(dev_ShowCursor, 2) { return 0; }

extern uint32_t rt_res_w, rt_res_h;
static void device_reset(uint32_t pp) {
    uint32_t w = MEM32(pp), h = MEM32(pp + 4);
    if (!w || !h) { w = rt_res_w; h = rt_res_h; }
    dev->bb_w = w; dev->bb_h = h;
    if (dev->rt) { res_release(dev->rt); dev->rt = 0; }
    if (dev->ds) { res_release(dev->ds); dev->ds = 0; }
    if (dev->backbuffer) res_release(dev->backbuffer);
    if (dev->autodepth) res_release(dev->autodepth);
    dev->backbuffer = res_surface(w, h, FMT_A8R8G8B8, 1, 0);
    dev->autodepth = res_surface(w, h, FMT_D24S8, 0, 1);
    dev->rt = dev->backbuffer; res_addref(dev->rt);
    dev->ds = dev->autodepth; if (dev->ds) res_addref(dev->ds);
    dev->vp_x = 0; dev->vp_y = 0; dev->vp_w = (float)w; dev->vp_h = (float)h; dev->vp_minz = 0; dev->vp_maxz = 1;
    mat_ident(dev->view); mat_ident(dev->proj);
    for (int i = 0; i < 4; i++) mat_ident(dev->world[i]);
    for (int i = 0; i < MAX_STAGES; i++) mat_ident(dev->texm[i]);
    dev->rs[7] = 1; dev->rs[14] = 1; dev->rs[19] = 2; dev->rs[20] = 1; dev->rs[22] = 3; dev->rs[23] = 4;
    dev->rs[25] = 8; dev->rs[60] = 0xFFFFFFFFu; dev->rs[168] = 0xFu; dev->rs[171] = 1;
    rsx_bind_targets();
}

METHOD(dev_Reset, 2) { device_reset(ARG(1)); return 0; }
METHOD(dev_Present, 5) {
    static int first_flip = 1;
    rt_frame++;
    rt_pump_events();
    {
        static struct timeval perf_t0;
        static int perf_f0;
        static uint32_t int_draws, int_vs_verts, int_hw_vs_verts, int_tex_up, int_evicts, int_swraps;
        static uint64_t int_vs_insts;
        int_draws += (uint32_t)frame_draws;
        int_vs_verts += frame_vs_verts;
        int_hw_vs_verts += frame_hw_vs_verts;
        int_vs_insts += frame_vs_insts;
        int_tex_up += frame_tex_uploads;
        int_evicts += frame_vram_evicts;
        int_swraps += frame_scratch_wraps;
        if (rt_frame <= 3) {
            rt_log("dev_Present frame=%d cur_fb=%u draws=%d hw_vtx=%u sw_vtx=%u tex_up=%u",
                   rt_frame, cur_fb, frame_draws, frame_hw_vs_verts, frame_vs_verts, frame_tex_uploads);
            if (rt_frame == 1) { gettimeofday(&perf_t0, NULL); perf_f0 = rt_frame; }
        } else if ((rt_frame - perf_f0) >= 120) {
            struct timeval now;
            gettimeofday(&now, NULL);
            double dt = (double)(now.tv_sec - perf_t0.tv_sec) + (double)(now.tv_usec - perf_t0.tv_usec) * 1e-6;
            int df = rt_frame - perf_f0;
            double fps = dt > 0.001 ? ((double)df / dt) : 0.0;
            uint32_t avg_inst = int_vs_verts ? (uint32_t)(int_vs_insts / int_vs_verts) : 0;
            rt_log("PERF f=%d fps=%.1f draws/f=%u hw_vtx/f=%u sw_vtx/f=%u inst/v=%u tex_up=%u evicts=%u swraps=%u",
                   rt_frame, fps, int_draws / (uint32_t)df, int_hw_vs_verts / (uint32_t)df,
                   int_vs_verts / (uint32_t)df, avg_inst, int_tex_up, int_evicts, int_swraps);
            perf_t0 = now;
            perf_f0 = rt_frame;
            int_draws = int_vs_verts = int_hw_vs_verts = int_tex_up = int_evicts = int_swraps = 0;
            int_vs_insts = 0;
        }
        frame_draws = 0;
        frame_vs_verts = frame_hw_vs_verts = frame_tex_uploads = frame_vram_evicts = frame_scratch_wraps = 0;
        frame_vs_insts = 0;
    }
    if (gamma_boost > 0.01f) {
        rsx_fifo_ensure(16 * 1024);
        /* 零拷贝乘法亮度提亮：result = dst * (1 + gamma_boost)，纯黑像素保持为 0 */
        float b = gamma_boost > 1.0f ? 1.0f : gamma_boost;
        gcmSurface sf;
        memset(&sf, 0, sizeof sf);
        sf.type = GCM_SURFACE_TYPE_LINEAR;
        sf.antiAlias = GCM_SURFACE_CENTER_1;
        sf.colorFormat = GCM_SURFACE_A8R8G8B8;
        sf.colorTarget = GCM_SURFACE_TARGET_0;
        sf.colorLocation[0] = GCM_LOCATION_RSX;
        sf.colorOffset[0] = disp_off[cur_fb];
        sf.colorPitch[0] = disp_pitch;
        for (int i = 1; i < 4; i++) {
            sf.colorLocation[i] = GCM_LOCATION_RSX;
            sf.colorOffset[i] = disp_off[cur_fb];
            sf.colorPitch[i] = 64;
        }
        sf.depthFormat = GCM_SURFACE_ZETA_Z24S8;
        sf.depthLocation = GCM_LOCATION_RSX;
        sf.depthOffset = depth_off;
        sf.depthPitch = depth_pitch;
        sf.width = disp_w; sf.height = disp_h;
        rsxSetSurface(gcm_ctx, &sf);
        rsxSetViewportClip(gcm_ctx, 0, disp_w, disp_h);
        rsxSetViewport(gcm_ctx, 0, 0, disp_w, disp_h, 0.0f, 1.0f,
                       (const f32[4]){disp_w * 0.5f, disp_h * -0.5f, 1.0f, 0.0f},
                       (const f32[4]){disp_w * 0.5f, disp_h * 0.5f, 0.0f, 0.0f});
        rsxSetScissor(gcm_ctx, 0, 0, disp_w, disp_h);
        rsxSetColorMask(gcm_ctx, GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B);
        rsxSetDepthTestEnable(gcm_ctx, GCM_FALSE);
        rsxSetDepthWriteEnable(gcm_ctx, GCM_FALSE);
        rsxSetCullFaceEnable(gcm_ctx, GCM_FALSE);
        rsxSetBlendEnable(gcm_ctx, GCM_TRUE);
        rsxSetBlendFunc(gcm_ctx, GCM_DST_COLOR, GCM_ONE, GCM_ZERO, GCM_ONE);
        rsxSetBlendEquation(gcm_ctx, GCM_FUNC_ADD, GCM_FUNC_ADD);

        static const float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        u32 qoff = 0;
        Ps3Vtx *q = (Ps3Vtx *)rsx_scratch_alloc(4 * sizeof(Ps3Vtx), &qoff);
        static const float qxy[4][4] = {
            {-1.0f,  1.0f, 0.0f, 0.0f},
            { 1.0f,  1.0f, 1.0f, 0.0f},
            {-1.0f, -1.0f, 0.0f, 1.0f},
            { 1.0f, -1.0f, 1.0f, 1.0f},
        };
        for (int i = 0; i < 4; i++) {
            q[i].x = qxy[i][0]; q[i].y = qxy[i][1]; q[i].z = 0.0f; q[i].w = 1.0f;
            q[i].r = b; q[i].g = b; q[i].b = b; q[i].a = 1.0f;
            q[i].u = qxy[i][2]; q[i].v = qxy[i][3]; q[i].s = 0.0f; q[i].t = 1.0f;
        }
        gcmTexture wt;
        memset(&wt, 0, sizeof wt);
        wt.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
        wt.mipmap = 1; wt.dimension = GCM_TEXTURE_DIMS_2D;
        wt.remap = ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                    (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                    (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                    (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                    (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                    (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                    (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                    (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
        wt.width = 1; wt.height = 1; wt.depth = 1;
        wt.location = GCM_LOCATION_RSX; wt.pitch = 4; wt.offset = white_tex_off;
        rsxInvalidateTextureCache(gcm_ctx, GCM_INVALIDATE_TEXTURE);
        rsxLoadTexture(gcm_ctx, 0, &wt);
        rsxTextureControl(gcm_ctx, 0, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
        rsxTextureFilter(gcm_ctx, 0, 0, GCM_TEXTURE_NEAREST, GCM_TEXTURE_NEAREST, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
        rsxTextureWrapMode(gcm_ctx, 0, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);

        if (rsx_vtx_cache_dirty) { rsxInvalidateVertexCache(gcm_ctx); rsx_vtx_cache_dirty = 0; }
        if (rsx_cur_vp != vp) {
            rsxLoadVertexProgram(gcm_ctx, vp, vp_ucode);
            rsxSetVertexAttribOutputMask(gcm_ctx, vp->output_mask);
            rsx_cur_vp = vp;
        }
        rsx_set_vp_consts4f(gcm_ctx, 0, 4, ident);
        rsx_cache.mvp_valid = 0;
        rsx_vsc_valid[0] = rsx_vsc_valid[1] = rsx_vsc_valid[2] = rsx_vsc_valid[3] = 0;
        if (rsx_cur_fp_off != fp_off) {
            rsxLoadFragmentProgramLocation(gcm_ctx, fp, fp_off, GCM_LOCATION_RSX);
            rsx_cur_fp_off = fp_off;
        }
        rsxBindVertexArrayAttrib(gcm_ctx, 0, 0, qoff, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(gcm_ctx, 3, 0, qoff + 16, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(gcm_ctx, 8, 0, qoff + 32, sizeof(Ps3Vtx), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsx_unbind_stale_vattrs((1u << 0) | (1u << 3) | (1u << 8));
        __asm__ volatile("eieio" ::: "memory");
        rsxDrawVertexArray(gcm_ctx, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
    }
    if (!first_flip) {
        int spins = 0;
        while (gcmGetFlipStatus() != 0 && spins++ < 5000) usleep(100);
        if (spins >= 5000) rt_log("dev_Present: flip status timeout at frame=%d", rt_frame);
    }
    /* 上一帧 flip 已完成，安全释放该帧期间标记延迟释放的显存 */
    drain_vram_free_slot(cur_fb ^ 1u);
    first_flip = 0;
    rsx_fifo_ensure(16 * 1024);
    gcmResetFlipStatus();
    for (int r = 0; gcmSetFlip(gcm_ctx, cur_fb) != 0 && r < 500; r++) usleep(100);
    gcmSetWaitFlip(gcm_ctx);
    rsxFlushBuffer(gcm_ctx);
    /* 在触及 512 KB 命令缓冲区末尾前手动跳回最初的 cmd_ring_begin，规避 cellGcmCallback 尾端回绕死锁 */
    rsx_fifo_ensure(0);
    cur_fb ^= 1;
    /* 切换到已完成 flip 的另一半 scratch 缓冲，零 rsxFinish 停顿 */
    scratch_pos = 0;
    rsx_vtx_cache_dirty = 1;
    rsx_bind_targets();
    return 0;
}
METHOD(dev_GetBackBuffer, 4) { res_addref(dev->backbuffer); MEM32_W(ARG(3), dev->backbuffer); return 0; }
METHOD(dev_GetRasterStatus, 2) { MEM32_W(ARG(1), 0); MEM32_W(ARG(1) + 4, 0); return 0; }
METHOD(dev_SetGammaRamp, 3) {
    uint32_t p = ARG(2);
    if (!p) return 0;
    for (int i = 0; i < 256; i++) {
        gamma_ramp[0][i] = MEM16(p + 0    + i * 2);
        gamma_ramp[1][i] = MEM16(p + 512  + i * 2);
        gamma_ramp[2][i] = MEM16(p + 1024 + i * 2);
    }
    int mid = (int)(gamma_ramp[0][128] >> 8);
    float boost = (mid - 128) / 64.0f;
    if (boost < 0.0f) boost = 0.0f;
    if (boost > 1.0f) boost = 1.0f;
    gamma_boost = boost;
    static int glog;
    if (glog < 12) {
        rt_log("SetGammaRamp[%d] mid=%d boost=%.2f", glog++, mid, gamma_boost);
    }
    return 0;
}
METHOD(dev_GetGammaRamp, 2) {
    uint32_t p = ARG(1);
    if (!p) return 0;
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++) MEM16_W(p + c * 512 + i * 2, gamma_ramp[c][i]);
    return 0;
}

METHOD(dev_CreateTexture, 8) {
    uint32_t h = res_texture(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 0);
    MEM32_W(ARG(7), h); return 0; }
METHOD(dev_CreateCubeTexture, 7) { MEM32_W(ARG(6), res_texture(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1)); return 0; }
METHOD(dev_CreateVertexBuffer, 6) { MEM32_W(ARG(5), res_buffer(RES_VB, ARG(1), ARG(2), ARG(3), ARG(4))); return 0; }
METHOD(dev_CreateIndexBuffer, 6) { MEM32_W(ARG(5), res_buffer(RES_IB, ARG(1), ARG(2), ARG(3), ARG(4))); return 0; }
METHOD(dev_CreateRenderTarget, 7) { MEM32_W(ARG(6), res_surface(ARG(1), ARG(2), ARG(3), 1, 0)); return 0; }
METHOD(dev_CreateDepthStencilSurface, 6) { MEM32_W(ARG(5), res_surface(ARG(1), ARG(2), ARG(3), 0, 1)); return 0; }
METHOD(dev_CreateImageSurface, 5) { MEM32_W(ARG(4), res_surface(ARG(1), ARG(2), ARG(3), 0, 0)); return 0; }

METHOD(dev_SetRenderTarget, 3) {
    if (ARG(1)) { res_addref(ARG(1)); res_release(dev->rt); dev->rt = ARG(1); }
    if (ARG(2)) { res_addref(ARG(2)); }
    res_release(dev->ds);
    dev->ds = ARG(2);
    Ps3Res *r = res_of(dev->rt);
    if (r) { dev->vp_x = 0; dev->vp_y = 0; dev->vp_w = (float)r->w; dev->vp_h = (float)r->h; }
    rsx_bind_targets();
    return 0;
}
METHOD(dev_GetRenderTarget, 2) { res_addref(dev->rt); MEM32_W(ARG(1), dev->rt); return 0; }
METHOD(dev_GetDepthStencilSurface, 2) {
    if (!dev->ds) return D3DERR_INVALIDCALL;
    res_addref(dev->ds); MEM32_W(ARG(1), dev->ds); return 0;
}
METHOD(dev_BeginScene, 1) { return 0; }
METHOD(dev_EndScene, 1) { return 0; }

METHOD(dev_Clear, 7) {
    rsx_fifo_ensure(8 * 1024);
    uint32_t count = ARG(1), prects = ARG(2), flags = ARG(3), color = ARG(4);
    float z = ARGF(5);
    static int clog;
    if (clog < 3) { rt_log("dev_Clear[f=%d] flags=%x color=%08x z=%.3f", rt_frame, flags, color, z); clog++; }
    u32 mask = 0;
    if (flags & 1) {
        /* 清除前恢复全通道写入掩码与裁剪区，避免受上一帧绘制状态影响 */
        rsxSetColorMask(gcm_ctx, GCM_COLOR_MASK_A | GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B);
        rsx_cache.cmask_valid = 0;
        rsxSetClearColor(gcm_ctx, color);
        mask |= GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A;
    }
    if ((flags & 2) && dev->ds) {
        /* RSX 清除深度缓冲受 DepthWriteEnable 限制，清除前必须显式开启深度写入 */
        rsxSetDepthWriteEnable(gcm_ctx, GCM_TRUE);
        rsx_cache.depth_valid = 0;
        mask |= GCM_CLEAR_Z;
    }
    if ((flags & 4) && dev->ds) {
        rsxSetStencilMask(gcm_ctx, 0xFF);
        mask |= GCM_CLEAR_S;
    }
    if ((flags & 6) && dev->ds) rsxSetClearDepthStencil(gcm_ctx, ((u32)(z * 0xFFFFFF) << 8) | (ARG(6) & 0xFF));
    if (mask) {
        rsx_cache.vp_valid = 0;
        if (count && prects) {
            for (uint32_t i = 0; i < count; i++) {
                int32_t x1 = (int32_t)MEM32(prects + 16 * i + 0);
                int32_t y1 = (int32_t)MEM32(prects + 16 * i + 4);
                int32_t x2 = (int32_t)MEM32(prects + 16 * i + 8);
                int32_t y2 = (int32_t)MEM32(prects + 16 * i + 12);
                if (x2 > x1 && y2 > y1) {
                    rsxSetScissor(gcm_ctx, (u16)x1, (u16)y1, (u16)(x2 - x1), (u16)(y2 - y1));
                    rsxClearSurface(gcm_ctx, mask);
                }
            }
        } else {
            rsxSetScissor(gcm_ctx, 0, 0, cur_rt_w, cur_rt_h);
            rsxClearSurface(gcm_ctx, mask);
        }
    }
    return 0;
}

static float *mat_slot(uint32_t s) {
    if (s == 2) return dev->view;
    if (s == 3) return dev->proj;
    if (s >= 16 && s < 24) return dev->texm[s - 16];
    if (s >= 256 && s < 260) return dev->world[s - 256];
    return NULL;
}
METHOD(dev_SetTransform, 3) {
    float *d = mat_slot(ARG(1));
    if (d && ARG(2)) {
        const uint8_t *src = (const uint8_t *)GPTR(ARG(2));
        for (int i = 0; i < 16; i++) d[i] = rd_f32le(src + 4 * i);
    }
    return 0;
}
METHOD(dev_GetTransform, 3) {
    float *d = mat_slot(ARG(1));
    if (d && ARG(2)) for (int i = 0; i < 16; i++) MEMF_W(ARG(2) + 4 * i, d[i]);
    return 0;
}
METHOD(dev_MultiplyTransform, 3) {
    float *d = mat_slot(ARG(1)), m[16], r[16];
    if (d && ARG(2)) {
        const uint8_t *src = (const uint8_t *)GPTR(ARG(2));
        for (int i = 0; i < 16; i++) m[i] = rd_f32le(src + 4 * i);
        mat_mul(r, m, d);
        memcpy(d, r, 64);
    }
    return 0;
}
METHOD(dev_SetViewport, 2) {
    uint32_t v = ARG(1);
    dev->vp_x = (float)MEM32(v); dev->vp_y = (float)MEM32(v + 4);
    dev->vp_w = (float)MEM32(v + 8); dev->vp_h = (float)MEM32(v + 12);
    dev->vp_minz = MEMF(v + 16); dev->vp_maxz = MEMF(v + 20);
    return 0;
}
METHOD(dev_GetViewport, 2) {
    uint32_t v = ARG(1);
    MEM32_W(v, (uint32_t)dev->vp_x); MEM32_W(v + 4, (uint32_t)dev->vp_y);
    MEM32_W(v + 8, (uint32_t)dev->vp_w); MEM32_W(v + 12, (uint32_t)dev->vp_h);
    MEMF_W(v + 16, dev->vp_minz); MEMF_W(v + 20, dev->vp_maxz);
    return 0;
}
METHOD(dev_SetMaterial, 2) { return 0; }
METHOD(dev_GetMaterial, 2) { return 0; }
METHOD(dev_SetLight, 3) { return 0; }
METHOD(dev_LightEnable, 3) { return 0; }
METHOD(dev_GetLightEnable, 3) { MEM32_W(ARG(2), 0); return 0; }
METHOD(dev_SetClipPlane, 3) { return 0; }
/* ---- StateBlock 状态块录制与回放 ---- */
typedef struct {
    uint8_t rs[RS_COUNT];
    uint8_t tss[MAX_STAGES][TSS_COUNT];
    uint8_t tex[MAX_STAGES];
    uint8_t vs, ps;
} SbMask;

typedef struct {
    SbMask mask;
    uint8_t rs_list[RS_COUNT];
    uint16_t n_rs;
    uint8_t tss_s[MAX_STAGES * TSS_COUNT];
    uint8_t tss_i[MAX_STAGES * TSS_COUNT];
    uint16_t n_tss;
    uint8_t tex_list[MAX_STAGES];
    uint8_t n_tex;
    uint32_t rs[RS_COUNT];
    uint32_t tss[MAX_STAGES][TSS_COUNT];
    uint32_t tex[MAX_STAGES];
    uint32_t vs, ps;
} Ps3StateBlock;

static Ps3StateBlock *sb_blocks[512];
static Ps3Dev sb_scratch, *sb_real;
static SbMask sb_rec_mask;
static int sb_recording;
#define SB_MARK(field) do { if (sb_recording) sb_rec_mask.field = 1; } while (0)

static void sb_xfer(Ps3StateBlock *b, int apply) {
    if (apply) {
        for (uint16_t k = 0; k < b->n_rs; k++) {
            uint8_t idx = b->rs_list[k];
            dev->rs[idx] = b->rs[idx];
        }
        for (uint16_t k = 0; k < b->n_tss; k++) {
            uint8_t s = b->tss_s[k], idx = b->tss_i[k];
            dev->tss[s][idx] = b->tss[s][idx];
        }
        for (uint8_t k = 0; k < b->n_tex; k++) {
            uint8_t s = b->tex_list[k];
            uint32_t nt = (b->tex[s] && res_of(b->tex[s])) ? b->tex[s] : 0;
            if (nt) res_addref(nt);
            res_release(dev->tex[s]);
            dev->tex[s] = nt;
        }
        if (b->mask.vs) dev->vs = b->vs;
        if (b->mask.ps) dev->ps = b->ps;
    } else {
        for (uint16_t k = 0; k < b->n_rs; k++) {
            uint8_t idx = b->rs_list[k];
            b->rs[idx] = dev->rs[idx];
        }
        for (uint16_t k = 0; k < b->n_tss; k++) {
            uint8_t s = b->tss_s[k], idx = b->tss_i[k];
            b->tss[s][idx] = dev->tss[s][idx];
        }
        for (uint8_t k = 0; k < b->n_tex; k++) {
            uint8_t s = b->tex_list[k];
            b->tex[s] = dev->tex[s];
        }
        if (b->mask.vs) b->vs = dev->vs;
        if (b->mask.ps) b->ps = dev->ps;
    }
}

static uint32_t sb_new(const SbMask *m) {
    for (uint32_t i = 1; i < 512; i++) {
        if (!sb_blocks[i]) {
            Ps3StateBlock *b = calloc(1, sizeof *b);
            if (!b) return 0;
            if (m) b->mask = *m;
            else memset(&b->mask, 1, sizeof b->mask);
            for (int r = 0; r < RS_COUNT; r++)
                if (b->mask.rs[r]) b->rs_list[b->n_rs++] = (uint8_t)r;
            for (int s = 0; s < MAX_STAGES; s++) {
                for (int t = 0; t < TSS_COUNT; t++)
                    if (b->mask.tss[s][t]) { b->tss_s[b->n_tss] = (uint8_t)s; b->tss_i[b->n_tss++] = (uint8_t)t; }
                if (b->mask.tex[s]) b->tex_list[b->n_tex++] = (uint8_t)s;
            }
            sb_xfer(b, 0);
            sb_blocks[i] = b;
            return i;
        }
    }
    return 0;
}

METHOD(dev_SetRenderState, 3) {
    if (ARG(1) < RS_COUNT) { dev->rs[ARG(1)] = ARG(2); SB_MARK(rs[ARG(1)]); }
    return 0;
}
METHOD(dev_GetRenderState, 3) { MEM32_W(ARG(2), ARG(1) < RS_COUNT ? dev->rs[ARG(1)] : 0); return 0; }
METHOD(dev_BeginStateBlock, 1) {
    if (sb_recording) return D3DERR_INVALIDCALL;
    sb_scratch = *dev;
    sb_real = dev;
    dev = &sb_scratch;
    memset(&sb_rec_mask, 0, sizeof sb_rec_mask);
    sb_recording = 1;
    return 0;
}
METHOD(dev_EndStateBlock, 2) {
    if (!sb_recording) return D3DERR_INVALIDCALL;
    sb_recording = 0;
    uint32_t id = sb_new(&sb_rec_mask);
    dev = sb_real;
    MEM32_W(ARG(1), id);
    return 0;
}
METHOD(dev_ApplyStateBlock, 2) {
    uint32_t id = ARG(1);
    if (id < 512 && sb_blocks[id]) sb_xfer(sb_blocks[id], 1);
    return 0;
}
METHOD(dev_CaptureStateBlock, 2) {
    uint32_t id = ARG(1);
    if (id < 512 && sb_blocks[id]) sb_xfer(sb_blocks[id], 0);
    return 0;
}
METHOD(dev_DeleteStateBlock, 2) {
    uint32_t id = ARG(1);
    if (id < 512 && sb_blocks[id]) { free(sb_blocks[id]); sb_blocks[id] = NULL; }
    return 0;
}
METHOD(dev_CreateStateBlock, 3) { MEM32_W(ARG(2), sb_new(NULL)); return 0; }
METHOD(dev_SetClipStatus, 2) { return 0; }
METHOD(dev_GetClipStatus, 2) { return 0; }
METHOD(dev_GetTexture, 3) { uint32_t t = ARG(1) < MAX_STAGES ? dev->tex[ARG(1)] : 0; res_addref(t); MEM32_W(ARG(2), t); return 0; }
METHOD(dev_SetTexture, 3) {
    if (ARG(1) < MAX_STAGES) {
        SB_MARK(tex[ARG(1)]);
        if (!sb_recording) {
            if (ARG(2)) res_addref(ARG(2));
            res_release(dev->tex[ARG(1)]);
        }
        dev->tex[ARG(1)] = ARG(2);
    }
    return 0;
}
METHOD(dev_GetTextureStageState, 4) { MEM32_W(ARG(3), ARG(1) < MAX_STAGES && ARG(2) < TSS_COUNT ? dev->tss[ARG(1)][ARG(2)] : 0); return 0; }
METHOD(dev_SetTextureStageState, 4) {
    if (ARG(1) < MAX_STAGES && ARG(2) < TSS_COUNT) {
        dev->tss[ARG(1)][ARG(2)] = ARG(3);
        SB_MARK(tss[ARG(1)][ARG(2)]);
    }
    return 0;
}
METHOD(dev_ValidateDevice, 2) { MEM32_W(ARG(1), 1); return 0; }
METHOD(dev_SetPaletteEntries, 3) {
    uint32_t p = ARG(1) & 0xFF;
    for (int i = 0; i < 256; i++) dev->palette[p][i] = MEM32(ARG(2) + 4 * i);
    dev->pal_gen++;
    return 0;
}
METHOD(dev_GetPaletteEntries, 3) { return 0; }
METHOD(dev_SetCurrentTexturePalette, 2) { dev->cur_palette = ARG(1); dev->pal_gen++; return 0; }
METHOD(dev_GetCurrentTexturePalette, 2) { MEM32_W(ARG(1), dev->cur_palette); return 0; }

METHOD(dev_DrawPrimitive, 4) {
    Ps3Res *vb = res_of(dev->stream[0]);
    if (!vb || !dev->stride[0]) return 0;
    rsx_draw_common(ARG(1), prim_verts(ARG(1), ARG(3)), vb->mem + ARG(2) * dev->stride[0], dev->stride[0], 0, 0, ARG(3), ARG(2), 0);
    return 0;
}
METHOD(dev_DrawIndexedPrimitive, 6) {
    Ps3Res *vb = res_of(dev->stream[0]), *ib = res_of(dev->ib);
    if (!vb || !ib || !dev->stride[0]) return 0;
    int idx32 = (ib->fmt == FMT_INDEX32);
    uint32_t min_v = ARG(2), num_v = ARG(3);
    uint32_t max_v = vb->size / dev->stride[0];
    uint32_t start_v = dev->base_vertex + min_v;
    if (start_v >= max_v) return 0;
    if (num_v > max_v - start_v) num_v = max_v - start_v;
    rsx_draw_common(ARG(1), num_v, vb->mem + start_v * dev->stride[0], dev->stride[0],
                    ib->mem + ARG(4) * (idx32 ? 4 : 2), idx32, ARG(5), dev->base_vertex, min_v);
    return 0;
}
METHOD(dev_DrawPrimitiveUP, 5) {
    rsx_draw_common(ARG(1), prim_verts(ARG(1), ARG(2)), ARG(3), ARG(4), 0, 0, ARG(2), 0, 0);
    if (dev->stream[0]) { res_release(dev->stream[0]); dev->stream[0] = 0; dev->stride[0] = 0; }
    return 0;
}
METHOD(dev_DrawIndexedPrimitiveUP, 9) {
    int idx32 = (ARG(6) == FMT_INDEX32);
    uint32_t min_v = ARG(2), num_v = ARG(3);
    rsx_draw_common(ARG(1), num_v, ARG(7) + min_v * ARG(8), ARG(8), ARG(5), idx32, ARG(4), 0, min_v);
    if (dev->stream[0]) { res_release(dev->stream[0]); dev->stream[0] = 0; dev->stride[0] = 0; }
    if (dev->ib) { res_release(dev->ib); dev->ib = 0; }
    return 0;
}

METHOD(dev_CreateVertexShader, 5) {
    uint32_t decl = ARG(1), func = ARG(2);
    static const int8_t n_params[90] = {
        [0] = 0, [1] = 2, [2] = 3, [3] = 3, [4] = 4, [5] = 3, [6] = 2, [7] = 2, [8] = 3, [9] = 3, [10] = 3, [11] = 3,
        [12] = 3, [13] = 3, [14] = 2, [15] = 2, [16] = 2, [17] = 3, [18] = 4, [19] = 2, [20] = 3, [21] = 3, [22] = 3,
        [23] = 3, [24] = 3, [64] = 1, [65] = 1, [66] = 1, [67] = 2, [68] = 2, [69] = 2, [70] = 2, [71] = 2, [72] = 2,
        [73] = 2, [74] = 2, [75] = 2, [76] = 3, [77] = 2, [78] = 2, [79] = 2, [80] = 4, [81] = 5, [82] = 2, [83] = 2,
        [84] = 2, [85] = 2, [86] = 2, [87] = 1, [88] = 4, [89] = 3,
    };
    for (int i = 0; i < 1024; i++) {
        if (!vs_table[i].used) {
            Ps3VS *v = &vs_table[i];
            memset(v, 0, sizeof *v);
            v->used = 1;
            v->has_func = (func != 0);
            v->has_consts = 0;
            v->max_r = -1;
            v->max_c = -1;
            v->diff_off = -1;
            v->tex_off = -1;
            for (int r = 0; r < 16; r++) v->in[r].stream = -1;
            static const int tsize[8] = {4, 8, 12, 16, 4, 4, 4, 8};
            int stream = 0, off = 0;
            for (uint32_t p = decl; p; p += 4) {
                uint32_t t = MEM32(p), kind = t >> 29;
                if (t == 0xFFFFFFFFu) break;
                if (kind == 1) { stream = (int)(t & 0xFu); off = 0; }
                else if (kind == 2) {
                    if (t & (1u << 28)) off += 4 * ((t >> 16) & 0xF);
                    else {
                        uint32_t type = (t >> 16) & 0xF, reg = t & 0x1F;
                        if (reg < 16) v->in[reg] = (Ps3VsIn){stream, off, (int)type};
                        if (reg == 0) { v->pos_off = off; v->pos_type = (int)type; }
                        else if (reg == 5 || (type == 4 && v->diff_off < 0)) { v->diff_off = off; }
                        else if ((reg == 7 || type == 1) && v->tex_off < 0) { v->tex_off = off; }
                        off += tsize[type & 7];
                    }
                } else if (kind == 4) {
                    uint32_t n = (t >> 25) & 0xF, addr = t & 0x7Fu;
                    for (uint32_t j = 0; j < n * 4 && addr + j / 4 < 96; j++) {
                        int ci = (int)(addr + j / 4);
                        v->consts[ci][j % 4] = MEMF(p + 4 + 4 * j);
                        v->const_set[ci] = 1;
                        if (ci > v->max_c) v->max_c = ci;
                    }
                    v->has_consts = 1;
                    p += 16 * n;
                }
            }
            if (func) {
                uint8_t used_in[16] = {0};
                int cap = 0;
                for (uint32_t p = func + 4; ; ) {
                    uint32_t t = MEM32(p), op = t & 0xFFFFu;
                    if (t == 0x0000FFFFu) break;
                    if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
                    if (op >= 90 || (op && !n_params[op])) break;
                    int np = n_params[op];
                    if (op && np >= 1 && np <= 4) {
                        uint32_t dtok = MEM32(p + 4);
                        uint8_t dtype = (uint8_t)((dtok >> 28) & 7);
                        uint16_t didx = (uint16_t)(dtok & 0x7FFu);
                        int dslot = -1;
                        if (dtype == 0 && didx < 12) dslot = (int)didx;
                        else if (dtype == 4 && didx == 0) dslot = 12;
                        else if (dtype == 5 && didx == 0) dslot = 13;
                        else if (dtype == 6 && didx == 0) dslot = 14;
                        else if (dtype == 3) dslot = 15;
                        /* 跳过写入未使用输出寄存器（oFog/oPts/oD1/oT1..7）的死指令 */
                        if (dslot >= 0) {
                            if (v->n_insts == cap) {
                                cap = cap ? cap * 2 : 32;
                                v->insts = realloc(v->insts, (size_t)cap * sizeof *v->insts);
                            }
                            Ps3VsInst ins;
                            memset(&ins, 0, sizeof ins);
                            ins.op = (uint8_t)op;
                            ins.n_src = (uint8_t)(np - 1);
                            ins.dst_slot = (uint8_t)dslot;
                            ins.dst_mask = (uint8_t)((dtok >> 16) & 0xFu);
                            if (!ins.dst_mask) ins.dst_mask = 0xFu;
                            if (dslot < 12 && dslot > v->max_r) v->max_r = dslot;
                            for (int k = 0; k < ins.n_src; k++) {
                                uint32_t stok = MEM32(p + 8 + 4 * (uint32_t)k);
                                uint8_t stype = (uint8_t)((stok >> 28) & 7);
                                uint16_t sidx = (uint16_t)(stok & 0x7FFu);
                                uint8_t sswz = (uint8_t)((stok >> 16) & 0xFFu);
                                uint8_t sneg = (((stok >> 24) & 0xFu) == 1u) ? 1 : 0;
                                uint8_t srel = ((stok >> 13) & 1u) ? 1 : 0;
                                if (stype == 0 && sidx >= 12) sidx = 0;
                                if (stype == 1 && sidx >= 16) sidx = 0;
                                ins.src_type[k] = stype;
                                ins.src_idx[k] = sidx;
                                ins.src_swz[k] = sswz;
                                ins.src_rel[k] = srel;
                                if (sswz == 0xE4u) ins.src_mode[k] = sneg ? 1 : 0;
                                else if (sswz == 0x00u || sswz == 0x55u || sswz == 0xAAu || sswz == 0xFFu) ins.src_mode[k] = sneg ? 3 : 2;
                                else ins.src_mode[k] = sneg ? 5 : 4;
                                if (stype == 1 && sidx < 16)
                                    used_in[sidx] = 1;
                                if (stype == 0 && sidx < 12) {
                                    int hi = (int)sidx + ((op >= 20 && op <= 24 && k == 1) ? 3 : 0);
                                    if (hi > 11) hi = 11;
                                    if (hi > v->max_r) v->max_r = hi;
                                }
                                if (stype == 2) {
                                    if (srel) {
                                        v->max_c = 95;
                                    } else {
                                        int hi = (int)sidx + ((op >= 20 && op <= 24 && k == 1) ? 3 : 0);
                                        if (hi > 95) hi = 95;
                                        if (hi > v->max_c) v->max_c = hi;
                                    }
                                }
                            }
                            v->insts[v->n_insts++] = ins;
                        }
                    }
                    p += 4 + 4 * (uint32_t)np;
                }
                for (int r = 0; r < 16; r++)
                    if (used_in[r]) v->active_regs[v->n_active_in++] = (uint8_t)r;
                for (int h = 0; h < ps3_hw_vs_count; h++) {
                    if (ps3_hw_vs_table[h].va == func) {
                        v->hw_vp = (const rsxVertexProgram *)ps3_hw_vs_table[h].vpo;
                        u32 hw_sz = 0;
                        rsxVertexProgramGetUCode(v->hw_vp, &v->hw_vp_ucode, &hw_sz);
                        break;
                    }
                }
            }
            static int vslog;
            if (vslog < 10) {
                rt_log("CreateVS[%d] id=%08X func=%08X insts=%d hw=%d max_c=%d pos=(%d,t%d) diff=%d tex=%d",
                       vslog, VS_BASE + i, func, v->n_insts, v->hw_vp != NULL, v->max_c,
                       v->pos_off, v->pos_type, v->diff_off, v->tex_off);
                vslog++;
            }
            MEM32_W(ARG(3), VS_BASE + i);
            return 0;
        }
    }
    MEM32_W(ARG(3), VS_BASE);
    return 0;
}
METHOD(dev_SetVertexShader, 2) { dev->vs = ARG(1); SB_MARK(vs); return 0; }
METHOD(dev_GetVertexShader, 2) { MEM32_W(ARG(1), dev->vs); return 0; }
static uint32_t ps_seq = 1;
METHOD(dev_DeleteVertexShader, 2) {
    Ps3VS *v = vs_of(ARG(1));
    if (v) {
        if (v->hw_vp && rsx_cur_vp == v->hw_vp) rsx_cur_vp = NULL;
        v->hw_vp = NULL;
        v->hw_vp_ucode = NULL;
        free(v->insts); v->insts = NULL; v->n_insts = 0; v->used = 0;
    }
    return 0;
}
METHOD(dev_SetVertexShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (!n || r >= 96) return 0;
    if (r + n > 96) n = 96 - r;
    const uint8_t *src = (const uint8_t *)GPTR(ARG(2));
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *p = src + i * 16;
        dev->vsc[r + i][0] = rd_f32le(p);
        dev->vsc[r + i][1] = rd_f32le(p + 4);
        dev->vsc[r + i][2] = rd_f32le(p + 8);
        dev->vsc[r + i][3] = rd_f32le(p + 12);
    }
    return 0;
}
METHOD(dev_GetVertexShaderConstant, 4) { return 0; }
METHOD(dev_SetStreamSource, 4) {
    uint32_t s = ARG(1);
    if (s < 16) {
        if (ARG(2)) res_addref(ARG(2));
        res_release(dev->stream[s]);
        dev->stream[s] = ARG(2);
        dev->stride[s] = ARG(3);
    }
    return 0;
}
METHOD(dev_GetStreamSource, 4) {
    uint32_t s = ARG(1);
    if (s < 16) { res_addref(dev->stream[s]); MEM32_W(ARG(2), dev->stream[s]); MEM32_W(ARG(3), dev->stride[s]); }
    return 0;
}
METHOD(dev_SetIndices, 3) {
    if (ARG(1)) res_addref(ARG(1));
    res_release(dev->ib);
    dev->ib = ARG(1);
    dev->base_vertex = ARG(2);
    return 0;
}
METHOD(dev_GetIndices, 3) { res_addref(dev->ib); MEM32_W(ARG(1), dev->ib); MEM32_W(ARG(2), dev->base_vertex); return 0; }
METHOD(dev_CreatePixelShader, 3) {
    static const int8_t n_params[90] = {
        [0] = 0, [1] = 2, [2] = 3, [3] = 3, [4] = 4, [5] = 3, [6] = 2, [7] = 2, [8] = 3, [9] = 3, [10] = 3, [11] = 3,
        [12] = 3, [13] = 3, [14] = 2, [15] = 2, [16] = 2, [17] = 3, [18] = 4, [19] = 2, [20] = 3, [21] = 3, [22] = 3,
        [23] = 3, [24] = 3, [64] = 1, [65] = 1, [66] = 1, [67] = 2, [68] = 2, [69] = 2, [70] = 2, [71] = 2, [72] = 2,
        [73] = 2, [74] = 2, [75] = 2, [76] = 3, [77] = 2, [78] = 2, [79] = 2, [80] = 4, [81] = 5, [82] = 2, [83] = 2,
        [84] = 2, [85] = 2, [86] = 2, [87] = 1, [88] = 4, [89] = 3,
    };
    uint32_t id = ps_seq++;
    uint8_t kind = PS_DEFAULT;
    int def_c0 = 0;
    uint32_t func = ARG(1);
    if (func) {
        for (uint32_t p = func + 4; ; ) {
            uint32_t t = MEM32(p), op = t & 0xFFFFu;
            if (t == 0x0000FFFFu) break;
            if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
            if (op == 0xFFFDu) { p += 4; continue; }
            if (op >= 90 || (op && !n_params[op])) break;
            int np = n_params[op];
            if (np >= 1) {
                uint32_t dtok = MEM32(p + 4);
                uint32_t dtype = (dtok >> 28) & 7u;
                uint32_t didx = dtok & 0x7FFu;
                uint32_t dmask = (dtok >> 16) & 0xFu;
                if (op == 81 && dtype == 2u && didx == 0u) {
                    def_c0 = 1;
                } else if (dtype == 0u && didx == 0u && (dmask & 8u)) {
                    /* 仅识别最终写入 r0.w 且引用外部 c0.w（非 def c0）的着色器 */
                    kind = PS_DEFAULT;
                    if (!def_c0 && dmask == 8u && ((op == 1 && np == 2) || (op == 5 && np == 3))) {
                        uint32_t s0 = MEM32(p + 8);
                        uint32_t t0 = (s0 >> 28) & 7u, i0 = s0 & 0x7FFu;
                        if (op == 1 && t0 == 2u && i0 == 0u) {
                            kind = PS_CONST_ALPHA;
                        } else if (op == 5) {
                            uint32_t s1 = MEM32(p + 12);
                            uint32_t t1 = (s1 >> 28) & 7u, i1 = s1 & 0x7FFu;
                            if ((t0 == 3u && i0 == 0u && t1 == 2u && i1 == 0u) ||
                                (t0 == 2u && i0 == 0u && t1 == 3u && i1 == 0u))
                                kind = PS_MUL_CONST_ALPHA;
                        }
                    }
                }
            }
            p += 4 + 4 * (uint32_t)np;
        }
    }
    if (id < 256) ps_kind[id] = kind;
    if (kind != PS_DEFAULT) rt_log("CreatePS id=%u func=%08X kind=%u", id, func, kind);
    MEM32_W(ARG(2), id);
    return 0;
}
METHOD(dev_SetPixelShader, 2) { dev->ps = ARG(1); SB_MARK(ps); return 0; }
METHOD(dev_GetPixelShader, 2) { MEM32_W(ARG(1), dev->ps); return 0; }
METHOD(dev_DeletePixelShader, 2) {
    uint32_t id = ARG(1);
    if (id < 256) ps_kind[id] = PS_DEFAULT;
    return 0;
}
METHOD(dev_SetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    for (uint32_t i = 0; i < n && r + i < 8; i++)
        for (int c = 0; c < 4; c++) dev->psc[r + i][c] = MEMF(ARG(2) + (i * 4 + c) * 4);
    return 0;
}
METHOD(dev_GetPixelShaderConstant, 4) { return 0; }
METHOD(dev_GetFrontBuffer, 2) {
    Ps3Res *dst = res_of(ARG(1));
    if (!dst || !dst->mem || dst->fmt != FMT_A8R8G8B8) return D3DERR_INVALIDCALL;
    void *fb = disp_buf[cur_fb ^ 1];
    if (!fb) fb = disp_buf[cur_fb];
    if (!fb) return 0;
    static u32 fb_ref = 0x3000;
    rsxFinish(gcm_ctx, fb_ref++);
    u32 cw = disp_w < dst->w ? disp_w : dst->w;
    u32 ch = disp_h < dst->h ? disp_h : dst->h;
    for (u32 y = 0; y < ch; y++) {
        const u32 *srow = (const u32 *)((const u8 *)fb + y * disp_pitch);
        u32 *drow = (u32 *)((u8 *)GPTR(dst->mem) + y * dst->pitch);
        for (u32 x = 0; x < cw; x++) drow[x] = __builtin_bswap32(srow[x] | 0xFF000000u);
    }
    dst->dirty = 1;
    if (dst->parent && dst->face == 0 && dst->level == 0) dst->parent->dirty = 1;
    return 0;
}
static int surf_vram_info(Ps3Res *s, u32 *off, u32 *pitch, u32 *w, u32 *h, void **ptr_out) {
    if (!s) return 0;
    if (s->obj == dev->backbuffer) {
        *off = disp_off[cur_fb]; *pitch = disp_pitch; *w = disp_w; *h = disp_h;
        if (ptr_out) *ptr_out = disp_buf[cur_fb];
        return 1;
    }
    if (s->parent && (s->parent->usage & 1) && s->parent->vram && s->parent->gcm_pitch) {
        *off = s->parent->vram_off; *pitch = s->parent->gcm_pitch; *w = s->parent->w; *h = s->parent->h;
        if (ptr_out) *ptr_out = s->parent->vram;
        return 1;
    }
    return 0;
}

METHOD(dev_CopyRects, 6) {
    rsx_fifo_ensure(8 * 1024);
    Ps3Res *src = res_of(ARG(1)), *dst = res_of(ARG(4));
    uint32_t prects = ARG(2), crects = ARG(3), ppts = ARG(5);
    static int crlog;
    if (crlog < 5 && src && dst) {
        rt_log("CopyRects[f=%d #%d] %X(%ux%u fmt=%x mem=%08X) -> %X(%ux%u fmt=%x mem=%08X) c=%u",
               rt_frame, crlog++, src->obj, src->w, src->h, src->fmt, src->mem, dst->obj, dst->w, dst->h, dst->fmt, dst->mem, crects);
    }
    u32 s_off, s_pitch, s_w, s_h, d_off, d_pitch, d_w, d_h;
    void *s_ptr = NULL, *d_ptr = NULL;
    int s_vram = surf_vram_info(src, &s_off, &s_pitch, &s_w, &s_h, &s_ptr);
    int d_vram = surf_vram_info(dst, &d_off, &d_pitch, &d_w, &d_h, &d_ptr);
    if (s_vram && d_vram) {
        u32 n = (prects && crects) ? crects : 1;
        for (u32 i = 0; i < n; i++) {
            int32_t sx0 = prects ? (int32_t)MEM32(prects + i * 16 + 0) : 0;
            int32_t sy0 = prects ? (int32_t)MEM32(prects + i * 16 + 4) : 0;
            int32_t sx1 = prects ? (int32_t)MEM32(prects + i * 16 + 8) : (int32_t)s_w;
            int32_t sy1 = prects ? (int32_t)MEM32(prects + i * 16 + 12) : (int32_t)s_h;
            int32_t dx0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 0) : sx0;
            int32_t dy0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 4) : sy0;
            if (sx0 < 0) { dx0 -= sx0; sx0 = 0; }
            if (sy0 < 0) { dy0 -= sy0; sy0 = 0; }
            if (dx0 < 0) { sx0 -= dx0; dx0 = 0; }
            if (dy0 < 0) { sy0 -= dy0; dy0 = 0; }
            int32_t rw = sx1 - sx0, rh = sy1 - sy0;
            if (sx0 + rw > (int32_t)s_w) rw = (int32_t)s_w - sx0;
            if (sy0 + rh > (int32_t)s_h) rh = (int32_t)s_h - sy0;
            if (dx0 + rw > (int32_t)d_w) rw = (int32_t)d_w - dx0;
            if (dy0 + rh > (int32_t)d_h) rh = (int32_t)d_h - dy0;
            if (rw <= 0 || rh <= 0) continue;
            rsxSetTransferImage(gcm_ctx, GCM_TRANSFER_LOCAL_TO_LOCAL,
                                d_off, d_pitch, (u16)dx0, (u16)dy0, s_off, s_pitch, (u16)sx0, (u16)sy0, (u16)rw, (u16)rh, 4);
        }
        rsxInvalidateTextureCache(gcm_ctx, GCM_INVALIDATE_TEXTURE);
        rsx_tex_cache_dirty = 0;
        rsx_cache.tex_valid = 0;
        return 0;
    }
    if (src && src->mem && d_vram && d_ptr && (src->fmt == FMT_A8R8G8B8 || src->fmt == FMT_X8R8G8B8)) {
        static u32 cr_ref = 0x3100;
        rsxFinish(gcm_ctx, cr_ref++);
        u32 alpha_or = (src->fmt == FMT_X8R8G8B8) ? 0xFF000000u : 0u;
        u32 n = (prects && crects) ? crects : 1;
        for (u32 i = 0; i < n; i++) {
            int32_t sx0 = prects ? (int32_t)MEM32(prects + i * 16 + 0) : 0;
            int32_t sy0 = prects ? (int32_t)MEM32(prects + i * 16 + 4) : 0;
            int32_t sx1 = prects ? (int32_t)MEM32(prects + i * 16 + 8) : (int32_t)src->w;
            int32_t sy1 = prects ? (int32_t)MEM32(prects + i * 16 + 12) : (int32_t)src->h;
            int32_t dx0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 0) : sx0;
            int32_t dy0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 4) : sy0;
            if (sx0 < 0) { dx0 -= sx0; sx0 = 0; }
            if (sy0 < 0) { dy0 -= sy0; sy0 = 0; }
            if (dx0 < 0) { sx0 -= dx0; dx0 = 0; }
            if (dy0 < 0) { sy0 -= dy0; dy0 = 0; }
            int32_t rw = sx1 - sx0, rh = sy1 - sy0;
            if (sx0 + rw > (int32_t)src->w) rw = (int32_t)src->w - sx0;
            if (sy0 + rh > (int32_t)src->h) rh = (int32_t)src->h - sy0;
            if (dx0 + rw > (int32_t)d_w) rw = (int32_t)d_w - dx0;
            if (dy0 + rh > (int32_t)d_h) rh = (int32_t)d_h - dy0;
            if (rw <= 0 || rh <= 0) continue;
            for (int32_t y = 0; y < rh; y++) {
                const u32 *srow = (const u32 *)((const u8 *)GPTR(src->mem) + (sy0 + y) * src->pitch) + sx0;
                u32 *drow = (u32 *)((u8 *)d_ptr + (dy0 + y) * d_pitch) + dx0;
                for (int32_t x = 0; x < rw; x++) drow[x] = __builtin_bswap32(srow[x]) | alpha_or;
            }
        }
        rsxInvalidateTextureCache(gcm_ctx, GCM_INVALIDATE_TEXTURE);
        rsx_tex_cache_dirty = 0;
        rsx_cache.tex_valid = 0;
        return 0;
    }
    if (src && dst && src->mem && dst->mem) {
        const Ps3Fmt *fi = fmt_info(src->fmt);
        u32 n = (prects && crects) ? crects : 1;
        for (u32 i = 0; i < n; i++) {
            int32_t sx0 = prects ? (int32_t)MEM32(prects + i * 16 + 0) : 0;
            int32_t sy0 = prects ? (int32_t)MEM32(prects + i * 16 + 4) : 0;
            int32_t sx1 = prects ? (int32_t)MEM32(prects + i * 16 + 8) : (int32_t)src->w;
            int32_t sy1 = prects ? (int32_t)MEM32(prects + i * 16 + 12) : (int32_t)src->h;
            int32_t dx0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 0) : sx0;
            int32_t dy0 = ppts ? (int32_t)MEM32(ppts + i * 8 + 4) : sy0;
            if (sx0 < 0) { dx0 -= sx0; sx0 = 0; }
            if (sy0 < 0) { dy0 -= sy0; sy0 = 0; }
            if (dx0 < 0) { sx0 -= dx0; dx0 = 0; }
            if (dy0 < 0) { sy0 -= dy0; dy0 = 0; }
            int32_t rw = sx1 - sx0, rh = sy1 - sy0;
            if (sx0 + rw > (int32_t)src->w) rw = (int32_t)src->w - sx0;
            if (sy0 + rh > (int32_t)src->h) rh = (int32_t)src->h - sy0;
            if (dx0 + rw > (int32_t)dst->w) rw = (int32_t)dst->w - dx0;
            if (dy0 + rh > (int32_t)dst->h) rh = (int32_t)dst->h - dy0;
            if (rw <= 0 || rh <= 0) continue;
            const u8 *sp = (const u8 *)GPTR(src->mem);
            u8 *dp = (u8 *)GPTR(dst->mem);
            if (fi->block) {
                int32_t bx0 = sx0 / 4, by0 = sy0 / 4, dbx0 = dx0 / 4, dby0 = dy0 / 4;
                int32_t bw = (rw + 3) / 4, bh = (rh + 3) / 4;
                u32 bsz = fi->block;
                for (int32_t y = 0; y < bh; y++)
                    memcpy(dp + (dby0 + y) * dst->pitch + dbx0 * bsz,
                           sp + (by0 + y) * src->pitch + bx0 * bsz, (size_t)bw * bsz);
            } else {
                u32 bpp = fi->bpp;
                for (int32_t y = 0; y < rh; y++)
                    memcpy(dp + (dy0 + y) * dst->pitch + dx0 * bpp,
                           sp + (sy0 + y) * src->pitch + sx0 * bpp, (size_t)rw * bpp);
            }
        }
        dst->dirty = 1;
        if (dst->parent && dst->face == 0 && dst->level == 0) dst->parent->dirty = 1;
    }
    return 0;
}

METHOD(dev_UpdateTexture, 3) {
    Ps3Res *src = res_of(ARG(1)), *dst = res_of(ARG(2));
    if (src && dst && src->mem && dst->mem && src->size == dst->size) {
        memcpy(GPTR(dst->mem), GPTR(src->mem), dst->size);
        dst->dirty = 1;
    }
    return 0;
}

static const ComEntry dev_vt[] = {
    {"IDirect3DDevice8::QueryInterface", dev_QueryInterface}, {"IDirect3DDevice8::AddRef", dev_AddRef},
    {"IDirect3DDevice8::Release", dev_Release}, {"IDirect3DDevice8::TestCooperativeLevel", dev_TestCooperativeLevel},
    {"IDirect3DDevice8::GetAvailableTextureMem", dev_GetAvailableTextureMem},
    {"IDirect3DDevice8::ResourceManagerDiscardBytes", dev_ResourceManagerDiscardBytes},
    {"IDirect3DDevice8::GetDirect3D", dev_GetDirect3D}, {"IDirect3DDevice8::GetDeviceCaps", dev_GetDeviceCaps},
    {"IDirect3DDevice8::GetDisplayMode", dev_GetDisplayMode},
    {"IDirect3DDevice8::GetCreationParameters", dev_GetCreationParameters},
    {"IDirect3DDevice8::SetCursorProperties", dev_SetCursorProperties},
    {"IDirect3DDevice8::SetCursorPosition", dev_SetCursorPosition}, {"IDirect3DDevice8::ShowCursor", dev_ShowCursor},
    {"IDirect3DDevice8::CreateAdditionalSwapChain", NULL}, {"IDirect3DDevice8::Reset", dev_Reset},
    {"IDirect3DDevice8::Present", dev_Present}, {"IDirect3DDevice8::GetBackBuffer", dev_GetBackBuffer},
    {"IDirect3DDevice8::GetRasterStatus", dev_GetRasterStatus}, {"IDirect3DDevice8::SetGammaRamp", dev_SetGammaRamp},
    {"IDirect3DDevice8::GetGammaRamp", dev_GetGammaRamp}, {"IDirect3DDevice8::CreateTexture", dev_CreateTexture},
    {"IDirect3DDevice8::CreateVolumeTexture", NULL}, {"IDirect3DDevice8::CreateCubeTexture", dev_CreateCubeTexture},
    {"IDirect3DDevice8::CreateVertexBuffer", dev_CreateVertexBuffer},
    {"IDirect3DDevice8::CreateIndexBuffer", dev_CreateIndexBuffer},
    {"IDirect3DDevice8::CreateRenderTarget", dev_CreateRenderTarget},
    {"IDirect3DDevice8::CreateDepthStencilSurface", dev_CreateDepthStencilSurface},
    {"IDirect3DDevice8::CreateImageSurface", dev_CreateImageSurface}, {"IDirect3DDevice8::CopyRects", dev_CopyRects},
    {"IDirect3DDevice8::UpdateTexture", dev_UpdateTexture}, {"IDirect3DDevice8::GetFrontBuffer", dev_GetFrontBuffer},
    {"IDirect3DDevice8::SetRenderTarget", dev_SetRenderTarget}, {"IDirect3DDevice8::GetRenderTarget", dev_GetRenderTarget},
    {"IDirect3DDevice8::GetDepthStencilSurface", dev_GetDepthStencilSurface},
    {"IDirect3DDevice8::BeginScene", dev_BeginScene}, {"IDirect3DDevice8::EndScene", dev_EndScene},
    {"IDirect3DDevice8::Clear", dev_Clear}, {"IDirect3DDevice8::SetTransform", dev_SetTransform},
    {"IDirect3DDevice8::GetTransform", dev_GetTransform}, {"IDirect3DDevice8::MultiplyTransform", dev_MultiplyTransform},
    {"IDirect3DDevice8::SetViewport", dev_SetViewport}, {"IDirect3DDevice8::GetViewport", dev_GetViewport},
    {"IDirect3DDevice8::SetMaterial", dev_SetMaterial}, {"IDirect3DDevice8::GetMaterial", dev_GetMaterial},
    {"IDirect3DDevice8::SetLight", dev_SetLight}, {"IDirect3DDevice8::GetLight", NULL},
    {"IDirect3DDevice8::LightEnable", dev_LightEnable}, {"IDirect3DDevice8::GetLightEnable", dev_GetLightEnable},
    {"IDirect3DDevice8::SetClipPlane", dev_SetClipPlane}, {"IDirect3DDevice8::GetClipPlane", NULL},
    {"IDirect3DDevice8::SetRenderState", dev_SetRenderState}, {"IDirect3DDevice8::GetRenderState", dev_GetRenderState},
    {"IDirect3DDevice8::BeginStateBlock", dev_BeginStateBlock}, {"IDirect3DDevice8::EndStateBlock", dev_EndStateBlock},
    {"IDirect3DDevice8::ApplyStateBlock", dev_ApplyStateBlock},
    {"IDirect3DDevice8::CaptureStateBlock", dev_CaptureStateBlock},
    {"IDirect3DDevice8::DeleteStateBlock", dev_DeleteStateBlock},
    {"IDirect3DDevice8::CreateStateBlock", dev_CreateStateBlock},
    {"IDirect3DDevice8::SetClipStatus", dev_SetClipStatus}, {"IDirect3DDevice8::GetClipStatus", dev_GetClipStatus},
    {"IDirect3DDevice8::GetTexture", dev_GetTexture}, {"IDirect3DDevice8::SetTexture", dev_SetTexture},
    {"IDirect3DDevice8::GetTextureStageState", dev_GetTextureStageState},
    {"IDirect3DDevice8::SetTextureStageState", dev_SetTextureStageState},
    {"IDirect3DDevice8::ValidateDevice", dev_ValidateDevice}, {"IDirect3DDevice8::GetInfo", NULL},
    {"IDirect3DDevice8::SetPaletteEntries", dev_SetPaletteEntries},
    {"IDirect3DDevice8::GetPaletteEntries", dev_GetPaletteEntries},
    {"IDirect3DDevice8::SetCurrentTexturePalette", dev_SetCurrentTexturePalette},
    {"IDirect3DDevice8::GetCurrentTexturePalette", dev_GetCurrentTexturePalette},
    {"IDirect3DDevice8::DrawPrimitive", dev_DrawPrimitive},
    {"IDirect3DDevice8::DrawIndexedPrimitive", dev_DrawIndexedPrimitive},
    {"IDirect3DDevice8::DrawPrimitiveUP", dev_DrawPrimitiveUP},
    {"IDirect3DDevice8::DrawIndexedPrimitiveUP", dev_DrawIndexedPrimitiveUP},
    {"IDirect3DDevice8::ProcessVertices", NULL}, {"IDirect3DDevice8::CreateVertexShader", dev_CreateVertexShader},
    {"IDirect3DDevice8::SetVertexShader", dev_SetVertexShader}, {"IDirect3DDevice8::GetVertexShader", dev_GetVertexShader},
    {"IDirect3DDevice8::DeleteVertexShader", dev_DeleteVertexShader},
    {"IDirect3DDevice8::SetVertexShaderConstant", dev_SetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderConstant", dev_GetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderDeclaration", NULL}, {"IDirect3DDevice8::GetVertexShaderFunction", NULL},
    {"IDirect3DDevice8::SetStreamSource", dev_SetStreamSource}, {"IDirect3DDevice8::GetStreamSource", dev_GetStreamSource},
    {"IDirect3DDevice8::SetIndices", dev_SetIndices}, {"IDirect3DDevice8::GetIndices", dev_GetIndices},
    {"IDirect3DDevice8::CreatePixelShader", dev_CreatePixelShader},
    {"IDirect3DDevice8::SetPixelShader", dev_SetPixelShader}, {"IDirect3DDevice8::GetPixelShader", dev_GetPixelShader},
    {"IDirect3DDevice8::DeletePixelShader", dev_DeletePixelShader},
    {"IDirect3DDevice8::SetPixelShaderConstant", dev_SetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderConstant", dev_GetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderFunction", NULL}, {"IDirect3DDevice8::DrawRectPatch", NULL},
    {"IDirect3DDevice8::DrawTriPatch", NULL}, {"IDirect3DDevice8::DeletePatch", NULL},
};

/* ---- IDirect3D8 ---- */
static void fill_caps(uint32_t out) {
    memset(GPTR(out), 0, 296);
    MEM32_W(out + 0, 1);                     /* D3DDEVTYPE_HAL */
    MEM32_W(out + 12, 0x00010000u | 0x20000);
    MEM32_W(out + 16, 0x000000FFu);
    MEM32_W(out + 20, 0x000000FFu);
    MEM32_W(out + 28, 0x00020101u);          /* DevCaps */
    MEM32_W(out + 36, 0x000000FFu);          /* ZCmpCaps */
    MEM32_W(out + 40, 0x00003FFFu);          /* SrcBlendCaps */
    MEM32_W(out + 44, 0x00003FFFu);          /* DestBlendCaps */
    MEM32_W(out + 48, 0x000000FFu);          /* AlphaCmpCaps */
    MEM32_W(out + 52, 0x00130000u);          /* ShadeCaps */
    MEM32_W(out + 56, 0x00001E03u);          /* TextureCaps */
    MEM32_W(out + 60, 0x03030700u);          /* TextureFilterCaps */
    MEM32_W(out + 80, 2048);                 /* MaxTextureWidth */
    MEM32_W(out + 84, 2048);                 /* MaxTextureHeight */
    MEM32_W(out + 148, 8);                   /* MaxTextureBlendStages */
    MEM32_W(out + 152, 8);                   /* MaxSimultaneousTextures */
    MEM32_W(out + 156, 0x000000FFu);         /* VertexProcessingCaps */
    MEM32_W(out + 160, 8);                   /* MaxActiveLights */
    MEM32_W(out + 168, 4);                   /* MaxVertexBlendMatrices */
    MEM32_W(out + 188, 65535);               /* MaxPrimitiveCount */
    MEM32_W(out + 192, 65535);               /* MaxVertexIndex */
    MEM32_W(out + 196, 16);                  /* MaxStreams */
    MEM32_W(out + 204, 0xFFFE0101u);         /* vs_1_1 */
    MEM32_W(out + 208, 96);
    MEM32_W(out + 212, 0xFFFF0101u);         /* ps_1_1 */
}

METHOD(d3d_AddRef, 1) { return 1; }
METHOD(d3d_Release, 1) { return 0; }
METHOD(d3d_GetAdapterCount, 1) { return 1; }
METHOD(d3d_GetAdapterIdentifier, 4) {
    memset(GPTR(ARG(3)), 0, 1088);
    strcpy(GPTR(ARG(3)), "rsx_ps3");
    strcpy(GPTR(ARG(3) + 512), "PS3 RSX (libgcm)");
    return 0;
}
METHOD(d3d_GetAdapterModeCount, 2) { return 1; }
METHOD(d3d_EnumAdapterModes, 4) {
    uint32_t m = ARG(3);
    MEM32_W(m, rt_res_w); MEM32_W(m + 4, rt_res_h); MEM32_W(m + 8, 60); MEM32_W(m + 12, FMT_X8R8G8B8);
    return 0;
}
METHOD(d3d_GetAdapterDisplayMode, 3) {
    uint32_t m = ARG(2);
    MEM32_W(m, rt_res_w); MEM32_W(m + 4, rt_res_h); MEM32_W(m + 8, 60); MEM32_W(m + 12, FMT_X8R8G8B8);
    return 0;
}
METHOD(d3d_CheckDeviceType, 6) { return 0; }
METHOD(d3d_CheckDeviceFormat, 7) { return 0; }
METHOD(d3d_CheckDeviceMultiSampleType, 6) { return 0; }
METHOD(d3d_CheckDepthStencilMatch, 6) { return 0; }
METHOD(d3d_GetDeviceCaps, 4) { fill_caps(ARG(3)); return 0; }
METHOD(d3d_GetAdapterMonitor, 2) { return 0x10001u; }
METHOD(d3d_CreateDevice, 7) {
    if (!dev) {
        rsx_init_once();
        dev = (Ps3Dev *)memalign(16, sizeof *dev);
        if (!dev) rt_fatal("d3d8: OOM Ps3Dev");
        memset(dev, 0, sizeof *dev);
        for (int s = 0; s < MAX_STAGES; s++) {
            dev->tss[s][1] = (s == 0) ? 4 : 1;  /* COLOROP: MODULATE / DISABLE */
            dev->tss[s][2] = 2;                 /* COLORARG1: D3DTA_TEXTURE */
            dev->tss[s][3] = 1;                 /* COLORARG2: D3DTA_CURRENT */
            dev->tss[s][4] = (s == 0) ? 2 : 1;  /* ALPHAOP: SELECTARG1 / DISABLE */
            dev->tss[s][5] = 2;                 /* ALPHAARG1: D3DTA_TEXTURE */
            dev->tss[s][6] = 1;                 /* ALPHAARG2: D3DTA_CURRENT */
        }
        dev->obj = com_new(com_vtable(dev_vt, sizeof dev_vt / sizeof *dev_vt), 16);
        vt_tex = com_vtable(tex_vt, sizeof tex_vt / sizeof *tex_vt);
        vt_cube = com_vtable(cube_vt, sizeof cube_vt / sizeof *cube_vt);
        vt_surf = com_vtable(surf_vt, sizeof surf_vt / sizeof *surf_vt);
        vt_vb = com_vtable(vb_vt, sizeof vb_vt / sizeof *vb_vt);
        vt_ib = com_vtable(ib_vt, sizeof ib_vt / sizeof *ib_vt);
    }
    device_reset(ARG(5));
    if (!(ARG(4) & 2)) g_fp_control_word &= ~0x300u;
    MEM32_W(ARG(6), dev->obj);
    return 0;
}

static const ComEntry d3d_vt[] = {
    {"IDirect3D8::QueryInterface", NULL}, {"IDirect3D8::AddRef", d3d_AddRef},
    {"IDirect3D8::Release", d3d_Release}, {"IDirect3D8::RegisterSoftwareDevice", NULL},
    {"IDirect3D8::GetAdapterCount", d3d_GetAdapterCount}, {"IDirect3D8::GetAdapterIdentifier", d3d_GetAdapterIdentifier},
    {"IDirect3D8::GetAdapterModeCount", d3d_GetAdapterModeCount}, {"IDirect3D8::EnumAdapterModes", d3d_EnumAdapterModes},
    {"IDirect3D8::GetAdapterDisplayMode", d3d_GetAdapterDisplayMode},
    {"IDirect3D8::CheckDeviceType", d3d_CheckDeviceType}, {"IDirect3D8::CheckDeviceFormat", d3d_CheckDeviceFormat},
    {"IDirect3D8::CheckDeviceMultiSampleType", d3d_CheckDeviceMultiSampleType},
    {"IDirect3DDevice8::CheckDepthStencilMatch", d3d_CheckDepthStencilMatch},
    {"IDirect3D8::GetDeviceCaps", d3d_GetDeviceCaps}, {"IDirect3D8::GetAdapterMonitor", d3d_GetAdapterMonitor},
    {"IDirect3D8::CreateDevice", d3d_CreateDevice},
};

WINAPI(Direct3DCreate8, "Direct3DCreate8", 1) {
    if (!d3d_obj) d3d_obj = com_new(com_vtable(d3d_vt, sizeof d3d_vt / sizeof *d3d_vt), 8);
    return d3d_obj;
}
#endif
