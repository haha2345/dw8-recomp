/*
 * runtime/video/dshow_shim.c
 *
 * Multi-instance DirectShow shim (IGraphBuilder, IMediaControl, IMediaEventEx,
 * IMediaSeeking, IBasicAudio, and WMAsfReader IBaseFilter/IFileSourceFilter/IPin).
 *
 * When compiled with -DDW8_ENABLE_FFMPEG (and optionally -DDW8_ENABLE_DXVK_NATIVE
 * / -DDW8_ENABLE_FAUDIO), decodes WMV3/VC-1 + WMAv2/WMAPro cutscenes in real time
 * (both muxed H00000/1/2/36.bin and dual-source Story H000xx.bin + E/J000xx.bin),
 * uploads BGRA bottom-up frames directly to DXVK textures via CVideoTextureRenderer,
 * and streams 48kHz stereo S16 audio to FAudio.
 *
 * Falls back cleanly to Stage-1 skip mode (EC_COMPLETE) when DW8_SKIP_MOVIES=1,
 * when video assets are absent (e.g. slim RP6 bundle), or in headless builds.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "../core/dispatch.h"
#include "../core/dw8_stub_tracker.h"
#include "../core/mem.h"
#include "../win32/win32_common.h"
#include "../win32/archive_vfs.h"
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
#include "../../host_pc/dw8_det_runtime.h"
#endif

void dw8_dshow_set_paused(int paused);
int  dw8_dshow_is_playing(void);

/* Optional external video frame upload hook (e.g. vk_adreno on Android, dxvk on host).
 * Exported unconditionally with C linkage so headless/no-FFmpeg builds still link cleanly. */
typedef int (*dw8_dshow_frame_upload_fn)(uint32_t d3d9_tex_va, const uint8_t *bgra,
                                         uint32_t w, uint32_t h, uint32_t stride);
static dw8_dshow_frame_upload_fn g_ext_frame_upload_cb = NULL;

void dw8_dshow_register_frame_upload_cb(dw8_dshow_frame_upload_fn cb) {
    __atomic_store_n(&g_ext_frame_upload_cb, cb, __ATOMIC_RELEASE);
}

#ifdef DW8_ENABLE_FAUDIO
#include "../audio/faudio_backend.h"
#endif

#ifdef DW8_ENABLE_DXVK_NATIVE
#include "../d3d9_bridge/dxvk_backend.h"
#endif

#ifdef DW8_ENABLE_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#endif

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEF_DS_STUB(NAME, N, ID) static void NAME(CPU *c) { dw8_stub_hit((ID), DW8_STUB_CALLER_EIP(c)); DW8_RET_STDCALL(c, N, DW8_S_OK); }
DEF_DS_STUB(ds_idisp_2, 2, DW8_STUB_DSHOW_IDISPATCH_STUB)
DEF_DS_STUB(ds_idisp_4, 4, DW8_STUB_DSHOW_IDISPATCH_STUB)
DEF_DS_STUB(ds_idisp_6, 6, DW8_STUB_DSHOW_IDISPATCH_STUB)
DEF_DS_STUB(ds_idisp_9, 9, DW8_STUB_DSHOW_IDISPATCH_STUB)
DEF_DS_STUB(ds_mc_1, 1, DW8_STUB_DSHOW_MEDIACONTROL_STUB)
DEF_DS_STUB(ds_mc_2, 2, DW8_STUB_DSHOW_MEDIACONTROL_STUB)
DEF_DS_STUB(ds_mc_3, 3, DW8_STUB_DSHOW_MEDIACONTROL_STUB)
DEF_DS_STUB(ds_me_2, 2, DW8_STUB_DSHOW_MEDIAEVENTEX_STUB)
DEF_DS_STUB(ds_me_4, 4, DW8_STUB_DSHOW_MEDIAEVENTEX_STUB)
DEF_DS_STUB(ds_ms_2, 2, DW8_STUB_DSHOW_MEDIASEEKING_STUB)
DEF_DS_STUB(ds_ms_6, 6, DW8_STUB_DSHOW_MEDIASEEKING_STUB)
DEF_DS_STUB(ds_gb_1, 1, DW8_STUB_DSHOW_GRAPHBUILDER_STUB)
DEF_DS_STUB(ds_gb_2, 2, DW8_STUB_DSHOW_GRAPHBUILDER_STUB)
DEF_DS_STUB(ds_gb_3, 3, DW8_STUB_DSHOW_GRAPHBUILDER_STUB)
DEF_DS_STUB(ds_gb_4, 4, DW8_STUB_DSHOW_GRAPHBUILDER_STUB)
DEF_DS_STUB(ds_pin_1, 1, DW8_STUB_DSHOW_PIN_STUB)
DEF_DS_STUB(ds_pin_2, 2, DW8_STUB_DSHOW_PIN_STUB)
DEF_DS_STUB(ds_pin_3, 3, DW8_STUB_DSHOW_PIN_STUB)
DEF_DS_STUB(ds_pin_7, 7, DW8_STUB_DSHOW_PIN_STUB)
DEF_DS_STUB(ds_fsf_curfile, 3, DW8_STUB_DSHOW_FILESOURCE_GET_CUR_FILE)
DEF_DS_STUB(ds_asf_1, 1, DW8_STUB_DSHOW_WMASFREADER_STUB)
DEF_DS_STUB(ds_asf_2, 2, DW8_STUB_DSHOW_WMASFREADER_STUB)
DEF_DS_STUB(ds_asf_3, 3, DW8_STUB_DSHOW_WMASFREADER_STUB)
#undef DEF_DS_STUB

