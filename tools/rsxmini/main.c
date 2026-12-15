/* 最小 RSX 测试程序：复用 d3d8_ps3.c 的初始化与绘制路径，用于快速定位黑屏问题（无需 2 分钟的 LLVM 编译）。 */
#include <rsx/rsx.h>
#include <rsx/gcm_sys.h>
#include <sysutil/video.h>
#include <malloc.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

extern const u8 sh4_vp_vpo[];
extern const u8 sh4_fp_fpo[];

static gcmContextData *ctx;
static void *host_io;
static void *disp_buf[2];
static u32 disp_off[2], disp_pitch, depth_off, depth_pitch, cur_fb;
static u32 disp_w = 1280, disp_h = 720;
static u8 *scratch_ptr;
static u32 scratch_off, scratch_pos;
static const rsxVertexProgram *vp;
static void *vp_ucode;
static const rsxFragmentProgram *fp;
static u32 fp_off;
static u32 white_off;

typedef struct { float x, y, z, w, r, g, b, a, u, v, s, t; } Vtx;

static void bind_targets(void) {
    gcmSurface sf;
    memset(&sf, 0, sizeof sf);
    sf.type = GCM_SURFACE_TYPE_LINEAR;
    sf.antiAlias = GCM_SURFACE_CENTER_1;
    sf.colorFormat = GCM_SURFACE_A8R8G8B8;
    sf.colorTarget = GCM_SURFACE_TARGET_0;
    sf.colorLocation[0] = GCM_LOCATION_RSX;
    sf.colorOffset[0] = disp_off[cur_fb];
    sf.colorPitch[0] = disp_pitch;
    for (int i = 1; i < 4; i++) { sf.colorLocation[i] = GCM_LOCATION_RSX; sf.colorOffset[i] = disp_off[cur_fb]; sf.colorPitch[i] = 64; }
    sf.depthFormat = GCM_SURFACE_ZETA_Z24S8;
    sf.depthLocation = GCM_LOCATION_RSX;
    sf.depthOffset = depth_off;
    sf.depthPitch = depth_pitch;
    sf.width = disp_w; sf.height = disp_h;
    rsxSetSurface(ctx, &sf);
}

static void init(void) {
    host_io = memalign(1024 * 1024, 4 * 1024 * 1024);
    rsxInit(&ctx, 64 * 1024, 4 * 1024 * 1024, host_io);
    videoState state; videoGetState(0, 0, &state);
    videoResolution res; videoGetResolution(state.displayMode.resolution, &res);
    disp_w = res.width; disp_h = res.height;
    videoConfiguration vcfg; memset(&vcfg, 0, sizeof vcfg);
    vcfg.resolution = state.displayMode.resolution;
    vcfg.format = VIDEO_BUFFER_FORMAT_XRGB;
    vcfg.pitch = disp_w * 4;
    videoConfigure(0, &vcfg, NULL, 0);
    gcmSetFlipMode(GCM_FLIP_VSYNC);
    disp_pitch = disp_w * 4;
    for (int i = 0; i < 2; i++) {
        disp_buf[i] = rsxMemalign(64 * 1024, disp_pitch * disp_h);
        rsxAddressToOffset(disp_buf[i], &disp_off[i]);
        gcmSetDisplayBuffer(i, disp_off[i], disp_pitch, disp_w, disp_h);
    }
    depth_pitch = disp_w * 4;
    void *depth = rsxMemalign(64 * 1024, depth_pitch * disp_h);
    rsxAddressToOffset(depth, &depth_off);
    void *vram_scratch = rsxMemalign(128, 2u << 20);
    scratch_ptr = (u8 *)vram_scratch;
    rsxAddressToOffset(scratch_ptr, &scratch_off);

    vp = (const rsxVertexProgram *)sh4_vp_vpo;
    u32 sz; rsxVertexProgramGetUCode(vp, &vp_ucode, &sz);
    fp = (const rsxFragmentProgram *)sh4_fp_fpo;
    void *fsrc; rsxFragmentProgramGetUCode(fp, &fsrc, &sz);
    void *fu = rsxMemalign(64, sz); memcpy(fu, fsrc, sz);
    rsxAddressToOffset(fu, &fp_off);
    u32 *w = rsxMemalign(128, 128); w[0] = 0xFFFFFFFFu;
    rsxAddressToOffset(w, &white_off);
    gcmResetFlipStatus();
    printf("mini: init %ux%u disp0=%x fp=%x scratch=%x\n", disp_w, disp_h, disp_off[0], fp_off, scratch_off);
}

