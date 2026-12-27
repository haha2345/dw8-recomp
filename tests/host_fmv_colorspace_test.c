/*
 * tests/host_fmv_colorspace_test.c
 *
 * Host verification suite for M2.9 (WP-B8 | P1-23, D-15, NEW-B13).
 * Linked against build/ffmpeg_x64 static libs and runtime/video/dshow_shim.c.
 *
 * Covers:
 *   1. sws_setColorspaceDetails via dw8_dshow_configure_sws_colorspace() under
 *      DW8_FMV_COLORSPACE = auto | 601 | 709 on synthetic BT.601 and BT.709 SMPTE
 *      75% color bars -> dumps P6 PPM frames for eval_delta_e2000.py verification
 *      (correct matrix ΔE2000 < 2.0; mismatched matrix ΔE2000 > 2.0).
 *   2. Real HD movie H*.bin decode from ~/workspace/DW8_Canonical/RES/H*.bin
 *      proving real HD frames decode cleanly through FFmpeg + sws_setColorspaceDetails.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

extern int dw8_dshow_resolve_fmv_colorspace(int src_colorspace, const char *env_override);
extern int dw8_dshow_configure_sws_colorspace(struct SwsContext *sws, int src_colorspace,
                                              int src_color_range, const char *env_override);

typedef struct { uint8_t r, g, b; } rgb_t;

static const rgb_t kBars[8] = {
    { 191, 191, 191 }, /* 75% White */
    { 191, 191,   0 }, /* Yellow */
    {   0, 191, 191 }, /* Cyan */
    {   0, 191,   0 }, /* Green */
    { 191,   0, 191 }, /* Magenta */
    { 191,   0,   0 }, /* Red */
    {   0,   0, 191 }, /* Blue */
    {  16,  16,  16 }, /* Black */
};

static uint8_t clamp_u8(double v) {
    if (v < 0.0) return 0u;
    if (v > 255.0) return 255u;
    return (uint8_t)llround(v);
}

static void encode_yuv420p_bars(AVFrame *f, double kr, double kb) {
    double kg = 1.0 - kr - kb;
    int w = f->width;
    int h = f->height;
    int bar_w = w / 8;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int bi = x / bar_w;
            if (bi > 7) bi = 7;
            double rf = kBars[bi].r / 255.0;
            double gf = kBars[bi].g / 255.0;
            double bf = kBars[bi].b / 255.0;
            double yy = kr * rf + kg * gf + kb * bf;
            /* Limited range TV Y: [16, 235] */
            f->data[0][y * f->linesize[0] + x] = clamp_u8(16.0 + 219.0 * yy);
        }
    }
    for (int y = 0; y < h / 2; ++y) {
        for (int x = 0; x < w / 2; ++x) {
            int bi = (x * 2) / bar_w;
            if (bi > 7) bi = 7;
            double rf = kBars[bi].r / 255.0;
            double gf = kBars[bi].g / 255.0;
            double bf = kBars[bi].b / 255.0;
            double yy = kr * rf + kg * gf + kb * bf;
            double cb = (bf - yy) / (2.0 * (1.0 - kb));
            double cr = (rf - yy) / (2.0 * (1.0 - kr));
            /* Limited range TV Cb/Cr: [16, 240] */
            f->data[1][y * f->linesize[1] + x] = clamp_u8(128.0 + 224.0 * cb);
            f->data[2][y * f->linesize[2] + x] = clamp_u8(128.0 + 224.0 * cr);
        }
    }
}

static void write_ppm_rgb_from_bgra(const char *path, const uint8_t *bgra, int w, int h, int stride) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    fprintf(fp, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; ++y) {
        const uint8_t *row = bgra + y * stride;
        for (int x = 0; x < w; ++x) {
            uint8_t rgb[3] = { row[x * 4 + 2], row[x * 4 + 1], row[x * 4 + 0] };
            assert(fwrite(rgb, 1, 3, fp) == 3);
        }
    }
    fclose(fp);
}

static void write_ppm_ref_bars(const char *path, int w, int h) {
    int bar_w = w / 8;
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    fprintf(fp, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int bi = x / bar_w;
            if (bi > 7) bi = 7;
            uint8_t rgb[3] = { kBars[bi].r, kBars[bi].g, kBars[bi].b };
            assert(fwrite(rgb, 1, 3, fp) == 3);
        }
    }
    fclose(fp);
}

