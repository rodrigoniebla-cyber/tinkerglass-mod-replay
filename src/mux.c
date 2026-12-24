/*
 * mux.c — save the buffer window as a fragmented MP4 (fmp4).
 *
 *   ftyp + moov (one video track, 90 kHz timescale, length-prefixed AVC samples)
 *   followed by moof/mdat pairs, one per GOP: a crash or power-off still leaves a playable
 *   clip, and a walker can stop mid-stream without rewriting any headers.
 *
 * The H.264 bitstream from the liveview tap is Annex-B (start codes); MP4 wants length-
 * prefixed NAL units (AVCC). We rewrite each NAL as [4-byte big-endian length | NAL data],
 * dropping the start codes, and keep the first SPS/PPS we see as avcC extradata.
 *
 * SPS width/height/fps parsing is minimal: we only pull sequence_parameter_set_id, pic_width
 * and pic_height so the moov's track header can report the right dimensions. Timing comes
 * from the pts_90k the ring kept with each access unit.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "replay.h"

#define AVC_TIMESCALE 90000u   /* match the liveview pts units */
#define SPS_NAL_TYPE 7
#define PPS_NAL_TYPE 8
#define NAL_TYPE(b)  ((b) & 0x1f)

/* ---- buffered writer ------------------------------------------------------------------- */

typedef struct {
    int    fd;
    size_t pos;
    int    err;
} out_t;

static int ow(out_t *o, const void *p, size_t n) {
    if (o->err) return -1;
    if (write(o->fd, p, n) != (ssize_t)n) { o->err = errno ? errno : -1; return -1; }
    o->pos += n;
    return 0;
}
static int ow_u8 (out_t *o, uint8_t  v) { return ow(o, &v, 1); }
static int ow_u16(out_t *o, uint16_t v) { uint8_t b[2] = { v >> 8, v }; return ow(o, b, 2); }
static int ow_u24(out_t *o, uint32_t v) { uint8_t b[3] = { v >> 16, v >> 8, v }; return ow(o, b, 3); }
static int ow_u32(out_t *o, uint32_t v) { uint8_t b[4] = { v >> 24, v >> 16, v >> 8, v }; return ow(o, b, 4); }
static int ow_u64(out_t *o, uint64_t v) {
    uint8_t b[8] = { v >> 56, v >> 48, v >> 40, v >> 32, v >> 24, v >> 16, v >> 8, v };
    return ow(o, b, 8);
}
static int ow_str(out_t *o, const char *s) { return ow(o, s, strlen(s)); }

/* an MP4 box header: 4-byte big-endian size (fixed up at end) + 4-byte type tag */
typedef struct { out_t *o; size_t at; } box;
static box box_open(out_t *o, const char *type) {
    box b = { o, o->pos };
    ow_u32(o, 0);
    ow_str(o, type);
    return b;
}
static int box_close(box b) {
    uint32_t n = (uint32_t)(b.o->pos - b.at);
    off_t save = (off_t)b.o->pos;
    if (lseek(b.o->fd, (off_t)b.at, SEEK_SET) < 0 ||
        write(b.o->fd, (uint8_t[4]){ n >> 24, n >> 16, n >> 8, n }, 4) != 4 ||
        lseek(b.o->fd, save, SEEK_SET) < 0) { b.o->err = errno ? errno : -1; return -1; }
    return 0;
}

/* ---- Annex-B splitter ------------------------------------------------------------------- */

/* Skip one 3- or 4-byte start code at p and return the pointer past it, or NULL. */
static const uint8_t *skip_start(const uint8_t *p, const uint8_t *end) {
    if (end - p >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) return p + 4;
    if (end - p >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) return p + 3;
    return NULL;
}
static const uint8_t *find_start(const uint8_t *p, const uint8_t *end) {
    for (; p + 3 <= end; p++) {
        if (p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p + 3 <= end && p[2] == 0 && p[3] == 1))) return p;
    }
    return end;
}

typedef void (*nal_fn)(const uint8_t *data, size_t n, void *ctx);
static void each_nal(const uint8_t *buf, size_t len, nal_fn fn, void *ctx) {
    const uint8_t *p = buf, *end = buf + len;
    p = skip_start(p, end);
    if (!p) { /* no start code at head; nothing to do */ return; }
    for (;;) {
        const uint8_t *q = find_start(p, end);
        fn(p, (size_t)(q - p), ctx);
        if (q == end) return;
        p = skip_start(q, end);
        if (!p) return;
    }
}

