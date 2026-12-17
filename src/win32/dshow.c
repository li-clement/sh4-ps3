/* DirectShow 最小实现：使用 pl_mpeg 解码 movie/*.pac 中的 MPEG-1 视频流，
 * 并通过 IMemInputPin::Receive 将解码后的 RGB32 帧投递给游戏自身的 CBaseVideoRenderer。 */
#include "../runtime/rt.h"

#define PL_MPEG_IMPLEMENTATION
#include "../../third_party/pl_mpeg/pl_mpeg.h"

#define S_OK 0
#define S_FALSE 1
#define E_NOTIMPL 0x80004001u
#define E_NOINTERFACE 0x80004002u
#define E_ABORT 0x80004004u
#define E_FAIL 0x80004005u
#define VFW_E_NOT_CONNECTED 0x80040209u
#define VFW_E_SAMPLE_TIME_NOT_SET 0x80040249u
#define REGDB_E_CLASSNOTREG 0x80040154u
#define EC_COMPLETE 1

#define VIDEO_W 640
#define VIDEO_H 480
#define VIDEO_STRIDE (VIDEO_W * 4)
#define VIDEO_BYTES (VIDEO_STRIDE * VIDEO_H)

/* ---- 全局图状态：游戏每次只创建一个播放器实例 ---- */
static uint32_t state;         /* OAFilterState: 0 停止, 1 暂停, 2 运行 */
static int complete_pending;   /* 是否待向 GetEvent 报告 EC_COMPLETE */
static int eof_reached;        /* 视频流是否已到末尾 */
static double position;        /* 当前播放位置（秒） */
static double duration_sec;    /* 估算或已知总时长（秒） */

void ds_track_write(const float *lr, int frames);
void ds_track_clear(void);
void ds_track_pause(int on);

#ifdef __PS3__
#define DSHOW_OUT_RATE 48000
#else
#define DSHOW_OUT_RATE 44100
#endif

static plm_t *g_plm;
static uint64_t g_start_ns;
static int g_last_frame = -1;
static int g_audio_ok;
static int g_audio_eof;
static double g_audio_time;
static int32_t g_audio_vol;    /* IBasicAudio volume in hundredths of dB (-10000..0) */
static uint8_t *g_conv_buf;    /* 非 640x480 视频缩放用的临时宿主机缓冲 */
static size_t g_conv_cap;

/* 游戏侧的渲染器滤镜及其输入 Pin */
static uint32_t renderer_filter;
static uint32_t renderer_in_pin;
static uint32_t renderer_out_pin;
static uint32_t renderer_mem_pin;

/* 投递给游戏的 IMediaSample 与像素缓冲（均在访客内存中） */
static uint32_t obj_sample;
static uint32_t sample_buf_va;
static uint32_t pmt_va;
static uint32_t vih_va;
static uint32_t iid_mem_va;
static uint32_t out_ptr_va;

static uint64_t dshow_now_ns(void) {
#ifdef __PS3__
    uint64_t tb;
    __asm__ volatile("mftb %0" : "=r"(tb));
    /* Cell PPU Time Base 固定频率 79.8 MHz */
    return (tb * 1000ull) / 79800000ull * 1000000ull +
           ((tb * 1000ull) % 79800000ull) * 1000000ull / 79800000ull;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
#endif
}

static uint32_t guid_data1(uint32_t iid) { return iid ? MEM32(iid) : 0; }

/* 单例 COM 对象与虚表 */
static uint32_t vt_graph, vt_control, vt_event, vt_audio, vt_position, vt_seeking, vt_mfilter,
    vt_filter, vt_pin, vt_enum, vt_sample;
static uint32_t obj_graph, obj_control, obj_event, obj_audio, obj_position, obj_seeking, obj_mfilter;

static uint32_t graph_interface(uint32_t iid, uint32_t out) {
    uint32_t o = 0;
    switch (guid_data1(iid)) {
    case 0x00000000u: case 0x56A868A9u: case 0x56A868A6u: o = obj_graph; break;    /* IUnknown, IGraphBuilder, IFilterGraph */
    case 0x56A868B1u: o = obj_control; break;                                      /* IMediaControl */
    case 0x56A868B6u: case 0x56A868C0u: o = obj_event; break;                      /* IMediaEvent, IMediaEventEx */
    case 0x56A868B3u: o = obj_audio; break;                                        /* IBasicAudio */
    case 0x56A868B2u: o = obj_position; break;                                     /* IMediaPosition */
    case 0x36B73880u: o = obj_seeking; break;                                      /* IMediaSeeking */
    case 0x56A86899u: o = obj_mfilter; break;                                      /* IMediaFilter */
    }
    if (!o) rt_log("dshow: graph has no interface %08X", guid_data1(iid));
    MEM32_W(out, o);
    return o ? S_OK : E_NOINTERFACE;
}