static void convert_and_dump(const char *out_ppm, AVFrame *src, const char *mode_env) {
    int w = src->width;
    int h = src->height;
    struct SwsContext *sws = sws_getContext(w, h, (enum AVPixelFormat)src->format,
                                            w, h, AV_PIX_FMT_BGRA,
                                            SWS_POINT, NULL, NULL, NULL);
    assert(sws != NULL);
    int rc = dw8_dshow_configure_sws_colorspace(sws, src->colorspace, src->color_range, mode_env);
    assert(rc >= 0);

    int stride = w * 4;
    uint8_t *bgra = (uint8_t *)calloc((size_t)stride * (size_t)h, 1);
    assert(bgra != NULL);
    uint8_t *dst_planes[4] = { bgra, NULL, NULL, NULL };
    int dst_lines[4] = { stride, 0, 0, 0 };
    int out_h = sws_scale(sws, (const uint8_t *const *)src->data, src->linesize, 0, h,
                          dst_planes, dst_lines);
    assert(out_h == h);
    write_ppm_rgb_from_bgra(out_ppm, bgra, w, h, stride);
    free(bgra);
    sws_freeContext(sws);
}

static void test_colorspace_bars(const char *out_dir) {
    /* Policy assertions (D-15): auto honors explicit 709/601, falls back to 601 when unspecified */
    assert(dw8_dshow_resolve_fmv_colorspace(AVCOL_SPC_BT709, "auto") == SWS_CS_ITU709);
    assert(dw8_dshow_resolve_fmv_colorspace(AVCOL_SPC_SMPTE170M, "auto") == SWS_CS_ITU601);
    assert(dw8_dshow_resolve_fmv_colorspace(AVCOL_SPC_BT470BG, "auto") == SWS_CS_ITU601);
    assert(dw8_dshow_resolve_fmv_colorspace(AVCOL_SPC_UNSPECIFIED, "auto") == SWS_CS_ITU601);
    assert(dw8_dshow_resolve_fmv_colorspace(AVCOL_SPC_UNSPECIFIED, "") == SWS_CS_ITU601);
    assert(dw8_dshow_resolve_fmv_colorspace(AVCOL_SPC_BT709, "601") == SWS_CS_ITU601);
    assert(dw8_dshow_resolve_fmv_colorspace(AVCOL_SPC_SMPTE170M, "709") == SWS_CS_ITU709);

    const int w = 64, h = 16;
    AVFrame *f601 = av_frame_alloc();
    AVFrame *f709 = av_frame_alloc();
    AVFrame *funsp = av_frame_alloc();
    assert(f601 && f709 && funsp);
    f601->format = f709->format = funsp->format = AV_PIX_FMT_YUV420P;
    f601->width  = f709->width  = funsp->width  = w;
    f601->height = f709->height = funsp->height = h;
    assert(av_frame_get_buffer(f601, 32) == 0);
    assert(av_frame_get_buffer(f709, 32) == 0);
    assert(av_frame_get_buffer(funsp, 32) == 0);

    encode_yuv420p_bars(f601, 0.2990, 0.1140);
    f601->colorspace = AVCOL_SPC_SMPTE170M;
    f601->color_range = AVCOL_RANGE_MPEG;

    encode_yuv420p_bars(f709, 0.2126, 0.0722);
    f709->colorspace = AVCOL_SPC_BT709;
    f709->color_range = AVCOL_RANGE_MPEG;

    encode_yuv420p_bars(funsp, 0.2990, 0.1140);
    funsp->colorspace = AVCOL_SPC_UNSPECIFIED;
    funsp->color_range = AVCOL_RANGE_MPEG;

    char p[512];
    snprintf(p, sizeof(p), "%s/ref_bars.ppm", out_dir);
    write_ppm_ref_bars(p, w, h);

    snprintf(p, sizeof(p), "%s/bars_601_auto.ppm", out_dir);
    convert_and_dump(p, f601, "auto");
    snprintf(p, sizeof(p), "%s/bars_601_601.ppm", out_dir);
    convert_and_dump(p, f601, "601");
    snprintf(p, sizeof(p), "%s/bars_601_mismatch_709.ppm", out_dir);
    convert_and_dump(p, f601, "709");

    snprintf(p, sizeof(p), "%s/bars_709_auto.ppm", out_dir);
    convert_and_dump(p, f709, "auto");
    snprintf(p, sizeof(p), "%s/bars_709_709.ppm", out_dir);
    convert_and_dump(p, f709, "709");
    snprintf(p, sizeof(p), "%s/bars_709_mismatch_601.ppm", out_dir);
    convert_and_dump(p, f709, "601");

    snprintf(p, sizeof(p), "%s/bars_unspec_auto.ppm", out_dir);
    convert_and_dump(p, funsp, "auto");

    av_frame_free(&f601);
    av_frame_free(&f709);
    av_frame_free(&funsp);
    fprintf(stderr, "[host_fmv_colorspace_test] PASS color-bar PPM dump -> %s\n", out_dir);
}