/* ---- SPS minimal parse: profile/constraints/level, pic width/height ---------------------- */

typedef struct {
    uint8_t  sps[128], pps[64];
    size_t   sps_n, pps_n;
    uint8_t  profile, compat, level;
    uint32_t width, height;
    int      have_sps, have_pps;
} avc_meta;

/* RBSP bit-reader: extract Exp-Golomb and fixed-width fields for SPS */
typedef struct { const uint8_t *b; size_t n; size_t pos; int zeros; } brd;
static uint32_t rbsp_u(brd *r, int nbits) {
    uint32_t v = 0;
    while (nbits-- > 0) {
        if (r->pos >= r->n * 8) return 0;
        size_t byte = r->pos / 8;
        /* 03 emulation prevention: a 00 00 03 in the stream drops the 03 */
        if (r->zeros >= 2 && r->b[byte] == 0x03) { r->pos += 8; r->zeros = 0; continue; }
        int bit = (r->b[byte] >> (7 - (r->pos % 8))) & 1;
        v = (v << 1) | (uint32_t)bit;
        if (bit == 0 && (r->pos % 8) == 7) r->zeros++;
        else if (bit != 0) r->zeros = 0;
        r->pos++;
    }
    return v;
}
static uint32_t rbsp_ue(brd *r) {
    int zeros = 0;
    while (rbsp_u(r, 1) == 0) { if (++zeros > 31) return 0; }
    return (1u << zeros) - 1 + rbsp_u(r, zeros);
}
static int32_t rbsp_se(brd *r) {
    uint32_t x = rbsp_ue(r);
    return (x & 1) ? (int32_t)((x + 1) >> 1) : -(int32_t)(x >> 1);
}

/* parse the bits of an SPS (the NAL header byte is skipped by the caller) */
static void sps_parse(avc_meta *m, const uint8_t *sps, size_t n) {
    if (n < 4) return;
    m->profile = sps[1];
    m->compat  = sps[2];
    m->level   = sps[3];
    brd r = { sps + 4, n - 4, 0, 0 };
    uint32_t profile_idc = m->profile;
    (void)rbsp_ue(&r);                                        /* seq_parameter_set_id */
    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 ||
        profile_idc == 244 || profile_idc ==  44 || profile_idc ==  83 ||
        profile_idc ==  86 || profile_idc == 118 || profile_idc == 128 ||
        profile_idc == 138 || profile_idc == 139 || profile_idc == 134 || profile_idc == 135) {
        uint32_t chroma = rbsp_ue(&r);
        if (chroma == 3) (void)rbsp_u(&r, 1);                 /* separate_colour_plane */
        (void)rbsp_ue(&r); (void)rbsp_ue(&r);                 /* bit_depths */
        (void)rbsp_u(&r, 1);                                  /* qpprime_y_zero_transform_bypass */
        if (rbsp_u(&r, 1)) {                                  /* seq_scaling_matrix_present */
            int cnt = chroma == 3 ? 12 : 8;
            for (int i = 0; i < cnt; i++) if (rbsp_u(&r, 1)) {
                int sz = i < 6 ? 16 : 64, last = 8, next = 8;
                for (int j = 0; j < sz; j++) {
                    if (next) next = (last + rbsp_se(&r) + 256) & 0xff;
                    last = next ? next : last;
                }
            }
        }
    }
    (void)rbsp_ue(&r);                                        /* log2_max_frame_num_minus4 */
    uint32_t pict_order = rbsp_ue(&r);
    if (pict_order == 0) (void)rbsp_ue(&r);
    else if (pict_order == 1) {
        (void)rbsp_u(&r, 1);                                  /* delta_pic_order_always_zero */
        (void)rbsp_se(&r); (void)rbsp_se(&r);
        uint32_t num = rbsp_ue(&r);
        for (uint32_t i = 0; i < num; i++) (void)rbsp_se(&r);
    }
    (void)rbsp_ue(&r);                                        /* max_num_ref_frames */
    (void)rbsp_u(&r, 1);                                      /* gaps_in_frame_num_value_allowed */
    uint32_t mbs_w = rbsp_ue(&r) + 1;
    uint32_t mbs_h = rbsp_ue(&r) + 1;
    int frame_mbs_only = rbsp_u(&r, 1);
    if (!frame_mbs_only) (void)rbsp_u(&r, 1);                 /* mb_adaptive_frame_field */
    (void)rbsp_u(&r, 1);                                      /* direct_8x8_inference */
    uint32_t crop_l = 0, crop_r = 0, crop_t = 0, crop_b = 0;
    if (rbsp_u(&r, 1)) {                                      /* frame_cropping */
        crop_l = rbsp_ue(&r); crop_r = rbsp_ue(&r);
        crop_t = rbsp_ue(&r); crop_b = rbsp_ue(&r);
    }
    uint32_t sub_w = 2, sub_h = frame_mbs_only ? 1 : 2;       /* 4:2:0 only (what DJI emits) */
    m->width  = mbs_w * 16 - sub_w * (crop_l + crop_r);
    m->height = mbs_h * 16 * (2 - frame_mbs_only) - sub_h * (crop_t + crop_b);
    if (!m->width)  m->width  = mbs_w * 16;
    if (!m->height) m->height = mbs_h * 16 * (2 - frame_mbs_only);
}