static void *salloc(u32 n, u32 *off) {
    n = (n + 15) & ~15u;
    if (scratch_pos + n > (2u << 20)) scratch_pos = 0;
    void *p = scratch_ptr + scratch_pos; *off = scratch_off + scratch_pos; scratch_pos += n; return p;
}

extern s32 rsxContextCallback(gcmContextData *context, u32 count);
static void rsx_set_vp_consts4f(gcmContextData *c, u32 start, u32 count4, const f32 *data) {
    u32 words = count4 * 6;
    if (c->current + words > c->end) {
        printf("consts wrap cur=%p end=%p\n", (void *)c->current, (void *)c->end); fflush(stdout);
        s32 rc = rsxContextCallback(c, words);
        printf("consts wrap done rc=%d cur=%p end=%p\n", (int)rc, (void *)c->current, (void *)c->end); fflush(stdout);
    }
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

static void draw_quad(float x0, float y0, float x1, float y1, float r, float g, float b) {
    u32 off;
    Vtx *v = salloc(4 * sizeof(Vtx), &off);
    float xs[4] = {x0, x1, x0, x1}, ys[4] = {y0, y0, y1, y1};
    for (int i = 0; i < 4; i++) { v[i] = (Vtx){xs[i], ys[i], 0, 1, r, g, b, 1, 0, 0, 0, 1}; }
    float m[16] = {0};
    m[0] = 2.0f / disp_w; m[3] = -1.0f; m[5] = -2.0f / disp_h; m[7] = 1.0f; m[10] = 1.0f; m[15] = 1.0f;
    rsxSetViewportClip(ctx, 0, disp_w, disp_h);
    rsxSetViewport(ctx, 0, 0, disp_w, disp_h, 0.0f, 1.0f,
                   (const f32[4]){disp_w * 0.5f, disp_h * -0.5f, 0.5f, 0.0f},
                   (const f32[4]){disp_w * 0.5f, disp_h * 0.5f, 0.5f, 0.0f});
    rsxSetScissor(ctx, 0, 0, disp_w, disp_h);
    rsxSetColorMask(ctx, GCM_COLOR_MASK_A | GCM_COLOR_MASK_R | GCM_COLOR_MASK_G | GCM_COLOR_MASK_B);
    rsxSetDepthTestEnable(ctx, GCM_FALSE);
    rsxSetDepthWriteEnable(ctx, GCM_FALSE);
    rsxSetAlphaTestEnable(ctx, GCM_FALSE);
    rsxSetStencilTestEnable(ctx, GCM_FALSE);
    rsxSetBlendEnable(ctx, GCM_FALSE);
    rsxSetCullFaceEnable(ctx, GCM_FALSE);
    rsxSetZMinMaxControl(ctx, GCM_FALSE, GCM_FALSE, GCM_TRUE);
    rsxSetUserClipPlaneControl(ctx, 0, 0, 0, 0, 0, 0);
    rsxSetShadeModel(ctx, GCM_SHADE_MODEL_SMOOTH);
    rsxSetVertexAttribOutputMask(ctx, vp->output_mask);
    gcmTexture gt; memset(&gt, 0, sizeof gt);
    gt.format = GCM_TEXTURE_FORMAT_A8R8G8B8 | GCM_TEXTURE_FORMAT_LIN;
    gt.mipmap = 1; gt.dimension = GCM_TEXTURE_DIMS_2D; gt.cubemap = GCM_FALSE;
    gt.remap = ((GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_B_SHIFT) |
                (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_G_SHIFT) |
                (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_R_SHIFT) |
                (GCM_TEXTURE_REMAP_TYPE_REMAP << GCM_TEXTURE_REMAP_TYPE_A_SHIFT) |
                (GCM_TEXTURE_REMAP_COLOR_B << GCM_TEXTURE_REMAP_COLOR_B_SHIFT) |
                (GCM_TEXTURE_REMAP_COLOR_G << GCM_TEXTURE_REMAP_COLOR_G_SHIFT) |
                (GCM_TEXTURE_REMAP_COLOR_R << GCM_TEXTURE_REMAP_COLOR_R_SHIFT) |
                (GCM_TEXTURE_REMAP_COLOR_A << GCM_TEXTURE_REMAP_COLOR_A_SHIFT));
    gt.width = 1; gt.height = 1; gt.depth = 1; gt.location = GCM_LOCATION_RSX; gt.pitch = 4; gt.offset = white_off;
    rsxLoadTexture(ctx, 0, &gt);
    rsxTextureControl(ctx, 0, GCM_TRUE, 0 << 8, 12 << 8, GCM_TEXTURE_MAX_ANISO_1);
    rsxTextureFilter(ctx, 0, 0, GCM_TEXTURE_LINEAR, GCM_TEXTURE_LINEAR, GCM_TEXTURE_CONVOLUTION_QUINCUNX);
    rsxTextureWrapMode(ctx, 0, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, GCM_TEXTURE_CLAMP_TO_EDGE, 0, GCM_TEXTURE_ZFUNC_LESS, 0);
    rsxInvalidateVertexCache(ctx);
    rsxLoadVertexProgram(ctx, vp, vp_ucode);
    rsx_set_vp_consts4f(ctx, 0, 4, m);
    rsxLoadFragmentProgramLocation(ctx, fp, fp_off, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(ctx, 0, 0, off, sizeof(Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(ctx, 3, 0, off + 16, sizeof(Vtx), 4, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxBindVertexArrayAttrib(ctx, 8, 0, off + 32, sizeof(Vtx), 2, GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
    rsxDrawVertexArray(ctx, GCM_TYPE_TRIANGLE_STRIP, 0, 4);
}

int main(void) {
    init();
    bind_targets();
    for (int f = 0; f < 600; f++) {
        rsxSetClearColor(ctx, 0xFF202040);
        rsxSetClearDepthStencil(ctx, 0xFFFFFF00);
        rsxClearSurface(ctx, GCM_CLEAR_R | GCM_CLEAR_G | GCM_CLEAR_B | GCM_CLEAR_A | GCM_CLEAR_Z | GCM_CLEAR_S);
        draw_quad(100, 100, 600, 400, 1, 1, 1);
        draw_quad(700, 300, 1200, 650, 1, 0, 0);
        if ((u8 *)ctx->current >= (u8 *)ctx->begin + 28 * 1024) {
            static u32 ref_id = 0x100;
            u32 begin_off = 0;
            rsxAddressToOffset(ctx->begin, &begin_off);
            rsxFinish(ctx, ref_id++);
            *ctx->current = 0x20000000u | (begin_off & 0x1FFFFFFCu);
            __asm__ volatile("sync" ::: "memory");
            ctx->current = ctx->begin;
            ctx->end = (u32 *)((u8 *)ctx->begin + 32 * 1024 - 4);
            gcmGetControlRegister()->put = begin_off;
            printf("manual wrap at f=%d -> begin_off=%x\n", f, begin_off);
        }
        if (f >= 34 && f <= 40) {
            gcmControlRegister *ctrl = gcmGetControlRegister();
            printf("f=%d cur=%p end=%p put=%x get=%x\n", f, (void *)ctx->current, (void *)ctx->end, ctrl->put, ctrl->get);
            fflush(stdout);
        }
        if (f > 0) while (gcmGetFlipStatus() != 0) usleep(100);
        gcmResetFlipStatus();
        gcmSetFlip(ctx, cur_fb);
        rsxFlushBuffer(ctx);
        gcmSetWaitFlip(ctx);
        cur_fb ^= 1;
        bind_targets();
        if (f == 60 || f == 300) {
            rsxFinish(ctx, 0x1234);
            u32 nz = 0;
            u32 *px = (u32 *)disp_buf[cur_fb];
            for (u32 i = 0; i < disp_w * disp_h; i += 4) if (px[i] != 0xFF202040u) nz++;
            printf("mini: frame %d non-clear pixels=%u cur=%p end=%p\n", f, nz, (void *)ctx->current, (void *)ctx->end);
        }
    }
    return 0;
}