/* ---- 共享 IUnknown 与通用桩 ---- */
METHOD(g_QueryInterface, 3) { return graph_interface(ARG(1), ARG(2)); }
METHOD(u_AddRef, 1) { return 2; }
METHOD(u_Release, 1) { return 1; }
METHOD(self_QueryInterface, 3) { MEM32_W(ARG(2), THIS); return S_OK; }
METHOD(ok_1, 1) { return S_OK; }
METHOD(ok_2, 2) { return S_OK; }
METHOD(ok_3, 3) { return S_OK; }
METHOD(ok_4, 4) { return S_OK; }
METHOD(ok_6, 6) { return S_OK; }
METHOD(false_1, 1) { return S_FALSE; }
METHOD(notimpl_2, 2) { return E_NOTIMPL; }
METHOD(notimpl_3, 3) { return E_NOTIMPL; }
METHOD(notimpl_4, 4) { return E_NOTIMPL; }
METHOD(out_zero_2, 2) { MEM32_W(ARG(1), 0); return S_OK; }
METHOD(out_zero64_2, 2) { MEM32_W(ARG(1), 0); MEM32_W(ARG(1) + 4, 0); return S_OK; }

/* ---- IMediaSample：供游戏 CBaseVideoRenderer 读取解码帧 ---- */
METHOD(sample_QueryInterface, 3) {
    uint32_t d1 = guid_data1(ARG(1));
    if (d1 == 0x00000000u || d1 == 0x56A8689Au) {  /* IUnknown 或 IMediaSample */
        MEM32_W(ARG(2), THIS);
        return S_OK;
    }
    MEM32_W(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(sample_GetPointer, 2) { MEM32_W(ARG(1), sample_buf_va); return S_OK; }
METHOD(sample_GetSize, 1) { return VIDEO_BYTES; }
METHOD(sample_GetTime, 3) { return VFW_E_SAMPLE_TIME_NOT_SET; }  /* 不设时间戳，让渲染器立即提交 */
METHOD(sample_GetMediaType, 2) { MEM32_W(ARG(1), 0); return S_FALSE; }
static const ComEntry sample_vt[] = {
    {"IMediaSample::QueryInterface", sample_QueryInterface}, {"IMediaSample::AddRef", u_AddRef},
    {"IMediaSample::Release", u_Release}, {"IMediaSample::GetPointer", sample_GetPointer},
    {"IMediaSample::GetSize", sample_GetSize}, {"IMediaSample::GetTime", sample_GetTime},
    {"IMediaSample::SetTime", ok_3}, {"IMediaSample::IsSyncPoint", ok_1},
    {"IMediaSample::IsPreroll", false_1}, {"IMediaSample::IsDiscontinuity", false_1},
    {"IMediaSample::GetActualDataLength", sample_GetSize}, {"IMediaSample::SetActualDataLength", ok_2},
    {"IMediaSample::GetMediaTime", notimpl_3}, {"IMediaSample::GetMediaType", sample_GetMediaType},
    {"IMediaSample::SetMediaType", ok_2}, {"IMediaSample::IsPreroll2", false_1},
    {"IMediaSample::SetPreroll", ok_2}, {"IMediaSample::SetMediaTime", ok_3},
};

/* ---- 滤镜与 Pin 桩 ---- */
static const char *const pin_names[3] = {"In", "Video", "Audio"};
#define PIN_FILTER(p) MEM32((p) + 4)
#define PIN_DIR(p) MEM32((p) + 8)
#define PIN_NAME(p) MEM32((p) + 12)
#define FILTER_PIN(f, i) MEM32((f) + 4 + 4 * (i))
#define ENUM_FILTER(e) MEM32((e) + 4)
#define ENUM_NEXT(e) MEM32((e) + 8)

static uint32_t new_filter(void) {
    uint32_t f = com_new(vt_filter, 16);
    for (int i = 0; i < 3; i++) {
        uint32_t p = com_new(vt_pin, 16);
        MEM32_W(p + 4, f);
        MEM32_W(p + 8, i > 0);
        MEM32_W(p + 12, i);
        MEM32_W(f + 4 + 4 * i, p);
    }
    return f;
}

static uint32_t wide_string(const char *s) {
    uint32_t n = (uint32_t)strlen(s), w = galloc(2 * n + 2);
    for (uint32_t i = 0; i <= n; i++) MEM16_W(w + 2 * i, (uint8_t)s[i]);
    return w;
}

METHOD(pin_ConnectedTo, 2) { MEM32_W(ARG(1), 0); return VFW_E_NOT_CONNECTED; }
METHOD(pin_QueryPinInfo, 2) {
    uint32_t info = ARG(1);
    MEM32_W(info, PIN_FILTER(THIS));
    MEM32_W(info + 4, PIN_DIR(THIS));
    const char *name = pin_names[PIN_NAME(THIS) % 3];
    for (uint32_t i = 0; i <= (uint32_t)strlen(name); i++) MEM16_W(info + 8 + 2 * i, (uint8_t)name[i]);
    return S_OK;
}
METHOD(pin_QueryDirection, 2) { MEM32_W(ARG(1), PIN_DIR(THIS)); return S_OK; }
METHOD(pin_QueryId, 2) { MEM32_W(ARG(1), wide_string(pin_names[PIN_NAME(THIS) % 3])); return S_OK; }
static const ComEntry pin_vt[] = {
    {"IPin::QueryInterface", self_QueryInterface}, {"IPin::AddRef", u_AddRef}, {"IPin::Release", u_Release},
    {"IPin::Connect", ok_3}, {"IPin::ReceiveConnection", ok_3}, {"IPin::Disconnect", ok_1},
    {"IPin::ConnectedTo", pin_ConnectedTo}, {"IPin::ConnectionMediaType", notimpl_2},
    {"IPin::QueryPinInfo", pin_QueryPinInfo}, {"IPin::QueryDirection", pin_QueryDirection},
    {"IPin::QueryId", pin_QueryId}, {"IPin::QueryAccept", ok_2}, {"IPin::EnumMediaTypes", notimpl_2},
    {"IPin::QueryInternalConnections", notimpl_3}, {"IPin::EndOfStream", ok_1}, {"IPin::BeginFlush", ok_1},
    {"IPin::EndFlush", ok_1}, {"IPin::NewSegment", ok_6},
};

METHOD(enum_Next, 4) {
    uint32_t want = ARG(1), out = ARG(2), got = 0, f = ENUM_FILTER(THIS);
    while (got < want && ENUM_NEXT(THIS) < 3) {
        uint32_t idx = ENUM_NEXT(THIS);
        MEM32_W(out + 4 * got++, FILTER_PIN(f, idx));
        MEM32_W(THIS + 8, idx + 1);
    }
    if (ARG(3)) MEM32_W(ARG(3), got);
    return got == want ? S_OK : S_FALSE;
}
METHOD(enum_Skip, 2) { MEM32_W(THIS + 8, ENUM_NEXT(THIS) + ARG(1)); return S_OK; }
METHOD(enum_Reset, 1) { MEM32_W(THIS + 8, 0); return S_OK; }
METHOD(enum_Clone, 2) {
    uint32_t e = com_new(vt_enum, 12);
    MEM32_W(e + 4, ENUM_FILTER(THIS));
    MEM32_W(e + 8, ENUM_NEXT(THIS));
    MEM32_W(ARG(1), e);
    return S_OK;
}
static const ComEntry enum_vt[] = {
    {"IEnumPins::QueryInterface", self_QueryInterface}, {"IEnumPins::AddRef", u_AddRef},
    {"IEnumPins::Release", u_Release}, {"IEnumPins::Next", enum_Next}, {"IEnumPins::Skip", enum_Skip},
    {"IEnumPins::Reset", enum_Reset}, {"IEnumPins::Clone", enum_Clone},
};

METHOD(filter_GetState, 3) { MEM32_W(ARG(2), state); return S_OK; }
METHOD(filter_EnumPins, 2) {
    uint32_t e = com_new(vt_enum, 12);
    MEM32_W(e + 4, THIS);
    MEM32_W(ARG(1), e);
    return S_OK;
}
METHOD(filter_FindPin, 3) {
    char id[16] = "";
    for (int i = 0; i < 15 && MEM16(ARG(1) + 2 * i); i++) id[i] = (char)MEM16(ARG(1) + 2 * i);
    for (int i = 0; i < 3; i++)
        if (!strcmp(id, pin_names[i])) { MEM32_W(ARG(2), FILTER_PIN(THIS, i)); return S_OK; }
    MEM32_W(ARG(2), 0);
    return E_FAIL;
}
METHOD(filter_QueryFilterInfo, 2) {
    memset(GPTR(ARG(1)), 0, 260);
    MEM32_W(ARG(1) + 256, obj_graph);
    return S_OK;
}
static const ComEntry filter_vt[] = {
    {"IBaseFilter::QueryInterface", self_QueryInterface}, {"IBaseFilter::AddRef", u_AddRef},
    {"IBaseFilter::Release", u_Release}, {"IBaseFilter::GetClassID", ok_2}, {"IBaseFilter::Stop", ok_1},
    {"IBaseFilter::Pause", ok_1}, {"IBaseFilter::Run", ok_2}, {"IBaseFilter::GetState", filter_GetState},
    {"IBaseFilter::SetSyncSource", ok_2}, {"IBaseFilter::GetSyncSource", out_zero_2},
    {"IBaseFilter::EnumPins", filter_EnumPins}, {"IBaseFilter::FindPin", filter_FindPin},
    {"IBaseFilter::QueryFilterInfo", filter_QueryFilterInfo}, {"IBaseFilter::JoinFilterGraph", ok_3},
    {"IBaseFilter::QueryVendorInfo", notimpl_2},
};

/* ---- 媒体格式配置与帧投递辅助函数 ---- */
static void setup_media_type(void) {
    if (!sample_buf_va) {
        sample_buf_va = galloc(VIDEO_BYTES);
        pmt_va = galloc(72);
        vih_va = galloc(88);
        iid_mem_va = galloc(16);
        out_ptr_va = galloc(4);
        obj_sample = com_new(vt_sample, 8);
        /* IID_IMemInputPin: {56a8689d-0ad4-11ce-b03a-0020af0ba770} */
        MEM32_W(iid_mem_va + 0, 0x56A8689Du);
        MEM32_W(iid_mem_va + 4, 0x11CE0AD4u);
        MEM32_W(iid_mem_va + 8, 0x20003AB0u);
        MEM32_W(iid_mem_va + 12, 0x70A70BAFu);
    }
    memset(GPTR(pmt_va), 0, 72);
    memset(GPTR(vih_va), 0, 88);
    /* 直接复制游戏 .rdata 中的 MEDIATYPE_Video, MEDIASUBTYPE_RGB32, FORMAT_VideoInfo */
    for (int i = 0; i < 4; i++) {
        MEM32_W(pmt_va + 0x00 + i * 4, MEM32(0x5D2584u + i * 4));
        MEM32_W(pmt_va + 0x10 + i * 4, MEM32(0x5D2574u + i * 4));
        MEM32_W(pmt_va + 0x2C + i * 4, MEM32(0x5D24F4u + i * 4));
    }
    MEM32_W(pmt_va + 0x20, 1);            /* bFixedSizeSamples */
    MEM32_W(pmt_va + 0x28, VIDEO_BYTES);  /* lSampleSize */
    MEM32_W(pmt_va + 0x40, 88);           /* cbFormat */
    MEM32_W(pmt_va + 0x44, vih_va);       /* pbFormat */

    /* BITMAPINFOHEADER 从 VIDEOINFOHEADER + 0x30 开始 */
    MEM32_W(vih_va + 0x30, 40);           /* biSize */
    MEM32_W(vih_va + 0x34, VIDEO_W);      /* biWidth */
    MEM32_W(vih_va + 0x38, VIDEO_H);      /* biHeight (正值=自底向上 DIB) */
    MEM16_W(vih_va + 0x3C, 1);            /* biPlanes */
    MEM16_W(vih_va + 0x3E, 32);           /* biBitCount */
    MEM32_W(vih_va + 0x44, VIDEO_BYTES);  /* biSizeImage */
}

static void call_filter_method(uint32_t filter, int slot, uint32_t extra_argc, uint32_t a1, uint32_t a2) {
    if (!filter) return;
    uint32_t vt = MEM32(filter);
    uint32_t fn = MEM32(vt + slot * 4);
    uint32_t args[3] = {filter, a1, a2};
    guest_call(fn, 1 + extra_argc, args, 1);
}

static uint32_t renderer_base(void) {
    if (!renderer_filter) return 0;
    if (MEM32(renderer_filter) == 0x5B7600u) return renderer_filter;
    if (MEM32(renderer_filter - 0x0Cu) == 0x5B7600u) return renderer_filter - 0x0Cu;
    return 0;
}

static void deliver_frame(plm_frame_t *frame) {
    uint32_t vr = renderer_base();
    if (!vr || !frame) return;
    uint32_t idx = MEM32(vr + 0x174u) & 1u;
    uint32_t dst_va = MEM32(vr + idx * 4 + 0x16Cu);
    if (!dst_va) {
        if (g_last_frame < 3)
            rt_log("dshow: dst_va=0 (vr=%08X idx=%u +16C=%08X +170=%08X +178=%u)",
                   vr, idx, MEM32(vr + 0x16Cu), MEM32(vr + 0x170u), MEM32(vr + 0x178u));
        return;
    }

    uint8_t *dst = (uint8_t *)GPTR(dst_va);
    if (frame->width == VIDEO_W && frame->height == VIDEO_H) {
        /* 直接以自顶向下顺序写入游戏纹理内存，无需再经 DoRenderSample 翻转拷贝 */
        plm_frame_to_bgra(frame, dst, VIDEO_STRIDE);
    } else {
        size_t need = (size_t)frame->width * (size_t)frame->height * 4u;
        if (!g_conv_buf || g_conv_cap < need) {
            free(g_conv_buf);
            g_conv_cap = need;
            g_conv_buf = (uint8_t *)malloc(g_conv_cap);
        }
        if (g_conv_buf) {
            int src_stride = frame->width * 4;
            plm_frame_to_bgra(frame, g_conv_buf, src_stride);
            for (int y = 0; y < VIDEO_H; y++) {
                int sy = y * frame->height / VIDEO_H;
                const uint8_t *srow = g_conv_buf + sy * src_stride;
                uint32_t *drow = (uint32_t *)(dst + y * VIDEO_STRIDE);
                for (int x = 0; x < VIDEO_W; x++) {
                    int sx = x * frame->width / VIDEO_W;
                    memcpy(&drow[x], &srow[sx * 4], 4);
                }
            }
        }
    }

    MEM32_W(vr + 0x178u, 1);
#ifdef __PS3__
    extern void d3d8_mark_video_textures_dirty(void);
    d3d8_mark_video_textures_dirty();
#endif
    if (g_last_frame < 3 || (g_last_frame % 120) == 0)
        rt_log("dshow: deliver frame=%d dst=%08X", g_last_frame, dst_va);
}

static void pump_movie_audio(double elapsed) {
    if (!g_audio_ok || g_audio_eof || !g_plm) return;
    int sr = plm_get_samplerate(g_plm);
    if (sr <= 0) return;
    float gain = g_audio_vol <= -10000 ? 0.0f : powf(10.0f, (float)g_audio_vol / 2000.0f);
    for (int iter = 0; iter < 8 && g_audio_time < elapsed + 0.30; iter++) {
        plm_samples_t *s = plm_decode_audio(g_plm);
        if (!s) { g_audio_eof = 1; break; }
        g_audio_time = s->time + (double)s->count / (double)sr;
        if (sr == DSHOW_OUT_RATE && gain == 1.0f) {
            ds_track_write(s->interleaved, (int)s->count);
        } else {
            /* Linear resample from MPEG-1 audio rate (typically 44100 Hz) to mixer OUT_RATE (48000 Hz on PS3). */
            int out_n = (int)((int64_t)s->count * DSHOW_OUT_RATE / sr);
            if (out_n <= 0) continue;
            if (out_n > 2048) out_n = 2048;
            float tmp[2048 * 2];
            double step = (double)sr / (double)DSHOW_OUT_RATE;
            for (int i = 0; i < out_n; i++) {
                double p = i * step;
                unsigned int idx = (unsigned int)p;
                float frac = (float)(p - idx);
                unsigned int nxt = idx + 1 < s->count ? idx + 1 : s->count - 1;
                float l = s->interleaved[idx * 2] * (1.0f - frac) + s->interleaved[nxt * 2] * frac;
                float r = s->interleaved[idx * 2 + 1] * (1.0f - frac) + s->interleaved[nxt * 2 + 1] * frac;
                tmp[i * 2] = l * gain;
                tmp[i * 2 + 1] = r * gain;
            }
            ds_track_write(tmp, out_n);
        }
    }
}

static void step_movie(void) {
    if (state != 2 || !g_plm || eof_reached) return;
    double elapsed = (double)(dshow_now_ns() - g_start_ns) / 1000000000.0;
    position = elapsed;
    pump_movie_audio(elapsed);

    /* 防止视频渲染线程未清标志导致永远无法触发 EC_COMPLETE */
    if (duration_sec > 0.0 && elapsed >= duration_sec + 0.5) {
        eof_reached = 1;
        complete_pending = 1;
        return;
    }

    double fps = plm_get_framerate(g_plm);
    if (fps <= 1.0 || fps > 120.0) fps = 30.0;

    int target = (int)(elapsed * fps);
    if (target <= g_last_frame) return;

    uint32_t vr = renderer_base();
    if (vr && MEM32(vr + 0x178u) == 1 && target <= g_last_frame + 2) return;

    /* 每次调用最多解码 1 帧，防止卡顿时连续追帧阻塞主线程 */
    plm_frame_t *frame = plm_decode_video(g_plm);
    if (!frame) {
        eof_reached = 1;
        complete_pending = 1;
        return;
    }
    g_last_frame = target;
    deliver_frame(frame);
}

/* ---- IGraphBuilder ---- */
METHOD(graph_AddFilter, 3) {
    uint32_t f = ARG(1);
    if (f && MEM32(f) != vt_filter) {
        renderer_filter = f;
        rt_log("dshow: captured game renderer filter %08X", f);
    }
    return S_OK;
}

METHOD(graph_RemoveFilter, 2) {
    uint32_t f = ARG(1);
    if (f && f == renderer_filter) {
        renderer_filter = 0;
        renderer_in_pin = 0;
        renderer_out_pin = 0;
        renderer_mem_pin = 0;
    }
    return S_OK;
}

static void connect_pins(uint32_t pout, uint32_t pin) {
    if (!pin || MEM32(pin) == vt_pin) return;
    renderer_out_pin = pout;
    renderer_in_pin = pin;
    setup_media_type();

    /* 通知游戏 CBaseInputPin 协商媒体格式 (640x480 RGB32) */
    uint32_t vt = MEM32(pin);
    uint32_t fn_rc = MEM32(vt + 4 * 4);  /* IPin::ReceiveConnection */
    uint32_t args_rc[3] = {pin, pout, pmt_va};
    uint32_t hr = guest_call(fn_rc, 3, args_rc, 1);

    /* 查询 IMemInputPin 接口用于后续 Receive 投递帧 */
    MEM32_W(out_ptr_va, 0);
    uint32_t fn_qi = MEM32(vt + 0 * 4);  /* IUnknown::QueryInterface */
    uint32_t args_qi[3] = {pin, iid_mem_va, out_ptr_va};
    uint32_t hr_qi = guest_call(fn_qi, 3, args_qi, 1);
    renderer_mem_pin = MEM32(out_ptr_va);
    rt_log("dshow: renderer pin=%08X ReceiveConnection=%08X IMemInputPin=%08X (qi=%08X)",
           pin, hr, renderer_mem_pin, hr_qi);
}

METHOD(graph_ConnectDirect, 4) {
    connect_pins(ARG(1), ARG(2));
    return S_OK;
}

METHOD(graph_Connect, 3) {
    connect_pins(ARG(1), ARG(2));
    return S_OK;
}

METHOD(graph_AddSourceFilter, 4) {  /* (LPCWSTR file, LPCWSTR name, IBaseFilter **out) */
    char file[260] = "", resolved[512] = "";
    for (int i = 0; i < 259 && MEM16(ARG(1) + 2 * i); i++) file[i] = (char)MEM16(ARG(1) + 2 * i);

    if (g_plm) { plm_destroy(g_plm); g_plm = NULL; }
    ds_track_clear();
    { uint32_t vr = renderer_base(); if (vr) MEM32_W(vr + 0x178u, 0); }
    position = 0.0;
    duration_sec = 0.0;
    eof_reached = 0;
    complete_pending = 0;
    g_last_frame = -1;
    g_audio_ok = 0;
    g_audio_eof = 0;
    g_audio_time = 0.0;

    rt_path(file, resolved, sizeof resolved);
    FILE *fh = fopen(resolved, "rb");
    if (fh) {
        g_plm = plm_create_with_file(fh, 1);
        if (g_plm) {
            int sr = (plm_get_num_audio_streams(g_plm) > 0) ? plm_get_samplerate(g_plm) : 0;
            g_audio_ok = (sr > 0);
            plm_set_audio_enabled(g_plm, g_audio_ok);
            plm_set_loop(g_plm, 0);
            int w = plm_get_width(g_plm), h = plm_get_height(g_plm);
            double fps = plm_get_framerate(g_plm);
            duration_sec = plm_get_duration(g_plm);
            rt_log("movie: %s -> %s (%dx%d @ %.2ffps, audio=%dHz, dur=%.1fs)", file, resolved, w, h, fps, sr, duration_sec);
        } else {
            fclose(fh);
            rt_log("movie: failed to init pl_mpeg for %s", resolved);
        }
    } else {
        rt_log("movie: cannot open %s (%s)", file, resolved);
    }

    MEM32_W(ARG(3), new_filter());
    return S_OK;
}

METHOD(graph_RenderFile_dbg, 3) {
    char file[260] = "";
    for (int i = 0; i < 259 && MEM16(ARG(1) + 2 * i); i++) file[i] = (char)MEM16(ARG(1) + 2 * i);
    rt_log("[DEBUG-9f1] IGraphBuilder::RenderFile(\"%s\")", file);
    return S_OK;
}
static const ComEntry graph_vt[] = {
    {"IGraphBuilder::QueryInterface", g_QueryInterface}, {"IGraphBuilder::AddRef", u_AddRef},
    {"IGraphBuilder::Release", u_Release}, {"IGraphBuilder::AddFilter", graph_AddFilter},
    {"IGraphBuilder::RemoveFilter", graph_RemoveFilter}, {"IGraphBuilder::EnumFilters", notimpl_2},
    {"IGraphBuilder::FindFilterByName", notimpl_3}, {"IGraphBuilder::ConnectDirect", graph_ConnectDirect},
    {"IGraphBuilder::Reconnect", ok_2}, {"IGraphBuilder::Disconnect", ok_2},
    {"IGraphBuilder::SetDefaultSyncSource", ok_1}, {"IGraphBuilder::Connect", graph_Connect},
    {"IGraphBuilder::Render", ok_2}, {"IGraphBuilder::RenderFile", graph_RenderFile_dbg},
    {"IGraphBuilder::AddSourceFilter", graph_AddSourceFilter}, {"IGraphBuilder::SetLogFile", ok_2},
    {"IGraphBuilder::Abort", ok_1}, {"IGraphBuilder::ShouldOperationContinue", ok_1},
};

/* ---- IMediaControl ---- */
METHOD(control_Run, 1) {
    state = 2;
    eof_reached = 0;
    g_audio_eof = 0;
    g_audio_time = 0.0;
    complete_pending = g_plm ? 0 : 1;
    g_start_ns = dshow_now_ns();
    g_last_frame = -1;
    position = 0.0;
    ds_track_clear();
    ds_track_pause(0);
    { uint32_t vr = renderer_base(); if (vr) MEM32_W(vr + 0x178u, 0); }

    /* 激活游戏自身的 CBaseVideoRenderer，使其处于 State_Running (IBaseFilter: Stop=4, Pause=5, Run=6) */
    if (renderer_filter) {
        call_filter_method(renderer_filter, 5, 0, 0, 0);  /* Pause */
        call_filter_method(renderer_filter, 6, 2, 0, 0);  /* Run(0) */
    }
    rt_log("  IMediaControl::Run (plm=%p renderer=%08X mem_pin=%08X)",
           (void *)g_plm, renderer_filter, renderer_mem_pin);
    return S_OK;
}
METHOD(control_Pause, 1) {
    state = 1;
    ds_track_pause(1);
    if (renderer_filter) call_filter_method(renderer_filter, 5, 0, 0, 0);
    return S_OK;
}
METHOD(control_Stop, 1) {
    state = 0;
    complete_pending = 0;
    ds_track_clear();
    ds_track_pause(0);
    { uint32_t vr = renderer_base(); if (vr) MEM32_W(vr + 0x178u, 0); }
    if (renderer_filter) call_filter_method(renderer_filter, 4, 0, 0, 0);
    if (g_plm) { plm_rewind(g_plm); g_last_frame = -1; eof_reached = 0; g_audio_eof = 0; g_audio_time = 0.0; }
    return S_OK;
}
METHOD(control_GetState, 3) { MEM32_W(ARG(2), state); return S_OK; }
static const ComEntry control_vt[] = {
    {"IMediaControl::QueryInterface", g_QueryInterface}, {"IMediaControl::AddRef", u_AddRef},
    {"IMediaControl::Release", u_Release}, {"IMediaControl::GetTypeInfoCount", notimpl_2},
    {"IMediaControl::GetTypeInfo", notimpl_4}, {"IMediaControl::GetIDsOfNames", NULL},
    {"IMediaControl::Invoke", NULL}, {"IMediaControl::Run", control_Run}, {"IMediaControl::Pause", control_Pause},
    {"IMediaControl::Stop", control_Stop}, {"IMediaControl::GetState", control_GetState},
    {"IMediaControl::RenderFile", ok_2}, {"IMediaControl::AddSourceFilter", notimpl_3},
    {"IMediaControl::get_FilterCollection", notimpl_2}, {"IMediaControl::get_RegFilterCollection", notimpl_2},
    {"IMediaControl::StopWhenReady", control_Stop},
};

/* ---- IMediaEventEx ---- */
METHOD(event_GetEvent, 5) {
    step_movie();
    if (!complete_pending) return E_ABORT;
    complete_pending = 0;
    MEM32_W(ARG(1), EC_COMPLETE);
    MEM32_W(ARG(2), S_OK);
    MEM32_W(ARG(3), 0);
    return S_OK;
}
METHOD(event_WaitForCompletion, 3) { complete_pending = 0; MEM32_W(ARG(2), EC_COMPLETE); return S_OK; }
static const ComEntry event_vt[] = {
    {"IMediaEventEx::QueryInterface", g_QueryInterface}, {"IMediaEventEx::AddRef", u_AddRef},
    {"IMediaEventEx::Release", u_Release}, {"IMediaEventEx::GetTypeInfoCount", notimpl_2},
    {"IMediaEventEx::GetTypeInfo", notimpl_4}, {"IMediaEventEx::GetIDsOfNames", NULL}, {"IMediaEventEx::Invoke", NULL},
    {"IMediaEventEx::GetEventHandle", out_zero_2}, {"IMediaEventEx::GetEvent", event_GetEvent},
    {"IMediaEventEx::WaitForCompletion", event_WaitForCompletion}, {"IMediaEventEx::CancelDefaultHandling", ok_2},
    {"IMediaEventEx::RestoreDefaultHandling", ok_2}, {"IMediaEventEx::FreeEventParams", ok_4},
    {"IMediaEventEx::SetNotifyWindow", ok_4}, {"IMediaEventEx::SetNotifyFlags", ok_2},
    {"IMediaEventEx::GetNotifyFlags", out_zero_2},
};

/* ---- IBasicAudio ---- */
METHOD(audio_put_Volume, 2) { g_audio_vol = (int32_t)ARG(1); return S_OK; }
METHOD(audio_get_Volume, 2) { MEM32_W(ARG(1), (uint32_t)g_audio_vol); return S_OK; }
static const ComEntry audio_vt[] = {
    {"IBasicAudio::QueryInterface", g_QueryInterface}, {"IBasicAudio::AddRef", u_AddRef},
    {"IBasicAudio::Release", u_Release}, {"IBasicAudio::GetTypeInfoCount", notimpl_2},
    {"IBasicAudio::GetTypeInfo", notimpl_4}, {"IBasicAudio::GetIDsOfNames", NULL}, {"IBasicAudio::Invoke", NULL},
    {"IBasicAudio::put_Volume", audio_put_Volume}, {"IBasicAudio::get_Volume", audio_get_Volume}, {"IBasicAudio::put_Balance", ok_2},
    {"IBasicAudio::get_Balance", out_zero_2},
};

/* ---- IMediaPosition：注意跨端序读写 64 位 double ---- */
static void put_double(uint32_t va, double d) {
    uint64_t u;
    memcpy(&u, &d, 8);
    MEM32_W(va, (uint32_t)u);
    MEM32_W(va + 4, (uint32_t)(u >> 32));
}
static double get_double(uint32_t va) {
    uint64_t u = (uint64_t)MEM32(va) | ((uint64_t)MEM32(va + 4) << 32);
    double d;
    memcpy(&d, &u, 8);
    return d;
}

METHOD(position_get_Duration, 2) { put_double(ARG(1), duration_sec); return S_OK; }
METHOD(position_put_CurrentPosition, 3) {
    position = get_double(g_esp + 8);
    ds_track_clear();
    if (g_plm) {
        if (position <= 0.01) { plm_rewind(g_plm); g_last_frame = -1; }
        else plm_seek(g_plm, position, 0);
        g_start_ns = dshow_now_ns() - (uint64_t)(position * 1000000000.0);
        eof_reached = 0;
        g_audio_eof = 0;
        g_audio_time = position;
    }
    return S_OK;
}
METHOD(position_get_CurrentPosition, 2) { step_movie(); put_double(ARG(1), position); return S_OK; }
METHOD(position_get_Rate, 2) { put_double(ARG(1), 1.0); return S_OK; }
METHOD(position_put_double, 3) { return S_OK; }
static const ComEntry position_vt[] = {
    {"IMediaPosition::QueryInterface", g_QueryInterface}, {"IMediaPosition::AddRef", u_AddRef},
    {"IMediaPosition::Release", u_Release}, {"IMediaPosition::GetTypeInfoCount", notimpl_2},
    {"IMediaPosition::GetTypeInfo", notimpl_4}, {"IMediaPosition::GetIDsOfNames", NULL}, {"IMediaPosition::Invoke", NULL},
    {"IMediaPosition::get_Duration", position_get_Duration},
    {"IMediaPosition::put_CurrentPosition", position_put_CurrentPosition},
    {"IMediaPosition::get_CurrentPosition", position_get_CurrentPosition},
    {"IMediaPosition::get_StopTime", position_get_Duration}, {"IMediaPosition::put_StopTime", position_put_double},
    {"IMediaPosition::get_PrerollTime", position_get_Duration}, {"IMediaPosition::put_PrerollTime", position_put_double},
    {"IMediaPosition::put_Rate", position_put_double}, {"IMediaPosition::get_Rate", position_get_Rate},
    {"IMediaPosition::CanSeekForward", out_zero_2}, {"IMediaPosition::CanSeekBackward", out_zero_2},
};

/* ---- IMediaSeeking ---- */
METHOD(seeking_GetPositions, 3) { MEM32_W(ARG(1) + 4, 0); MEM32_W(ARG(1), 0); MEM32_W(ARG(2) + 4, 0); MEM32_W(ARG(2), 0); return S_OK; }
METHOD(seeking_SetPositions, 5) { return S_OK; }
METHOD(seeking_ConvertTimeFormat, 5) { MEM32_W(ARG(1) + 4, 0); MEM32_W(ARG(1), 0); return S_OK; }
METHOD(seeking_GetRate, 2) { put_double(ARG(1), 1.0); return S_OK; }
METHOD(seeking_SetRate, 3) { return S_OK; }
static const ComEntry seeking_vt[] = {
    {"IMediaSeeking::QueryInterface", g_QueryInterface}, {"IMediaSeeking::AddRef", u_AddRef},
    {"IMediaSeeking::Release", u_Release}, {"IMediaSeeking::GetCapabilities", out_zero_2},
    {"IMediaSeeking::CheckCapabilities", out_zero_2}, {"IMediaSeeking::IsFormatSupported", ok_2},
    {"IMediaSeeking::QueryPreferredFormat", ok_2}, {"IMediaSeeking::GetTimeFormat", ok_2},
    {"IMediaSeeking::IsUsingTimeFormat", ok_2}, {"IMediaSeeking::SetTimeFormat", ok_2},
    {"IMediaSeeking::GetDuration", out_zero64_2}, {"IMediaSeeking::GetStopPosition", out_zero64_2},
    {"IMediaSeeking::GetCurrentPosition", out_zero64_2}, {"IMediaSeeking::ConvertTimeFormat", seeking_ConvertTimeFormat},
    {"IMediaSeeking::SetPositions", seeking_SetPositions}, {"IMediaSeeking::GetPositions", seeking_GetPositions},
    {"IMediaSeeking::GetAvailable", seeking_GetPositions}, {"IMediaSeeking::SetRate", seeking_SetRate},
    {"IMediaSeeking::GetRate", seeking_GetRate}, {"IMediaSeeking::GetPreroll", out_zero64_2},
};

/* ---- IMediaFilter ---- */
static const ComEntry mfilter_vt[] = {
    {"IMediaFilter::QueryInterface", g_QueryInterface}, {"IMediaFilter::AddRef", u_AddRef},
    {"IMediaFilter::Release", u_Release}, {"IMediaFilter::GetClassID", ok_2}, {"IMediaFilter::Stop", control_Stop},
    {"IMediaFilter::Pause", control_Pause}, {"IMediaFilter::Run", control_Run}, {"IMediaFilter::GetState", control_GetState},
    {"IMediaFilter::SetSyncSource", ok_2}, {"IMediaFilter::GetSyncSource", out_zero_2},
};

#define VT(name) com_vtable(name##_vt, sizeof name##_vt / sizeof *name##_vt)
static void dshow_init(void) {
    if (vt_graph) return;
    vt_graph = VT(graph); vt_control = VT(control); vt_event = VT(event); vt_audio = VT(audio);
    vt_position = VT(position); vt_seeking = VT(seeking); vt_mfilter = VT(mfilter);
    vt_filter = VT(filter); vt_pin = VT(pin); vt_enum = VT(enum); vt_sample = VT(sample);
    obj_graph = com_new(vt_graph, 8); obj_control = com_new(vt_control, 8); obj_event = com_new(vt_event, 8);
    obj_audio = com_new(vt_audio, 8); obj_position = com_new(vt_position, 8); obj_seeking = com_new(vt_seeking, 8);
    obj_mfilter = com_new(vt_mfilter, 8);
}

WINAPI(CoCreateInstance, "CoCreateInstance", 5) {
    dshow_init();
    uint32_t clsid = guid_data1(ARG(0)), out = ARG(4);
    rt_log("[DEBUG-9f1] CoCreateInstance clsid=%08X ctx=%08X out=%08X", clsid, ARG(3), out);
    switch (clsid) {
    case 0xE436EBB3u: return graph_interface(ARG(3), out);  /* CLSID_FilterGraph */
    case 0x336475D0u: case 0x4A2286E0u: case 0xFEB50740u: case 0x79376820u:
        MEM32_W(out, new_filter());
        return S_OK;
    }
    rt_log("CoCreateInstance(%08X-%04X): no such class", clsid, MEM16(ARG(0) + 4));
    MEM32_W(out, 0);
    return REGDB_E_CLASSNOTREG;
}