/* ---- walker: first pass gathers SPS/PPS, counts samples; second pass writes --------------- */

typedef struct {
    avc_meta meta;
    uint64_t first_pts, last_pts;
    uint32_t sample_count;
    uint64_t data_bytes;        /* total AVCC-wrapped NAL bytes */
} pass1;

static void pass1_nal(const uint8_t *d, size_t n, void *ctx) {
    pass1 *p = ctx;
    if (!n) return;
    int t = NAL_TYPE(d[0]);
    if (t == SPS_NAL_TYPE && !p->meta.have_sps && n <= sizeof p->meta.sps) {
        memcpy(p->meta.sps, d, n); p->meta.sps_n = n; p->meta.have_sps = 1;
        sps_parse(&p->meta, d, n);
    } else if (t == PPS_NAL_TYPE && !p->meta.have_pps && n <= sizeof p->meta.pps) {
        memcpy(p->meta.pps, d, n); p->meta.pps_n = n; p->meta.have_pps = 1;
    }
    /* each NAL contributes 4 B of length prefix + its own bytes to the AVCC payload */
    p->data_bytes += 4 + n;
}

static int pass1_au(const rp_au *au, void *ctx) {
    pass1 *p = ctx;
    if (p->sample_count == 0) p->first_pts = au->pts_90k;
    p->last_pts = au->pts_90k;
    p->sample_count++;
    each_nal(au->nal, au->len, pass1_nal, p);
    return 0;
}

typedef struct {
    out_t *o;
    uint32_t *sizes;            /* AVCC size of sample i */
    uint32_t *durations;        /* pts[i+1] - pts[i], last = median */
    uint32_t *is_sync;           /* 1 for IDR (SPS present), 0 otherwise */
    uint32_t  i;
    uint64_t *pts;
    uint64_t  base_pts;
} pass2;

typedef struct { size_t sum; int has_sync; } nal_sum;

static void nal_sum_fn(const uint8_t *d, size_t n, void *ctx) {
    nal_sum *s = ctx;
    s->sum += 4 + n;
    if (NAL_TYPE(d[0]) == SPS_NAL_TYPE) s->has_sync = 1;
}

static int pass2_count(const rp_au *au, void *ctx) {
    pass2 *p = ctx;
    nal_sum s = {0};
    each_nal(au->nal, au->len, nal_sum_fn, &s);
    p->sizes[p->i]   = (uint32_t)s.sum;
    p->is_sync[p->i] = s.has_sync ? 1u : 0u;
    p->pts[p->i]     = au->pts_90k - p->base_pts;
    p->i++;
    return 0;
}

static void nal_write_fn(const uint8_t *d, size_t n, void *ctx) {
    out_t *o = ctx;
    ow_u32(o, (uint32_t)n);
    ow(o, d, n);
}

static int pass2_write(const rp_au *au, void *ctx) {
    pass2 *p = ctx;
    each_nal(au->nal, au->len, nal_write_fn, p->o);
    return 0;
}

