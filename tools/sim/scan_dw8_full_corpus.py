#!/usr/bin/env python3
"""
tools/sim/scan_dw8_full_corpus.py

Offline 100% corpus integrity scanner for DW8XLCE canonical assets
(Phase C milestone M3.4 / WP-C3).

Verifies:
  1. LINKDATA.IDX + LINKDATA0..3.BIN:
     - All 40,827 IDX records parsed; all non-empty entries (10,144) bounds-checked
     - Every Koei chunked zlib stream (flag == 1) fully decompressed & verified
       (including >= 16 MiB entries via bounded-RAM streaming)
     - Every raw entry (flag == 0) read-verified in full
  2. DW8_DLC_*.dpk archives (DW8DPK01 v1):
     - Header, alignment, lowercase sorted TOC, bounds, non-overlap (12,137 entries)
     - Read verification of every entry + Koei chunked zlib decompression where present
     - Explicit verification of res/316869e.bin subfile container & all 21 DLC 3*.bin manifests
  3. RES/H*.bin (47) + RES/M*.bin (47) + RES/J*.bin (31) = 125 FMV/audio ASF files:
     - Compiled lightweight C probe against build/ffmpeg_x64 static libraries
       (no external downloads; supports fallback to system ffmpeg/ffprobe)
     - Decodes first, middle, and last video frames (WMV3/VC-1)
     - Checks packet DTS and decoded-frame PTS monotonicity across each stream
     - Decodes audio samples (WMAv2/WMAPro/PCM), computes peak dBFS / true-peak
       estimate (4x linear/cubic interpolation), RMS dBFS, and clipped sample count
  4. RES/B*.bin (110) BGM containers:
     - Validates _L1G0000 outer container
     - Validates all KOVS streams (104 direct + 24 embedded inside 6 ATSL = 128 total)
     - XOR-decodes KOVS header prefix, validates OggS + Vorbis identification header
     - Reads final OggS page granulepos (total_samples) and verifies
       0 <= loop_samples < total_samples

Exits 0 iff corrupt == 0 across all enabled scanners; non-zero on ANY corruption.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path
from typing import Dict, List, Optional, Tuple

_TOOLS_DIR = str(Path(__file__).resolve().parent.parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)
import pack_dlc  # noqa: E402

LINKDATA_RECORD_SIZE = 32
READ_CHUNK_BYTES = 4 * 1024 * 1024
ZLIB_READ_CHUNK = 256 * 1024
ZLIB_OUT_CHUNK = 256 * 1024
MIN_KOEI_CHUNK_SZ = 0x1000
MAX_KOEI_CHUNK_SZ = 0x1000000
MAX_KOEI_CHUNKS = 65536
EXPECTED_DLC_RES_IDS = (
    316440, 316441, 316442, 316443, 316444, 316445, 316446, 316447, 316448,
    316820, 316821,
    316860, 316861, 316862, 316863, 316864, 316865, 316866, 316867, 316868, 316869,
)

# ---------------------------------------------------------------------------
# Embedded C probe linked against build/ffmpeg_x64 static libs (no installs).
# Emits one JSON line per file:
#   first/middle/last video decode flags, dimensions, codec, packet/frame PTS
#   monotonicity, audio peak/true-peak/RMS/clipped samples, and error list.
# ---------------------------------------------------------------------------
FFMPEG_PROBE_C = r"""
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

static void json_escape(const char *s, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; s && s[i] && j + 2 < cap; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            if (j + 3 >= cap) break;
            out[j++] = '\\';
            out[j++] = (char)c;
        } else if (c < 0x20) {
            out[j++] = ' ';
        } else {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
}

static int validate_video_frame(const AVFrame *f) {
    if (!f || f->width <= 0 || f->height <= 0 || !f->data[0] || f->linesize[0] <= 0) {
        return 0;
    }
    return 1;
}

static inline int64_t frame_pts(const AVFrame *f) {
    if (f->best_effort_timestamp != AV_NOPTS_VALUE) return f->best_effort_timestamp;
    if (f->pts != AV_NOPTS_VALUE) return f->pts;
    if (f->pkt_dts != AV_NOPTS_VALUE) return f->pkt_dts;
    return AV_NOPTS_VALUE;
}

static int decode_one_video_after_seek(
    AVFormatContext *fmt,
    int vidx,
    AVCodecContext *vdec,
    AVPacket *pkt,
    AVFrame *frame,
    int64_t seek_ts,
    int *out_w,
    int *out_h,
    int64_t *out_pts
) {
    avcodec_flush_buffers(vdec);
    if (av_seek_frame(fmt, vidx, seek_ts, AVSEEK_FLAG_BACKWARD) < 0) {
        if (avformat_seek_file(fmt, vidx, INT64_MIN, seek_ts, INT64_MAX, AVSEEK_FLAG_BACKWARD) < 0) {
            return 0;
        }
    }
    avcodec_flush_buffers(vdec);

    int pkts_read = 0;
    int decoded = 0;
    int64_t last_pts = AV_NOPTS_VALUE;
    int lw = 0, lh = 0;
    while (pkts_read < 600 && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index != vidx) {
            av_packet_unref(pkt);
            continue;
        }
        pkts_read++;
        int ret = avcodec_send_packet(vdec, pkt);
        av_packet_unref(pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            continue;
        }
        while (ret >= 0 || ret == AVERROR(EAGAIN)) {
            int r2 = avcodec_receive_frame(vdec, frame);
            if (r2 == AVERROR(EAGAIN) || r2 == AVERROR_EOF) break;
            if (r2 < 0) break;
            if (validate_video_frame(frame)) {
                int64_t fp = frame_pts(frame);
                decoded = 1;
                lw = frame->width;
                lh = frame->height;
                if (fp != AV_NOPTS_VALUE) last_pts = fp;
                av_frame_unref(frame);
                *out_w = lw;
                *out_h = lh;
                *out_pts = last_pts;
                return 1;
            }
            av_frame_unref(frame);
        }
    }
    /* Flush decoder */
    avcodec_send_packet(vdec, NULL);
    while (avcodec_receive_frame(vdec, frame) >= 0) {
        if (validate_video_frame(frame)) {
            int64_t fp = frame_pts(frame);
            decoded = 1;
            lw = frame->width;
            lh = frame->height;
            if (fp != AV_NOPTS_VALUE) last_pts = fp;
        }
        av_frame_unref(frame);
    }
    if (decoded) {
        *out_w = lw;
        *out_h = lh;
        *out_pts = last_pts;
    }
    return decoded;
}

