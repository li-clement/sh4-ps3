/* Direct3D 8 on PS3 RSX (libgcm): 实现 D3D8 COM 接口、GDDR3 纹理上传（含原生 DXT1/3/5）与基础渲染管线。 */
#ifdef __PS3__
#include "../runtime/rt.h"
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>
#include <sysutil/video.h>
#include <malloc.h>
#include <math.h>
#include <string.h>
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
    int is_depth, is_rt;
    void *vram;                 /* RSX GDDR3 显存指针 */
    u32 vram_off;
    u8 gcm_fmt;
    u32 gcm_pitch;
} Ps3Res;

typedef struct {
    uint32_t obj;
    uint32_t rs[RS_COUNT];
    uint32_t tss[MAX_STAGES][TSS_COUNT];
    float world[4][16], view[16], proj[16], texm[MAX_STAGES][16];
    float vp_x, vp_y, vp_w, vp_h, vp_minz, vp_maxz;
    uint32_t tex[MAX_STAGES];
    uint32_t stream[16], stride[16];
    uint32_t ib, base_vertex;
    uint32_t vs, ps;
    float vsc[96][4], psc[8][4];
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
    uint8_t op, n_prm;
    uint32_t prm[4];
} Ps3VsInst;

typedef struct {
    int used, has_func;
    Ps3VsIn in[16];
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

/* 顶点/索引环形缓冲（位于 RSX 显存中，供每帧动态上传） */
#define RSX_SCRATCH_SIZE (8u << 20)
static u8 *scratch_ptr;
static u32 scratch_off;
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
    videoResolution res;
    videoGetResolution(state.displayMode.resolution, &res);
    disp_w = res.width ? res.width : 1280;
    disp_h = res.height ? res.height : 720;

    videoConfiguration vcfg;
    memset(&vcfg, 0, sizeof vcfg);
    vcfg.resolution = state.displayMode.resolution;
    vcfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    vcfg.pitch = disp_w * 4;
    videoConfigure(0, &vcfg, NULL, 0);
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

    scratch_ptr = (u8 *)rsxMemalign(128, RSX_SCRATCH_SIZE);
    rsxAddressToOffset(scratch_ptr, &scratch_off);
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
           depth_buf, depth_off, fp_ucode, fp_off, scratch_ptr, scratch_off);
}

static Ps3Res *res_of(uint32_t obj);

static void rsx_bind_targets(void) {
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
}

static void rsx_scratch_reserve(u32 bytes) {
    bytes = (bytes + 15u) & ~15u;
    if (scratch_pos + bytes > RSX_SCRATCH_SIZE) {
        static u32 s_finish_ref = 0x1000;
        rsxFinish(gcm_ctx, s_finish_ref++);
        scratch_pos = 0;
    }
}