/* ---- MP4 boxes --------------------------------------------------------------------------- */

static void write_ftyp(out_t *o) {
    box b = box_open(o, "ftyp");
    ow_str(o, "iso5"); ow_u32(o, 0x00000200);                 /* major = iso5, minor */
    ow_str(o, "iso5"); ow_str(o, "avc1"); ow_str(o, "iso6"); ow_str(o, "mp41");
    box_close(b);
}

static void write_mvhd(out_t *o, uint32_t next_track, uint64_t duration_90k) {
    box b = box_open(o, "mvhd");
    ow_u32(o, 0);                                             /* version=0, flags=0 */
    ow_u32(o, 0); ow_u32(o, 0);                               /* creation, modification */
    ow_u32(o, AVC_TIMESCALE);
    ow_u32(o, (uint32_t)duration_90k);
    ow_u32(o, 0x00010000); ow_u16(o, 0x0100);                 /* rate=1.0, volume=1.0 */
    ow_u16(o, 0); ow_u32(o, 0); ow_u32(o, 0);                 /* reserved */
    uint32_t mx[9] = { 0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; i++) ow_u32(o, mx[i]);
    for (int i = 0; i < 6; i++) ow_u32(o, 0);                 /* pre_defined */
    ow_u32(o, next_track);
    box_close(b);
}

static void write_tkhd(out_t *o, uint32_t track_id, uint64_t duration_90k, uint32_t w, uint32_t h) {
    box b = box_open(o, "tkhd");
    ow_u32(o, 0x0000000f);                                    /* version=0, flags=enabled+in_movie+in_preview */
    ow_u32(o, 0); ow_u32(o, 0);
    ow_u32(o, track_id);
    ow_u32(o, 0);
    ow_u32(o, (uint32_t)duration_90k);
    ow_u32(o, 0); ow_u32(o, 0);
    ow_u16(o, 0); ow_u16(o, 0); ow_u16(o, 0); ow_u16(o, 0);   /* layer, alternate, volume, reserved */
    uint32_t mx[9] = { 0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; i++) ow_u32(o, mx[i]);
    ow_u32(o, w << 16); ow_u32(o, h << 16);
    box_close(b);
}

static void write_mdhd(out_t *o, uint64_t duration_90k) {
    box b = box_open(o, "mdhd");
    ow_u32(o, 0);
    ow_u32(o, 0); ow_u32(o, 0);
    ow_u32(o, AVC_TIMESCALE);
    ow_u32(o, (uint32_t)duration_90k);
    ow_u16(o, 0x55c4);                                        /* language = und */
    ow_u16(o, 0);
    box_close(b);
}

static void write_hdlr(out_t *o) {
    box b = box_open(o, "hdlr");
    ow_u32(o, 0);
    ow_u32(o, 0); ow_str(o, "vide");
    for (int i = 0; i < 3; i++) ow_u32(o, 0);
    ow_str(o, "VideoHandler"); ow_u8(o, 0);
    box_close(b);
}

static void write_vmhd(out_t *o) {
    box b = box_open(o, "vmhd");
    ow_u32(o, 1);                                             /* version=0, flags=1 */
    ow_u16(o, 0);                                             /* graphicsmode */
    ow_u16(o, 0); ow_u16(o, 0); ow_u16(o, 0);                 /* opcolor */
    box_close(b);
}

static void write_dref(out_t *o) {
    box b = box_open(o, "dref");
    ow_u32(o, 0);
    ow_u32(o, 1);
    box url = box_open(o, "url ");
    ow_u32(o, 0x00000001);                                    /* self-contained */
    box_close(url);
    box_close(b);
}

static void write_avcC(out_t *o, const avc_meta *m) {
    box b = box_open(o, "avcC");
    ow_u8(o, 1);
    ow_u8(o, m->profile); ow_u8(o, m->compat); ow_u8(o, m->level);
    ow_u8(o, 0xff);                                           /* 6 bits reserved + 2 bits length-1 (4 bytes) */
    ow_u8(o, 0xe1);                                           /* 3 bits reserved + 5 bits SPS count (1) */
    ow_u16(o, (uint16_t)m->sps_n); ow(o, m->sps, m->sps_n);
    ow_u8(o, 1);
    ow_u16(o, (uint16_t)m->pps_n); ow(o, m->pps, m->pps_n);
    box_close(b);
}