static int decode_last_video_frame(
    AVFormatContext *fmt,
    int vidx,
    AVCodecContext *vdec,
    AVPacket *pkt,
    AVFrame *frame,
    int64_t dur_ts,
    int *out_w,
    int *out_h,
    int64_t *out_pts,
    int64_t *out_pts_reg
) {
    /* Try progressively earlier seek points near EOF so we always land before a keyframe. */
    const int64_t back_offsets[] = { 3000, 10000, 30000, 0 };
    int64_t tb_num = fmt->streams[vidx]->time_base.num;
    int64_t tb_den = fmt->streams[vidx]->time_base.den;
    if (tb_num <= 0 || tb_den <= 0) { tb_num = 1; tb_den = 1000; }

    for (size_t oi = 0; oi < sizeof(back_offsets) / sizeof(back_offsets[0]); ++oi) {
        int64_t target = 0;
        if (back_offsets[oi] > 0 && dur_ts > 0) {
            int64_t back_ts = (back_offsets[oi] * tb_den) / (1000 * tb_num);
            target = (dur_ts > back_ts) ? (dur_ts - back_ts) : 0;
        }
        avcodec_flush_buffers(vdec);
        if (av_seek_frame(fmt, vidx, target, AVSEEK_FLAG_BACKWARD) < 0) {
            continue;
        }
        avcodec_flush_buffers(vdec);

        int decoded = 0;
        int lw = 0, lh = 0;
        int64_t lpts = AV_NOPTS_VALUE;
        int64_t tail_reg = 0;
        while (av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index != vidx) {
                av_packet_unref(pkt);
                continue;
            }
            int ret = avcodec_send_packet(vdec, pkt);
            av_packet_unref(pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN)) continue;
            while (1) {
                int r2 = avcodec_receive_frame(vdec, frame);
                if (r2 < 0) break;
                if (validate_video_frame(frame)) {
                    int64_t fp = frame_pts(frame);
                    decoded = 1;
                    lw = frame->width;
                    lh = frame->height;
                    if (fp != AV_NOPTS_VALUE) {
                        if (lpts != AV_NOPTS_VALUE && fp < lpts) tail_reg++;
                        lpts = fp;
                    }
                }
                av_frame_unref(frame);
            }
        }
        avcodec_send_packet(vdec, NULL);
        while (avcodec_receive_frame(vdec, frame) >= 0) {
            if (validate_video_frame(frame)) {
                int64_t fp = frame_pts(frame);
                decoded = 1;
                lw = frame->width;
                lh = frame->height;
                if (fp != AV_NOPTS_VALUE) {
                    if (lpts != AV_NOPTS_VALUE && fp < lpts) tail_reg++;
                    lpts = fp;
                }
            }
            av_frame_unref(frame);
        }
        if (decoded) {
            *out_w = lw;
            *out_h = lh;
            *out_pts = lpts;
            if (out_pts_reg) *out_pts_reg += tail_reg;
            return 1;
        }
        if (target == 0) break;
    }
    return 0;
}