static void *rsx_scratch_alloc(u32 bytes, u32 *out_off) {
    bytes = (bytes + 15u) & ~15u;
    rsx_scratch_reserve(bytes);
    void *p = scratch_ptr + scratch_pos;
    *out_off = scratch_off + scratch_pos;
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
typedef struct { u32 off, size; int used; } VramBlk;
static VramBlk vram_blks[64];
static int vram_n_blks;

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
    if (!surf_vram_pool) {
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
    uint32_t need = (size + 4095u) & ~4095u;
    if (surf_vram_pool) {
        for (int i = 0; i < vram_n_blks; i++) {
            if (!vram_blks[i].used && vram_blks[i].size >= need) {
                u32 off = vram_blks[i].off;
                if (vram_blks[i].size > need && vram_n_blks < 64) {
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
    if (r->vram && !r->parent) rsxFree(r->vram);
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
        /* >= 4 MB 的大表面（如 4096x4096 = 64 MB）放入映射的 RSX 显存池，避免挤爆 160 MB 主存堆 */
        r->mem = (r->size >= (4u << 20)) ? vram_guest_alloc(r->size) : galloc(r->size);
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
        r->mem = (r->size >= (4u << 20)) ? vram_guest_alloc(r->size) : galloc(r->size);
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
    r->mem = galloc(size);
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

static void tex_upload_if_dirty(Ps3Res *t) {
    if (!t || !t->mem) return;
    if (!t->dirty && !(t->fmt == FMT_P8 && t->pal_gen != dev->pal_gen)) return;
    t->dirty = 0;
    t->pal_gen = dev->pal_gen;
    const Ps3Fmt *fi = fmt_info(t->fmt);
    u32 dst_pitch = (t->fmt == FMT_P8) ? t->w * 4 : t->pitch;
    u32 dst_size = (t->fmt == FMT_P8) ? dst_pitch * t->h : t->size;
    /* RSX 线性纹理 (LIN) 不支持 REPEAT/MIRRORED_REPEAT，2 的幂次贴图需用 SZ 模式 */
    int use_sz = !(t->usage & 1) && is_pow2(t->w) && is_pow2(t->h) && t->w <= 2048 && t->h <= 2048;
    u8 base_fmt = fi->gcm_fmt & (u8)(~GCM_TEXTURE_FORMAT_LIN);
    if (!t->vram) {
        t->vram = rsxMemalign(128, dst_size ? dst_size : 128);
        if (!t->vram) return;
        rsxAddressToOffset(t->vram, &t->vram_off);
    }
    t->gcm_fmt = base_fmt | (use_sz ? GCM_TEXTURE_FORMAT_SWZ : GCM_TEXTURE_FORMAT_LIN);
    t->gcm_pitch = use_sz ? 0 : dst_pitch;

    const u8 *src = (const u8 *)GPTR(t->mem);
    if (fi->block) {
        /* RSX 上 DXT1/DXT3/DXT5 即使在 SZ 模式下 4x4 块也保持线性排布，无需 Morton 混淆 */
        memcpy(t->vram, src, t->size);
    } else if (use_sz) {
        static u32 xlut[2048], ylut[2048];
        build_morton_luts(t->w, t->h, xlut, ylut);
        u32 w = t->w, h = t->h;
        if (t->fmt == FMT_P8) {
            u32 *dst = (u32 *)t->vram;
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
            u32 *dst = (u32 *)t->vram;
            for (u32 y = 0; y < h; y++) {
                u32 yb = ylut[y];
                const u32 *row = (const u32 *)(src + y * t->pitch);
                for (u32 x = 0; x < w; x++) dst[xlut[x] | yb] = __builtin_bswap32(row[x]);
            }
        } else if (fi->bpp == 2) {
            u16 *dst = (u16 *)t->vram;
            for (u32 y = 0; y < h; y++) {
                u32 yb = ylut[y];
                const u16 *row = (const u16 *)(src + y * t->pitch);
                for (u32 x = 0; x < w; x++) dst[xlut[x] | yb] = __builtin_bswap16(row[x]);
            }
        } else {
            u8 *dst = (u8 *)t->vram;
            for (u32 y = 0; y < h; y++) {
                u32 yb = ylut[y];
                const u8 *row = src + y * t->pitch;
                for (u32 x = 0; x < w; x++) dst[xlut[x] | yb] = row[x];
            }
        }
    } else if (t->fmt == FMT_P8) {
        u32 *dst = (u32 *)t->vram;
        const uint32_t *pal = dev->palette[dev->cur_palette & 0xFF];
        for (u32 i = 0; i < t->w * t->h; i++) {
            uint32_t c = pal[src[i]];
            dst[i] = 0xFF000000u | ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
        }
    } else if (t->fmt == FMT_A8R8G8B8 || t->fmt == FMT_X8R8G8B8) {
        /* 访客内存为小端 BGRA 字节序，RSX A8R8G8B8 为大端 ARGB 字节序：32-bit bswap32 即可。 */
        const u32 *s32 = (const u32 *)src;
        u32 *d32 = (u32 *)t->vram;
        u32 cnt = t->size / 4;
        for (u32 i = 0; i < cnt; i++) d32[i] = __builtin_bswap32(s32[i]);
    } else if (fi->bpp == 2) {
        const u16 *s16 = (const u16 *)src;
        u16 *d16 = (u16 *)t->vram;
        u32 cnt = t->size / 2;
        for (u32 i = 0; i < cnt; i++) d16[i] = __builtin_bswap16(s16[i]);
    } else {
        memcpy(t->vram, src, t->size);
    }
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

extern s32 rsxContextCallback(gcmContextData *context, u32 count);

/* 直接写入 NV4097_SET_TRANSFORM_CONSTANT_LOAD (0x1EFC) FIFO 命令，绕过 librsx 中的 fctidz 截断 bug */
static void rsx_set_vp_consts4f(gcmContextData *c, u32 start, u32 count4, const f32 *data) {
    u32 words = count4 * 6;
    if (c->current + words > c->end) rsxContextCallback(c, words);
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

static int frame_draws;

static float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

/* 读取单个 D3D8 顶点属性寄存器 v[0..15] */
static void read_vs_attr(uint32_t addr, int type, float out[4]) {
    switch (type & 7) {
    case 0: /* FLOAT1 */
        out[0] = MEMF(addr); out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 1: /* FLOAT2 */
        out[0] = MEMF(addr); out[1] = MEMF(addr + 4); out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 2: /* FLOAT3 */
        out[0] = MEMF(addr); out[1] = MEMF(addr + 4); out[2] = MEMF(addr + 8); out[3] = 1.0f;
        break;
    case 3: /* FLOAT4 */
        out[0] = MEMF(addr); out[1] = MEMF(addr + 4); out[2] = MEMF(addr + 8); out[3] = MEMF(addr + 12);
        break;
    case 4: { /* D3DCOLOR (BGRA 小端 32-bit -> RGBA [0..1]) */
        uint32_t c = MEM32(addr);
        out[0] = ((c >> 16) & 0xFF) * (1.0f / 255.0f);
        out[1] = ((c >> 8) & 0xFF) * (1.0f / 255.0f);
        out[2] = (c & 0xFF) * (1.0f / 255.0f);
        out[3] = ((c >> 24) & 0xFF) * (1.0f / 255.0f);
        break;
    }
    case 5: { /* UBYTE4 */
        uint32_t c = MEM32(addr);
        out[0] = (float)(c & 0xFF);
        out[1] = (float)((c >> 8) & 0xFF);
        out[2] = (float)((c >> 16) & 0xFF);
        out[3] = (float)((c >> 24) & 0xFF);
        break;
    }
    case 6: /* SHORT2 */
        out[0] = (float)(int16_t)MEM16(addr);
        out[1] = (float)(int16_t)MEM16(addr + 2);
        out[2] = 0.0f; out[3] = 1.0f;
        break;
    case 7: /* SHORT4 */
        out[0] = (float)(int16_t)MEM16(addr);
        out[1] = (float)(int16_t)MEM16(addr + 2);
        out[2] = (float)(int16_t)MEM16(addr + 4);
        out[3] = (float)(int16_t)MEM16(addr + 6);
        break;
    }
}

static inline void vs_read_src(uint32_t tok, const float r[12][4], const float vin[16][4],
                               const float c[96][4], int a0, float out[4]) {
    static const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    uint32_t type = (tok >> 28) & 7;
    uint32_t n = tok & 0x7FFu;
    const float *base = zero4;
    if (type == 0) base = r[n < 12 ? n : 0];
    else if (type == 1) base = vin[n < 16 ? n : 0];
    else if (type == 2) {
        int idx = ((tok >> 13) & 1) ? (a0 + (int)n) : (int)n;
        if (idx >= 0 && idx < 96) base = c[idx];
    }
    uint32_t sw = (tok >> 16) & 0xFFu;
    if (sw == 0xE4u) {
        out[0] = base[0]; out[1] = base[1]; out[2] = base[2]; out[3] = base[3];
    } else {
        out[0] = base[sw & 3];
        out[1] = base[(sw >> 2) & 3];
        out[2] = base[(sw >> 4) & 3];
        out[3] = base[(sw >> 6) & 3];
    }
    if (((tok >> 24) & 0xFu) == 1u) {
        out[0] = -out[0]; out[1] = -out[1]; out[2] = -out[2]; out[3] = -out[3];
    }
}

/* 在 PPU CPU 上逐顶点执行 D3D8 vs_1_1 字节码（支持全部 3D 动态光照、骨骼蒙皮 a0 与 2D 变换） */
static void eval_vs_1_1(const Ps3VS *vs, const float vin[16][4], const float c[96][4],
                        float oPos[4], float oD0[4], float oT0[4]) {
    float r[12][4];
    memset(r, 0, sizeof r);
    oPos[0] = 0.0f; oPos[1] = 0.0f; oPos[2] = 0.0f; oPos[3] = 1.0f;
    oD0[0] = 1.0f; oD0[1] = 1.0f; oD0[2] = 1.0f; oD0[3] = 1.0f;
    oT0[0] = 0.0f; oT0[1] = 0.0f; oT0[2] = 0.0f; oT0[3] = 1.0f;
    int a0 = 0;

    for (int i = 0; i < vs->n_insts; i++) {
        const Ps3VsInst *ins = &vs->insts[i];
        float s0[4], s1[4], s2[4], res[4];
        if (ins->n_prm > 1) vs_read_src(ins->prm[1], r, vin, c, a0, s0);
        if (ins->n_prm > 2 && (ins->op < 20 || ins->op > 24)) vs_read_src(ins->prm[2], r, vin, c, a0, s1);
        if (ins->n_prm > 3) vs_read_src(ins->prm[3], r, vin, c, a0, s2);

        switch (ins->op) {
        case 1: /* mov */
            res[0] = s0[0]; res[1] = s0[1]; res[2] = s0[2]; res[3] = s0[3];
            break;
        case 2: /* add */
            res[0] = s0[0] + s1[0]; res[1] = s0[1] + s1[1]; res[2] = s0[2] + s1[2]; res[3] = s0[3] + s1[3];
            break;
        case 3: /* sub */
            res[0] = s0[0] - s1[0]; res[1] = s0[1] - s1[1]; res[2] = s0[2] - s1[2]; res[3] = s0[3] - s1[3];
            break;
        case 4: /* mad */
            res[0] = s0[0] * s1[0] + s2[0]; res[1] = s0[1] * s1[1] + s2[1];
            res[2] = s0[2] * s1[2] + s2[2]; res[3] = s0[3] * s1[3] + s2[3];
            break;
        case 5: /* mul */
            res[0] = s0[0] * s1[0]; res[1] = s0[1] * s1[1]; res[2] = s0[2] * s1[2]; res[3] = s0[3] * s1[3];
            break;
        case 6: { /* rcp */
            float v = (s0[3] == 0.0f) ? 3.0e38f : (1.0f / s0[3]);
            res[0] = res[1] = res[2] = res[3] = v;
            break;
        }
        case 7: { /* rsq */
            float a = fabsf(s0[3]);
            float v = (a == 0.0f) ? 3.0e38f : (1.0f / sqrtf(a));
            res[0] = res[1] = res[2] = res[3] = v;
            break;
        }
        case 8: { /* dp3 */
            float d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2];
            res[0] = res[1] = res[2] = res[3] = d;
            break;
        }
        case 9: { /* dp4 */
            float d = s0[0] * s1[0] + s0[1] * s1[1] + s0[2] * s1[2] + s0[3] * s1[3];
            res[0] = res[1] = res[2] = res[3] = d;
            break;
        }
        case 10: /* min */
            for (int k = 0; k < 4; k++) res[k] = s0[k] < s1[k] ? s0[k] : s1[k];
            break;
        case 11: /* max */
            for (int k = 0; k < 4; k++) res[k] = s0[k] > s1[k] ? s0[k] : s1[k];
            break;
        case 12: /* slt */
            for (int k = 0; k < 4; k++) res[k] = s0[k] < s1[k] ? 1.0f : 0.0f;
            break;
        case 13: /* sge */
            for (int k = 0; k < 4; k++) res[k] = s0[k] >= s1[k] ? 1.0f : 0.0f;
            break;
        case 14: { /* exp */
            float v = exp2f(s0[3]);
            res[0] = res[1] = res[2] = res[3] = v;
            break;
        }
        case 15: case 79: { /* log / logp */
            float a = fabsf(s0[3]);
            float v = (a == 0.0f) ? -3.0e38f : log2f(a);
            res[0] = res[1] = res[2] = res[3] = v;
            break;
        }
        case 16: { /* lit */
            float d = s0[0] > 0.0f ? s0[0] : 0.0f;
            float p = s0[3] < -127.9961f ? -127.9961f : (s0[3] > 127.9961f ? 127.9961f : s0[3]);
            res[0] = 1.0f; res[1] = d;
            res[2] = (s0[0] > 0.0f && s0[1] > 0.0f) ? powf(s0[1], p) : 0.0f;
            res[3] = 1.0f;
            break;
        }
        case 17: /* dst */
            res[0] = 1.0f; res[1] = s0[1] * s1[1]; res[2] = s0[2]; res[3] = s1[3];
            break;
        case 19: /* frc */
            for (int k = 0; k < 4; k++) res[k] = s0[k] - floorf(s0[k]);
            break;
        case 78: { /* expp */
            float f = floorf(s0[3]);
            res[0] = exp2f(f); res[1] = s0[3] - f; res[2] = exp2f(s0[3]); res[3] = 1.0f;
            break;
        }
        case 20: case 21: case 22: case 23: case 24: { /* m4x4, m4x3, m3x4, m3x3, m3x2 */
            static const int rows[5] = {4, 3, 4, 3, 2};
            static const int dims[5] = {4, 4, 3, 3, 3};
            int nr = rows[ins->op - 20], dim = dims[ins->op - 20];
            uint32_t mtok = ins->prm[2];
            uint32_t mtype = (mtok >> 28) & 7;
            int base_idx = (int)(mtok & 0x7FFu) + (((mtok >> 13) & 1) ? a0 : 0);
            res[0] = res[1] = res[2] = res[3] = 0.0f;
            for (int row = 0; row < nr; row++) {
                const float *mv = NULL;
                int idx = base_idx + row;
                if (mtype == 2 && idx >= 0 && idx < 96) mv = c[idx];
                else if (mtype == 0 && idx >= 0 && idx < 12) mv = r[idx];
                if (mv) {
                    float d = s0[0] * mv[0] + s0[1] * mv[1] + s0[2] * mv[2];
                    if (dim == 4) d += s0[3] * mv[3];
                    res[row] = d;
                }
            }
            break;
        }
        default:
            continue;
        }

        uint32_t dtok = ins->prm[0];
        uint32_t dtype = (dtok >> 28) & 7;
        uint32_t dn = dtok & 0x7FFu;
        uint32_t mask = (dtok >> 16) & 0xFu;
        if (!mask) mask = 0xFu;
        if (dtype == 3) {
            a0 = (int)floorf(res[0] + 0.5f);
        } else {
            float *dst = NULL;
            if (dtype == 0 && dn < 12) dst = r[dn];
            else if (dtype == 4 && dn == 0) dst = oPos;
            else if (dtype == 5 && dn == 0) dst = oD0;
            else if (dtype == 6 && dn == 0) dst = oT0;
            if (dst) {
                if (mask & 1) dst[0] = res[0];
                if (mask & 2) dst[1] = res[1];
                if (mask & 4) dst[2] = res[2];
                if (mask & 8) dst[3] = res[3];
            }
        }
    }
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

static void rsx_draw_common(uint32_t pt, uint32_t n_verts, uint32_t stream_va, uint32_t stride,
                            uint32_t idx_va, int idx_32, uint32_t n_prims, uint32_t base_vtx, uint32_t min_vtx) {
    if (!n_verts || !n_prims || !stream_va) return;
    frame_draws++;
    static int dlog;
    if (dlog < 5) { rt_log("rsx_draw pt=%u nv=%u np=%u", pt, n_verts, n_prims); dlog++; }

    Ps3VS *vs = vs_of(dev->vs);
    uint32_t fvf = dev->vs < 0xF0000000u ? dev->vs : 0;
    int rhw = fvf ? ((fvf & 0x0E) == 0x04) : (vs && !vs->has_func && vs->pos_type == 3);

    uint32_t cop = dev->tss[0][1];    /* D3DTSS_COLOROP: 1=DISABLE, 2=SELECTARG1, 3=SELECTARG2, 4=MOD, 5=MOD2X, 6=MOD4X */
    uint32_t carg1 = dev->tss[0][2] & 0xFu;
    uint32_t carg2 = dev->tss[0][3] & 0xFu;
    uint32_t aop = dev->tss[0][4];    /* D3DTSS_ALPHAOP */
    uint32_t aarg1 = dev->tss[0][5] & 0xFu;
    uint32_t aarg2 = dev->tss[0][6] & 0xFu;
    uint32_t tf = dev->rs[60];        /* D3DRS_TEXTUREFACTOR */
    float tf_r = ((tf >> 16) & 0xFF) * (1.0f / 255.0f);
    float tf_g = ((tf >> 8) & 0xFF) * (1.0f / 255.0f);
    float tf_b = (tf & 0xFF) * (1.0f / 255.0f);
    float tf_a = ((tf >> 24) & 0xFF) * (1.0f / 255.0f);

    /* 判断阶段 0 是否需要采样纹理（同时考虑 COLOROP 与 ALPHAOP） */
    int col_uses_tex = (cop != 1) && !((cop == 2 && carg1 != 2) || (cop == 3 && carg2 != 2));
    int alp_uses_tex = (aop != 1) && (aarg1 == 2 || (aop >= 3 && aarg2 == 2));
    int use_tex = (dev->ps != 0) || col_uses_tex || alp_uses_tex;
    int col_tex_only = (!dev->ps) && ((cop == 2 && carg1 == 2) || (cop == 3 && carg2 == 2));
    int col_tfactor = (!dev->ps) && (((cop == 2) && carg1 == 3) || ((cop == 3) && carg2 == 3) ||
                                     ((cop >= 4 && cop <= 6) && (carg1 == 3 || carg2 == 3)));
    int alp_tex_only = (!dev->ps) && ((aop == 2 && aarg1 == 2) || (aop == 3 && aarg2 == 2));
    int alp_tfactor = (!dev->ps) && (((aop == 2) && aarg1 == 3) || ((aop == 3) && aarg2 == 3) ||
                                     ((aop >= 4 && aop <= 6) && (aarg1 == 3 || aarg2 == 3)));

    /* 提前同时预留顶点与索引缓冲，避免写入索引时触发回绕覆盖刚写入的顶点数据 */
    u32 n_idx = idx_va ? prim_verts(pt, n_prims) : 0;
    u32 vbytes = ((u32)(n_verts * sizeof(Ps3Vtx)) + 15u) & ~15u;
    u32 ibytes = idx_va ? (((n_idx * (idx_32 ? 4u : 2u)) + 15u) & ~15u) : 0;
    rsx_scratch_reserve(vbytes + ibytes);

    u32 vbuf_off = 0;
    Ps3Vtx *vout = rsx_scratch_alloc(n_verts * sizeof(Ps3Vtx), &vbuf_off);

    if (vs && vs->has_func) {
        /* 合并顶点声明内嵌常量（D3DVSD_CONST）到设备常量槽 */
        for (int k = 0; k < 96; k++)
            if (vs->const_set[k]) memcpy(dev->vsc[k], vs->consts[k], 16);

        /* 预先解析各流基址与步长，支持多流输入 */
        uint32_t st_base[16], st_stride[16];
        st_base[0] = stream_va;
        st_stride[0] = stride;
        for (int s = 1; s < 16; s++) {
            Ps3Res *vb = res_of(dev->stream[s]);
            st_base[s] = vb ? (vb->mem + (base_vtx + min_vtx) * dev->stride[s]) : 0;
            st_stride[s] = dev->stride[s];
        }

        for (uint32_t i = 0; i < n_verts; i++) {
            float vin[16][4];
            for (int reg = 0; reg < 16; reg++) {
                int st = vs->in[reg].stream;
                if (st >= 0 && st < 16 && st_base[st]) {
                    read_vs_attr(st_base[st] + i * st_stride[st] + (uint32_t)vs->in[reg].off,
                                 vs->in[reg].type, vin[reg]);
                } else {
                    vin[reg][0] = 0.0f; vin[reg][1] = 0.0f; vin[reg][2] = 0.0f; vin[reg][3] = 1.0f;
                }
            }
            float oPos[4], oD0[4], oT0[4];
            eval_vs_1_1(vs, vin, dev->vsc, oPos, oD0, oT0);
            vout[i].x = oPos[0]; vout[i].y = oPos[1]; vout[i].z = oPos[2]; vout[i].w = oPos[3];
            vout[i].r = col_tex_only ? 1.0f : (col_tfactor ? tf_r : clamp01(oD0[0]));
            vout[i].g = col_tex_only ? 1.0f : (col_tfactor ? tf_g : clamp01(oD0[1]));
            vout[i].b = col_tex_only ? 1.0f : (col_tfactor ? tf_b : clamp01(oD0[2]));
            vout[i].a = alp_tex_only ? 1.0f : (alp_tfactor ? tf_a : clamp01(oD0[3]));
            vout[i].u = oT0[0];
            vout[i].v = oT0[1];
            vout[i].s = 0.0f;
            vout[i].t = 1.0f;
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

        for (uint32_t i = 0; i < n_verts; i++) {
            uint32_t s = stream_va + i * stride;
            vout[i].x = MEMF(s + pos_off);
            vout[i].y = MEMF(s + pos_off + 4);
            vout[i].z = MEMF(s + pos_off + 8);
            vout[i].w = 1.0f;
            float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
            if (has_diffuse && diff_off + 4 <= stride) {
                uint32_t c = MEM32(s + diff_off);
                a = ((c >> 24) & 0xFF) * (1.0f / 255.0f);
                r = ((c >> 16) & 0xFF) * (1.0f / 255.0f);
                g = ((c >> 8) & 0xFF) * (1.0f / 255.0f);
                b = (c & 0xFF) * (1.0f / 255.0f);
            }
            vout[i].r = col_tex_only ? 1.0f : (col_tfactor ? tf_r : r);
            vout[i].g = col_tex_only ? 1.0f : (col_tfactor ? tf_g : g);
            vout[i].b = col_tex_only ? 1.0f : (col_tfactor ? tf_b : b);
            vout[i].a = alp_tex_only ? 1.0f : (alp_tfactor ? tf_a : a);
            if ((n_tex > 0 || !fvf) && tex_off + 8 <= stride) {
                vout[i].u = MEMF(s + tex_off);
                vout[i].v = MEMF(s + tex_off + 4);
            } else {
                vout[i].u = 0.0f;
                vout[i].v = 0.0f;
            }
            vout[i].s = 0.0f;
            vout[i].t = 1.0f;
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
    if (vs && vs->has_func) {
        /* 顶点着色器已将 oPos 变换到裁剪空间，GPU 顶点程序使用单位矩阵直通 */
        mat_ident(mvp_t);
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

    rsxSetViewportClip(gcm_ctx, 0, cur_rt_w, cur_rt_h);
    rsxSetViewport(gcm_ctx, (u16)vpx, (u16)vpy, (u16)vpw, (u16)vph, zmin, zmax,
                   (const f32[4]){vpw * 0.5f, vph * -0.5f, zmax - zmin, 0.0f},
                   (const f32[4]){vpx + vpw * 0.5f, vpy + vph * 0.5f, zmin, 0.0f});
    rsxSetScissor(gcm_ctx, (u16)vpx, (u16)vpy, (u16)vpw, (u16)vph);

    uint32_t cwe = dev->rs[168];  /* D3DRS_COLORWRITEENABLE */
    u32 cmask = ((cwe & 1) ? GCM_COLOR_MASK_R : 0) | ((cwe & 2) ? GCM_COLOR_MASK_G : 0) |
                ((cwe & 4) ? GCM_COLOR_MASK_B : 0) | ((cwe & 8) ? GCM_COLOR_MASK_A : 0);
    rsxSetColorMask(gcm_ctx, cmask);
    if (dev->rs[15]) {  /* D3DRS_ALPHATESTENABLE */
        u32 afn = (dev->rs[25] >= 1 && dev->rs[25] <= 8) ? (0x0200u + dev->rs[25] - 1) : GCM_ALWAYS;
        rsxSetAlphaTestEnable(gcm_ctx, GCM_TRUE);
        rsxSetAlphaFunc(gcm_ctx, afn, dev->rs[24] & 0xFF);
    } else {
        rsxSetAlphaTestEnable(gcm_ctx, GCM_FALSE);
    }
    rsxSetStencilTestEnable(gcm_ctx, GCM_FALSE);
    rsxSetDepthTestEnable(gcm_ctx, (dev->rs[7] && dev->ds) ? GCM_TRUE : GCM_FALSE);
    rsxSetDepthWriteEnable(gcm_ctx, (dev->rs[14] && dev->ds) ? GCM_TRUE : GCM_FALSE);
    u32 zfn = (dev->rs[23] >= 1 && dev->rs[23] <= 8) ? (0x0200u + dev->rs[23] - 1) : GCM_LEQUAL;
    rsxSetDepthFunc(gcm_ctx, zfn);
    if (dev->rs[22] == 1) {
        rsxSetCullFaceEnable(gcm_ctx, GCM_FALSE);
    } else {
        rsxSetCullFaceEnable(gcm_ctx, GCM_TRUE);
        rsxSetFrontFace(gcm_ctx, GCM_FRONTFACE_CW);
        rsxSetCullFace(gcm_ctx, dev->rs[22] == 2 ? GCM_CULL_FRONT : GCM_CULL_BACK);
    }
    rsxSetZMinMaxControl(gcm_ctx, GCM_FALSE, GCM_FALSE, GCM_TRUE);
    rsxSetUserClipPlaneControl(gcm_ctx, 0, 0, 0, 0, 0, 0);
    rsxSetShadeModel(gcm_ctx, GCM_SHADE_MODEL_SMOOTH);

    if (dev->rs[27]) {  /* D3DRS_ALPHABLENDENABLE */
        rsxSetBlendEnable(gcm_ctx, GCM_TRUE);
        u16 sb, db;
        if (dev->rs[19] == 12) { sb = GCM_SRC_ALPHA; db = GCM_ONE_MINUS_SRC_ALPHA; }
        else if (dev->rs[19] == 13) { sb = GCM_ONE_MINUS_SRC_ALPHA; db = GCM_SRC_ALPHA; }
        else { sb = gcm_blend(dev->rs[19]); db = gcm_blend(dev->rs[20]); }
        rsxSetBlendFunc(gcm_ctx, sb, db, sb, db);
        u16 bop = gcm_blend_op(dev->rs[171]);
        rsxSetBlendEquation(gcm_ctx, bop, bop);
    } else {
        rsxSetBlendEnable(gcm_ctx, GCM_FALSE);
    }

    Ps3Res *tex = use_tex ? res_of(dev->tex[0]) : NULL;
    if (tex && tex->kind == RES_TEXTURE) tex_upload_if_dirty(tex);
    int has_tex = (tex && tex->vram) ? 1 : 0;
    {
        gcmTexture gt;
        memset(&gt, 0, sizeof gt);
        gt.format = has_tex ? tex->gcm_fmt : (GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN);
        gt.mipmap = 1;
        gt.dimension = GCM_TEXTURE_DIMS_2D;
        gt.cubemap = GCM_FALSE;
        gt.remap = has_tex ? gcm_remap_for_fmt(tex->fmt) : gcm_remap_for_fmt(FMT_A8R8G8B8);
        gt.width = has_tex ? tex->w : 1;
        gt.height = has_tex ? tex->h : 1;
        gt.depth = 1;
        gt.location = GCM_LOCATION_RSX;
        gt.pitch = has_tex ? tex->gcm_pitch : 4;
        gt.offset = has_tex ? tex->vram_off : white_tex_off;
        rsxInvalidateTextureCache(gcm_ctx, GCM_INVALIDATE_TEXTURE);
        rsxLoadTexture(gcm_ctx, 0, &gt);
        rsxTextureControl(gcm_ctx, 0, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
        rsxTextureFilter(gcm_ctx, 0, 0, GCM_TEXTURE_LINEAR, GCM_TEXTURE_LINEAR, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
        int is_lin = (gt.format & GCM_TEXTURE_FORMAT_LIN) != 0;
        u8 wrap_u = (is_lin || dev->tss[0][13] == 3) ? GCM_TEXTURE_CLAMP_TO_EDGE :
                    (dev->tss[0][13] == 2) ? GCM_TEXTURE_MIRRORED_REPEAT : GCM_TEXTURE_REPEAT;
        u8 wrap_v = (is_lin || dev->tss[0][14] == 3) ? GCM_TEXTURE_CLAMP_TO_EDGE :
                    (dev->tss[0][14] == 2) ? GCM_TEXTURE_MIRRORED_REPEAT : GCM_TEXTURE_REPEAT;
        rsxTextureWrapMode(gcm_ctx, 0, wrap_u, wrap_v, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
    }

    static int log_3d_cnt = -1;
    if (log_3d_cnt < 0 && dev->vs == 0xF0000005u) log_3d_cnt = 0;
    if (dlog < 10 || (log_3d_cnt >= 0 && log_3d_cnt < 24)) {
        if (log_3d_cnt >= 0 && log_3d_cnt < 24) log_3d_cnt++;
        float cx = mvp_t[0]*vout[0].x + mvp_t[1]*vout[0].y + mvp_t[2]*vout[0].z + mvp_t[3]*vout[0].w;
        float cy = mvp_t[4]*vout[0].x + mvp_t[5]*vout[0].y + mvp_t[6]*vout[0].z + mvp_t[7]*vout[0].w;
        float cz = mvp_t[8]*vout[0].x + mvp_t[9]*vout[0].y + mvp_t[10]*vout[0].z + mvp_t[11]*vout[0].w;
        float cw = mvp_t[12]*vout[0].x + mvp_t[13]*vout[0].y + mvp_t[14]*vout[0].z + mvp_t[15]*vout[0].w;
        float iw = (cw != 0.0f) ? (1.0f / cw) : 0.0f;
        rt_log("3d[%d f=%d] rt=%X vs=%08X nv=%u tex=%X(fmt=%x) cop=%u(%u,%u) aop=%u(%u) bl=%u(%u,%u) rgba=(%.2f,%.2f,%.2f,%.2f) ndc=(%.2f,%.2f,%.2f w=%.0f)",
               log_3d_cnt, rt_frame, dev->rt, dev->vs, n_verts,
               dev->tex[0], tex ? tex->fmt : 0, cop, carg1, carg2, aop, aarg1,
               dev->rs[27], dev->rs[19], dev->rs[20],
               vout[0].r, vout[0].g, vout[0].b, vout[0].a, cx*iw, cy*iw, cz*iw, cw);
        dlog++;
    }

    rsxInvalidateVertexCache(gcm_ctx);
    rsxLoadVertexProgram(gcm_ctx, vp, vp_ucode);
    rsxSetVertexAttribOutputMask(gcm_ctx, vp->output_mask);
    rsx_set_vp_consts4f(gcm_ctx, 0, 4, mvp_t);
    const rsxFragmentProgram *use_fp = (!dev->ps && cop == 5) ? fp2x : (!dev->ps && cop == 6) ? fp4x : fp;
    u32 use_fp_off = (!dev->ps && cop == 5) ? fp2x_off : (!dev->ps && cop == 6) ? fp4x_off : fp_off;
    rsxLoadFragmentProgramLocation(gcm_ctx, use_fp, use_fp_off, GCM_LOCATION_RSX);

    rsxBindVertexArrayAttrib(gcm_ctx, 0, 0, vbuf_off, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(gcm_ctx, 3, 0, vbuf_off + 16, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(gcm_ctx, 8, 0, vbuf_off + 32, sizeof(Ps3Vtx), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);

    if (idx_va) {
        u32 ib_off = 0;
        if (idx_32) {
            u32 *io = rsx_scratch_alloc(n_idx * 4, &ib_off);
            for (u32 i = 0; i < n_idx; i++) {
                u32 idx = MEM32(idx_va + i * 4);
                idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                io[i] = idx < n_verts ? idx : (n_verts - 1);
            }
            rsxDrawIndexArray(gcm_ctx, gcm_prim(pt), ib_off, n_idx, GCM_INDEX_TYPE_32B, GCM_LOCATION_RSX);
        } else {
            u16 *io = rsx_scratch_alloc(n_idx * 2, &ib_off);
            for (u32 i = 0; i < n_idx; i++) {
                u32 idx = MEM16(idx_va + i * 2);
                idx = (idx >= min_vtx) ? (idx - min_vtx) : 0;
                io[i] = (u16)(idx < n_verts ? idx : (n_verts - 1));
            }
            rsxDrawIndexArray(gcm_ctx, gcm_prim(pt), ib_off, n_idx, GCM_INDEX_TYPE_16B, GCM_LOCATION_RSX);
        }
    } else {
        rsxDrawVertexArray(gcm_ctx, gcm_prim(pt), 0, prim_verts(pt, n_prims));
    }
    if (frame_draws == 50 || frame_draws == 200 || frame_draws == 500)
        rt_log("rsx_draw frame=%d draws=%d", rt_frame, frame_draws);
    if ((frame_draws & 31) == 0) rsxFlushBuffer(gcm_ctx);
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
    if (rt_frame <= 5 || (rt_frame % 30) == 0)
        rt_log("dev_Present frame=%d cur_fb=%u draws=%d", rt_frame, cur_fb, frame_draws);
    frame_draws = 0;
    if (gamma_boost > 0.01f) {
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

        rsxInvalidateVertexCache(gcm_ctx);
        rsxLoadVertexProgram(gcm_ctx, vp, vp_ucode);
        rsxSetVertexAttribOutputMask(gcm_ctx, vp->output_mask);
        rsx_set_vp_consts4f(gcm_ctx, 0, 4, ident);
        rsxLoadFragmentProgramLocation(gcm_ctx, fp, fp_off, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(gcm_ctx, 0, 0, qoff, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(gcm_ctx, 3, 0, qoff + 16, sizeof(Ps3Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxBindVertexArrayAttrib(gcm_ctx, 8, 0, qoff + 32, sizeof(Ps3Vtx), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
        rsxDrawVertexArray(gcm_ctx, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
    }
    if (!first_flip) {
        int spins = 0;
        while (gcmGetFlipStatus() != 0 && spins++ < 5000) usleep(100);
        if (spins >= 5000) rt_log("dev_Present: flip status timeout at frame=%d", rt_frame);
    }
    first_flip = 0;
    gcmResetFlipStatus();
    for (int r = 0; gcmSetFlip(gcm_ctx, cur_fb) != 0 && r < 500; r++) usleep(100);
    gcmSetWaitFlip(gcm_ctx);
    rsxFlushBuffer(gcm_ctx);
    /* 在触及 512 KB 命令缓冲区末尾前手动跳回最初的 cmd_ring_begin，规避 cellGcmCallback 尾端回绕死锁 */
    if ((u8 *)gcm_ctx->current >= (u8 *)cmd_ring_begin + 448 * 1024) {
        static u32 fifo_ref = 1;
        rsxFinish(gcm_ctx, fifo_ref++);
        *gcm_ctx->current = 0x20000000u | (cmd_ring_off & 0x1FFFFFFCu);
        __asm__ volatile("sync" ::: "memory");
        gcm_ctx->begin = cmd_ring_begin;
        gcm_ctx->current = cmd_ring_begin;
        gcm_ctx->end = (u32 *)((u8 *)cmd_ring_begin + 480 * 1024);
        gcmGetControlRegister()->put = cmd_ring_off;
    }
    cur_fb ^= 1;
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
    if (ARG(1) == 1280 && ARG(2) == 720) rt_log("[DEBUG-9f1 f=%d] CreateTexture %X 1280x720 fmt=%x", rt_frame, h, ARG(5));
    MEM32_W(ARG(7), h); return 0; }
METHOD(dev_CreateCubeTexture, 7) { MEM32_W(ARG(6), res_texture(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1)); return 0; }
METHOD(dev_CreateVertexBuffer, 6) { MEM32_W(ARG(5), res_buffer(RES_VB, ARG(1), ARG(2), ARG(3), ARG(4))); return 0; }
METHOD(dev_CreateIndexBuffer, 6) { MEM32_W(ARG(5), res_buffer(RES_IB, ARG(1), ARG(2), ARG(3), ARG(4))); return 0; }
METHOD(dev_CreateRenderTarget, 7) { MEM32_W(ARG(6), res_surface(ARG(1), ARG(2), ARG(3), 1, 0)); return 0; }
METHOD(dev_CreateDepthStencilSurface, 6) { MEM32_W(ARG(5), res_surface(ARG(1), ARG(2), ARG(3), 0, 1)); return 0; }
METHOD(dev_CreateImageSurface, 5) { MEM32_W(ARG(4), res_surface(ARG(1), ARG(2), ARG(3), 0, 0)); return 0; }

METHOD(dev_SetRenderTarget, 3) {
    if (rt_frame >= 1250 && rt_frame <= 1320) {
        Ps3Res *r1 = res_of(ARG(2));
        rt_log("[DEBUG-9f1 f=%d] SetRenderTarget rt=%X ds=%X (%ux%u)", rt_frame, ARG(1), ARG(2), r1 ? r1->w : 0, r1 ? r1->h : 0);
    }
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
    uint32_t count = ARG(1), prects = ARG(2), flags = ARG(3), color = ARG(4);
    float z = ARGF(5);
    static int clog;
    if (clog < 5 || rt_frame == 2400 || (rt_frame >= 900 && rt_frame <= 5200)) { rt_log("dev_Clear[f=%d] flags=%x color=%08x z=%.3f", rt_frame, flags, color, z); clog++; }
    u32 mask = 0;
    if (flags & 1) {
        /* 清除前恢复全通道写入掩码与裁剪区，避免受上一帧绘制状态影响 */
        rsxSetColorMask(gcm_ctx, GCM_COLOR_MASK_A | GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B);
        rsxSetClearColor(gcm_ctx, color);
        mask |= GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A;
    }
    if ((flags & 2) && dev->ds) {
        /* RSX 清除深度缓冲受 DepthWriteEnable 限制，清除前必须显式开启深度写入 */
        rsxSetDepthWriteEnable(gcm_ctx, GCM_TRUE);
        mask |= GCM_CLEAR_Z;
    }
    if ((flags & 4) && dev->ds) {
        rsxSetStencilMask(gcm_ctx, 0xFF);
        mask |= GCM_CLEAR_S;
    }
    if ((flags & 6) && dev->ds) rsxSetClearDepthStencil(gcm_ctx, ((u32)(z * 0xFFFFFF) << 8) | (ARG(6) & 0xFF));
    if (mask) {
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
    if (d && ARG(2)) for (int i = 0; i < 16; i++) d[i] = MEMF(ARG(2) + 4 * i);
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
        for (int i = 0; i < 16; i++) m[i] = MEMF(ARG(2) + 4 * i);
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
    for (int i = 0; i < RS_COUNT; i++) if (b->mask.rs[i]) {
        if (apply) dev->rs[i] = b->rs[i]; else b->rs[i] = dev->rs[i];
    }
    for (int s = 0; s < MAX_STAGES; s++) {
        for (int i = 0; i < TSS_COUNT; i++) if (b->mask.tss[s][i]) {
            if (apply) dev->tss[s][i] = b->tss[s][i]; else b->tss[s][i] = dev->tss[s][i];
        }
        if (b->mask.tex[s]) {
            if (apply) {
                uint32_t nt = (b->tex[s] && res_of(b->tex[s])) ? b->tex[s] : 0;
                if (nt) res_addref(nt);
                res_release(dev->tex[s]);
                dev->tex[s] = nt;
            } else {
                b->tex[s] = dev->tex[s];
            }
        }
    }
    if (b->mask.vs) { if (apply) dev->vs = b->vs; else b->vs = dev->vs; }
    if (b->mask.ps) { if (apply) dev->ps = b->ps; else b->ps = dev->ps; }
}

static uint32_t sb_new(const SbMask *m) {
    for (uint32_t i = 1; i < 512; i++) {
        if (!sb_blocks[i]) {
            Ps3StateBlock *b = calloc(1, sizeof *b);
            if (!b) return 0;
            if (m) b->mask = *m;
            else memset(&b->mask, 1, sizeof b->mask);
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
                        v->consts[addr + j / 4][j % 4] = MEMF(p + 4 + 4 * j);
                        v->const_set[addr + j / 4] = 1;
                    }
                    p += 16 * n;
                }
            }
            if (func) {
                int cap = 0;
                for (uint32_t p = func + 4; ; ) {
                    uint32_t t = MEM32(p), op = t & 0xFFFFu;
                    if (t == 0x0000FFFFu) break;
                    if (op == 0xFFFEu) { p += 4 + 4 * ((t >> 16) & 0x7FFFu); continue; }
                    if (op >= 90 || (op && !n_params[op])) break;
                    int np = n_params[op];
                    if (op && np <= 4) {
                        if (v->n_insts == cap) {
                            cap = cap ? cap * 2 : 32;
                            v->insts = realloc(v->insts, (size_t)cap * sizeof *v->insts);
                        }
                        Ps3VsInst ins = {(uint8_t)op, (uint8_t)np, {0, 0, 0, 0}};
                        for (int k = 0; k < np; k++) ins.prm[k] = MEM32(p + 4 + 4 * (uint32_t)k);
                        v->insts[v->n_insts++] = ins;
                    }
                    p += 4 + 4 * (uint32_t)np;
                }
            }
            static int vslog;
            if (vslog < 10) {
                rt_log("CreateVS[%d] id=%08X func=%08X insts=%d pos=(%d,t%d) diff=%d tex=%d",
                       vslog, VS_BASE + i, func, v->n_insts, v->pos_off, v->pos_type, v->diff_off, v->tex_off);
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
    if (v) { free(v->insts); v->insts = NULL; v->n_insts = 0; v->used = 0; }
    return 0;
}
METHOD(dev_SetVertexShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    for (uint32_t i = 0; i < n && r + i < 96; i++)
        for (int c = 0; c < 4; c++) dev->vsc[r + i][c] = MEMF(ARG(2) + (i * 4 + c) * 4);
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
METHOD(dev_CreatePixelShader, 3) { MEM32_W(ARG(2), ps_seq++); return 0; }
METHOD(dev_SetPixelShader, 2) { dev->ps = ARG(1); SB_MARK(ps); return 0; }
METHOD(dev_GetPixelShader, 2) { MEM32_W(ARG(1), dev->ps); return 0; }
METHOD(dev_DeletePixelShader, 2) { return 0; }
METHOD(dev_SetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    for (uint32_t i = 0; i < n && r + i < 8; i++)
        for (int c = 0; c < 4; c++) dev->psc[r + i][c] = MEMF(ARG(2) + (i * 4 + c) * 4);
    return 0;
}
METHOD(dev_GetPixelShaderConstant, 4) { return 0; }
METHOD(dev_GetFrontBuffer, 2) { return 0; }
static int surf_vram_info(Ps3Res *s, u32 *off, u32 *pitch, u32 *w, u32 *h) {
    if (!s) return 0;
    if (s->obj == dev->backbuffer) {
        *off = disp_off[cur_fb]; *pitch = disp_pitch; *w = disp_w; *h = disp_h;
        return 1;
    }
    if (s->parent && (s->parent->usage & 1) && s->parent->vram && s->parent->gcm_pitch) {
        *off = s->parent->vram_off; *pitch = s->parent->gcm_pitch; *w = s->parent->w; *h = s->parent->h;
        return 1;
    }
    return 0;
}

METHOD(dev_CopyRects, 6) {
    Ps3Res *src = res_of(ARG(1)), *dst = res_of(ARG(4));
    uint32_t prects = ARG(2), crects = ARG(3), ppts = ARG(5);
    static int crlog;
    if ((crlog < 10 || rt_frame == 2400 || (rt_frame >= 1250 && rt_frame <= 1320)) && src && dst) {
        rt_log("CopyRects[f=%d #%d] %X(%ux%u fmt=%x mem=%08X) -> %X(%ux%u fmt=%x mem=%08X) c=%u",
               rt_frame, crlog++, src->obj, src->w, src->h, src->fmt, src->mem, dst->obj, dst->w, dst->h, dst->fmt, dst->mem, crects);
    }
    u32 s_off, s_pitch, s_w, s_h, d_off, d_pitch, d_w, d_h;
    if (surf_vram_info(src, &s_off, &s_pitch, &s_w, &s_h) &&
        surf_vram_info(dst, &d_off, &d_pitch, &d_w, &d_h)) {
        u32 cw = s_w < d_w ? s_w : d_w;
        u32 ch = s_h < d_h ? s_h : d_h;
        rsxSetTransferImage(gcm_ctx, GCM_TRANSFER_LOCAL_TO_LOCAL,
                            d_off, d_pitch, 0, 0, s_off, s_pitch, 0, 0, cw, ch, 4);
        rsxInvalidateTextureCache(gcm_ctx, GCM_INVALIDATE_TEXTURE);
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
        dev = calloc(1, sizeof *dev);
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