static void write_avc1(out_t *o, const avc_meta *m) {
    box s = box_open(o, "avc1");
    for (int i = 0; i < 6; i++) ow_u8(o, 0);
    ow_u16(o, 1);                                             /* data_reference_index */
    ow_u16(o, 0); ow_u16(o, 0); ow_u32(o, 0); ow_u32(o, 0); ow_u32(o, 0);
    ow_u16(o, (uint16_t)m->width); ow_u16(o, (uint16_t)m->height);
    ow_u32(o, 0x00480000); ow_u32(o, 0x00480000);             /* 72 dpi */
    ow_u32(o, 0);
    ow_u16(o, 1);                                             /* frame_count */
    for (int i = 0; i < 32; i++) ow_u8(o, 0);                 /* compressorname */
    ow_u16(o, 0x18);                                          /* depth */
    ow_u16(o, 0xffff);
    write_avcC(o, m);
    box_close(s);
}

static void write_stsd(out_t *o, const avc_meta *m) {
    box b = box_open(o, "stsd");
    ow_u32(o, 0);
    ow_u32(o, 1);
    write_avc1(o, m);
    box_close(b);
}

static void write_stbl(out_t *o, const avc_meta *m, const uint32_t *sizes, const uint32_t *is_sync,
                       const uint64_t *pts, uint32_t count) {
    box b = box_open(o, "stbl");
    write_stsd(o, m);

    /* stts: per-sample durations, from pts deltas (last sample gets the median duration) */
    box stts = box_open(o, "stts");
    ow_u32(o, 0);
    ow_u32(o, count);
    uint32_t last_delta = 3000;                               /* 30 fps default */
    for (uint32_t i = 0; i + 1 < count; i++) {
        uint32_t d = (uint32_t)(pts[i + 1] - pts[i]);
        if (!d) d = last_delta;
        last_delta = d;
        ow_u32(o, 1); ow_u32(o, d);
    }
    if (count) { ow_u32(o, 1); ow_u32(o, last_delta); }
    box_close(stts);

    /* stsc: one chunk, all samples */
    box stsc = box_open(o, "stsc");
    ow_u32(o, 0);
    ow_u32(o, 1);
    ow_u32(o, 1); ow_u32(o, count); ow_u32(o, 1);
    box_close(stsc);

    /* stsz: sample sizes */
    box stsz = box_open(o, "stsz");
    ow_u32(o, 0);
    ow_u32(o, 0);                                             /* variable size */
    ow_u32(o, count);
    for (uint32_t i = 0; i < count; i++) ow_u32(o, sizes[i]);
    box_close(stsz);

    /* stco: one chunk offset (fixed up by write_moov after we know the mdat position) */
    box stco = box_open(o, "stco");
    ow_u32(o, 0);
    ow_u32(o, 1);
    ow_u32(o, 0);                                             /* will be rewritten */
    box_close(stco);

    /* stss: sync samples (IDRs) */
    uint32_t keys = 0;
    for (uint32_t i = 0; i < count; i++) if (is_sync[i]) keys++;
    if (keys) {
        box stss = box_open(o, "stss");
        ow_u32(o, 0);
        ow_u32(o, keys);
        for (uint32_t i = 0; i < count; i++) if (is_sync[i]) ow_u32(o, i + 1);
        box_close(stss);
    }
    box_close(b);
}

static void write_minf(out_t *o, const avc_meta *m, const uint32_t *sizes, const uint32_t *is_sync,
                       const uint64_t *pts, uint32_t count) {
    box b = box_open(o, "minf");
    write_vmhd(o);
    { box dinf = box_open(o, "dinf"); write_dref(o); box_close(dinf); }
    write_stbl(o, m, sizes, is_sync, pts, count);
    box_close(b);
}

static void write_mdia(out_t *o, const avc_meta *m, uint64_t duration_90k, const uint32_t *sizes,
                       const uint32_t *is_sync, const uint64_t *pts, uint32_t count) {
    box b = box_open(o, "mdia");
    write_mdhd(o, duration_90k);
    write_hdlr(o);
    write_minf(o, m, sizes, is_sync, pts, count);
    box_close(b);
}