/* DirectShow IIDs */
static const dw8_guid_t kIID_IMediaControl = {
    0x56a868b1u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kIID_IMediaEvent = {
    0x56a868b6u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kIID_IMediaEventEx = {
    0x56a868c0u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kIID_IMediaSeeking = {
    0x36b73880u, 0xc2c8u, 0x11cfu, {0x8b, 0x46, 0x00, 0x80, 0x5f, 0x6c, 0xef, 0x60}
};
static const dw8_guid_t kIID_IBasicAudio = {
    0x56a868b3u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kIID_IFileSourceFilter = {
    0x56a868a6u, 0x0ad4u, 0x11ceu, {0xb0, 0x3a, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};

#ifdef DW8_ENABLE_FFMPEG
/* AM_MEDIA_TYPE GUIDs for CVideoTextureRenderer::SetMediaType (RGB24) */
static const dw8_guid_t kMEDIATYPE_Video = {
    0x73646976u, 0x0000u, 0x0010u, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const dw8_guid_t kMEDIASUBTYPE_RGB24 = {
    0xe436eb7du, 0x524fu, 0x11ceu, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}
};
static const dw8_guid_t kFORMAT_VideoInfo = {
    0x05589f80u, 0xc356u, 0x11ceu, {0xbf, 0x01, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a}
};

static void dshow_write_guid(uint32_t va, const dw8_guid_t *g) {
    wr32(va + 0u, g->data1);
    wr16(va + 4u, g->data2);
    wr16(va + 6u, g->data3);
    memcpy(DW8_PTR(va + 8u), g->data4, 8u);
}
#endif

/* COM object kinds encoded in [obj+8] = (kind << 16) | idx */
enum {
    DSHOW_OBJ_NONE   = 0,
    DSHOW_OBJ_GRAPH  = 1,
    DSHOW_OBJ_MCTRL  = 2,
    DSHOW_OBJ_MEVENT = 3,
    DSHOW_OBJ_MSEEK  = 4,
    DSHOW_OBJ_AUDIO  = 5,
    DSHOW_OBJ_WMASF  = 6,
    DSHOW_OBJ_FSF    = 7,
    DSHOW_OBJ_PIN    = 8
};

#define DW8_MAX_DSHOW_GRAPHS   8u
#define DW8_MAX_DSHOW_SOURCES  16u
#define DW8_DSHOW_FREELIST_CAP 256u
#define DW8_DSHOW_FRAME_RING   48u
#define DW8_DSHOW_AUDIO_RATE   48000u
#define DW8_DSHOW_AUDIO_CH     2u
#define DW8_DSHOW_MAX_PCM_BUF  16384u

typedef struct {
    int      used;
    uint32_t gen;
    uint32_t ref_cnt;
    char     raw_path[1024];
    char     resolved_path[1024];
} dshow_source_t;

typedef struct {
    uint8_t *bgra;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    int64_t  pts_100ns;
} dshow_frame_t;

typedef struct {
    int             used;
    uint32_t        gen;
    uint32_t        ref_cnt;
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_mutex_t decode_lock;

    uint32_t renderer_va;
    uint32_t amt_guest_va;
    int      tex_initialized;
    int      skip_mode;

    uint32_t state;       /* 0=Stopped, 1=Paused, 2=Running */
    int      app_paused;  /* 1 when host lifecycle (Android onPause) paused playback */
    int      complete_cd; /* skip_mode countdown */
    uint32_t run_calls;
    uint32_t poll_calls;
    int      eof_emitted;

    uint64_t play_start_ns;
    int64_t  base_pos_100ns;
    int64_t  a_clock_base_100ns;
    int64_t  last_audio_played_100ns;
    int64_t  last_audio_pos_100ns;
    uint64_t last_audio_wall_ns;
    int64_t  max_pos_100ns;
    int      a_clock_started;
    int      pts_origin_set;
    int64_t  pts_origin_100ns;
    int64_t  duration_100ns;
    int64_t  stop_pos_100ns;
    double   rate;
    int32_t  volume_mb;
    int32_t  balance_mb;

    pthread_t worker;
    int       worker_started;
    int       worker_stop;

    int       v_open;
    int       v_demux_eof;
    int       v_eof;
    uint32_t  vid_w;
    uint32_t  vid_h;
    int64_t   frame_dur_100ns;
    int       a_open;
    int       a_owns_fmt;
    int       a_demux_eof;
    int       a_eof;

#ifdef DW8_ENABLE_FFMPEG
    AVIOContext       *v_avio;
    AVFormatContext   *v_fmt;
    AVCodecContext    *v_dec;
    struct SwsContext *sws;
    int                sws_colorspace;
    int                sws_color_range;
    int                v_stream_idx;
    AVFrame           *v_avframe;
    AVPacket          *v_pkt;

    AVIOContext       *a_avio;
    AVFormatContext   *a_fmt;
    AVCodecContext    *a_dec;
    SwrContext        *swr;
    int                a_stream_idx;
    AVFrame           *a_avframe;
    AVPacket          *a_pkt;
    int16_t           *pending_pcm;
    uint32_t           pending_pcm_cap;
    uint32_t           pending_pcm_frames;
    uint32_t           pending_pcm_off;
#endif

#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_stream_t *audio_stream;
#endif
    int                  audio_stream_id;

    dshow_frame_t frame_ring[DW8_DSHOW_FRAME_RING];
    uint32_t      f_head;
    uint32_t      f_tail;
    uint32_t      f_count;
    uint8_t      *upload_bgra;
    uint32_t      upload_bgra_cap;
} dshow_graph_t;

static uint32_t g_vtbl_graph  = 0;
static uint32_t g_vtbl_mctrl  = 0;
static uint32_t g_vtbl_mevent = 0;
static uint32_t g_vtbl_mseek  = 0;
static uint32_t g_vtbl_audio  = 0;
static uint32_t g_vtbl_wmasf  = 0;
static uint32_t g_vtbl_fsf    = 0;
static uint32_t g_vtbl_pin    = 0;

static pthread_mutex_t g_dshow_lock = PTHREAD_MUTEX_INITIALIZER;
static dshow_graph_t   g_graphs[DW8_MAX_DSHOW_GRAPHS];
static dshow_source_t  g_sources[DW8_MAX_DSHOW_SOURCES];
static int             g_dshow_app_paused = 0;
static uint32_t        g_dshow_freelist[DW8_DSHOW_FREELIST_CAP];
static uint32_t        g_dshow_free_count = 0;

static uint64_t dshow_now_ns(void) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && dw8_det_dshow_now_ns) {
        return dw8_det_dshow_now_ns();
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
uint64_t dw8_dshow_query_now_ns_for_test(void) {
    return dshow_now_ns();
}
#endif

static uint32_t alloc_dshow_obj(uint32_t vtbl, uint32_t kind, uint32_t idx, uint32_t gen) {
    uint32_t o = 0u;
    pthread_mutex_lock(&g_dshow_lock);
    if (g_dshow_free_count > 0u) {
        o = g_dshow_freelist[--g_dshow_free_count];
    }
    pthread_mutex_unlock(&g_dshow_lock);
    if (!o) {
        o = dw8_com_alloc(16u);
    }
    wr32(o + 0u, vtbl);
    wr32(o + 4u, 1u);
    wr32(o + 8u, ((kind & 0xFFFFu) << 16) | (idx & 0xFFFFu));
    wr32(o + 12u, gen);
    return o;
}

static int decode_obj_tag(uint32_t obj, uint32_t *out_kind, uint32_t *out_idx, uint32_t *out_gen) {
    if (obj < DW8_COM_ARENA_BASE || obj + 16u > DW8_COM_ARENA_END) return 0;
    uint32_t tag = rd32(obj + 8u);
    uint32_t gen = rd32(obj + 12u);
    if (out_kind) *out_kind = tag >> 16;
    if (out_idx)  *out_idx  = tag & 0xFFFFu;
    if (out_gen)  *out_gen  = gen;
    return 1;
}

static dshow_graph_t *graph_from_obj(uint32_t obj) {
    uint32_t kind = 0, idx = 0, gen = 0;
    if (!decode_obj_tag(obj, &kind, &idx, &gen)) return NULL;
    if (kind < DSHOW_OBJ_GRAPH || kind > DSHOW_OBJ_AUDIO) return NULL;
    if (idx >= DW8_MAX_DSHOW_GRAPHS) return NULL;
    dshow_graph_t *g = &g_graphs[idx];
    if (!g->used || g->gen != gen) return NULL;
    return g;
}

static dshow_source_t *source_from_obj(uint32_t obj) {
    uint32_t kind = 0, idx = 0, gen = 0;
    if (!decode_obj_tag(obj, &kind, &idx, &gen)) return NULL;
    if (kind < DSHOW_OBJ_WMASF || kind > DSHOW_OBJ_PIN) return NULL;
    if (idx >= DW8_MAX_DSHOW_SOURCES) return NULL;
    dshow_source_t *s = &g_sources[idx];
    if (!s->used || s->gen != gen) return NULL;
    return s;
}

static void graph_free_frames_locked(dshow_graph_t *g) {
    for (uint32_t i = 0; i < DW8_DSHOW_FRAME_RING; ++i) {
        free(g->frame_ring[i].bgra);
        g->frame_ring[i].bgra   = NULL;
        g->frame_ring[i].width  = 0;
        g->frame_ring[i].height = 0;
        g->frame_ring[i].stride = 0;
        g->frame_ring[i].pts_100ns = 0;
    }
    g->f_head  = 0;
    g->f_tail  = 0;
    g->f_count = 0;
}

static void graph_teardown(dshow_graph_t *g) {
    if (!g) return;
    pthread_mutex_lock(&g->lock);
    g->worker_stop = 1;
    pthread_cond_broadcast(&g->cond);
    int was_started = g->worker_started;
    pthread_mutex_unlock(&g->lock);

    if (was_started) {
        pthread_join(g->worker, NULL);
        g->worker_started = 0;
    }

#ifdef DW8_ENABLE_FAUDIO
    if (g->audio_stream) {
        dw8_faudio_stream_close(g->audio_stream);
        g->audio_stream = NULL;
    }
#endif
    g->audio_stream_id = -1;
    g->app_paused = 0;
    g->a_clock_started = 0;
    g->a_clock_base_100ns = 0;
    g->last_audio_played_100ns = 0;
    g->last_audio_pos_100ns = 0;
    g->last_audio_wall_ns = 0;
    g->max_pos_100ns = 0;
    g->pts_origin_set = 0;
    g->pts_origin_100ns = 0;

#ifdef DW8_ENABLE_FFMPEG
    if (g->a_dec) { avcodec_free_context(&g->a_dec); }
    if (g->swr)   { swr_free(&g->swr); }
    if (g->a_avframe) { av_frame_free(&g->a_avframe); }
    if (g->a_pkt)     { av_packet_free(&g->a_pkt); }
    if (g->a_owns_fmt && g->a_fmt) { avformat_close_input(&g->a_fmt); }
    g->a_fmt = NULL;
    if (g->a_owns_fmt && g->a_avio) {
        free(g->a_avio->opaque);
        g->a_avio->opaque = NULL;
        av_freep(&g->a_avio->buffer);
        avio_context_free(&g->a_avio);
    }
    g->a_avio = NULL;
    g->a_owns_fmt = 0;

    if (g->v_dec) { avcodec_free_context(&g->v_dec); }
    if (g->sws)   { sws_freeContext(g->sws); g->sws = NULL; }
    if (g->v_avframe) { av_frame_free(&g->v_avframe); }
    if (g->v_pkt)     { av_packet_free(&g->v_pkt); }
    if (g->v_fmt)     { avformat_close_input(&g->v_fmt); }
    if (g->v_avio) {
        free(g->v_avio->opaque);
        g->v_avio->opaque = NULL;
        av_freep(&g->v_avio->buffer);
        avio_context_free(&g->v_avio);
    }

    free(g->pending_pcm);
    g->pending_pcm = NULL;
    g->pending_pcm_cap = 0;
    g->pending_pcm_frames = 0;
    g->pending_pcm_off = 0;
#endif

    pthread_mutex_lock(&g->lock);
    graph_free_frames_locked(g);
    free(g->upload_bgra);
    g->upload_bgra = NULL;
    g->upload_bgra_cap = 0;
    g->v_open = 0;
    g->a_open = 0;
    g->v_demux_eof = 0;
    g->v_eof = 0;
    g->a_demux_eof = 0;
    g->a_eof = 0;
    g->tex_initialized = 0;
    g->renderer_va = 0;
    g->state = 0;
    g->complete_cd = 0;
    g->run_calls = 0;
    g->poll_calls = 0;
    g->eof_emitted = 0;
    pthread_mutex_unlock(&g->lock);
}

static uint32_t dshow_obj_addref_va(uint32_t obj) {
    uint32_t kind = 0, idx = 0, gen = 0;
    if (!decode_obj_tag(obj, &kind, &idx, &gen)) return 2u;
    pthread_mutex_lock(&g_dshow_lock);
    uint32_t rc = rd32(obj + 4u) + 1u;
    wr32(obj + 4u, rc);
    if (kind >= DSHOW_OBJ_GRAPH && kind <= DSHOW_OBJ_AUDIO && idx < DW8_MAX_DSHOW_GRAPHS) {
        if (g_graphs[idx].used && g_graphs[idx].gen == gen) {
            g_graphs[idx].ref_cnt++;
        }
    } else if (kind >= DSHOW_OBJ_WMASF && kind <= DSHOW_OBJ_PIN && idx < DW8_MAX_DSHOW_SOURCES) {
        if (g_sources[idx].used && g_sources[idx].gen == gen) {
            g_sources[idx].ref_cnt++;
        }
    }
    pthread_mutex_unlock(&g_dshow_lock);
    return rc;
}

static void ds_addref(CPU *c) {
    DW8_RET_STDCALL(c, 1, dshow_obj_addref_va(DW8_ARG(c, 0)));
}

static void ds_release(CPU *c) {
    uint32_t self = DW8_ARG(c, 0);
    uint32_t rc = 0u;
    uint32_t kind = 0, idx = 0, gen = 0;
    dshow_graph_t *close_graph = NULL;

    if (decode_obj_tag(self, &kind, &idx, &gen)) {
        pthread_mutex_lock(&g_dshow_lock);
        uint32_t cur = rd32(self + 4u);
        if (cur > 0u) {
            rc = cur - 1u;
            wr32(self + 4u, rc);
            if (rc == 0u && g_dshow_free_count < DW8_DSHOW_FREELIST_CAP) {
                g_dshow_freelist[g_dshow_free_count++] = self;
            }
            if (kind >= DSHOW_OBJ_GRAPH && kind <= DSHOW_OBJ_AUDIO && idx < DW8_MAX_DSHOW_GRAPHS) {
                dshow_graph_t *g = &g_graphs[idx];
                if (g->used && g->gen == gen) {
                    if (g->ref_cnt > 0u) g->ref_cnt--;
                    if (g->ref_cnt == 0u) {
                        g->used = 0;
                        g->gen++;
                        close_graph = g;
                    }
                }
            } else if (kind >= DSHOW_OBJ_WMASF && kind <= DSHOW_OBJ_PIN && idx < DW8_MAX_DSHOW_SOURCES) {
                dshow_source_t *s = &g_sources[idx];
                if (s->used && s->gen == gen) {
                    if (s->ref_cnt > 0u) s->ref_cnt--;
                    if (s->ref_cnt == 0u) {
                        s->used = 0;
                        s->gen++;
                        s->raw_path[0] = '\0';
                        s->resolved_path[0] = '\0';
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_dshow_lock);
    }

    if (close_graph) {
        graph_teardown(close_graph);
        pthread_mutex_destroy(&close_graph->lock);
        pthread_cond_destroy(&close_graph->cond);
        pthread_mutex_destroy(&close_graph->decode_lock);
    }
    DW8_RET_STDCALL(c, 1, rc);
}

static void ds_generic_qi(CPU *c) {
    uint32_t self = DW8_ARG(c, 0), ppv = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }
    dshow_obj_addref_va(self);
    wr32(ppv, self);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* ---- Path resolution with E->J audio fallback ---- */

static int try_resolve_existing(const char *utf8_path, char *out_host, size_t cap) {
    if (!utf8_path || !utf8_path[0]) return 0;
    out_host[0] = '\0';
    (void)dw8_win32_resolve_path(utf8_path, out_host, cap, 0);
    if (out_host[0] && access(out_host, R_OK) == 0) {
        struct stat st;
        if (stat(out_host, &st) == 0 && S_ISREG(st.st_mode)) {
            if (!dw8_archive_is_mounted() || strcmp(out_host, dw8_win32_get_game_dir()) != 0) {
                return 1;
            }
        }
    }
    if (dw8_archive_is_mounted()) {
        uint32_t arc_idx = 0u;
        uint64_t arc_sz = 0ull;
        if (dw8_archive_lookup(utf8_path, &arc_idx, &arc_sz, NULL)) {
            snprintf(out_host, cap, "@arc:%u:%llu", arc_idx, (unsigned long long)arc_sz);
            return 1;
        }
    }
    out_host[0] = '\0';
    return 0;
}

static int dshow_resolve_movie_path(const char *utf8_path, char *out_host, size_t cap) {
    if (!utf8_path) return 0;

    /* Check SD cutscene fallback/preference: RES/H%05d.bin -> RES/M%05d.bin */
    const char *prefer_sd = getenv("DW8_PREFER_SD_MOVIES");
    char alt[1024];
    snprintf(alt, sizeof(alt), "%s", utf8_path);
    int has_sd_alt = 0;
    for (size_t i = 0; alt[i]; ++i) {
        if ((alt[i] == '/' || alt[i] == '\\') &&
            strncasecmp(alt + i + 1, "RES", 3) == 0 &&
            (alt[i + 4] == '/' || alt[i + 4] == '\\') &&
            (alt[i + 5] == 'H' || alt[i + 5] == 'h')) {
            alt[i + 5] = 'M';
            has_sd_alt = 1;
            break;
        }
    }
    if (!has_sd_alt && (strncasecmp(alt, "RES/", 4) == 0 || strncasecmp(alt, "RES\\", 4) == 0)) {
        if (alt[4] == 'H' || alt[4] == 'h') {
            alt[4] = 'M';
            has_sd_alt = 1;
        }
    }
    if (prefer_sd && strcmp(prefer_sd, "1") == 0 && has_sd_alt) {
        if (try_resolve_existing(alt, out_host, cap)) {
            return 1;
        }
    }

    if (try_resolve_existing(utf8_path, out_host, cap)) {
        return 1;
    }
    if (has_sd_alt && try_resolve_existing(alt, out_host, cap)) {
        return 1;
    }

    /* Story audio fallback: DW8 calls L"./RES/E000xx.bin" when only J000xx.bin exists */
    snprintf(alt, sizeof(alt), "%s", utf8_path);
    for (size_t i = 0; alt[i]; ++i) {
        if ((alt[i] == '/' || alt[i] == '\\') &&
            strncasecmp(alt + i + 1, "RES", 3) == 0 &&
            (alt[i + 4] == '/' || alt[i + 4] == '\\') &&
            (alt[i + 5] == 'E' || alt[i + 5] == 'e')) {
            alt[i + 5] = 'J';
            if (try_resolve_existing(alt, out_host, cap)) {
                return 1;
            }
            break;
        }
    }
    if (strncasecmp(alt, "RES/", 4) == 0 || strncasecmp(alt, "RES\\", 4) == 0) {
        if (alt[4] == 'E' || alt[4] == 'e') {
            alt[4] = 'J';
            if (try_resolve_existing(alt, out_host, cap)) {
                return 1;
            }
        }
    }
    return 0;
}

static int dshow_skip_requested(void) {
    const char *env = getenv("DW8_SKIP_MOVIES");
    return (env && strcmp(env, "1") == 0);
}

static void graph_reset_clock_anchor_locked(dshow_graph_t *g) {
    uint64_t now = dshow_now_ns();
    g->play_start_ns        = now;
    g->a_clock_started      = 0;
    g->last_audio_pos_100ns = g->base_pos_100ns;
    g->last_audio_wall_ns   = now;
    g->max_pos_100ns        = g->base_pos_100ns;
#ifdef DW8_ENABLE_FAUDIO
    if (g->audio_stream_id >= 0) {
        int64_t played = dw8_faudio_stream_get_played_100ns(g->audio_stream_id);
        g->a_clock_base_100ns = (played >= 0) ? played : 0;
    } else {
        g->a_clock_base_100ns = 0;
    }
#else
    g->a_clock_base_100ns = 0;
#endif
    g->last_audio_played_100ns = g->a_clock_base_100ns;
}

static int64_t graph_current_pos_100ns_locked(dshow_graph_t *g) {
    if (g->state != 2u || g->app_paused) {
        return g->base_pos_100ns;
    }
    double r = (g->rate > 0.0) ? g->rate : 1.0;
    int64_t pos = g->base_pos_100ns;
    uint64_t now = dshow_now_ns();

#ifdef DW8_ENABLE_FAUDIO
    if (g->a_open && g->audio_stream && g->audio_stream_id >= 0) {
        int64_t played = dw8_faudio_stream_get_played_100ns(g->audio_stream_id);
        if (played >= 0) {
            if (played < g->a_clock_base_100ns) {
                g->a_clock_base_100ns = played;
                g->last_audio_played_100ns = played;
            }
            int64_t a_delta = played - g->a_clock_base_100ns;
            if (a_delta > 0) {
                g->a_clock_started = 1;
                int64_t apos = g->base_pos_100ns + (int64_t)((double)a_delta * r);
                if (played > g->last_audio_played_100ns) {
                    g->last_audio_played_100ns = played;
                    g->last_audio_pos_100ns = apos;
                    g->last_audio_wall_ns   = now;
                    pos = apos;
                } else {
                    uint64_t gap_ns = (now > g->last_audio_wall_ns) ? (now - g->last_audio_wall_ns) : 0ull;
                    if ((g->a_eof && dw8_faudio_stream_queued_frames(g->audio_stream) == 0u) ||
                        gap_ns > 80000000ULL) {
                        pos = g->last_audio_pos_100ns + (int64_t)(((double)gap_ns / 100.0) * r);
                    } else {
                        pos = apos + (int64_t)(((double)gap_ns / 100.0) * r);
                    }
                }
            } else {
                uint64_t wait_ns = (now > g->play_start_ns) ? (now - g->play_start_ns) : 0ull;
                if (g->a_eof && dw8_faudio_stream_queued_frames(g->audio_stream) == 0u) {
                    pos = g->base_pos_100ns + (int64_t)(((double)wait_ns / 100.0) * r);
                } else if (wait_ns > 60000000ULL) {
                    pos = g->base_pos_100ns + (int64_t)(((double)(wait_ns - 60000000ULL) / 100.0) * r);
                } else {
                    pos = g->base_pos_100ns;
                }
            }
            if (pos < g->max_pos_100ns) {
                pos = g->max_pos_100ns;
            } else {
                g->max_pos_100ns = pos;
            }
            if (g->duration_100ns > 0 && pos > g->duration_100ns) {
                pos = g->duration_100ns;
            }
            return pos;
        }
    }
#endif

    uint64_t elapsed_ns = (now > g->play_start_ns) ? (now - g->play_start_ns) : 0ull;
    int64_t delta_100ns = (int64_t)(((double)elapsed_ns / 100.0) * r);
    pos = g->base_pos_100ns + delta_100ns;
    if (pos < g->max_pos_100ns) {
        pos = g->max_pos_100ns;
    } else {
        g->max_pos_100ns = pos;
    }
    if (g->duration_100ns > 0 && pos > g->duration_100ns) {
        pos = g->duration_100ns;
    }
    return pos;
}

#ifdef DW8_ENABLE_FFMPEG

static int64_t av_pts_to_100ns(int64_t pts, AVRational tb) {
    if (pts == AV_NOPTS_VALUE || tb.den <= 0) return 0;
    return av_rescale_q(pts, tb, (AVRational){1, 10000000});
}

/* M2.9 / P1-23 (D-15): Configure swscale colorspace matrix per DW8_FMV_COLORSPACE=auto|601|709.
 * Default "auto": honor explicit stream BT.709/BT.601 tag, else fall back to PC original BT.601. */
int dw8_dshow_resolve_fmv_colorspace(int src_colorspace, const char *env_override) {
    const char *mode = env_override ? env_override : getenv("DW8_FMV_COLORSPACE");
    if (mode && mode[0] != '\0') {
        if (strcasecmp(mode, "709") == 0 || strcasecmp(mode, "bt709") == 0) {
            return SWS_CS_ITU709;
        }
        if (strcasecmp(mode, "601") == 0 || strcasecmp(mode, "bt601") == 0) {
            return SWS_CS_ITU601;
        }
    }
    if (src_colorspace == AVCOL_SPC_BT709) {
        return SWS_CS_ITU709;
    }
    if (src_colorspace == AVCOL_SPC_BT470BG || src_colorspace == AVCOL_SPC_SMPTE170M) {
        return SWS_CS_ITU601;
    }
    return SWS_CS_ITU601;
}

int dw8_dshow_configure_sws_colorspace(struct SwsContext *sws, int src_colorspace,
                                       int src_color_range, const char *env_override) {
    if (!sws) return -1;
    int cs_id = dw8_dshow_resolve_fmv_colorspace(src_colorspace, env_override);
    int src_range = (src_color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
    int dst_range = 1; /* full-range BGRA 0..255 */
    const int *inv_table = sws_getCoefficients(cs_id);
    const int *table = sws_getCoefficients(SWS_CS_DEFAULT);
    return sws_setColorspaceDetails(sws, inv_table, src_range, table, dst_range,
                                    0, 1 << 16, 1 << 16);
}

static int push_video_frame_to_ring(dshow_graph_t *g, AVFrame *src_frame) {
    if (!g->sws || g->vid_w == 0u || g->vid_h == 0u) return -1;

    if ((int)src_frame->colorspace != g->sws_colorspace ||
        (int)src_frame->color_range != g->sws_color_range) {
        (void)dw8_dshow_configure_sws_colorspace(g->sws, src_frame->colorspace,
                                                 src_frame->color_range, NULL);
        g->sws_colorspace = src_frame->colorspace;
        g->sws_color_range = src_frame->color_range;
    }

    uint32_t w = g->vid_w;
    uint32_t h = g->vid_h;
    uint32_t stride = w * 4u;
    size_t bytes = (size_t)stride * (size_t)h;

    uint8_t *buf = (uint8_t *)malloc(bytes);
    if (!buf) return -1;

    uint8_t *dst_planes[4] = { buf, NULL, NULL, NULL };
    int dst_lines[4] = { (int)stride, 0, 0, 0 };
    sws_scale(g->sws, (const uint8_t *const *)src_frame->data, src_frame->linesize,
              0, (int)h, dst_planes, dst_lines);

    int64_t raw_pts = (src_frame->best_effort_timestamp != AV_NOPTS_VALUE)
                          ? src_frame->best_effort_timestamp
                          : src_frame->pts;
    int64_t pts_100ns = av_pts_to_100ns(raw_pts, g->v_fmt->streams[g->v_stream_idx]->time_base);

    pthread_mutex_lock(&g->lock);
    if (g->f_count >= DW8_DSHOW_FRAME_RING) {
        free(buf);
        pthread_mutex_unlock(&g->lock);
        return 0;
    }
    if (!g->pts_origin_set && pts_100ns > 0) {
        g->pts_origin_100ns = pts_100ns;
        g->pts_origin_set = 1;
    } else if (!g->pts_origin_set) {
        g->pts_origin_100ns = 0;
        g->pts_origin_set = 1;
    }
    pts_100ns -= g->pts_origin_100ns;
    if (pts_100ns < 0) pts_100ns = 0;
    dshow_frame_t *slot = &g->frame_ring[g->f_tail];
    free(slot->bgra);
    slot->bgra      = buf;
    slot->width     = w;
    slot->height    = h;
    slot->stride    = stride;
    slot->pts_100ns = pts_100ns;
    g->f_tail = (g->f_tail + 1u) % DW8_DSHOW_FRAME_RING;
    g->f_count++;
    pthread_mutex_unlock(&g->lock);
    return 1;
}

static int flush_pending_pcm(dshow_graph_t *g) {
#ifdef DW8_ENABLE_FAUDIO
    if (!g->audio_stream || !g->pending_pcm || g->pending_pcm_frames == 0u) return 1;
    while (g->pending_pcm_frames > 0u) {
        const int16_t *ptr = g->pending_pcm + (size_t)g->pending_pcm_off * DW8_DSHOW_AUDIO_CH;
        int wr = dw8_faudio_stream_write_s16(g->audio_stream, ptr, g->pending_pcm_frames);
        if (wr < 0) {
            pthread_mutex_lock(&g->lock);
            g->pending_pcm_frames = 0u;
            g->pending_pcm_off = 0u;
            pthread_mutex_unlock(&g->lock);
            return -1;
        }
        if (wr == 0) {
            return 0; /* FAudio ring full; caller should wait 4ms */
        }
        uint32_t n = (uint32_t)wr;
        pthread_mutex_lock(&g->lock);
        if (n >= g->pending_pcm_frames) {
            g->pending_pcm_frames = 0u;
            g->pending_pcm_off = 0u;
        } else {
            g->pending_pcm_off += n;
            g->pending_pcm_frames -= n;
        }
        pthread_mutex_unlock(&g->lock);
    }
    return 1;
#else
    pthread_mutex_lock(&g->lock);
    g->pending_pcm_frames = 0u;
    g->pending_pcm_off = 0u;
    pthread_mutex_unlock(&g->lock);
    return 1;
#endif
}

static int decode_and_queue_audio_frame(dshow_graph_t *g, AVFrame *af) {
    if (!g->swr) return 0;
    int max_out = swr_get_out_samples(g->swr, af->nb_samples) + 64;
    if (max_out <= 0) return 0;
    if ((uint32_t)max_out > g->pending_pcm_cap) {
        uint32_t ncap = (uint32_t)max_out;
        int16_t *nb = (int16_t *)realloc(g->pending_pcm, (size_t)ncap * DW8_DSHOW_AUDIO_CH * sizeof(int16_t));
        if (!nb) return -1;
        g->pending_pcm = nb;
        g->pending_pcm_cap = ncap;
    }
    uint8_t *out_planes[1] = { (uint8_t *)g->pending_pcm };
    int out_frames = swr_convert(g->swr, out_planes, max_out,
                                 (const uint8_t **)af->extended_data, af->nb_samples);
    if (out_frames <= 0) return 0;
    pthread_mutex_lock(&g->lock);
    g->pending_pcm_frames = (uint32_t)out_frames;
    g->pending_pcm_off = 0u;
    pthread_mutex_unlock(&g->lock);
    return flush_pending_pcm(g);
}

static int drain_audio_decoder(dshow_graph_t *g) {
    if (!g->a_dec || !g->a_avframe) return 1;
    for (;;) {
        int r = avcodec_receive_frame(g->a_dec, g->a_avframe);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
            return 1;
        }
        if (r < 0) return -1;
        int fr = decode_and_queue_audio_frame(g, g->a_avframe);
        av_frame_unref(g->a_avframe);
        if (fr == 0) {
            return 0; /* ring full */
        }
    }
}

static int step_audio_separate(dshow_graph_t *g) {
    if (!g->a_open || !g->a_owns_fmt || g->a_eof || !g->a_fmt || !g->a_dec) return 1;
    if (g->pending_pcm_frames > 0u) {
        int fr = flush_pending_pcm(g);
        if (fr <= 0) return fr;
    }
    int dr = drain_audio_decoder(g);
    if (dr <= 0) return dr;
    if (g->a_demux_eof) {
        if (g->pending_pcm_frames == 0u) {
            g->a_eof = 1;
            return 1;
        }
        return 0;
    }

#ifdef DW8_ENABLE_FAUDIO
    if (g->audio_stream && dw8_faudio_stream_queued_frames(g->audio_stream) >= 24000u) {
        return 1; /* already >=0.5s buffered */
    }
#endif

    for (int iter = 0; iter < 8; ++iter) {
        int rr = av_read_frame(g->a_fmt, g->a_pkt);
        if (rr < 0) {
            g->a_demux_eof = 1;
            avcodec_send_packet(g->a_dec, NULL);
            int d_eof = drain_audio_decoder(g);
            if (d_eof == 0 || g->pending_pcm_frames > 0u) {
                return 0; /* retry after 4ms until all tail PCM drains into FAudio */
            }
            g->a_eof = 1;
            return 1;
        }
        if (g->a_pkt->stream_index == g->a_stream_idx) {
            avcodec_send_packet(g->a_dec, g->a_pkt);
            av_packet_unref(g->a_pkt);
            int d2 = drain_audio_decoder(g);
            if (d2 <= 0) return d2;
#ifdef DW8_ENABLE_FAUDIO
            if (g->audio_stream && dw8_faudio_stream_queued_frames(g->audio_stream) >= 24000u) {
                return 1;
            }
#endif
        } else {
            av_packet_unref(g->a_pkt);
        }
    }
    return 1;
}

static int step_video_or_muxed(dshow_graph_t *g) {
    /* Always drain muxed audio BEFORE returning early on g->v_eof */
    if (g->a_open && !g->a_owns_fmt && !g->a_eof) {
        if (g->pending_pcm_frames > 0u) {
            int fr = flush_pending_pcm(g);
            if (fr == 0) return 0;
        }
        if (drain_audio_decoder(g) == 0) return 0;
        if (g->v_demux_eof && g->pending_pcm_frames == 0u) {
            g->a_eof = 1;
        }
    }

    if (!g->v_open || g->v_eof || !g->v_fmt || !g->v_dec) return 1;

    /* Check if video decoder already holds a frame */
    for (;;) {
        int vr = avcodec_receive_frame(g->v_dec, g->v_avframe);
        if (vr == 0) {
            int pr = push_video_frame_to_ring(g, g->v_avframe);
            av_frame_unref(g->v_avframe);
            if (pr > 0) return 1;
            return 0;
        }
        if (vr != AVERROR(EAGAIN)) {
            g->v_eof = 1;
            if (g->a_open && !g->a_owns_fmt && !g->a_eof) {
                if (g->pending_pcm_frames > 0u || drain_audio_decoder(g) == 0) {
                    return 0;
                }
                g->a_eof = 1;
            }
            return 1;
        }

        pthread_mutex_lock(&g->lock);
        uint32_t fc = g->f_count;
        pthread_mutex_unlock(&g->lock);
        if (fc >= DW8_DSHOW_FRAME_RING) return 0;
#ifdef DW8_ENABLE_FAUDIO
        /* Throttle muxed ASF audio buffering to <=0.5s (24000 frames) once video frames exist */
        if (g->a_open && !g->a_owns_fmt && g->audio_stream && fc > 0u &&
            dw8_faudio_stream_queued_frames(g->audio_stream) >= 24000u) {
            return 0;
        }
#endif

        if (g->v_demux_eof) {
            g->v_eof = 1;
            return 1;
        }

        int rr = av_read_frame(g->v_fmt, g->v_pkt);
        if (rr < 0) {
            g->v_demux_eof = 1;
            avcodec_send_packet(g->v_dec, NULL);
            if (g->a_open && !g->a_owns_fmt && g->a_dec && !g->a_eof) {
                avcodec_send_packet(g->a_dec, NULL);
                if (drain_audio_decoder(g) == 0 || g->pending_pcm_frames > 0u) {
                    return 0; /* retry after 4ms to finish draining muxed tail PCM */
                }
                g->a_eof = 1;
            }
            /* Drain remaining video frames on next iterations */
            vr = avcodec_receive_frame(g->v_dec, g->v_avframe);
            if (vr == 0) {
                push_video_frame_to_ring(g, g->v_avframe);
                av_frame_unref(g->v_avframe);
            } else {
                g->v_eof = 1;
            }
            return 1;
        }

        if (g->v_pkt->stream_index == g->v_stream_idx) {
            avcodec_send_packet(g->v_dec, g->v_pkt);
            av_packet_unref(g->v_pkt);
        } else if (g->a_open && !g->a_owns_fmt && g->a_dec &&
                   g->v_pkt->stream_index == g->a_stream_idx) {
            avcodec_send_packet(g->a_dec, g->v_pkt);
            av_packet_unref(g->v_pkt);
            if (drain_audio_decoder(g) == 0) return 0;
        } else {
            av_packet_unref(g->v_pkt);
        }
    }
}

static void *dshow_decode_worker(void *arg) {
    dshow_graph_t *g = (dshow_graph_t *)arg;
    for (;;) {
        pthread_mutex_lock(&g->lock);
        while (!g->worker_stop &&
               (g->state != 2u || g->app_paused ||
                ((g->v_eof || g->f_count >= DW8_DSHOW_FRAME_RING) &&
                 (!g->a_open || (g->a_eof && g->pending_pcm_frames == 0u))))) {
            pthread_cond_wait(&g->cond, &g->lock);
        }
        if (g->worker_stop) {
            pthread_mutex_unlock(&g->lock);
            break;
        }
        pthread_mutex_unlock(&g->lock);

        pthread_mutex_lock(&g->decode_lock);
        pthread_mutex_lock(&g->lock);
        int stop_now = g->worker_stop || (g->state != 2u) || g->app_paused;
        pthread_mutex_unlock(&g->lock);

        int need_wait_4ms = 0;
        if (!stop_now) {
            int vr = step_video_or_muxed(g);
            int ar = step_audio_separate(g);
            if (vr == 0 || ar == 0) {
                need_wait_4ms = 1;
            }
        }
        pthread_mutex_unlock(&g->decode_lock);

        if (need_wait_4ms) {
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
            if (dw8_det_is_enabled && dw8_det_is_enabled()) {
                (void)dshow_now_ns();
                sched_yield();
                continue;
            }
#endif
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += 4000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_mutex_lock(&g->lock);
            if (!g->worker_stop && g->state == 2u && !g->app_paused) {
                pthread_cond_timedwait(&g->cond, &g->lock, &ts);
            }
            pthread_mutex_unlock(&g->lock);
        }
    }
    return NULL;
}

static int open_audio_stream_on_fmt(dshow_graph_t *g, AVFormatContext *fmt, int owns_fmt) {
    int st_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (st_idx < 0) return 0;
    AVStream *st = fmt->streams[st_idx];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return -1;
    AVCodecContext *dec = avcodec_alloc_context3(codec);
    if (!dec) return -1;
    if (avcodec_parameters_to_context(dec, st->codecpar) < 0 || avcodec_open2(dec, codec, NULL) < 0) {
        avcodec_free_context(&dec);
        return -1;
    }

    AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
    SwrContext *swr = NULL;
    if (swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, (int)DW8_DSHOW_AUDIO_RATE,
                            &dec->ch_layout, dec->sample_fmt, dec->sample_rate, 0, NULL) < 0 ||
        !swr || swr_init(swr) < 0) {
        if (swr) swr_free(&swr);
        avcodec_free_context(&dec);
        return -1;
    }

    g->a_fmt        = fmt;
    g->a_owns_fmt   = owns_fmt;
    g->a_dec        = dec;
    g->swr          = swr;
    g->a_stream_idx = st_idx;
    g->a_avframe    = av_frame_alloc();
    g->a_pkt        = av_packet_alloc();
    g->a_open       = 1;
    g->a_demux_eof  = 0;
    g->a_eof        = 0;

    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        int64_t a_dur = av_rescale_q(fmt->duration, AV_TIME_BASE_Q, (AVRational){1, 10000000});
        if (a_dur > g->duration_100ns) {
            g->duration_100ns = a_dur;
            g->stop_pos_100ns = a_dur;
        }
    }

#ifdef DW8_ENABLE_FAUDIO
    if (!g->audio_stream) {
        g->audio_stream = dw8_faudio_stream_open(DW8_DSHOW_AUDIO_CH, DW8_DSHOW_AUDIO_RATE);
        if (g->audio_stream) {
            g->audio_stream_id = dw8_faudio_stream_id(g->audio_stream);
            dw8_faudio_stream_set_paused(g->audio_stream, (g->state == 2u && !g->app_paused) ? 0 : 1);
            dw8_faudio_stream_set_volume_mb(g->audio_stream, g->volume_mb);
            dw8_faudio_stream_set_balance_mb(g->audio_stream, g->balance_mb);
        }
    }
#endif
    return 1;
}

typedef struct {
    uint32_t entry_idx;
    uint64_t size;
    int64_t  pos;
} dshow_arc_avio_t;

static int dshow_arc_read_packet(void *opaque, uint8_t *buf, int buf_size) {
    dshow_arc_avio_t *ctx = (dshow_arc_avio_t *)opaque;
    if (!ctx || buf_size <= 0) return AVERROR_EOF;
    if (ctx->pos < 0 || (uint64_t)ctx->pos >= ctx->size) return AVERROR_EOF;
    ssize_t r = dw8_archive_pread_entry(ctx->entry_idx, buf, (size_t)buf_size, (uint64_t)ctx->pos);
    if (r < 0) return AVERROR(EIO);
    if (r == 0) return AVERROR_EOF;
    ctx->pos += r;
    return (int)r;
}

static int64_t dshow_arc_seek(void *opaque, int64_t offset, int whence) {
    dshow_arc_avio_t *ctx = (dshow_arc_avio_t *)opaque;
    if (!ctx) return AVERROR(EINVAL);
    if (whence == AVSEEK_SIZE) {
        return (int64_t)ctx->size;
    }
    int base_whence = whence & ~AVSEEK_FORCE;
    int64_t target = 0;
    if (base_whence == SEEK_SET) target = offset;
    else if (base_whence == SEEK_CUR) target = ctx->pos + offset;
    else if (base_whence == SEEK_END) target = (int64_t)ctx->size + offset;
    else return AVERROR(EINVAL);

    if (target < 0) return AVERROR(EINVAL);
    ctx->pos = target;
    return ctx->pos;
}

static void close_avformat_and_avio(AVFormatContext **pfmt, AVIOContext **pavio) {
    if (pfmt && *pfmt) {
        avformat_close_input(pfmt);
    }
    if (pavio && *pavio) {
        free((*pavio)->opaque);
        (*pavio)->opaque = NULL;
        av_freep(&(*pavio)->buffer);
        avio_context_free(pavio);
    }
}

static int open_avformat_path_or_arc(AVFormatContext **out_fmt, AVIOContext **out_avio,
                                     const char *resolved) {
    *out_fmt = NULL;
    *out_avio = NULL;
    if (strncmp(resolved, "@arc:", 5) != 0) {
        if (avformat_open_input(out_fmt, resolved, NULL, NULL) < 0 || !*out_fmt) {
            *out_fmt = NULL;
            return -1;
        }
        return 0;
    }

    uint32_t entry_idx = 0u;
    unsigned long long entry_sz = 0ull;
    if (sscanf(resolved + 5, "%u:%llu", &entry_idx, &entry_sz) != 2) {
        return -1;
    }

    const int avio_buf_sz = 32768;
    uint8_t *avio_buf = (uint8_t *)av_malloc((size_t)avio_buf_sz);
    dshow_arc_avio_t *ctx = (dshow_arc_avio_t *)calloc(1, sizeof(dshow_arc_avio_t));
    if (!avio_buf || !ctx) {
        av_free(avio_buf);
        free(ctx);
        return -1;
    }
    ctx->entry_idx = entry_idx;
    ctx->size = (uint64_t)entry_sz;
    ctx->pos = 0;

    AVIOContext *avio = avio_alloc_context(
        avio_buf, avio_buf_sz, 0, ctx, dshow_arc_read_packet, NULL, dshow_arc_seek);
    if (!avio) {
        av_free(avio_buf);
        free(ctx);
        return -1;
    }
    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) {
        free(avio->opaque);
        avio->opaque = NULL;
        av_freep(&avio->buffer);
        avio_context_free(&avio);
        return -1;
    }
    fmt->pb = avio;
    fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_open_input(&fmt, "dw8_movie.asf", NULL, NULL) < 0 || !fmt) {
        if (fmt) avformat_free_context(fmt);
        free(avio->opaque);
        avio->opaque = NULL;
        av_freep(&avio->buffer);
        avio_context_free(&avio);
        return -1;
    }
    *out_fmt = fmt;
    *out_avio = avio;
    return 0;
}

static int open_video_file(dshow_graph_t *g, const char *host_path) {
    AVFormatContext *fmt = NULL;
    AVIOContext *avio = NULL;
    if (open_avformat_path_or_arc(&fmt, &avio, host_path) < 0 || !fmt) {
        return -1;
    }
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        close_avformat_and_avio(&fmt, &avio);
        return -1;
    }
    int v_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (v_idx < 0) {
        close_avformat_and_avio(&fmt, &avio);
        return -1;
    }
    AVStream *vst = fmt->streams[v_idx];
    const AVCodec *vcodec = avcodec_find_decoder(vst->codecpar->codec_id);
    if (!vcodec) {
        close_avformat_and_avio(&fmt, &avio);
        return -1;
    }
    AVCodecContext *vdec = avcodec_alloc_context3(vcodec);
    if (!vdec) {
        close_avformat_and_avio(&fmt, &avio);
        return -1;
    }
    if (avcodec_parameters_to_context(vdec, vst->codecpar) < 0 || avcodec_open2(vdec, vcodec, NULL) < 0) {
        avcodec_free_context(&vdec);
        close_avformat_and_avio(&fmt, &avio);
        return -1;
    }
    uint32_t w = (uint32_t)(vdec->width > 0 ? vdec->width : vst->codecpar->width);
    uint32_t h = (uint32_t)(vdec->height > 0 ? vdec->height : vst->codecpar->height);
    if (w == 0u || h == 0u) {
        avcodec_free_context(&vdec);
        close_avformat_and_avio(&fmt, &avio);
        return -1;
    }

    struct SwsContext *sws = sws_getContext((int)w, (int)h, vdec->pix_fmt,
                                            (int)w, (int)h, AV_PIX_FMT_BGRA,
                                            SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws) {
        avcodec_free_context(&vdec);
        close_avformat_and_avio(&fmt, &avio);
        return -1;
    }
    (void)dw8_dshow_configure_sws_colorspace(sws, vdec->colorspace, vdec->color_range, NULL);

    g->v_avio          = avio;
    g->v_fmt           = fmt;
    g->v_dec           = vdec;
    g->sws             = sws;
    g->sws_colorspace  = vdec->colorspace;
    g->sws_color_range = vdec->color_range;
    g->v_stream_idx    = v_idx;
    g->v_avframe    = av_frame_alloc();
    g->v_pkt        = av_packet_alloc();
    g->vid_w        = w;
    g->vid_h        = h;
    g->v_open         = 1;
    g->v_demux_eof    = 0;
    g->v_eof          = 0;
    g->pts_origin_set = 0;
    g->pts_origin_100ns = 0;

    if (vst->avg_frame_rate.num > 0 && vst->avg_frame_rate.den > 0) {
        g->frame_dur_100ns = av_rescale_q(1, av_inv_q(vst->avg_frame_rate), (AVRational){1, 10000000});
    } else {
        g->frame_dur_100ns = 333333LL;
    }
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        g->duration_100ns = av_rescale_q(fmt->duration, AV_TIME_BASE_Q, (AVRational){1, 10000000});
    } else if (vst->duration != AV_NOPTS_VALUE && vst->duration > 0) {
        g->duration_100ns = av_pts_to_100ns(vst->duration, vst->time_base);
    } else {
        g->duration_100ns = 0;
    }
    g->stop_pos_100ns = g->duration_100ns;

    /* Check for muxed audio track (opening movies H00000/1/2/36.bin) */
    (void)open_audio_stream_on_fmt(g, fmt, 0);
    return 0;
}

static void upload_frame_to_renderer(dshow_graph_t *g, const uint8_t *bgra,
                                     uint32_t w, uint32_t h, uint32_t stride) {
    if (!g->renderer_va || !g->tex_initialized || !bgra) return;
    uint32_t tex_wrap_va = rd32(g->renderer_va + 0x160u);
    uint32_t d3d9_tex_va = (tex_wrap_va >= 0x10000u) ? rd32(tex_wrap_va + 0x08u) : 0u;
    if (d3d9_tex_va < 0x10000u) return;

    dw8_dshow_frame_upload_fn ext_cb = __atomic_load_n(&g_ext_frame_upload_cb, __ATOMIC_ACQUIRE);
    if (ext_cb) {
        (void)ext_cb(d3d9_tex_va, bgra, w, h, stride);
        return;
    }
#ifdef DW8_ENABLE_DXVK_NATIVE
    (void)dw8_dxvk_tex_upload_bgra_bottom_up(d3d9_tex_va, bgra, w, h, stride);
#else
    (void)w; (void)h; (void)stride;
#endif
}

static void invoke_renderer_set_media_type(CPU *c, dshow_graph_t *g) {
    if (!g->renderer_va || g->vid_w == 0u || g->vid_h == 0u) return;
    if (!g->amt_guest_va) {
        g->amt_guest_va = dw8_com_alloc(256u);
    }
    uint32_t amt_va = g->amt_guest_va;
    uint32_t vih_va = amt_va + 72u;
    uint32_t img_bytes = g->vid_w * g->vid_h * 3u;
    memset(DW8_PTR(amt_va), 0, 256u);

    /* AM_MEDIA_TYPE (72 bytes) */
    dshow_write_guid(amt_va + 0x00u, &kMEDIATYPE_Video);
    dshow_write_guid(amt_va + 0x10u, &kMEDIASUBTYPE_RGB24);
    wr32(amt_va + 0x20u, 1u); /* bFixedSizeSamples */
    wr32(amt_va + 0x24u, 0u); /* bTemporalCompression */
    wr32(amt_va + 0x28u, img_bytes);
    dshow_write_guid(amt_va + 0x2Cu, &kFORMAT_VideoInfo);
    wr32(amt_va + 0x3Cu, 0u);  /* pUnk */
    wr32(amt_va + 0x40u, 88u); /* cbFormat */
    wr32(amt_va + 0x44u, vih_va);

    /* VIDEOINFOHEADER (88 bytes) */
    wr32(vih_va + 0x08u, g->vid_w); /* rcSource.right */
    wr32(vih_va + 0x0Cu, g->vid_h); /* rcSource.bottom */
    wr32(vih_va + 0x18u, g->vid_w); /* rcTarget.right */
    wr32(vih_va + 0x1Cu, g->vid_h); /* rcTarget.bottom */
    wr64(vih_va + 0x28u, (uint64_t)(g->frame_dur_100ns > 0 ? g->frame_dur_100ns : 333333LL));
    /* BITMAPINFOHEADER at +0x30 (40 bytes) */
    wr32(vih_va + 0x30u, 40u);
    wr32(vih_va + 0x34u, g->vid_w);
    wr32(vih_va + 0x38u, g->vid_h);
    wr16(vih_va + 0x3Cu, 1u);  /* biPlanes */
    wr16(vih_va + 0x3Eu, 24u); /* biBitCount */
    wr32(vih_va + 0x40u, 0u);  /* BI_RGB */
    wr32(vih_va + 0x44u, img_bytes);

    uint32_t vtbl_va = rd32(g->renderer_va);
    uint32_t fn_va   = (vtbl_va >= 0x10000u) ? rd32(vtbl_va + 0x90u) : 0u;
    if (!fn_va) return;

    CPU saved = *c;
    c->esp = (saved.esp - 0x80u) & ~0xFu;
    push32(c, amt_va);
    push32(c, 0x0EFFFFFEu);
    c->ecx = g->renderer_va;
    dispatch(c, fn_va);
    int32_t hr = (int32_t)c->eax;
    *c = saved;

    if (hr >= 0) {
        uint32_t tex_wrap_va = rd32(g->renderer_va + 0x160u);
        uint32_t d3d9_tex_va = (tex_wrap_va >= 0x10000u) ? rd32(tex_wrap_va + 0x08u) : 0u;
        if (d3d9_tex_va >= 0x10000u) {
            g->tex_initialized = 1;
            /* Pre-decode frame 0 synchronously and upload */
            for (int tries = 0; tries < 64 && !g->v_eof && g->f_count == 0u; ++tries) {
                (void)step_video_or_muxed(g);
            }
            if (g->f_count > 0u) {
                dshow_frame_t *f0 = &g->frame_ring[g->f_head];
                upload_frame_to_renderer(g, f0->bgra, f0->width, f0->height, f0->stride);
            }
        }
    }
}

static void graph_seek_to_100ns(dshow_graph_t *g, int64_t pos_100ns) {
    if (pos_100ns < 0) pos_100ns = 0;

    pthread_mutex_lock(&g->decode_lock);
    pthread_mutex_lock(&g->lock);
    graph_free_frames_locked(g);
    g->base_pos_100ns = pos_100ns;
    g->poll_calls     = 0u;
    g->eof_emitted    = 0;
    g->v_demux_eof    = 0;
    g->v_eof          = 0;
    g->a_demux_eof    = 0;
    g->a_eof          = 0;
    g->pending_pcm_frames = 0u;
    g->pending_pcm_off    = 0u;
    if (pos_100ns == 0) {
        g->pts_origin_set   = 0;
        g->pts_origin_100ns = 0;
    }
    graph_reset_clock_anchor_locked(g);
    pthread_mutex_unlock(&g->lock);

    if (g->v_open && g->v_fmt) {
        int64_t ts_us = av_rescale_q(pos_100ns, (AVRational){1, 10000000}, AV_TIME_BASE_Q);
        (void)av_seek_frame(g->v_fmt, -1, ts_us, AVSEEK_FLAG_BACKWARD);
        if (g->v_dec) avcodec_flush_buffers(g->v_dec);
        if (g->a_open && !g->a_owns_fmt && g->a_dec) {
            avcodec_flush_buffers(g->a_dec);
        }
    }
    if (g->a_open && g->a_owns_fmt && g->a_fmt) {
        int64_t ts_us = av_rescale_q(pos_100ns, (AVRational){1, 10000000}, AV_TIME_BASE_Q);
        (void)av_seek_frame(g->a_fmt, -1, ts_us, AVSEEK_FLAG_BACKWARD);
        if (g->a_dec) avcodec_flush_buffers(g->a_dec);
    }
    if (g->swr) {
        swr_init(g->swr);
    }
#ifdef DW8_ENABLE_FAUDIO
    if (g->audio_stream) {
        dw8_faudio_stream_flush(g->audio_stream);
    }
#endif
    pthread_mutex_unlock(&g->decode_lock);

    pthread_mutex_lock(&g->lock);
    graph_reset_clock_anchor_locked(g);
    pthread_cond_broadcast(&g->cond);
    pthread_mutex_unlock(&g->lock);
}

#endif /* DW8_ENABLE_FFMPEG */

/* ---- IMediaControl ---- */

static void mctrl_Run(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    if (!g) { DW8_RET_STDCALL(c, 1, DW8_E_FAIL); return; }

    pthread_mutex_lock(&g->lock);
    if (g->skip_mode || !g->v_open) {
        g->run_calls++;
        if (g->run_calls > 1u) {
            /* Reject looping/re-entrant Run() in skip mode so m_pTexture==NULL never renders */
            g->state = 0u;
            g->complete_cd = 0;
            pthread_mutex_unlock(&g->lock);
            DW8_RET_STDCALL(c, 1, DW8_E_FAIL);
            return;
        }
        g->state = 2u;      /* State_Running so L_009CBA60 exits via [2]->0x009CBAEC */
        g->complete_cd = 2; /* Poll #1 returns E_ABORT; Poll #2 fires EC_COMPLETE */
        pthread_mutex_unlock(&g->lock);
        DW8_RET_STDCALL(c, 1, DW8_S_OK);
        return;
    }

    g->run_calls++;
    g->eof_emitted   = 0;
    g->poll_calls    = 0u;
    g->app_paused    = __atomic_load_n(&g_dshow_app_paused, __ATOMIC_ACQUIRE);
    graph_reset_clock_anchor_locked(g);
    g->state         = 2u;

#ifdef DW8_ENABLE_FFMPEG
    if (!g->worker_started
#if defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
        && !(dw8_det_is_enabled && dw8_det_is_enabled())
#endif
    ) {
        g->worker_stop = 0;
        if (pthread_create(&g->worker, NULL, dshow_decode_worker, g) == 0) {
            g->worker_started = 1;
        }
    }
#endif
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_stream_t *ast = g->audio_stream;
#endif
    int app_paused_now = g->app_paused;
    pthread_cond_broadcast(&g->cond);
    pthread_mutex_unlock(&g->lock);

#ifdef DW8_ENABLE_FAUDIO
    if (ast) {
        dw8_faudio_stream_set_paused(ast, app_paused_now ? 1 : 0);
    }
#else
    (void)app_paused_now;
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static void mctrl_Pause(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    if (!g) { DW8_RET_STDCALL(c, 1, DW8_S_OK); return; }

    pthread_mutex_lock(&g->lock);
    if (g->skip_mode || !g->tex_initialized) {
        g->state = 0u; /* Never report Paused in skip mode so L_009C02F0 avoids NULL+0x17 */
        if (g->run_calls <= 1u) {
            g->complete_cd = 1;
        }
        pthread_mutex_unlock(&g->lock);
        DW8_RET_STDCALL(c, 1, DW8_S_OK);
        return;
    }

    if (g->state == 2u) {
        g->base_pos_100ns = graph_current_pos_100ns_locked(g);
    }
    g->state = 1u;
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_stream_t *ast = g->audio_stream;
#endif
    pthread_cond_broadcast(&g->cond);
    pthread_mutex_unlock(&g->lock);

#ifdef DW8_ENABLE_FAUDIO
    if (ast) {
        dw8_faudio_stream_set_paused(ast, 1);
    }
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

static void mctrl_Stop(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    if (!g) { DW8_RET_STDCALL(c, 1, DW8_S_OK); return; }

    pthread_mutex_lock(&g->lock);
    g->state          = 0u;
    g->complete_cd    = 0;
    g->run_calls      = 0u;
    g->poll_calls     = 0u;
    g->base_pos_100ns = 0;
    g->eof_emitted    = 0;
    int need_seek_reset = (!g->skip_mode && (g->v_open || g->a_open));
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_stream_t *ast = g->audio_stream;
#endif
    pthread_cond_broadcast(&g->cond);
    pthread_mutex_unlock(&g->lock);

#ifdef DW8_ENABLE_FAUDIO
    if (ast) {
        dw8_faudio_stream_set_paused(ast, 1);
        dw8_faudio_stream_flush(ast);
    }
#endif
#ifdef DW8_ENABLE_FFMPEG
    if (need_seek_reset) {
        graph_seek_to_100ns(g, 0);
    }
#else
    (void)need_seek_reset;
#endif
    DW8_RET_STDCALL(c, 1, DW8_S_OK);
}

/* IMediaControl::GetState (10): (this, msTimeout, pfs) */
static void mctrl_GetState(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t pfs = DW8_ARG(c, 2);
    uint32_t st = 0u;
    if (g) {
        pthread_mutex_lock(&g->lock);
        st = g->state;
        pthread_mutex_unlock(&g->lock);
    }
    if (pfs >= 0x10000u) wr32(pfs, st);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* ---- IMediaEventEx ---- */

/* IMediaEvent::GetEvent (8): (this, lEventCode, lParam1, lParam2, msTimeout) */
static void mevent_GetEvent(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t pcode = DW8_ARG(c, 1), p1 = DW8_ARG(c, 2), p2 = DW8_ARG(c, 3);
    if (!g) { DW8_RET_STDCALL(c, 5, 0x80004004u); return; }

    pthread_mutex_lock(&g->lock);
    if (g->skip_mode || !g->v_open) {
        if (g->complete_cd > 1) {
            g->complete_cd--;
            pthread_mutex_unlock(&g->lock);
            DW8_RET_STDCALL(c, 5, 0x80004004u); /* E_ABORT: still playing */
            return;
        }
        if (g->complete_cd == 1) {
            g->complete_cd = 0;
            g->state = 0u;
            pthread_mutex_unlock(&g->lock);
            if (pcode >= 0x10000u) wr32(pcode, 1u); /* EC_COMPLETE */
            if (p1 >= 0x10000u) wr32(p1, 0u);
            if (p2 >= 0x10000u) wr32(p2, 0u);
            DW8_RET_STDCALL(c, 5, DW8_S_OK);
            return;
        }
        pthread_mutex_unlock(&g->lock);
        DW8_RET_STDCALL(c, 5, 0x80004004u);
        return;
    }

    g->poll_calls++;
    int64_t pos_100ns = graph_current_pos_100ns_locked(g);

#if defined(DW8_ENABLE_FFMPEG) && defined(DW8_TEST_AUTOMATION) && DW8_TEST_AUTOMATION
    if (dw8_det_is_enabled && dw8_det_is_enabled() && g->state == 2u && !g->app_paused) {
        pthread_mutex_unlock(&g->lock);
        pthread_mutex_lock(&g->decode_lock);
        for (int det_step = 0; det_step < 16; ++det_step) {
            pthread_mutex_lock(&g->lock);
            int have_due = (g->v_eof || g->f_count >= 4u) &&
                           (!g->a_open || g->a_eof || g->pending_pcm_frames == 0u);
            pthread_mutex_unlock(&g->lock);
            int vr = step_video_or_muxed(g);
            int ar = step_audio_separate(g);
            if (have_due || (vr == 0 && ar == 0)) {
                break;
            }
        }
        pthread_mutex_unlock(&g->decode_lock);
        pthread_mutex_lock(&g->lock);
    }
#endif

#ifdef DW8_ENABLE_FFMPEG
    uint8_t *up_buf = NULL;
    uint32_t up_w = 0, up_h = 0, up_stride = 0;
    if (g->state == 2u && !g->app_paused && g->f_count > 0u) {
        while (g->f_count > 0u) {
            dshow_frame_t *head_f = &g->frame_ring[g->f_head];
            if (head_f->pts_100ns > pos_100ns && g->poll_calls > 1u) {
                break;
            }
            /* Swap out newest due frame without copying */
            free(up_buf);
            up_buf    = head_f->bgra;
            up_w      = head_f->width;
            up_h      = head_f->height;
            up_stride = head_f->stride;
            head_f->bgra = NULL;
            g->f_head = (g->f_head + 1u) % DW8_DSHOW_FRAME_RING;
            g->f_count--;
            if (g->f_count > 0u && g->frame_ring[g->f_head].pts_100ns > pos_100ns) {
                break;
            }
        }
        pthread_cond_broadcast(&g->cond);
    }

    int v_done = g->v_eof && (g->f_count == 0u);
    int a_done = !g->a_open || (g->a_eof && g->pending_pcm_frames == 0u);
    dw8_faudio_stream_t *ast = NULL;
#ifdef DW8_ENABLE_FAUDIO
    ast = g->audio_stream;
#endif
    uint32_t poll_n = g->poll_calls;
    uint32_t cur_st = g->state;
    int eof_emitted = g->eof_emitted;
    uint64_t last_a_wall = g->last_audio_wall_ns;
    pthread_mutex_unlock(&g->lock);

    if (up_buf) {
        upload_frame_to_renderer(g, up_buf, up_w, up_h, up_stride);
        free(up_buf);
    }

#ifdef DW8_ENABLE_FAUDIO
    if (a_done && ast) {
        if (dw8_faudio_stream_queued_frames(ast) > 0u) {
            uint64_t now_ns = dshow_now_ns();
            if (!(now_ns > last_a_wall && (now_ns - last_a_wall) > 300000000ULL)) {
                a_done = 0;
            }
        }
    }
#else
    (void)last_a_wall;
#endif

    int cap_done = 0;
    const char *max_ms_env = getenv("DW8_MOVIE_MAX_MS");
    if (max_ms_env && max_ms_env[0]) {
        int64_t max_ms = strtoll(max_ms_env, NULL, 10);
        if (max_ms > 0 && pos_100ns >= max_ms * 10000LL) {
            cap_done = 1;
        }
    }

    if (cur_st == 2u && !eof_emitted && poll_n >= 2u && ((v_done && a_done) || cap_done)) {
        pthread_mutex_lock(&g->lock);
        g->eof_emitted = 1;
        g->state       = 0u;
        pthread_mutex_unlock(&g->lock);
        if (pcode >= 0x10000u) wr32(pcode, 1u); /* EC_COMPLETE */
        if (p1 >= 0x10000u) wr32(p1, 0u);
        if (p2 >= 0x10000u) wr32(p2, 0u);
        DW8_RET_STDCALL(c, 5, DW8_S_OK);
        return;
    }
#else
    (void)pos_100ns;
    pthread_mutex_unlock(&g->lock);
#endif

    DW8_RET_STDCALL(c, 5, 0x80004004u); /* E_ABORT */
}

/* IMediaEvent::WaitForCompletion (9): (this, msTimeout, pEvCode) -> EC_COMPLETE (1) */
static void mevent_WaitForCompletion(CPU *c) {
    uint32_t pcode = DW8_ARG(c, 2);
    if (pcode >= 0x10000u) wr32(pcode, 1u); /* EC_COMPLETE */
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* ---- IMediaSeeking ---- */

/* IMediaSeeking::GetCapabilities (3): (this, pCapabilities) */
static void mseek_GetCapabilities(CPU *c) {
    uint32_t p = DW8_ARG(c, 1);
    if (p >= 0x10000u) wr32(p, 0x000001FFu);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void mseek_GetDuration(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p = DW8_ARG(c, 1);
    int64_t val = 0;
    if (g && !g->skip_mode && g->v_open) {
        pthread_mutex_lock(&g->lock);
        val = g->duration_100ns;
        pthread_mutex_unlock(&g->lock);
    }
    if (p >= 0x10000u) wr64(p, (uint64_t)val);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void mseek_GetStopPosition(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p = DW8_ARG(c, 1);
    int64_t val = 0;
    if (g && !g->skip_mode && g->v_open) {
        pthread_mutex_lock(&g->lock);
        val = g->stop_pos_100ns;
        pthread_mutex_unlock(&g->lock);
    }
    if (p >= 0x10000u) wr64(p, (uint64_t)val);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void mseek_GetCurrentPosition(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p = DW8_ARG(c, 1);
    int64_t val = 0;
    if (g && !g->skip_mode && g->v_open) {
        pthread_mutex_lock(&g->lock);
        val = graph_current_pos_100ns_locked(g);
        pthread_mutex_unlock(&g->lock);
    }
    if (p >= 0x10000u) wr64(p, (uint64_t)val);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void mseek_SetPositions(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t pcur   = DW8_ARG(c, 1);
    uint32_t cur_fl = DW8_ARG(c, 2);
    uint32_t pstop  = DW8_ARG(c, 3);
    uint32_t stp_fl = DW8_ARG(c, 4);
    if (g && !g->skip_mode && g->v_open) {
        uint32_t cur_mode = cur_fl & 0x3u;
        if (pcur >= 0x10000u && cur_mode != 0u) {
            int64_t req = (int64_t)rd64(pcur);
            if (cur_mode == 2u) {
                pthread_mutex_lock(&g->lock);
                req += graph_current_pos_100ns_locked(g);
                pthread_mutex_unlock(&g->lock);
            }
            if (req < 0) req = 0;
#ifdef DW8_ENABLE_FFMPEG
            graph_seek_to_100ns(g, req);
#else
            pthread_mutex_lock(&g->lock);
            g->base_pos_100ns = req;
            g->play_start_ns = dshow_now_ns();
            pthread_mutex_unlock(&g->lock);
#endif
            if (cur_fl & 0x10u) {
                wr64(pcur, (uint64_t)req);
            }
        }
        uint32_t stp_mode = stp_fl & 0x3u;
        if (pstop >= 0x10000u && stp_mode != 0u) {
            int64_t sreq = (int64_t)rd64(pstop);
            pthread_mutex_lock(&g->lock);
            if (stp_mode == 2u) sreq += g->stop_pos_100ns;
            if (sreq < 0) sreq = 0;
            g->stop_pos_100ns = sreq;
            pthread_mutex_unlock(&g->lock);
            if (stp_fl & 0x10u) wr64(pstop, (uint64_t)sreq);
        }
    }
    DW8_RET_STDCALL(c, 5, DW8_S_OK);
}

static void mseek_GetPositions(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p1 = DW8_ARG(c, 1);
    uint32_t p2 = DW8_ARG(c, 2);
    int64_t cur = 0, stp = 0;
    if (g && !g->skip_mode && g->v_open) {
        pthread_mutex_lock(&g->lock);
        cur = graph_current_pos_100ns_locked(g);
        stp = g->stop_pos_100ns;
        pthread_mutex_unlock(&g->lock);
    }
    if (p1 >= 0x10000u) wr64(p1, (uint64_t)cur);
    if (p2 >= 0x10000u) wr64(p2, (uint64_t)stp);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void mseek_GetAvailable(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p1 = DW8_ARG(c, 1);
    uint32_t p2 = DW8_ARG(c, 2);
    int64_t dur = 0;
    if (g && !g->skip_mode && g->v_open) {
        pthread_mutex_lock(&g->lock);
        dur = g->duration_100ns;
        pthread_mutex_unlock(&g->lock);
    }
    if (p1 >= 0x10000u) wr64(p1, 0ull);
    if (p2 >= 0x10000u) wr64(p2, (uint64_t)dur);
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void mseek_SetRate(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint64_t bits = DW8_ARG64(c, 1);
    double r = 1.0;
    memcpy(&r, &bits, sizeof(r));
    /* M2.9 / P2-12 (ERR-B17): reject NaN/Inf/non-positive rates cleanly. */
    if (!isfinite(r) || r <= 0.0) {
        DW8_RET_STDCALL(c, 3, DW8_E_INVALIDARG);
        return;
    }
    if (r < 0.1) r = 0.1;
    if (r > 4.0) r = 4.0;
    if (g) {
        pthread_mutex_lock(&g->lock);
        if (g->state == 2u) {
            g->base_pos_100ns = graph_current_pos_100ns_locked(g);
            graph_reset_clock_anchor_locked(g);
        }
        g->rate = r;
        pthread_mutex_unlock(&g->lock);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static void mseek_GetRate(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p = DW8_ARG(c, 1);
    double r = 0.0;
    if (g && !g->skip_mode && g->v_open) {
        pthread_mutex_lock(&g->lock);
        r = g->rate;
        pthread_mutex_unlock(&g->lock);
    }
    uint64_t bits = 0;
    memcpy(&bits, &r, sizeof(bits));
    if (p >= 0x10000u) wr64(p, bits);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void mseek_GetPreroll(CPU *c) {
    uint32_t p = DW8_ARG(c, 1);
    if (p >= 0x10000u) wr64(p, 0ull);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* ---- IBasicAudio ---- */

static void audio_put_Volume(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    int32_t mb = (int32_t)DW8_ARG(c, 1);
    if (g) {
        pthread_mutex_lock(&g->lock);
        g->volume_mb = mb;
#ifdef DW8_ENABLE_FAUDIO
        dw8_faudio_stream_t *ast = g->audio_stream;
#endif
        pthread_mutex_unlock(&g->lock);
#ifdef DW8_ENABLE_FAUDIO
        if (ast) dw8_faudio_stream_set_volume_mb(ast, mb);
#endif
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void audio_get_Volume(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p = DW8_ARG(c, 1);
    int32_t mb = 0;
    if (g) {
        pthread_mutex_lock(&g->lock);
        mb = g->volume_mb;
        pthread_mutex_unlock(&g->lock);
    }
    if (p >= 0x10000u) wr32(p, (uint32_t)mb);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void audio_put_Balance(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    int32_t bal = (int32_t)DW8_ARG(c, 1);
    if (g) {
        pthread_mutex_lock(&g->lock);
        g->balance_mb = bal;
#ifdef DW8_ENABLE_FAUDIO
        dw8_faudio_stream_t *ast = g->audio_stream;
#endif
        pthread_mutex_unlock(&g->lock);
#ifdef DW8_ENABLE_FAUDIO
        if (ast) dw8_faudio_stream_set_balance_mb(ast, bal);
#endif
    }
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

static void audio_get_Balance(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t p = DW8_ARG(c, 1);
    int32_t bal = 0;
    if (g) {
        pthread_mutex_lock(&g->lock);
        bal = g->balance_mb;
        pthread_mutex_unlock(&g->lock);
    }
    if (p >= 0x10000u) wr32(p, (uint32_t)bal);
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* ---- Vtables ---- */

static void graph_QueryInterface(CPU *c);

static uint32_t get_mctrl_vtbl(void) {
    if (g_vtbl_mctrl) return g_vtbl_mctrl;
    static const dw8_shim_fn fns[16] = {
        graph_QueryInterface, ds_addref, ds_release,
        ds_idisp_2, ds_idisp_4, ds_idisp_6, ds_idisp_9, /* IDispatch (3..6) */
        mctrl_Run,     /* 7  Run(1) */
        mctrl_Pause,   /* 8  Pause(1) */
        mctrl_Stop,    /* 9  Stop(1) */
        mctrl_GetState,/* 10 GetState(3) */
        ds_mc_2,       /* 11 RenderFile(2) */
        ds_mc_3,       /* 12 AddSourceFilter(3) */
        ds_mc_2,       /* 13 get_FilterCollection(2) */
        ds_mc_2,       /* 14 get_RegFilterCollection(2) */
        ds_mc_1,       /* 15 StopWhenReady(1) */
    };
    g_vtbl_mctrl = dw8_com_build_vtable("IMediaControl", NULL, fns, 16);
    return g_vtbl_mctrl;
}

static uint32_t get_mevent_vtbl(void) {
    if (g_vtbl_mevent) return g_vtbl_mevent;
    static const dw8_shim_fn fns[16] = {
        graph_QueryInterface, ds_addref, ds_release,
        ds_idisp_2, ds_idisp_4, ds_idisp_6, ds_idisp_9,
        ds_me_2,                 /* 7  GetEventHandle(2) */
        mevent_GetEvent,         /* 8  GetEvent(5) */
        mevent_WaitForCompletion,/* 9  WaitForCompletion(3) */
        ds_me_2,                 /* 10 CancelDefaultHandling(2) */
        ds_me_2,                 /* 11 RestoreDefaultHandling(2) */
        ds_me_4,                 /* 12 FreeEventParams(4) */
        ds_me_4,                 /* 13 SetNotifyWindow(4) */
        ds_me_2,                 /* 14 SetNotifyFlags(2) */
        ds_me_2,                 /* 15 GetNotifyFlags(2) */
    };
    g_vtbl_mevent = dw8_com_build_vtable("IMediaEventEx", NULL, fns, 16);
    return g_vtbl_mevent;
}

static uint32_t get_mseek_vtbl(void) {
    if (g_vtbl_mseek) return g_vtbl_mseek;
    static const dw8_shim_fn fns[21] = {
        graph_QueryInterface, ds_addref, ds_release,
        mseek_GetCapabilities,   /* 3  GetCapabilities(2) */
        ds_ms_2, ds_ms_2, ds_ms_2, ds_ms_2, ds_ms_2, ds_ms_2,
        mseek_GetDuration,       /* 10 GetDuration(2) */
        mseek_GetStopPosition,   /* 11 GetStopPosition(2) */
        mseek_GetCurrentPosition,/* 12 GetCurrentPosition(2) */
        ds_ms_6,                 /* 13 ConvertTimeFormat(6) */
        mseek_SetPositions,      /* 14 SetPositions(5) */
        mseek_GetPositions,      /* 15 GetPositions(3) */
        mseek_GetAvailable,      /* 16 GetAvailable(3) */
        mseek_SetRate,           /* 17 SetRate(3) */
        mseek_GetRate,           /* 18 GetRate(2) */
        mseek_GetPreroll,        /* 19 GetPreroll(2) */
        ds_ms_2,                 /* 20 pad */
    };
    g_vtbl_mseek = dw8_com_build_vtable("IMediaSeeking", NULL, fns, 21);
    return g_vtbl_mseek;
}

static uint32_t get_audio_vtbl(void) {
    if (g_vtbl_audio) return g_vtbl_audio;
    static const dw8_shim_fn fns[11] = {
        graph_QueryInterface, ds_addref, ds_release,
        ds_idisp_2, ds_idisp_4, ds_idisp_6, ds_idisp_9,
        audio_put_Volume,  /* 7  put_Volume(2) */
        audio_get_Volume,  /* 8  get_Volume(2) */
        audio_put_Balance, /* 9  put_Balance(2) */
        audio_get_Balance  /* 10 get_Balance(2) */
    };
    g_vtbl_audio = dw8_com_build_vtable("IBasicAudio", NULL, fns, 11);
    return g_vtbl_audio;
}

/* ---- IGraphBuilder / IFilterGraph ---- */

static void graph_QueryInterface(CPU *c) {
    uint32_t self    = DW8_ARG(c, 0);
    uint32_t riid_va = DW8_ARG(c, 1);
    uint32_t ppv     = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }

    uint32_t kind = 0, idx = 0, gen = 0;
    if (!decode_obj_tag(self, &kind, &idx, &gen) ||
        kind < DSHOW_OBJ_GRAPH || kind > DSHOW_OBJ_AUDIO ||
        idx >= DW8_MAX_DSHOW_GRAPHS) {
        dshow_obj_addref_va(self);
        wr32(ppv, self);
        DW8_RET_STDCALL(c, 3, DW8_S_OK);
        return;
    }

    dw8_guid_t riid;
    dw8_read_guid(riid_va, &riid);

    uint32_t child_kind = 0;
    uint32_t child_vtbl = 0;
    if (dw8_guid_eq(&riid, &kIID_IMediaControl)) {
        child_kind = DSHOW_OBJ_MCTRL;
        child_vtbl = get_mctrl_vtbl();
    } else if (dw8_guid_eq(&riid, &kIID_IMediaEvent) || dw8_guid_eq(&riid, &kIID_IMediaEventEx)) {
        child_kind = DSHOW_OBJ_MEVENT;
        child_vtbl = get_mevent_vtbl();
    } else if (dw8_guid_eq(&riid, &kIID_IMediaSeeking)) {
        child_kind = DSHOW_OBJ_MSEEK;
        child_vtbl = get_mseek_vtbl();
    } else if (dw8_guid_eq(&riid, &kIID_IBasicAudio)) {
        child_kind = DSHOW_OBJ_AUDIO;
        child_vtbl = get_audio_vtbl();
    }

    if (child_kind != 0u) {
        pthread_mutex_lock(&g_dshow_lock);
        if (g_graphs[idx].used && g_graphs[idx].gen == gen) {
            g_graphs[idx].ref_cnt++;
        }
        pthread_mutex_unlock(&g_dshow_lock);
        wr32(ppv, alloc_dshow_obj(child_vtbl, child_kind, idx, gen));
    } else {
        dshow_obj_addref_va(self);
        wr32(ppv, self);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IFilterGraph::AddFilter (3): (this, pFilter, pName) */
static void graph_AddFilter(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t pFilter = DW8_ARG(c, 1);
    if (g && pFilter >= 0x1000Cu &&
        rd32(pFilter) == 0x00A03E0Cu &&
        rd32(pFilter - 0x0Cu) == 0x00A03D44u) {
        pthread_mutex_lock(&g->lock);
        g->renderer_va = pFilter - 0x0Cu;
        pthread_mutex_unlock(&g->lock);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IGraphBuilder::Render (12): (this, pPinOut) */
static void graph_Render(CPU *c) {
    dshow_graph_t *g  = graph_from_obj(DW8_ARG(c, 0));
    dshow_source_t *s = source_from_obj(DW8_ARG(c, 1));
    if (!g || !s) { DW8_RET_STDCALL(c, 2, DW8_S_OK); return; }

    if (dshow_skip_requested() || !s->resolved_path[0]) {
        pthread_mutex_lock(&g->lock);
        g->skip_mode = 1;
        pthread_mutex_unlock(&g->lock);
        DW8_RET_STDCALL(c, 2, DW8_S_OK);
        return;
    }

#ifdef DW8_ENABLE_FFMPEG
    if (open_video_file(g, s->resolved_path) == 0) {
        g->skip_mode = 0;
        invoke_renderer_set_media_type(c, g);
        fprintf(stderr, "[dshow] Opened FFmpeg video %s (%ux%u, audio=%d, tex=%d)\n",
                s->resolved_path, g->vid_w, g->vid_h, g->a_open, g->tex_initialized);
    } else {
        pthread_mutex_lock(&g->lock);
        g->skip_mode = 1;
        pthread_mutex_unlock(&g->lock);
    }
#else
    pthread_mutex_lock(&g->lock);
    g->skip_mode = 1;
    pthread_mutex_unlock(&g->lock);
#endif
    DW8_RET_STDCALL(c, 2, DW8_S_OK);
}

/* IGraphBuilder::RenderFile (13): (this, lpcwstrFile, lpcwstrPlayList) */
static void graph_RenderFile(CPU *c) {
    dshow_graph_t *g = graph_from_obj(DW8_ARG(c, 0));
    uint32_t wpath_va = DW8_ARG(c, 1);
    if (!g || !wpath_va) { DW8_RET_STDCALL(c, 3, DW8_S_OK); return; }

    char utf8[1024];
    char resolved[1024];
    utf8[0] = '\0';
    resolved[0] = '\0';
    dw8_read_wstr_utf8(wpath_va, utf8, sizeof(utf8));
    int found = dshow_resolve_movie_path(utf8, resolved, sizeof(resolved));

    if (g->v_open) {
        /* Story cutscene companion audio attach onto existing video graph */
        if (g->skip_mode || !found || dshow_skip_requested()) {
            DW8_RET_STDCALL(c, 3, DW8_S_OK);
            return;
        }
#ifdef DW8_ENABLE_FFMPEG
        if (!g->a_open) {
            AVFormatContext *afmt = NULL;
            AVIOContext *aavio = NULL;
            if (open_avformat_path_or_arc(&afmt, &aavio, resolved) == 0 && afmt) {
                if (avformat_find_stream_info(afmt, NULL) >= 0 &&
                    open_audio_stream_on_fmt(g, afmt, 1) > 0) {
                    g->a_avio = aavio;
                    pthread_mutex_lock(&g->lock);
                    pthread_cond_broadcast(&g->cond);
                    pthread_mutex_unlock(&g->lock);
                    fprintf(stderr, "[dshow] Attached companion audio %s\n", resolved);
                } else {
                    close_avformat_and_avio(&afmt, &aavio);
                }
            }
        }
#endif
        DW8_RET_STDCALL(c, 3, DW8_S_OK);
        return;
    }

    if (dshow_skip_requested() || !found) {
        pthread_mutex_lock(&g->lock);
        g->skip_mode = 1;
        pthread_mutex_unlock(&g->lock);
        DW8_RET_STDCALL(c, 3, DW8_S_OK);
        return;
    }

#ifdef DW8_ENABLE_FFMPEG
    if (open_video_file(g, resolved) == 0) {
        g->skip_mode = 0;
        invoke_renderer_set_media_type(c, g);
    } else {
        pthread_mutex_lock(&g->lock);
        g->skip_mode = 1;
        pthread_mutex_unlock(&g->lock);
    }
#else
    pthread_mutex_lock(&g->lock);
    g->skip_mode = 1;
    pthread_mutex_unlock(&g->lock);
#endif
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

uint32_t dw8_dshow_create_filter_graph(const dw8_guid_t *riid) {
    (void)riid;
    if (!g_vtbl_graph) {
        static const dw8_shim_fn fns[18] = {
            graph_QueryInterface, ds_addref, ds_release,
            /* IFilterGraph (3..9) */
            graph_AddFilter, /* 3  AddFilter(3) */
            ds_gb_2, /* 4  RemoveFilter(2) */
            ds_gb_2, /* 5  EnumFilters(2) */
            ds_gb_3, /* 6  FindFilterByName(3) */
            ds_gb_4, /* 7  ConnectDirect(4) */
            ds_gb_2, /* 8  Reconnect(2) */
            ds_gb_2, /* 9  Disconnect(2) */
            ds_gb_1, /* 10 SetDefaultSyncSource(1) */
            /* IGraphBuilder (11..17) */
            ds_gb_3,         /* 11 Connect(3) */
            graph_Render,    /* 12 Render(2) */
            graph_RenderFile,/* 13 RenderFile(3) */
            ds_gb_4,         /* 14 AddSourceFilter(4) */
            ds_gb_2,         /* 15 SetLogFile(2) */
            ds_gb_1,         /* 16 Abort(1) */
            ds_gb_1,         /* 17 ShouldOperationContinue(1) */
        };
        g_vtbl_graph = dw8_com_build_vtable("IGraphBuilder", NULL, fns, 18);
    }

    uint32_t slot = DW8_MAX_DSHOW_GRAPHS;
    uint32_t gen = 0;
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_register_pause_cb(dw8_dshow_set_paused);
#endif
    pthread_mutex_lock(&g_dshow_lock);
    for (uint32_t i = 0; i < DW8_MAX_DSHOW_GRAPHS; ++i) {
        if (!g_graphs[i].used) {
            uint32_t prev_gen = g_graphs[i].gen + 1u;
            uint32_t saved_amt = g_graphs[i].amt_guest_va;
            if (prev_gen == 0u) prev_gen = 1u;
            memset(&g_graphs[i], 0, sizeof(g_graphs[i]));
            g_graphs[i].used    = 1;
            g_graphs[i].gen     = prev_gen;
            g_graphs[i].ref_cnt = 1u;
            g_graphs[i].rate    = 1.0;
            g_graphs[i].skip_mode = 1;
            g_graphs[i].amt_guest_va = saved_amt;
            g_graphs[i].audio_stream_id = -1;
            g_graphs[i].app_paused = __atomic_load_n(&g_dshow_app_paused, __ATOMIC_ACQUIRE);
            pthread_mutex_init(&g_graphs[i].lock, NULL);
            pthread_cond_init(&g_graphs[i].cond, NULL);
            pthread_mutex_init(&g_graphs[i].decode_lock, NULL);
            slot = i;
            gen  = prev_gen;
            break;
        }
    }
    pthread_mutex_unlock(&g_dshow_lock);

    if (slot >= DW8_MAX_DSHOW_GRAPHS) {
        fprintf(stderr, "[dshow] Graph table full (max %u)\n", DW8_MAX_DSHOW_GRAPHS);
        return 0u;
    }
    uint32_t obj = alloc_dshow_obj(g_vtbl_graph, DSHOW_OBJ_GRAPH, slot, gen);
    fprintf(stderr, "[dshow] Created IGraphBuilder 0x%08X (slot=%u)\n", obj, slot);
    return obj;
}

/* ---- WMAsfReader / IFileSourceFilter / IPin ---- */

static uint32_t get_pin_vtbl(void) {
    if (g_vtbl_pin) return g_vtbl_pin;
    static const dw8_shim_fn fns[18] = {
        ds_generic_qi, ds_addref, ds_release,
        ds_pin_3, /* 3  Connect(3) */
        ds_pin_3, /* 4  ReceiveConnection(3) */
        ds_pin_1, /* 5  Disconnect(1) */
        ds_pin_2, /* 6  ConnectedTo(2) */
        ds_pin_2, /* 7  ConnectionMediaType(2) */
        ds_pin_2, /* 8  QueryPinInfo(2) */
        ds_pin_2, /* 9  QueryDirection(2) */
        ds_pin_2, /* 10 QueryId(2) */
        ds_pin_2, /* 11 QueryAccept(2) */
        ds_pin_2, /* 12 EnumMediaTypes(2) */
        ds_pin_3, /* 13 QueryInternalConnections(3) */
        ds_pin_1, /* 14 EndOfStream(1) */
        ds_pin_1, /* 15 BeginFlush(1) */
        ds_pin_1, /* 16 EndFlush(1) */
        ds_pin_7, /* 17 NewSegment(7: this, tStart[2], tStop[2], double dRate[2]) */
    };
    g_vtbl_pin = dw8_com_build_vtable("IPin", NULL, fns, 18);
    return g_vtbl_pin;
}

/* IFileSourceFilter::Load (3): (this, pszFileName, pmt) */
static void fsf_Load(CPU *c) {
    dshow_source_t *s = source_from_obj(DW8_ARG(c, 0));
    uint32_t wpath_va = DW8_ARG(c, 1);
    if (s && wpath_va >= 0x10000u) {
        dw8_read_wstr_utf8(wpath_va, s->raw_path, sizeof(s->raw_path));
        (void)dshow_resolve_movie_path(s->raw_path, s->resolved_path, sizeof(s->resolved_path));
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

static uint32_t get_fsf_vtbl(void) {
    if (g_vtbl_fsf) return g_vtbl_fsf;
    static const dw8_shim_fn fns[5] = {
        ds_generic_qi, ds_addref, ds_release,
        fsf_Load, /* 3  Load(this, pszFileName, pmt) */
        ds_fsf_curfile,  /* 4  GetCurFile(this, ppszFileName, pmt) */
    };
    g_vtbl_fsf = dw8_com_build_vtable("IFileSourceFilter", NULL, fns, 5);
    return g_vtbl_fsf;
}

static void wmasf_QueryInterface(CPU *c) {
    uint32_t self    = DW8_ARG(c, 0);
    uint32_t riid_va = DW8_ARG(c, 1);
    uint32_t ppv     = DW8_ARG(c, 2);
    if (!ppv) { DW8_RET_STDCALL(c, 3, DW8_E_POINTER); return; }

    uint32_t kind = 0, idx = 0, gen = 0;
    dw8_guid_t riid;
    dw8_read_guid(riid_va, &riid);
    if (dw8_guid_eq(&riid, &kIID_IFileSourceFilter) &&
        decode_obj_tag(self, &kind, &idx, &gen) &&
        idx < DW8_MAX_DSHOW_SOURCES) {
        pthread_mutex_lock(&g_dshow_lock);
        if (g_sources[idx].used && g_sources[idx].gen == gen) {
            g_sources[idx].ref_cnt++;
        }
        pthread_mutex_unlock(&g_dshow_lock);
        wr32(ppv, alloc_dshow_obj(get_fsf_vtbl(), DSHOW_OBJ_FSF, idx, gen));
    } else {
        dshow_obj_addref_va(self);
        wr32(ppv, self);
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

/* IBaseFilter::FindPin (11): (this, Id, ppPin) */
static void wmasf_FindPin(CPU *c) {
    uint32_t self  = DW8_ARG(c, 0);
    uint32_t ppPin = DW8_ARG(c, 2);
    uint32_t kind = 0, idx = 0, gen = 0;
    if (ppPin) {
        if (decode_obj_tag(self, &kind, &idx, &gen) && idx < DW8_MAX_DSHOW_SOURCES) {
            pthread_mutex_lock(&g_dshow_lock);
            if (g_sources[idx].used && g_sources[idx].gen == gen) {
                g_sources[idx].ref_cnt++;
            }
            pthread_mutex_unlock(&g_dshow_lock);
            wr32(ppPin, alloc_dshow_obj(get_pin_vtbl(), DSHOW_OBJ_PIN, idx, gen));
        } else {
            wr32(ppPin, alloc_dshow_obj(get_pin_vtbl(), DSHOW_OBJ_PIN, 0u, 0u));
        }
    }
    DW8_RET_STDCALL(c, 3, DW8_S_OK);
}

uint32_t dw8_dshow_create_wmasf_reader(const dw8_guid_t *riid) {
    (void)riid;
    if (!g_vtbl_wmasf) {
        static const dw8_shim_fn fns[15] = {
            wmasf_QueryInterface, ds_addref, ds_release,
            ds_asf_2,       /* 3  GetClassID(2) */
            ds_asf_1,       /* 4  Stop(1) */
            ds_asf_1,       /* 5  Pause(1) */
            ds_asf_3,       /* 6  Run(this, tStart_lo, tStart_hi) */
            ds_asf_3,       /* 7  GetState(3) */
            ds_asf_2,       /* 8  SetSyncSource(2) */
            ds_asf_2,       /* 9  GetSyncSource(2) */
            ds_asf_2,       /* 10 EnumPins(2) */
            wmasf_FindPin,  /* 11 FindPin(3) */
            ds_asf_2,       /* 12 QueryFilterInfo(2) */
            ds_asf_3,       /* 13 JoinFilterGraph(3) */
            ds_asf_2,       /* 14 QueryVendorInfo(2) */
        };
        g_vtbl_wmasf = dw8_com_build_vtable("WMAsfReader", NULL, fns, 15);
    }

    uint32_t slot = DW8_MAX_DSHOW_SOURCES;
    uint32_t gen = 0;
    pthread_mutex_lock(&g_dshow_lock);
    for (uint32_t i = 0; i < DW8_MAX_DSHOW_SOURCES; ++i) {
        if (!g_sources[i].used) {
            uint32_t prev_gen = g_sources[i].gen + 1u;
            if (prev_gen == 0u) prev_gen = 1u;
            memset(&g_sources[i], 0, sizeof(g_sources[i]));
            g_sources[i].used    = 1;
            g_sources[i].gen     = prev_gen;
            g_sources[i].ref_cnt = 1u;
            slot = i;
            gen  = prev_gen;
            break;
        }
    }
    pthread_mutex_unlock(&g_dshow_lock);

    if (slot >= DW8_MAX_DSHOW_SOURCES) {
        fprintf(stderr, "[dshow] Source table full (max %u)\n", DW8_MAX_DSHOW_SOURCES);
        return 0u;
    }
    uint32_t obj = alloc_dshow_obj(g_vtbl_wmasf, DSHOW_OBJ_WMASF, slot, gen);
    fprintf(stderr, "[dshow] Created WMAsfReader 0x%08X (slot=%u)\n", obj, slot);
    return obj;
}

void dw8_dshow_set_paused(int paused) {
    int p = paused ? 1 : 0;
    __atomic_store_n(&g_dshow_app_paused, p, __ATOMIC_RELEASE);

    dshow_graph_t *active[DW8_MAX_DSHOW_GRAPHS];
    uint32_t count = 0u;
    pthread_mutex_lock(&g_dshow_lock);
    for (uint32_t i = 0; i < DW8_MAX_DSHOW_GRAPHS; ++i) {
        if (g_graphs[i].used && g_graphs[i].ref_cnt > 0u) {
            active[count++] = &g_graphs[i];
        }
    }
    pthread_mutex_unlock(&g_dshow_lock);

    for (uint32_t i = 0; i < count; ++i) {
        dshow_graph_t *g = active[i];
        pthread_mutex_lock(&g->lock);
        if (p) {
            if (!g->app_paused) {
                if (g->state == 2u) {
                    g->base_pos_100ns = graph_current_pos_100ns_locked(g);
                }
                g->app_paused = 1;
                pthread_cond_broadcast(&g->cond);
            }
        } else {
            if (g->app_paused) {
                g->app_paused = 0;
                graph_reset_clock_anchor_locked(g);
                pthread_cond_broadcast(&g->cond);
            }
        }
#ifdef DW8_ENABLE_FAUDIO
        dw8_faudio_stream_t *ast = g->audio_stream;
        uint32_t st = g->state;
#endif
        pthread_mutex_unlock(&g->lock);
#ifdef DW8_ENABLE_FAUDIO
        if (ast) {
            dw8_faudio_stream_set_paused(ast, (p || st != 2u) ? 1 : 0);
        }
#endif
    }
}

int dw8_dshow_is_playing(void) {
    int playing = 0;
    pthread_mutex_lock(&g_dshow_lock);
    for (uint32_t i = 0; i < DW8_MAX_DSHOW_GRAPHS; ++i) {
        if (g_graphs[i].used &&
            __atomic_load_n(&g_graphs[i].state, __ATOMIC_RELAXED) == 2u &&
            !__atomic_load_n(&g_graphs[i].app_paused, __ATOMIC_RELAXED)) {
            playing = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_dshow_lock);
    return playing;
}

void dw8_dshow_shutdown(void) {
#ifdef DW8_ENABLE_FAUDIO
    dw8_faudio_register_pause_cb(NULL);
#endif
    __atomic_store_n(&g_dshow_app_paused, 0, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < DW8_MAX_DSHOW_GRAPHS; ++i) {
        pthread_mutex_lock(&g_dshow_lock);
        int active = g_graphs[i].used;
        if (active) {
            g_graphs[i].used = 0;
            g_graphs[i].gen++;
        }
        pthread_mutex_unlock(&g_dshow_lock);
        if (active) {
            graph_teardown(&g_graphs[i]);
            pthread_mutex_destroy(&g_graphs[i].lock);
            pthread_cond_destroy(&g_graphs[i].cond);
            pthread_mutex_destroy(&g_graphs[i].decode_lock);
        }
        g_graphs[i].amt_guest_va = 0u;
    }

    pthread_mutex_lock(&g_dshow_lock);
    for (uint32_t i = 0; i < DW8_MAX_DSHOW_SOURCES; ++i) {
        g_sources[i].used = 0;
        g_sources[i].gen++;
        g_sources[i].ref_cnt = 0;
        g_sources[i].raw_path[0] = '\0';
        g_sources[i].resolved_path[0] = '\0';
    }
    g_vtbl_graph   = 0u;
    g_vtbl_mctrl   = 0u;
    g_vtbl_mevent  = 0u;
    g_vtbl_mseek   = 0u;
    g_vtbl_audio   = 0u;
    g_vtbl_wmasf   = 0u;
    g_vtbl_fsf     = 0u;
    g_vtbl_pin     = 0u;
    g_dshow_free_count = 0u;
    memset(g_dshow_freelist, 0, sizeof(g_dshow_freelist));
    pthread_mutex_unlock(&g_dshow_lock);
}