static void test_real_h_bin_decode(const char *movie_path) {
    AVFormatContext *fmt = NULL;
    int rc = avformat_open_input(&fmt, movie_path, NULL, NULL);
    assert(rc == 0 && fmt != NULL);
    assert(avformat_find_stream_info(fmt, NULL) >= 0);

    int v_idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    assert(v_idx >= 0);
    AVStream *vst = fmt->streams[v_idx];
    const AVCodec *codec = avcodec_find_decoder(vst->codecpar->codec_id);
    assert(codec != NULL);

    AVCodecContext *dec = avcodec_alloc_context3(codec);
    assert(dec != NULL);
    assert(avcodec_parameters_to_context(dec, vst->codecpar) >= 0);
    assert(avcodec_open2(dec, codec, NULL) >= 0);

    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    assert(pkt && frame);

    int decoded_frames = 0;
    uint32_t non_black_pixels = 0u;
    int out_w = 0, out_h = 0;
    struct SwsContext *sws = NULL;
    uint8_t *bgra = NULL;
    int cs_used = -1;

    while (decoded_frames < 5 && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == v_idx) {
            if (avcodec_send_packet(dec, pkt) == 0) {
                while (decoded_frames < 5 && avcodec_receive_frame(dec, frame) == 0) {
                    if (!sws) {
                        out_w = frame->width;
                        out_h = frame->height;
                        assert(out_w >= 640 && out_h >= 360);
                        sws = sws_getContext(out_w, out_h, (enum AVPixelFormat)frame->format,
                                             out_w, out_h, AV_PIX_FMT_BGRA,
                                             SWS_BILINEAR, NULL, NULL, NULL);
                        assert(sws != NULL);
                        cs_used = dw8_dshow_resolve_fmv_colorspace(frame->colorspace, "auto");
                        assert(dw8_dshow_configure_sws_colorspace(sws, frame->colorspace,
                                                                  frame->color_range, "auto") >= 0);
                        bgra = (uint8_t *)malloc((size_t)out_w * 4u * (size_t)out_h);
                        assert(bgra != NULL);
                    }
                    uint8_t *dst[4] = { bgra, NULL, NULL, NULL };
                    int lines[4] = { out_w * 4, 0, 0, 0 };
                    int sh = sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize,
                                       0, out_h, dst, lines);
                    assert(sh == out_h);
                    uint32_t nb = 0u;
                    int total = out_w * out_h;
                    for (int i = 0; i < total; ++i) {
                        if (bgra[i * 4 + 0] || bgra[i * 4 + 1] || bgra[i * 4 + 2]) nb++;
                    }
                    if (nb > non_black_pixels) non_black_pixels = nb;
                    decoded_frames++;
                }
            }
        }
        av_packet_unref(pkt);
    }

    assert(decoded_frames >= 3);
    assert(out_w >= 1280 && out_h >= 720);
    fprintf(stdout,
            "{\"movie\":\"%s\",\"width\":%d,\"height\":%d,\"decoded_frames\":%d,"
            "\"sws_cs_id\":%d,\"max_non_black_pixels\":%u,\"codec\":\"%s\",\"stream_colorspace\":%d}\n",
            movie_path, out_w, out_h, decoded_frames, cs_used,
            non_black_pixels, codec->name, (int)dec->colorspace);

    free(bgra);
    if (sws) sws_freeContext(sws);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
}

int main(int argc, char **argv) {
    const char *out_dir = (argc >= 2) ? argv[1] : "/tmp/dw8_fmv_cs_test";
    const char *movie = (argc >= 3) ? argv[2] : NULL;
    test_colorspace_bars(out_dir);
    if (movie && movie[0] != '\0') {
        test_real_h_bin_decode(movie);
    }
    fprintf(stderr, "[host_fmv_colorspace_test] ALL TESTS PASSED\n");
    return 0;
}