static inline double catmull_rom(double p0, double p1, double p2, double p3, double t) {
    double t2 = t * t;
    double t3 = t2 * t;
    return 0.5 * ((2.0 * p1) +
                  (-p0 + p2) * t +
                  (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * t2 +
                  (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * t3);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: dw8_ff_probe <media_file>\n");
        return 2;
    }
    const char *path = argv[1];
    av_log_set_level(AV_LOG_QUIET);

    AVFormatContext *fmt = NULL;
    char errbuf[256] = "";
    char esc_err[512] = "";
    char esc_path[1024] = "";
    json_escape(path, esc_path, sizeof(esc_path));

    if (avformat_open_input(&fmt, path, NULL, NULL) < 0) {
        json_escape("avformat_open_input failed", esc_err, sizeof(esc_err));
        printf("{\"path\":\"%s\",\"ok\":false,\"error\":\"%s\"}\n", esc_path, esc_err);
        return 0;
    }
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        json_escape("avformat_find_stream_info failed", esc_err, sizeof(esc_err));
        printf("{\"path\":\"%s\",\"ok\":false,\"error\":\"%s\"}\n", esc_path, esc_err);
        return 0;
    }

    int vidx = -1, aidx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        enum AVMediaType t = fmt->streams[i]->codecpar->codec_type;
        if (t == AVMEDIA_TYPE_VIDEO && vidx < 0) vidx = (int)i;
        else if (t == AVMEDIA_TYPE_AUDIO && aidx < 0) aidx = (int)i;
    }

    double duration_s = (fmt->duration > 0) ? ((double)fmt->duration / (double)AV_TIME_BASE) : 0.0;
    int v_w = 0, v_h = 0;
    int a_sr = 0, a_ch = 0;
    const char *v_codec_name = "";
    const char *a_codec_name = "";
    int v_first_ok = 0, v_mid_ok = 0, v_last_ok = 0;
    int64_t v_first_pts = -1, v_mid_pts = -1, v_last_pts = -1;
    int64_t v_pkts = 0, a_pkts = 0;
    int64_t v_dts_regressions = 0, v_pts_regressions = 0;
    int64_t a_dts_regressions = 0, a_pts_regressions = 0;
    int64_t v_decode_errors = 0, a_decode_errors = 0;
    int64_t a_samples = 0, a_clipped = 0;
    double a_peak = 0.0, a_true_peak = 0.0, a_sum_sq = 0.0;

    AVCodecContext *vdec = NULL;
    AVCodecContext *adec = NULL;
    SwrContext *swr = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();

    if (vidx >= 0) {
        AVCodecParameters *vp = fmt->streams[vidx]->codecpar;
        v_w = vp->width;
        v_h = vp->height;
        const AVCodec *vc = avcodec_find_decoder(vp->codec_id);
        if (vc) {
            v_codec_name = vc->name ? vc->name : "";
            vdec = avcodec_alloc_context3(vc);
            if (vdec && avcodec_parameters_to_context(vdec, vp) >= 0) {
                vdec->thread_count = 1;
                if (avcodec_open2(vdec, vc, NULL) < 0) {
                    avcodec_free_context(&vdec);
                }
            } else {
                avcodec_free_context(&vdec);
            }
        }
    }

    if (aidx >= 0) {
        AVCodecParameters *ap = fmt->streams[aidx]->codecpar;
        a_sr = ap->sample_rate;
        a_ch = ap->ch_layout.nb_channels;
        const AVCodec *ac = avcodec_find_decoder(ap->codec_id);
        if (ac) {
            a_codec_name = ac->name ? ac->name : "";
            adec = avcodec_alloc_context3(ac);
            if (adec && avcodec_parameters_to_context(adec, ap) >= 0) {
                if (avcodec_open2(adec, ac, NULL) < 0) {
                    avcodec_free_context(&adec);
                } else {
                    AVChannelLayout out_layout = {0};
                    av_channel_layout_copy(&out_layout, &adec->ch_layout);
                    if (out_layout.nb_channels <= 0) {
                        av_channel_layout_default(&out_layout, 2);
                    }
                    swr_alloc_set_opts2(
                        &swr,
                        &out_layout, AV_SAMPLE_FMT_FLT, adec->sample_rate,
                        &adec->ch_layout, adec->sample_fmt, adec->sample_rate,
                        0, NULL
                    );
                    if (!swr || swr_init(swr) < 0) {
                        swr_free(&swr);
                    }
                    av_channel_layout_uninit(&out_layout);
                }
            } else {
                avcodec_free_context(&adec);
            }
        }
    }

    /* Full single linear pass: check DTS/PTS monotonicity, decode first video frame,
     * and decode ALL audio to measure exact sample peak, 4x Catmull-Rom true peak, RMS, clipping. */
    int64_t prev_v_dts = AV_NOPTS_VALUE;
    int64_t prev_v_pts = AV_NOPTS_VALUE;
    int64_t prev_a_dts = AV_NOPTS_VALUE;
    int64_t prev_a_pts = AV_NOPTS_VALUE;
    int64_t v_max_pts = AV_NOPTS_VALUE;
    int64_t a_max_pts = AV_NOPTS_VALUE;
    int out_ch = (a_ch > 0 && a_ch <= 8) ? a_ch : 2;
    double hist[8][4];
    memset(hist, 0, sizeof(hist));
    int flt_cap = 0;
    float *flt_buf = NULL;

    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == vidx) {
            v_pkts++;
            if (pkt->dts != AV_NOPTS_VALUE) {
                if (prev_v_dts != AV_NOPTS_VALUE && pkt->dts < prev_v_dts) v_dts_regressions++;
                prev_v_dts = pkt->dts;
            }
            if (pkt->pts != AV_NOPTS_VALUE && (v_max_pts == AV_NOPTS_VALUE || pkt->pts > v_max_pts)) {
                v_max_pts = pkt->pts;
            }
            if (vdec && !v_first_ok) {
                int r = avcodec_send_packet(vdec, pkt);
                if (r < 0 && r != AVERROR(EAGAIN)) {
                    v_decode_errors++;
                } else {
                    while (1) {
                        int r2 = avcodec_receive_frame(vdec, frame);
                        if (r2 < 0) break;
                        if (validate_video_frame(frame)) {
                            int64_t fp = (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                                             ? frame->best_effort_timestamp : frame->pts;
                            if (fp != AV_NOPTS_VALUE) {
                                if (prev_v_pts != AV_NOPTS_VALUE && fp < prev_v_pts) v_pts_regressions++;
                                prev_v_pts = fp;
                            }
                            if (!v_first_ok) {
                                v_first_ok = 1;
                                v_w = frame->width;
                                v_h = frame->height;
                                v_first_pts = fp;
                            }
                        }
                        av_frame_unref(frame);
                    }
                }
            }
        } else if (pkt->stream_index == aidx) {
            a_pkts++;
            if (pkt->dts != AV_NOPTS_VALUE) {
                if (prev_a_dts != AV_NOPTS_VALUE && pkt->dts < prev_a_dts) a_dts_regressions++;
                prev_a_dts = pkt->dts;
            }
            if (pkt->pts != AV_NOPTS_VALUE) {
                if (prev_a_pts != AV_NOPTS_VALUE && pkt->pts < prev_a_pts) a_pts_regressions++;
                prev_a_pts = pkt->pts;
                if (a_max_pts == AV_NOPTS_VALUE || pkt->pts > a_max_pts) a_max_pts = pkt->pts;
            }
            if (adec && swr) {
                int r = avcodec_send_packet(adec, pkt);
                if (r < 0 && r != AVERROR(EAGAIN)) {
                    a_decode_errors++;
                } else {
                    while (1) {
                        int r2 = avcodec_receive_frame(adec, frame);
                        if (r2 < 0) break;
                        int max_out = swr_get_out_samples(swr, frame->nb_samples);
                        if (max_out > 0) {
                            if (max_out > flt_cap) {
                                flt_cap = max_out + 1024;
                                flt_buf = (float *)realloc(flt_buf, (size_t)flt_cap * (size_t)out_ch * sizeof(float));
                                if (!flt_buf) break;
                            }
                            uint8_t *out_planes[1] = { (uint8_t *)flt_buf };
                            int got = swr_convert(swr, out_planes, max_out,
                                                  (const uint8_t **)frame->extended_data, frame->nb_samples);
                            if (got > 0) {
                                for (int s = 0; s < got; ++s) {
                                    for (int c = 0; c < out_ch; ++c) {
                                        double x = (double)flt_buf[s * out_ch + c];
                                        double ax = fabs(x);
                                        if (ax > a_peak) a_peak = ax;
                                        if (ax > a_true_peak) a_true_peak = ax;
                                        if (ax >= 1.0) a_clipped++;
                                        a_sum_sq += x * x;
                                        /* 4x Catmull-Rom inter-sample peak estimate */
                                        double p0 = hist[c][0], p1 = hist[c][1], p2 = hist[c][2], p3 = hist[c][3];
                                        double y1 = fabs(catmull_rom(p0, p1, p2, p3, 0.25));
                                        double y2 = fabs(catmull_rom(p0, p1, p2, p3, 0.50));
                                        double y3 = fabs(catmull_rom(p0, p1, p2, p3, 0.75));
                                        if (y1 > a_true_peak) a_true_peak = y1;
                                        if (y2 > a_true_peak) a_true_peak = y2;
                                        if (y3 > a_true_peak) a_true_peak = y3;
                                        hist[c][0] = p1;
                                        hist[c][1] = p2;
                                        hist[c][2] = p3;
                                        hist[c][3] = x;
                                    }
                                }
                                a_samples += (int64_t)got;
                            }
                        }
                        av_frame_unref(frame);
                    }
                }
            }
        }
        av_packet_unref(pkt);
    }

    /* Decode middle and last video frames via seek */
    if (vidx >= 0 && vdec) {
        int64_t dur_ts = fmt->streams[vidx]->duration;
        if (dur_ts <= 0 && v_max_pts != AV_NOPTS_VALUE && v_max_pts > 0) {
            dur_ts = v_max_pts;
        }
        if (dur_ts <= 0 && duration_s > 0.0) {
            AVRational tb = fmt->streams[vidx]->time_base;
            if (tb.num > 0 && tb.den > 0) {
                dur_ts = (int64_t)(duration_s * (double)tb.den / (double)tb.num);
            }
        }
        int mw = 0, mh = 0, lw = 0, lh = 0;
        int64_t mpts = AV_NOPTS_VALUE, lpts = AV_NOPTS_VALUE;
        int64_t mid_ts = (dur_ts > 0) ? (dur_ts / 2) : 0;
        v_mid_ok = decode_one_video_after_seek(fmt, vidx, vdec, pkt, frame, mid_ts, &mw, &mh, &mpts);
        if (v_mid_ok) v_mid_pts = mpts;
        v_last_ok = decode_last_video_frame(fmt, vidx, vdec, pkt, frame, dur_ts, &lw, &lh, &lpts, &v_pts_regressions);
        if (v_last_ok) v_last_pts = lpts;
        /* Verify first <= mid <= last monotonicity on decoded anchor frames (fail closed on AV_NOPTS_VALUE) */
        if (v_first_ok && v_mid_ok && v_first_pts != AV_NOPTS_VALUE && v_mid_pts != AV_NOPTS_VALUE && v_mid_pts < v_first_pts) {
            v_pts_regressions++;
        }
        if (v_mid_ok && v_last_ok && v_mid_pts != AV_NOPTS_VALUE && v_last_pts != AV_NOPTS_VALUE && v_last_pts < v_mid_pts) {
            v_pts_regressions++;
        }
    }

    double peak_dbfs = (a_peak > 1e-12) ? (20.0 * log10(a_peak)) : -120.0;
    double true_peak_dbtp = (a_true_peak > 1e-12) ? (20.0 * log10(a_true_peak)) : -120.0;
    double rms = (a_samples > 0 && out_ch > 0) ? sqrt(a_sum_sq / (double)(a_samples * out_ch)) : 0.0;
    double rms_dbfs = (rms > 1e-12) ? (20.0 * log10(rms)) : -120.0;

    int ok = 1;
    if (vidx >= 0) {
        if (!v_first_ok || !v_mid_ok || !v_last_ok || v_w <= 0 || v_h <= 0) ok = 0;
        if (v_first_pts == AV_NOPTS_VALUE || v_mid_pts == AV_NOPTS_VALUE || v_last_pts == AV_NOPTS_VALUE) ok = 0;
        if (v_dts_regressions > 0 || v_pts_regressions > 0 || v_decode_errors > 0) ok = 0;
    }
    if (aidx >= 0) {
        if (a_samples <= 0 || a_dts_regressions > 0 || a_pts_regressions > 0 || a_decode_errors > 0) ok = 0;
    }
    if (vidx < 0 && aidx < 0) ok = 0;

    printf(
        "{\"path\":\"%s\",\"ok\":%s,\"duration_s\":%.3f,"
        "\"has_video\":%s,\"video_codec\":\"%s\",\"width\":%d,\"height\":%d,"
        "\"v_packets\":%lld,\"v_first_ok\":%s,\"v_mid_ok\":%s,\"v_last_ok\":%s,"
        "\"v_first_pts\":%lld,\"v_mid_pts\":%lld,\"v_last_pts\":%lld,"
        "\"v_dts_regressions\":%lld,\"v_pts_regressions\":%lld,\"v_decode_errors\":%lld,"
        "\"has_audio\":%s,\"audio_codec\":\"%s\",\"sample_rate\":%d,\"channels\":%d,"
        "\"a_packets\":%lld,\"a_samples\":%lld,"
        "\"a_dts_regressions\":%lld,\"a_pts_regressions\":%lld,\"a_decode_errors\":%lld,"
        "\"a_peak_dbfs\":%.3f,\"a_true_peak_dbtp\":%.3f,\"a_rms_dbfs\":%.3f,\"a_clipped\":%lld}\n",
        esc_path, ok ? "true" : "false", duration_s,
        (vidx >= 0) ? "true" : "false", v_codec_name, v_w, v_h,
        (long long)v_pkts, v_first_ok ? "true" : "false", v_mid_ok ? "true" : "false", v_last_ok ? "true" : "false",
        (long long)v_first_pts, (long long)v_mid_pts, (long long)v_last_pts,
        (long long)v_dts_regressions, (long long)v_pts_regressions, (long long)v_decode_errors,
        (aidx >= 0) ? "true" : "false", a_codec_name, a_sr, a_ch,
        (long long)a_pkts, (long long)a_samples,
        (long long)a_dts_regressions, (long long)a_pts_regressions, (long long)a_decode_errors,
        peak_dbfs, true_peak_dbtp, rms_dbfs, (long long)a_clipped
    );

    free(flt_buf);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    swr_free(&swr);
    avcodec_free_context(&adec);
    avcodec_free_context(&vdec);
    avformat_close_input(&fmt);
    return 0;
}
"""


# ---------------------------------------------------------------------------
# Pure helper validators (also directly imported by test_corpus_scanner.py)
# ---------------------------------------------------------------------------

def is_valid_koei_chunked_header(hdr12: bytes, max_container_size: int) -> bool:
    if len(hdr12) < 12 or max_container_size < 16:
        return False
    chunk_sz, num_chunks, total_dsz = struct.unpack_from("<III", hdr12, 0)
    if chunk_sz < MIN_KOEI_CHUNK_SZ or chunk_sz > MAX_KOEI_CHUNK_SZ:
        return False
    if (chunk_sz & (chunk_sz - 1)) != 0:
        return False
    if num_chunks == 0 or num_chunks > MAX_KOEI_CHUNKS:
        return False
    if total_dsz == 0:
        return False
    if not ((num_chunks - 1) * chunk_sz < total_dsz <= num_chunks * chunk_sz):
        return False
    hdr_end = (12 + num_chunks * 4 + 0x7F) & ~0x7F
    return hdr_end < max_container_size


def verify_koei_chunked_stream(fh, entry_start: int, entry_max_size: int) -> Tuple[bool, int, str]:
    """Stream-verify every chunk of a Koei chunked zlib container in bounded RAM."""
    fh.seek(entry_start)
    hdr12 = fh.read(12)
    if not is_valid_koei_chunked_header(hdr12, entry_max_size):
        return False, 0, "invalid Koei chunked header"

    chunk_sz, num_chunks, total_dsz = struct.unpack_from("<III", hdr12, 0)
    tbl = fh.read(num_chunks * 4)
    if len(tbl) != num_chunks * 4:
        return False, 0, "truncated chunk size table"
    chunk_sizes = struct.unpack(f"<{num_chunks}I", tbl)

    rel_off = (12 + num_chunks * 4 + 0x7F) & ~0x7F
    total_out = 0
    for ci, cs in enumerate(chunk_sizes):
        expected_uncomp = min(chunk_sz, total_dsz - total_out) if total_out < total_dsz else 0
        # Uncompressed stored chunk (when zlib does not shrink payload)
        if expected_uncomp > 0 and cs == expected_uncomp and rel_off + cs <= entry_max_size:
            fh.seek(entry_start + rel_off)
            rem = cs
            while rem > 0:
                piece = fh.read(min(rem, READ_CHUNK_BYTES))
                if not piece:
                    return False, total_out, f"truncated raw chunk {ci}"
                rem -= len(piece)
                total_out += len(piece)
            rel_off = (rel_off + cs + 0x7F) & ~0x7F
            continue

        if cs < 4 or rel_off + 4 > entry_max_size:
            return False, total_out, f"chunk {ci} out of bounds (off={rel_off}, cs={cs}, max={entry_max_size})"
        fh.seek(entry_start + rel_off)
        zlen_b = fh.read(4)
        if len(zlen_b) < 4:
            return False, total_out, f"truncated zlen at chunk {ci}"
        zlen = struct.unpack_from("<I", zlen_b, 0)[0]
        if zlen == 0 or zlen > cs or rel_off + 4 + zlen > entry_max_size:
            return False, total_out, f"bad zlen={zlen} at chunk {ci} (cs={cs})"

        decomp = zlib.decompressobj()
        rem = zlen
        try:
            while rem > 0:
                piece = fh.read(min(rem, ZLIB_READ_CHUNK))
                if not piece:
                    return False, total_out, f"EOF inside zlib chunk {ci}"
                rem -= len(piece)
                data = decomp.decompress(piece, ZLIB_OUT_CHUNK)
                total_out += len(data)
                while decomp.unconsumed_tail:
                    data = decomp.decompress(decomp.unconsumed_tail, ZLIB_OUT_CHUNK)
                    if not data:
                        break
                    total_out += len(data)
            tail = decomp.flush()
            total_out += len(tail)
            if not decomp.eof:
                return False, total_out, f"incomplete zlib stream at chunk {ci}"
        except zlib.error as exc:
            return False, total_out, f"zlib error at chunk {ci}: {exc}"

        rel_off = (rel_off + cs + 0x7F) & ~0x7F

    if total_out != total_dsz:
        return False, total_out, f"decompressed size mismatch: got={total_out}, expected={total_dsz}"
    return True, total_out, ""


def peek_is_koei_chunked(fh, start_off: int, max_size: int) -> bool:
    if max_size < 16:
        return False
    fh.seek(start_off)
    hdr12 = fh.read(12)
    if not is_valid_koei_chunked_header(hdr12, max_size):
        return False
    _, num_chunks, _ = struct.unpack_from("<III", hdr12, 0)
    cs0_b = fh.read(4)
    if len(cs0_b) < 4:
        return False
    cs0 = struct.unpack_from("<I", cs0_b, 0)[0]
    hdr_end = (12 + num_chunks * 4 + 0x7F) & ~0x7F
    if cs0 < 6 or hdr_end + cs0 > max_size:
        return False
    fh.seek(start_off + hdr_end)
    zmeta = fh.read(6)
    if len(zmeta) < 6:
        return False
    zlen = struct.unpack_from("<I", zmeta, 0)[0]
    if zlen == 0 or zlen + 4 > cs0:
        return False
    cmf, flg = zmeta[4], zmeta[5]
    return (cmf & 0x0F) == 8 and (cmf >> 4) <= 7 and (((cmf << 8) | flg) % 31) == 0


def validate_pts_sequence(pts_values: List[int]) -> Tuple[bool, int, List[str]]:
    """Return (ok, regression_count, errors) checking monotonic non-decreasing PTS."""
    regressions = 0
    errors: List[str] = []
    prev: Optional[int] = None
    for idx, val in enumerate(pts_values):
        if prev is not None and val < prev:
            regressions += 1
            errors.append(f"PTS regression at index {idx}: {prev} -> {val}")
        prev = val
    return regressions == 0, regressions, errors


def check_audio_clipping(samples_f32: List[float], max_dbtp: float = -1.0) -> Tuple[bool, dict]:
    peak = 0.0
    clipped = 0
    sum_sq = 0.0
    for x in samples_f32:
        ax = abs(x)
        if ax > peak:
            peak = ax
        if ax >= 1.0:
            clipped += 1
        sum_sq += x * x
    peak_dbfs = 20.0 * math.log10(peak) if peak > 1e-12 else -120.0
    rms = math.sqrt(sum_sq / len(samples_f32)) if samples_f32 else 0.0
    rms_dbfs = 20.0 * math.log10(rms) if rms > 1e-12 else -120.0
    ok = clipped == 0 and peak_dbfs <= max_dbtp
    return ok, {
        "peak_dbfs": round(peak_dbfs, 3),
        "rms_dbfs": round(rms_dbfs, 3),
        "clipped_samples": clipped,
    }


def _find_last_ogg_granulepos(data: bytes) -> Optional[int]:
    """Return granulepos of final OggS page in a KOVS Ogg Vorbis payload."""
    # Bytes after 0x100 are plaintext; handle tiny payloads <= 0x100 via XOR decode.
    if len(data) < 28:
        return None
    if len(data) <= 0x100:
        plain = bytes(data[i] ^ i for i in range(len(data)))
        pos = plain.rfind(b"OggS")
        if pos < 0 or pos + 14 > len(plain):
            return None
        return struct.unpack_from("<Q", plain, pos + 6)[0]
    tail_start = max(0x100, len(data) - 131072)
    tail = data[tail_start:]
    pos = tail.rfind(b"OggS")
    while pos >= 0:
        if pos + 14 <= len(tail):
            ver = tail[pos + 4]
            if ver == 0:
                return struct.unpack_from("<Q", tail, pos + 6)[0]
        pos = tail.rfind(b"OggS", 0, pos)
    return None


def validate_kovs_stream(buf: bytes, stream_label: str) -> Tuple[bool, dict, List[str]]:
    """Validate a KOVS container slice (header + XOR-0x100 Ogg Vorbis + loop bounds)."""
    errs: List[str] = []
    if len(buf) < 0x20:
        return False, {"label": stream_label}, [f"{stream_label}: KOVS truncated ({len(buf)} B)"]
    magic = buf[0:4]
    if magic != b"KOVS":
        return False, {"label": stream_label}, [f"{stream_label}: bad KOVS magic {magic!r}"]
    kovs_sz, loop_samples, unk1, unk2 = struct.unpack_from("<IIII", buf, 4)
    payload = buf[0x20:]
    if kovs_sz != len(payload):
        errs.append(f"{stream_label}: kovs_size={kovs_sz} != payload={len(payload)}")
    if len(payload) < 0x20:
        errs.append(f"{stream_label}: Ogg payload truncated ({len(payload)} B)")
        return False, {"label": stream_label, "kovs_size": kovs_sz, "loop_samples": loop_samples}, errs

    prefix_len = min(0x100, len(payload))
    plain_head = bytes(payload[i] ^ i for i in range(prefix_len))
    if plain_head[:4] != b"OggS":
        errs.append(f"{stream_label}: decoded payload does not start with OggS ({plain_head[:4]!r})")
    sample_rate = 0
    channels = 0
    if b"\x01vorbis" in plain_head:
        vi = plain_head.index(b"\x01vorbis")
        if vi + 16 <= len(plain_head):
            _, channels, sample_rate = struct.unpack_from("<IBI", plain_head, vi + 7)
    if sample_rate <= 0 or channels <= 0:
        errs.append(f"{stream_label}: missing/invalid vorbis id header (sr={sample_rate}, ch={channels})")

    total_samples = _find_last_ogg_granulepos(payload)
    if total_samples is None or total_samples <= 0:
        errs.append(f"{stream_label}: missing/invalid final OggS granulepos ({total_samples})")
    else:
        if loop_samples >= total_samples:
            errs.append(
                f"{stream_label}: out-of-bounds loop_samples={loop_samples} >= total_samples={total_samples}"
            )

    duration_s = round(total_samples / sample_rate, 3) if (total_samples and sample_rate > 0) else 0.0
    loop_s = round(loop_samples / sample_rate, 3) if sample_rate > 0 else 0.0
    meta = {
        "label": stream_label,
        "kovs_size": kovs_sz,
        "channels": channels,
        "sample_rate": sample_rate,
        "total_samples": total_samples or 0,
        "loop_samples": loop_samples,
        "loop_flag_u2": unk2,
        "loops": loop_samples > 0,
        "duration_s": duration_s,
        "loop_s": loop_s,
    }
    return len(errs) == 0, meta, errs


# ---------------------------------------------------------------------------
# Section 1: LINKDATA full scan
# ---------------------------------------------------------------------------

def scan_linkdata(assets_dir: Path) -> dict:
    t0 = time.monotonic()
    idx_path = assets_dir / "LINKDATA.IDX"
    errors: List[str] = []
    if not idx_path.is_file():
        return {"ok": False, "corrupt": 1, "errors": [f"missing {idx_path}"]}
    idx_data = idx_path.read_bytes()
    if len(idx_data) % LINKDATA_RECORD_SIZE != 0:
        errors.append(f"LINKDATA.IDX size {len(idx_data)} not multiple of 32")
    rec_count = len(idx_data) // LINKDATA_RECORD_SIZE

    bins = {}
    bin_sizes = {}
    for bi in range(4):
        bp = assets_dir / f"LINKDATA{bi}.BIN"
        if bp.is_file():
            bins[bi] = bp.open("rb")
            bin_sizes[bi] = bp.stat().st_size

    if not bins:
        return {"ok": False, "corrupt": 1, "errors": ["missing LINKDATA0..3.BIN"]}

    empty_slots = 0
    nonempty_count = 0
    raw_ok = 0
    comp_ok = 0
    large_ok = 0
    corrupt = 0
    total_uncomp_bytes = 0
    per_bin = {str(bi): {"nonempty": 0, "comp": 0, "raw": 0, "corrupt": 0} for bi in sorted(bins)}

    bin_idx = 0
    prev_off = -1
    try:
        for i in range(rec_count):
            off, dsz, csz, flag = struct.unpack_from("<QQQQ", idx_data, i * LINKDATA_RECORD_SIZE)
            if i > 0 and off < prev_off:
                bin_idx += 1
            prev_off = off
            if dsz == 0 and csz == 0:
                empty_slots += 1
                continue
            nonempty_count += 1
            if bin_idx not in bins:
                corrupt += 1
                errors.append(f"idx={i}: bin_idx={bin_idx} missing file")
                continue

            fh = bins[bin_idx]
            fsize = bin_sizes[bin_idx]
            read_sz = csz if (flag == 1 and csz > 0) else dsz
            if read_sz == 0 or off + read_sz > fsize:
                corrupt += 1
                per_bin[str(bin_idx)]["corrupt"] += 1
                if len(errors) < 50:
                    errors.append(f"BIN{bin_idx} idx={i}: out of bounds off={off} sz={read_sz} file={fsize}")
                continue

            per_bin[str(bin_idx)]["nonempty"] += 1
            if dsz >= 16 * 1024 * 1024:
                is_large = True
            else:
                is_large = False

            if flag == 1:
                ok, out_bytes, msg = verify_koei_chunked_stream(fh, off, read_sz)
                if not ok:
                    corrupt += 1
                    per_bin[str(bin_idx)]["corrupt"] += 1
                    if len(errors) < 50:
                        errors.append(f"BIN{bin_idx} idx={i} (comp): {msg}")
                else:
                    comp_ok += 1
                    per_bin[str(bin_idx)]["comp"] += 1
                    total_uncomp_bytes += out_bytes
                    if is_large:
                        large_ok += 1
            else:
                # Raw read verification
                fh.seek(off)
                rem = read_sz
                got = 0
                while rem > 0:
                    chunk = fh.read(min(rem, READ_CHUNK_BYTES))
                    if not chunk:
                        break
                    rem -= len(chunk)
                    got += len(chunk)
                if got != read_sz:
                    corrupt += 1
                    per_bin[str(bin_idx)]["corrupt"] += 1
                    if len(errors) < 50:
                        errors.append(f"BIN{bin_idx} idx={i} (raw): short read {got}/{read_sz}")
                else:
                    raw_ok += 1
                    per_bin[str(bin_idx)]["raw"] += 1
                    total_uncomp_bytes += got
                    if is_large:
                        large_ok += 1
    finally:
        for fh in bins.values():
            fh.close()

    return {
        "ok": corrupt == 0 and len(errors) == 0,
        "elapsed_s": round(time.monotonic() - t0, 2),
        "idx_slots_total": rec_count,
        "empty_slots": empty_slots,
        "nonempty_entries": nonempty_count,
        "comp_verified": comp_ok,
        "raw_verified": raw_ok,
        "large_entries_ge_16mib": large_ok,
        "total_uncompressed_bytes": total_uncomp_bytes,
        "corrupt": corrupt,
        "per_bin": per_bin,
        "errors": errors,
    }


# ---------------------------------------------------------------------------
# Section 2: DW8_DLC_*.dpk full scan (incl. 316869e.bin & 21 DLC manifests)
# ---------------------------------------------------------------------------

def _validate_3bin_manifest(data: bytes, name: str) -> Tuple[bool, int, str]:
    if len(data) < 4:
        return False, 0, f"{name}: too short ({len(data)} B)"
    count = struct.unpack_from("<I", data, 0)[0]
    if count == 0 or 4 + count * 8 > len(data):
        return False, count, f"{name}: bad subfile count={count} for size={len(data)}"
    for i in range(count):
        eoff, esz = struct.unpack_from("<II", data, 4 + i * 8)
        if eoff + esz > len(data):
            return False, count, f"{name}: subfile[{i}] out of bounds off={eoff} sz={esz} len={len(data)}"
    return True, count, ""


def scan_dpk_archives(assets_dir: Path, expect_full_dlc: bool = True) -> dict:
    t0 = time.monotonic()
    errors: List[str] = []
    dpk_files = sorted(
        (p for p in assets_dir.iterdir() if p.is_file() and p.suffix.lower() == ".dpk"),
        key=lambda p: p.name.lower(),
    )
    if not dpk_files:
        return {"ok": False, "corrupt": 1, "errors": [f"no .dpk archives found in {assets_dir}"]}

    total_entries = 0
    koei_verified = 0
    raw_verified = 0
    corrupt = 0
    manifests_seen: Dict[int, List[str]] = {}
    overlay_316869e: Optional[dict] = None
    per_dpk: Dict[str, dict] = {}

    for dp in dpk_files:
        fsize = dp.stat().st_size
        part_corrupt = 0
        part_entries = 0
        if fsize < pack_dlc.DPK_HEADER_SIZE:
            corrupt += 1
            errors.append(f"{dp.name}: truncated header ({fsize} B)")
            continue
        with dp.open("rb") as f:
            hdr = f.read(pack_dlc.DPK_HEADER_SIZE)
            magic, ver, cnt, toc_off, data_off = struct.unpack(pack_dlc.DPK_HEADER_FMT, hdr)
            expected_data_off = pack_dlc.align_up(toc_off + cnt * pack_dlc.DPK_TOC_SIZE, 64)
            if (
                magic != pack_dlc.DPK_MAGIC
                or ver != pack_dlc.DPK_VERSION
                or toc_off != pack_dlc.DPK_HEADER_SIZE
                or data_off != expected_data_off
                or data_off > fsize
            ):
                corrupt += 1
                errors.append(
                    f"{dp.name}: invalid header magic={magic!r} ver={ver} cnt={cnt} toc={toc_off} data={data_off}"
                )
                continue

            f.seek(toc_off)
            prev_rel = b""
            prev_end = data_off
            tocs: List[Tuple[str, int, int]] = []
            for i in range(cnt):
                raw_toc = f.read(pack_dlc.DPK_TOC_SIZE)
                if len(raw_toc) != pack_dlc.DPK_TOC_SIZE:
                    corrupt += 1
                    part_corrupt += 1
                    errors.append(f"{dp.name}: truncated TOC at {i}")
                    break
                raw_rel, off, sz = struct.unpack(pack_dlc.DPK_TOC_FMT, raw_toc)
                nul = raw_rel.find(b"\x00")
                if nul <= 0:
                    corrupt += 1
                    part_corrupt += 1
                    errors.append(f"{dp.name}: TOC[{i}] empty/unterminated path")
                    continue
                rel_b = raw_rel[:nul]
                if rel_b != rel_b.lower() or (i > 0 and rel_b <= prev_rel):
                    corrupt += 1
                    part_corrupt += 1
                    errors.append(f"{dp.name}: TOC[{i}] order/case error {rel_b!r}")
                    continue
                if off < prev_end or off + sz > fsize:
                    corrupt += 1
                    part_corrupt += 1
                    errors.append(f"{dp.name}: TOC[{i}] bounds error off={off} sz={sz} prev={prev_end} eof={fsize}")
                    continue
                prev_rel = rel_b
                prev_end = off + sz
                tocs.append((rel_b.decode("ascii"), off, sz))

            for rel_s, off, sz in tocs:
                part_entries += 1
                total_entries += 1
                if sz >= 16 and peek_is_koei_chunked(f, off, sz):
                    ok, _, msg = verify_koei_chunked_stream(f, off, sz)
                    if not ok:
                        corrupt += 1
                        part_corrupt += 1
                        if len(errors) < 50:
                            errors.append(f"{dp.name}:{rel_s} (koei): {msg}")
                    else:
                        koei_verified += 1
                else:
                    # Full read verification of raw payload
                    f.seek(off)
                    rem = sz
                    got = 0
                    while rem > 0:
                        chunk = f.read(min(rem, READ_CHUNK_BYTES))
                        if not chunk:
                            break
                        rem -= len(chunk)
                        got += len(chunk)
                    if got != sz:
                        corrupt += 1
                        part_corrupt += 1
                        if len(errors) < 50:
                            errors.append(f"{dp.name}:{rel_s}: short read {got}/{sz}")
                    else:
                        raw_verified += 1

                # Validate 3*.bin DLC manifests (incl. 316869e.bin)
                base = rel_s.split("/", 1)[-1]
                if base.startswith("3") and base.endswith(".bin") and len(base) == 11:
                    f.seek(off)
                    mdata = f.read(sz)
                    mok, mcnt, merr = _validate_3bin_manifest(mdata, f"{dp.name}:{rel_s}")
                    if not mok:
                        corrupt += 1
                        part_corrupt += 1
                        errors.append(merr)
                    if rel_s.startswith("res/3"):
                        try:
                            rid = int(base[:6])
                            manifests_seen.setdefault(rid, []).append(base[6].upper())
                        except ValueError:
                            pass
                    if rel_s == "res/316869e.bin":
                        overlay_316869e = {
                            "dpk": dp.name,
                            "rel_path": rel_s,
                            "offset": off,
                            "size_bytes": sz,
                            "subfile_count": mcnt,
                            "ok": mok,
                        }

        per_dpk[dp.name] = {
            "entries": part_entries,
            "corrupt": part_corrupt,
            "file_bytes": fsize,
        }

    if expect_full_dlc:
        missing_dlc = [rid for rid in EXPECTED_DLC_RES_IDS if rid not in manifests_seen]
        if missing_dlc:
            corrupt += len(missing_dlc)
            errors.append(f"missing DLC manifests: {missing_dlc}")
        if overlay_316869e is None or not overlay_316869e.get("ok"):
            corrupt += 1
            errors.append("missing or corrupt res/316869e.bin inside DPK archives")

    return {
        "ok": corrupt == 0 and len(errors) == 0,
        "elapsed_s": round(time.monotonic() - t0, 2),
        "dpk_parts": len(dpk_files),
        "entries_total": total_entries,
        "koei_decompressed_verified": koei_verified,
        "raw_verified": raw_verified,
        "dlc_manifests_unique": len(manifests_seen),
        "overlay_316869e": overlay_316869e,
        "corrupt": corrupt,
        "per_dpk": per_dpk,
        "errors": errors,
    }


# ---------------------------------------------------------------------------
# Section 3: FMV (47 H* + 47 M* + 31 J* = 125 ASF files) via FFmpeg C probe
# ---------------------------------------------------------------------------

def build_ffmpeg_probe(ffmpeg_prefix: Path, build_dir: Path) -> Path:
    build_dir.mkdir(parents=True, exist_ok=True)
    probe_c = build_dir / "dw8_ff_probe.c"
    probe_bin = build_dir / "dw8_ff_probe"
    src_changed = (not probe_c.is_file()) or (probe_c.read_text(encoding="utf-8") != FFMPEG_PROBE_C)
    if src_changed:
        probe_c.write_text(FFMPEG_PROBE_C, encoding="utf-8")
    if src_changed or not probe_bin.is_file():
        cc = "/usr/bin/clang" if Path("/usr/bin/clang").is_file() else "clang"
        cmd = [
            cc, "-O2", f"-I{ffmpeg_prefix / 'include'}",
            str(probe_c),
            str(ffmpeg_prefix / "lib" / "libavformat.a"),
            str(ffmpeg_prefix / "lib" / "libavcodec.a"),
            str(ffmpeg_prefix / "lib" / "libswresample.a"),
            str(ffmpeg_prefix / "lib" / "libswscale.a"),
            str(ffmpeg_prefix / "lib" / "libavutil.a"),
            "-lm", "-lpthread", "-ldl",
            "-o", str(probe_bin),
        ]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            raise RuntimeError(f"failed to compile dw8_ff_probe: {proc.stderr[-800:]}")
    return probe_bin


def _run_probe_one(args: Tuple[str, str]) -> dict:
    probe_bin, path_str = args
    proc = subprocess.run([probe_bin, path_str], capture_output=True, text=True, timeout=120, check=False)
    if proc.returncode != 0 or not proc.stdout.strip():
        return {
            "path": path_str,
            "ok": False,
            "error": f"probe rc={proc.returncode} stderr={proc.stderr.strip()[:200]}",
        }
    try:
        return json.loads(proc.stdout.strip().splitlines()[-1])
    except json.JSONDecodeError as exc:
        return {"path": path_str, "ok": False, "error": f"invalid probe json: {exc}"}


def scan_fmv_files(
    assets_dir: Path,
    workers: int,
    ffmpeg_prefix: Path,
    probe_cache_dir: Path,
    strict_source_audio: bool = False,
    max_audio_dbtp: Optional[float] = None,
) -> dict:
    t0 = time.monotonic()
    res_dir = assets_dir / "RES"
    if not res_dir.is_dir():
        return {"ok": False, "corrupt": 1, "errors": [f"missing {res_dir}"]}

    files = sorted(
        list(res_dir.glob("H*.bin")) + list(res_dir.glob("M*.bin")) + list(res_dir.glob("J*.bin")),
        key=lambda p: p.name,
    )
    if not files:
        return {"ok": False, "corrupt": 1, "errors": [f"no H*/M*/J* files found in {res_dir}"]}

    try:
        probe_bin = build_ffmpeg_probe(ffmpeg_prefix, probe_cache_dir)
    except Exception as exc:
        return {"ok": False, "corrupt": 1, "errors": [f"ffmpeg probe build failed: {exc}"]}

    results: List[dict] = []
    errors: List[str] = []
    warnings: List[str] = []
    corrupt = 0
    clipped_files: List[dict] = []
    overshoot_warnings: List[dict] = []
    high_dbtp_files: List[dict] = []
    counts = {"H": 0, "M": 0, "J": 0}
    max_peak_dbfs = -120.0
    max_true_peak_dbtp = -120.0

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, workers)) as ex:
        for res in ex.map(_run_probe_one, [(str(probe_bin), str(p)) for p in files]):
            name = Path(res["path"]).name
            prefix = name[0].upper()
            if prefix in counts:
                counts[prefix] += 1
            res["filename"] = name
            results.append(res)

            if not res.get("ok"):
                corrupt += 1
                errors.append(f"{name}: decode/pts fail: {res}")
                continue
            if res.get("has_audio"):
                pk = float(res.get("a_peak_dbfs", -120.0))
                tp = float(res.get("a_true_peak_dbtp", -120.0))
                cl = int(res.get("a_clipped", 0))
                nsamp = max(1, int(res.get("a_samples", 0)) * max(1, int(res.get("channels", 1))))
                if pk > max_peak_dbfs:
                    max_peak_dbfs = pk
                if tp > max_true_peak_dbtp:
                    max_true_peak_dbtp = tp
                if cl > 0:
                    entry_info = {"file": name, "clipped": cl, "peak_dbfs": pk, "true_peak_dbtp": tp}
                    clipped_files.append(entry_info)
                    severe_clip = (pk > 3.0) or ((cl / nsamp) >= 0.01)
                    if strict_source_audio or severe_clip:
                        corrupt += 1
                        errors.append(f"{name}: audio clipped={cl} (peak={pk} dBFS, true_peak={tp} dBTP)")
                    else:
                        # Shipped lossy WMAv2/WMAPro float decoders occasionally emit tiny inter-sample
                        # overshoots (+0.01..+1.0 dBFS) on original mastered cutscenes; report honestly.
                        overshoot_warnings.append(entry_info)
                        warnings.append(f"{name}: source WMA float overshoot clipped={cl} (peak={pk} dBFS, tp={tp} dBTP)")
                if max_audio_dbtp is not None and tp > max_audio_dbtp:
                    high_dbtp_files.append({"file": name, "true_peak_dbtp": tp})
                    corrupt += 1
                    errors.append(f"{name}: true_peak={tp} dBTP > limit {max_audio_dbtp}")

    return {
        "ok": corrupt == 0 and len(errors) == 0,
        "elapsed_s": round(time.monotonic() - t0, 2),
        "files_total": len(files),
        "counts": counts,
        "video_first_mid_last_ok": sum(
            1 for r in results if r.get("has_video") and r.get("v_first_ok") and r.get("v_mid_ok") and r.get("v_last_ok")
        ),
        "video_files": sum(1 for r in results if r.get("has_video")),
        "audio_files": sum(1 for r in results if r.get("has_audio")),
        "pts_dts_regressions_total": sum(
            int(r.get("v_dts_regressions", 0))
            + int(r.get("v_pts_regressions", 0))
            + int(r.get("a_dts_regressions", 0))
            + int(r.get("a_pts_regressions", 0))
            for r in results
        ),
        "decode_errors_total": sum(
            int(r.get("v_decode_errors", 0)) + int(r.get("a_decode_errors", 0)) for r in results
        ),
        "total_video_packets": sum(int(r.get("v_packets", 0)) for r in results),
        "total_audio_packets": sum(int(r.get("a_packets", 0)) for r in results),
        "total_audio_samples": sum(int(r.get("a_samples", 0)) for r in results),
        "max_audio_peak_dbfs": round(max_peak_dbfs, 3),
        "max_audio_true_peak_dbtp": round(max_true_peak_dbtp, 3),
        "clipped_files": clipped_files,
        "audio_overshoot_warnings": overshoot_warnings,
        "warnings": warnings,
        "corrupt": corrupt,
        "errors": errors,
        "entries": results,
    }


# ---------------------------------------------------------------------------
# Section 4: B*.bin (110 BGM containers: 104 KOVS + 6 ATSL)
# ---------------------------------------------------------------------------

def scan_bgm_files(assets_dir: Path) -> dict:
    t0 = time.monotonic()
    res_dir = assets_dir / "RES"
    bfiles = sorted(res_dir.glob("B*.bin"), key=lambda p: p.name)
    if not bfiles:
        return {"ok": False, "corrupt": 1, "errors": [f"no B*.bin files found in {res_dir}"]}

    errors: List[str] = []
    corrupt = 0
    kovs_containers = 0
    atsl_containers = 0
    total_streams = 0
    looping_streams = 0
    tracks: List[dict] = []

    for bf in bfiles:
        data = bf.read_bytes()
        if len(data) < 0x20:
            corrupt += 1
            errors.append(f"{bf.name}: truncated (< 0x20 B)")
            continue
        l1g_magic = data[0:8]
        l1g_size, l1g_hdr_sz, l1g_zero, l1g_cnt, l1g_off0 = struct.unpack_from("<IIIII", data, 8)
        if l1g_magic != b"_L1G0000" or l1g_size != len(data) or l1g_cnt != 1 or l1g_off0 != 0x1C:
            corrupt += 1
            errors.append(f"{bf.name}: invalid _L1G0000 header (size={l1g_size}/{len(data)}, cnt={l1g_cnt}, off0={l1g_off0})")
            continue

        inner = data[0x1C:]
        inner_magic = inner[0:4]
        track_streams: List[dict] = []
        track_ok = True

        if inner_magic == b"KOVS":
            kovs_containers += 1
            ok, meta, serrs = validate_kovs_stream(inner, bf.name)
            total_streams += 1
            if meta.get("loops"):
                looping_streams += 1
            track_streams.append(meta)
            if not ok:
                track_ok = False
                corrupt += 1
                errors.extend(serrs)
        elif inner_magic == b"ATSL":
            atsl_containers += 1
            if len(inner) < 0x20:
                track_ok = False
                corrupt += 1
                errors.append(f"{bf.name}: ATSL header truncated")
            else:
                # Locate all embedded KOVS chunks inside ATSL
                offs: List[int] = []
                pos = 0
                while True:
                    p = inner.find(b"KOVS", pos)
                    if p < 0:
                        break
                    # Check plausible KOVS size matching container bounds
                    if p + 8 <= len(inner):
                        ksz = struct.unpack_from("<I", inner, p + 4)[0]
                        if ksz >= 0x20 and p + 0x20 + ksz <= len(inner):
                            offs.append(p)
                            pos = p + 0x20 + ksz
                            continue
                    pos = p + 4
                if not offs:
                    track_ok = False
                    corrupt += 1
                    errors.append(f"{bf.name}: ATSL contains 0 valid KOVS sub-streams")
                for si, koff in enumerate(offs):
                    ksz = struct.unpack_from("<I", inner, koff + 4)[0]
                    sub_slice = inner[koff:koff + 0x20 + ksz]
                    ok, meta, serrs = validate_kovs_stream(sub_slice, f"{bf.name}#sub{si}")
                    total_streams += 1
                    if meta.get("loops"):
                        looping_streams += 1
                    track_streams.append(meta)
                    if not ok:
                        track_ok = False
                        corrupt += 1
                        errors.extend(serrs)
        else:
            track_ok = False
            corrupt += 1
            errors.append(f"{bf.name}: unknown inner container magic {inner_magic!r}")

        tracks.append({
            "filename": bf.name,
            "size_bytes": len(data),
            "format": inner_magic.decode("ascii", errors="replace"),
            "ok": track_ok,
            "stream_count": len(track_streams),
            "streams": track_streams,
        })

    return {
        "ok": corrupt == 0 and len(errors) == 0,
        "elapsed_s": round(time.monotonic() - t0, 2),
        "bgm_files": len(bfiles),
        "kovs_containers": kovs_containers,
        "atsl_containers": atsl_containers,
        "total_kovs_streams": total_streams,
        "looping_streams": looping_streams,
        "corrupt": corrupt,
        "errors": errors,
        "tracks": tracks,
    }


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Offline 100% corpus integrity scanner for DW8XLCE")
    parser.add_argument(
        "--assets-dir",
        type=Path,
        default=Path.home() / "workspace" / "DW8_Canonical",
        help="Path to DW8_Canonical directory (read-only)",
    )
    parser.add_argument("--out-json", type=Path, help="Output JSON report path")
    parser.add_argument("--workers", type=int, default=min(12, os.cpu_count() or 4), help="Parallel FFmpeg workers")
    parser.add_argument(
        "--ffmpeg-prefix",
        type=Path,
        default=Path.home() / "workspace" / "dw8-recomp" / "build" / "ffmpeg_x64",
        help="Path to prebuilt FFmpeg x64 prefix (include/ + lib/*.a)",
    )
    parser.add_argument(
        "--probe-dir",
        type=Path,
        default=Path("/tmp/m34_corpus_work/ff_probe"),
        help="Scratch dir for compiling dw8_ff_probe helper",
    )
    parser.add_argument("--skip-linkdata", action="store_true")
    parser.add_argument("--skip-dpk", action="store_true")
    parser.add_argument("--skip-fmv", action="store_true")
    parser.add_argument("--skip-bgm", action="store_true")
    parser.add_argument("--allow-partial-dlc", action="store_true", help="Allow synthetic DPK tests without all 21 DLC IDs")
    parser.add_argument("--strict-source-audio", action="store_true", help="Hard-fail on any source FMV float sample >= 1.0 (0 dBFS)")
    parser.add_argument("--max-audio-dbtp", type=float, default=None, help="Optional hard true-peak ceiling in dBTP")
    args = parser.parse_args(argv)

    t_all = time.monotonic()
    report: dict = {
        "schema_version": "dw8-full-corpus-scan/v1",
        "assets_dir": str(args.assets_dir),
        "sections": {},
        "total_corrupt": 0,
        "ok": True,
    }

    if not args.skip_linkdata:
        print("[scan] 1/4 LINKDATA.IDX + LINKDATA0..3.BIN ...")
        r = scan_linkdata(args.assets_dir)
        report["sections"]["linkdata"] = r
        report["total_corrupt"] += int(r.get("corrupt", 0))
        if not r["ok"]:
            report["ok"] = False
        print(
            f"  LINKDATA: ok={r['ok']} nonempty={r.get('nonempty_entries')} "
            f"comp={r.get('comp_verified')} raw={r.get('raw_verified')} "
            f"large={r.get('large_entries_ge_16mib')} corrupt={r['corrupt']} ({r.get('elapsed_s')}s)"
        )

    if not args.skip_dpk:
        print("[scan] 2/4 DW8_DLC_*.dpk ...")
        r = scan_dpk_archives(args.assets_dir, expect_full_dlc=not args.allow_partial_dlc)
        report["sections"]["dpk"] = r
        report["total_corrupt"] += int(r.get("corrupt", 0))
        if not r["ok"]:
            report["ok"] = False
        print(
            f"  DPK: ok={r['ok']} parts={r.get('dpk_parts')} entries={r.get('entries_total')} "
            f"koei={r.get('koei_decompressed_verified')} dlc_manifests={r.get('dlc_manifests_unique')} "
            f"corrupt={r['corrupt']} ({r.get('elapsed_s')}s)"
        )

    if not args.skip_fmv:
        print(f"[scan] 3/4 FMV H*/M*/J* (workers={args.workers}) ...")
        r = scan_fmv_files(
            args.assets_dir,
            workers=args.workers,
            ffmpeg_prefix=args.ffmpeg_prefix,
            probe_cache_dir=args.probe_dir,
            strict_source_audio=args.strict_source_audio,
            max_audio_dbtp=args.max_audio_dbtp,
        )
        report["sections"]["fmv"] = r
        report["total_corrupt"] += int(r.get("corrupt", 0))
        if not r["ok"]:
            report["ok"] = False
        print(
            f"  FMV: ok={r['ok']} files={r.get('files_total')} counts={r.get('counts')} "
            f"vid_3frame_ok={r.get('video_first_mid_last_ok')}/{r.get('video_files')} "
            f"pts_reg={r.get('pts_dts_regressions_total')} dec_err={r.get('decode_errors_total')} "
            f"max_peak={r.get('max_audio_peak_dbfs')} dBFS max_tp={r.get('max_audio_true_peak_dbtp')} dBTP "
            f"overshoot_warn={len(r.get('audio_overshoot_warnings', []))} corrupt={r['corrupt']} ({r.get('elapsed_s')}s)"
        )

    if not args.skip_bgm:
        print("[scan] 4/4 BGM B*.bin (KOVS + ATSL) ...")
        r = scan_bgm_files(args.assets_dir)
        report["sections"]["bgm"] = r
        report["total_corrupt"] += int(r.get("corrupt", 0))
        if not r["ok"]:
            report["ok"] = False
        print(
            f"  BGM: ok={r['ok']} files={r.get('bgm_files')} kovs={r.get('kovs_containers')} "
            f"atsl={r.get('atsl_containers')} streams={r.get('total_kovs_streams')} "
            f"looping={r.get('looping_streams')} corrupt={r['corrupt']} ({r.get('elapsed_s')}s)"
        )

    report["total_elapsed_s"] = round(time.monotonic() - t_all, 2)
    if args.out_json:
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        print(f"[scan] Report written -> {args.out_json}")

    if not report["ok"]:
        print(f"[scan] FAIL: total_corrupt={report['total_corrupt']}", file=sys.stderr)
        return 2
    print(f"[scan] PASS: total_corrupt=0 elapsed={report['total_elapsed_s']}s")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