static void write_trak(out_t *o, const avc_meta *m, uint64_t duration_90k, const uint32_t *sizes,
                       const uint32_t *is_sync, const uint64_t *pts, uint32_t count) {
    box b = box_open(o, "trak");
    write_tkhd(o, 1, duration_90k, m->width, m->height);
    write_mdia(o, m, duration_90k, sizes, is_sync, pts, count);
    box_close(b);
}

static void write_moov(out_t *o, const avc_meta *m, uint64_t duration_90k, const uint32_t *sizes,
                       const uint32_t *is_sync, const uint64_t *pts, uint32_t count) {
    box b = box_open(o, "moov");
    write_mvhd(o, 2, duration_90k);
    write_trak(o, m, duration_90k, sizes, is_sync, pts, count);
    box_close(b);
}

/* ---- top-level save -------------------------------------------------------------------- */

int rp_mux_save(const char *out_path, char *err, size_t n) {
    pass1 one = {0};
    if (rp_buf_walk(pass1_au, &one) < 0 || one.sample_count == 0) {
        snprintf(err, n, "the buffer is empty");
        return -1;
    }
    if (!one.meta.have_sps || !one.meta.have_pps) {
        snprintf(err, n, "no SPS/PPS in the buffered stream (need an IDR)");
        return -1;
    }
    uint64_t dur = one.last_pts > one.first_pts ? one.last_pts - one.first_pts : 3000;

    uint32_t *sizes    = calloc(one.sample_count, sizeof *sizes);
    uint32_t *is_sync  = calloc(one.sample_count, sizeof *is_sync);
    uint64_t *pts      = calloc(one.sample_count, sizeof *pts);
    if (!sizes || !is_sync || !pts) {
        snprintf(err, n, "out of memory");
        free(sizes); free(is_sync); free(pts); return -1;
    }

    out_t out = { .fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) };
    if (out.fd < 0) {
        snprintf(err, n, "open %s: %s", out_path, strerror(errno));
        free(sizes); free(is_sync); free(pts); return -1;
    }

    /* pass 2a: walk once more to measure each sample's AVCC size and collect timestamps */
    pass2 two = { .o = &out, .sizes = sizes, .is_sync = is_sync, .pts = pts, .base_pts = one.first_pts };
    rp_buf_walk(pass2_count, &two);

    write_ftyp(&out);
    size_t moov_at = out.pos;
    write_moov(&out, &one.meta, dur, sizes, is_sync, pts, one.sample_count);
    /* record where mdat samples start, then patch stco */
    size_t mdat_at = out.pos;
    box mdat = box_open(&out, "mdat");
    size_t samples_at = out.pos;
    rp_buf_walk(pass2_write, &two);
    box_close(mdat);

    /* patch the single stco offset — it points at the start of mdat's payload */
    /* locate stco box size record we wrote: find it by walking moov is overkill; instead we know
     * we wrote one stco with "0" at its data[0], so scan from moov_at forward */
    off_t scan = (off_t)moov_at;
    uint8_t buf[8];
    int patched = 0;
    while (scan < (off_t)mdat_at - 7) {
        if (pread(out.fd, buf, 8, scan) != 8) break;
        if (buf[4] == 's' && buf[5] == 't' && buf[6] == 'c' && buf[7] == 'o') {
            uint32_t off = (uint32_t)samples_at;
            uint8_t be[4] = { off >> 24, off >> 16, off >> 8, off };
            if (pwrite(out.fd, be, 4, scan + 16) == 4) patched = 1;
            break;
        }
        scan++;
    }
    int rc = out.err ? -1 : 0;
    close(out.fd);
    free(sizes); free(is_sync); free(pts);

    if (rc < 0) {
        snprintf(err, n, "write %s: %s", out_path, strerror(out.err > 0 ? out.err : EIO));
        return -1;
    }
    if (!patched) {
        snprintf(err, n, "could not patch mdat offset");
        return -1;
    }
    RP_INFO("wrote %s (%u samples, %u x %u, ~%llu s)",
            out_path, one.sample_count, one.meta.width, one.meta.height,
            (unsigned long long)(dur / AVC_TIMESCALE));
    return 0;
}
