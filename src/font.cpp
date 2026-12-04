// TrueType reader and rasteriser. Font files are untrusted: every read is
// bounds-checked and every size derived from the outline itself.
#include "draw.h"
#include <fcntl.h>
#include <math.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct Font {
    const u8 * d;
    size_t     n;
    u32        glyf, glyf_n, loca, loca_n, hmtx, hmtx_n, cmap;        // cmap: offset of the chosen subtable
    u32        glyphs, hmetrics;
    int        upem, ascent, descent, cmap_fmt;
    bool       long_loca;
};

struct Glyph {
    u64   key;
    int   x, y, w, h;        // bitmap placement relative to the pen on the baseline
    float adv;
    u8 *  cov;
};

static Font    fonts[4];
static int     nfonts;
static Glyph * cache;
static u32     cache_n, cache_cap;

// ---------------------------------------------------------------- reading

static u32
r8 (const Font * f, u64 o)
{
    return o < f->n ? f->d[o] : 0;
}
static u32
r16 (const Font * f, u64 o)
{
    return o + 2 <= f->n ? (u32) f->d[o] << 8 | f->d[o + 1] : 0;
}
static i32
s16 (const Font * f, u64 o)
{
    return (i16) r16 (f, o);
}
static u32
r32 (const Font * f, u64 o)
{
    return r16 (f, o) << 16 | r16 (f, o + 2);
}

static bool
find_table (const Font * f, const char * tag, u32 * off, u32 * len)
{
    u32 count = r16 (f, 4);
    for (u32 i = 0; i < count; i++) {
        u64 e = 12 + (u64) i * 16;
        if (e + 16 > f->n || memcmp (f->d + e, tag, 4) != 0)
            continue;
        *off = r32 (f, e + 8);
        *len = r32 (f, e + 12);
        return *off < f->n && *len <= f->n - *off;
    }
    return false;
}

static bool
font_parse (Font * f, const u8 * d, size_t n)
{
    *f      = Font{};
    f->d    = d;
    f->n    = n;
    u32 ver = r32 (f, 0), head, hhea, maxp, cm, len;
    if (ver != 0x00010000 && ver != 0x74727565)
        return false;
    if (!find_table (f, "head", &head, &len) || !find_table (f, "hhea", &hhea, &len) || !find_table (f, "maxp", &maxp, &len) ||
        !find_table (f, "cmap", &cm, &len) || !find_table (f, "glyf", &f->glyf, &f->glyf_n) ||
        !find_table (f, "loca", &f->loca, &f->loca_n) || !find_table (f, "hmtx", &f->hmtx, &f->hmtx_n))
        return false;
    f->upem      = (int) r16 (f, head + 18);
    f->long_loca = r16 (f, head + 50) != 0;
    f->ascent    = s16 (f, hhea + 4);
    f->descent   = -s16 (f, hhea + 6);
    f->hmetrics  = r16 (f, hhea + 34);
    f->glyphs    = r16 (f, maxp + 4);
    if (f->upem < 16 || f->upem > 16384 || !f->hmetrics || f->ascent <= 0 || f->ascent > 4 * f->upem || f->descent < 0 ||
        f->descent > 4 * f->upem)
        return false;
    u32 subs = r16 (f, cm + 2);
    for (u32 i = 0; i < subs; i++) {
        u32 plat = r16 (f, cm + 4 + (u64) i * 8), off = r32 (f, cm + 8 + (u64) i * 8);
        if (plat != 0 && plat != 3)
            continue;
        u64 at = (u64) cm + off;
        if (at + 8 > f->n)
            continue;
        int fmt = (int) r16 (f, at);
        if ((fmt == 4 && !f->cmap_fmt) || fmt == 12) {
            f->cmap     = (u32) at;
            f->cmap_fmt = fmt;
        }
    }
    return f->cmap_fmt != 0;
}

static u32
glyph_index (const Font * f, u32 cp)
{
    u64 c = f->cmap;
    if (f->cmap_fmt == 12) {
        u32 lo = 0, hi = r32 (f, c + 12);
        while (lo < hi) {
            u32 m = lo + (hi - lo) / 2;
            u64 g = c + 16 + (u64) m * 12;
            if (cp > r32 (f, g + 4))
                lo = m + 1;
            else if (cp < r32 (f, g))
                hi = m;
            else
                return r32 (f, g + 8) + (cp - r32 (f, g));
        }
        return 0;
    }
    if (cp > 0xffff)
        return 0;
    u32 segx2 = r16 (f, c + 6) & ~1u;
    u32 lo = 0, hi = segx2 / 2;
    while (lo < hi) {
        u32 m = (lo + hi) / 2;
        if (cp > r16 (f, c + 14 + (u64) m * 2))
            lo = m + 1;
        else
            hi = m;
    }
    if (lo >= segx2 / 2)
        return 0;
    u64 sc    = c + 16 + segx2 + (u64) lo * 2;
    u32 start = r16 (f, sc), delta = r16 (f, sc + segx2);
    u64 ro_at = sc + 2ull * segx2;
    u32 ro    = r16 (f, ro_at);
    if (cp < start)
        return 0;
    if (!ro)
        return (cp + delta) & 0xffff;
    u32 g = r16 (f, ro_at + ro + 2ull * (cp - start));
    return g ? (g + delta) & 0xffff : 0;
}

// ---------------------------------------------------------------- outlines

struct Seg {
    float x0, y0, x1, y1;
};
struct Outline {
    Vec<Seg> segs;
    int      parts;        // composite pieces read, to stop hostile nesting
};

static void
add_line (Outline * o, float x0, float y0, float x1, float y1)
{
    if (o->segs.n < 100000)
        o->segs.push ({x0, y0, x1, y1});
}
static void
add_quad (Outline * o, float x0, float y0, float cx, float cy, float x1, float y1)
{
    const int steps = 6;
    float     px = x0, py = y0;
    for (int i = 1; i <= steps; i++) {
        float t = (float) i / steps, u = 1 - t;
        float x = u * u * x0 + 2 * u * t * cx + t * t * x1, y = u * u * y0 + 2 * u * t * cy + t * t * y1;
        add_line (o, px, py, x, y);
        px = x, py = y;
    }
}

struct Pt {
    float x, y;
    bool  on;
};

// m maps font units to pixels: x' = m0 x + m2 y + m4, y' = m1 x + m3 y + m5.
static void
load_outline (const Font * f, u32 g, const float m[6], Outline * o, int depth)
{
    if (g >= f->glyphs || depth > 5 || o->parts++ > 64)
        return;
    u64 a, b;
    if (f->long_loca)
        a = r32 (f, f->loca + (u64) g * 4), b = r32 (f, f->loca + (u64) g * 4 + 4);
    else
        a = r16 (f, f->loca + (u64) g * 2) * 2ull, b = r16 (f, f->loca + (u64) g * 2 + 2) * 2ull;
    if (b <= a || b > f->glyf_n || b - a < 10)
        return;
    u64 p = f->glyf + a, end = f->glyf + b;
    int contours = s16 (f, p);
    p += 10;
    if (contours < 0) {
        for (;;) {
            if (p + 4 > end)
                return;
            u32 fl = r16 (f, p), sub = r16 (f, p + 2);
            p += 4;
            float e = 0, h = 0, k[4] = {1, 0, 0, 1};
            if (fl & 1)
                e = (float) s16 (f, p), h = (float) s16 (f, p + 2), p += 4;
            else
                e = (float) (signed char) r8 (f, p), h = (float) (signed char) r8 (f, p + 1), p += 2;
            if (!(fl & 2))
                e = h = 0;        // point-matching: rare, not supported
            if (fl & 8)
                k[0] = k[3] = (float) s16 (f, p) / 16384, p += 2;
            else if (fl & 0x40)
                k[0] = (float) s16 (f, p) / 16384, k[3] = (float) s16 (f, p + 2) / 16384, p += 4;
            else if (fl & 0x80) {
                for (int i = 0; i < 4; i++)
                    k[i] = (float) s16 (f, p + (u64) i * 2) / 16384;
                p += 8;
            }
            float c[6] = {m[0] * k[0] + m[2] * k[1], m[1] * k[0] + m[3] * k[1], m[0] * k[2] + m[2] * k[3],
                          m[1] * k[2] + m[3] * k[3], m[0] * e + m[2] * h + m[4], m[1] * e + m[3] * h + m[5]};
            load_outline (f, sub, c, o, depth + 1);
            if (!(fl & 0x20))
                return;
        }
    }
    if (!contours)
        return;
    u64 ends = p;
    u32 npts = r16 (f, ends + (u64) (contours - 1) * 2) + 1;
    p += (u64) contours * 2;
    p += 2 + r16 (f, p);
    if (p >= end || npts > 20000)
        return;
    Pt * pt = (Pt *) calloc (npts, sizeof (Pt));
    u8 * fl = (u8 *) calloc (npts, 1);
    if (!pt || !fl)
        die ("out of memory");
    for (u32 i = 0; i < npts && p < end;) {
        u8  v   = (u8) r8 (f, p++);
        u32 rep = v & 8 ? r8 (f, p++) + 1 : 1;
        while (rep-- && i < npts)
            fl[i++] = v;
    }
    int v = 0;
    for (u32 i = 0; i < npts; i++) {
        if (fl[i] & 2)
            v += fl[i] & 16 ? (int) r8 (f, p) : -(int) r8 (f, p), p++;
        else if (!(fl[i] & 16))
            v += s16 (f, p), p += 2;
        pt[i].x  = (float) v;
        pt[i].on = fl[i] & 1;
    }
    v = 0;
    for (u32 i = 0; i < npts; i++) {
        if (fl[i] & 4)
            v += fl[i] & 32 ? (int) r8 (f, p) : -(int) r8 (f, p), p++;
        else if (!(fl[i] & 32))
            v += s16 (f, p), p += 2;
        float x = pt[i].x, y = (float) v;
        pt[i].x = m[0] * x + m[2] * y + m[4];
        pt[i].y = m[1] * x + m[3] * y + m[5];
    }
    u32 start = 0;
    for (int ci = 0; ci < contours; ci++) {
        u32 last = r16 (f, ends + (u64) ci * 2);
        if (last >= npts || last < start)
            break;
        u32        cn = last - start + 1;
        const Pt * q  = pt + start;
        // Begin on a curve point, inventing one between two control points.
        Pt   first = q[0].on ? q[0] : q[cn - 1].on ? q[cn - 1] :
                                                     Pt{(q[0].x + q[cn - 1].x) / 2, (q[0].y + q[cn - 1].y) / 2, true};
        Pt   cur = first, ctl = {};
        bool have = false;
        for (u32 i = 0; i < cn; i++) {
            Pt n = q[i];
            if (n.on) {
                if (have)
                    add_quad (o, cur.x, cur.y, ctl.x, ctl.y, n.x, n.y);
                else
                    add_line (o, cur.x, cur.y, n.x, n.y);
                cur  = n;
                have = false;
            } else {
                if (have) {
                    Pt mid = {(ctl.x + n.x) / 2, (ctl.y + n.y) / 2, true};
                    add_quad (o, cur.x, cur.y, ctl.x, ctl.y, mid.x, mid.y);
                    cur = mid;
                }
                ctl  = n;
                have = true;
            }
        }
        if (have)
            add_quad (o, cur.x, cur.y, ctl.x, ctl.y, first.x, first.y);
        else
            add_line (o, cur.x, cur.y, first.x, first.y);
        start = last + 1;
    }
    free (pt);
    free (fl);
}

// ---------------------------------------------------------------- rasterising

// Adds one edge to a signed-area accumulation buffer; a running sum along each
// row then gives exact coverage.
static void
edge (float * acc, int w, int h, Seg s)
{
    if (s.y0 == s.y1)
        return;
    float dir = 1;
    if (s.y0 > s.y1) {
        swap (s.x0, s.x1);
        swap (s.y0, s.y1);
        dir = -1;
    }
    float slope = (s.x1 - s.x0) / (s.y1 - s.y0), x = s.x0;
    for (int y = max (0, (int) s.y0); y < h && (float) y < s.y1; y++) {
        float * row = acc + (size_t) y * (size_t) w;
        float   dy  = min ((float) (y + 1), s.y1) - max ((float) y, s.y0);
        if (dy <= 0)
            continue;
        float nx = x + slope * dy, d = dy * dir;
        float a = clamp (min (x, nx), 0.f, (float) (w - 2)), b = clamp (max (x, nx), 0.f, (float) (w - 2));
        int   ai = (int) a, bi = (int) ceilf (b);
        if (bi <= ai + 1) {
            float mid = (a + b) / 2 - (float) ai;
            row[ai] += d - d * mid;
            row[ai + 1] += d * mid;
        } else {
            float inv = 1 / (b - a), af = a - (float) ai, bf = b - (float) bi + 1;
            float a0 = 0.5f * inv * (1 - af) * (1 - af), am = 0.5f * inv * bf * bf;
            row[ai] += d * a0;
            if (bi == ai + 2) {
                row[ai + 1] += d * (1 - a0 - am);
            } else {
                float a1 = inv * (1.5f - af);
                row[ai + 1] += d * (a1 - a0);
                for (int k = ai + 2; k < bi - 1; k++)
                    row[k] += d * inv;
                row[bi - 1] += d * (1 - (a1 + (float) (bi - ai - 3) * inv) - am);
            }
            row[bi] += d * am;
        }
        x = nx;
    }
}

static void
rasterise (Glyph * g, Outline * o)
{
    if (!o->segs.n)
        return;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (size_t i = 0; i < o->segs.n; i++) {
        Seg s = o->segs[i];
        x0 = min (x0, min (s.x0, s.x1)), x1 = max (x1, max (s.x0, s.x1));
        y0 = min (y0, min (s.y0, s.y1)), y1 = max (y1, max (s.y0, s.y1));
    }
    if (!(x0 > -2000 && y0 > -2000 && x1 < 2000 && y1 < 2000))
        return;        // also rejects NaN
    g->x        = (int) floorf (x0);
    g->y        = (int) floorf (y0);
    g->w        = (int) ceilf (x1) - g->x + 2;
    g->h        = (int) ceilf (y1) - g->y + 1;
    size_t  n   = (size_t) g->w * (size_t) g->h;
    float * acc = (float *) calloc (n, sizeof (float));
    g->cov      = (u8 *) malloc (n);
    if (!acc || !g->cov)
        die ("out of memory");
    for (size_t i = 0; i < o->segs.n; i++) {
        Seg s = o->segs[i];
        s.x0 -= (float) g->x, s.x1 -= (float) g->x, s.y0 -= (float) g->y, s.y1 -= (float) g->y;
        edge (acc, g->w, g->h, s);
    }
    for (int y = 0; y < g->h; y++) {
        float sum = 0;
        for (int x = 0; x < g->w; x++) {
            size_t k = (size_t) y * (size_t) g->w + (size_t) x;
            sum += acc[k];
            g->cov[k] = (u8) (min (fabsf (sum), 1.f) * 255 + 0.5f);
        }
    }
    free (acc);
}

// Columns, least significant bit on top, for U+0020..U+007E.
static const u8 builtin[95][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00},
    {0x00, 0x00, 0x5F, 0x00, 0x00},
    {0x00, 0x07, 0x00, 0x07, 0x00},
    {0x14, 0x7F, 0x14, 0x7F, 0x14},
    {0x24, 0x2A, 0x7F, 0x2A, 0x12},
    {0x23, 0x13, 0x08, 0x64, 0x62},
    {0x36, 0x49, 0x56, 0x20, 0x50},
    {0x00, 0x08, 0x07, 0x03, 0x00},
    {0x00, 0x1C, 0x22, 0x41, 0x00},
    {0x00, 0x41, 0x22, 0x1C, 0x00},
    {0x2A, 0x1C, 0x7F, 0x1C, 0x2A},
    {0x08, 0x08, 0x3E, 0x08, 0x08},
    {0x00, 0x80, 0x70, 0x30, 0x00},
    {0x08, 0x08, 0x08, 0x08, 0x08},
    {0x00, 0x00, 0x60, 0x60, 0x00},
    {0x20, 0x10, 0x08, 0x04, 0x02},
    {0x3E, 0x51, 0x49, 0x45, 0x3E},
    {0x00, 0x42, 0x7F, 0x40, 0x00},
    {0x72, 0x49, 0x49, 0x49, 0x46},
    {0x21, 0x41, 0x49, 0x4D, 0x33},
    {0x18, 0x14, 0x12, 0x7F, 0x10},
    {0x27, 0x45, 0x45, 0x45, 0x39},
    {0x3C, 0x4A, 0x49, 0x49, 0x31},
    {0x41, 0x21, 0x11, 0x09, 0x07},
    {0x36, 0x49, 0x49, 0x49, 0x36},
    {0x46, 0x49, 0x49, 0x29, 0x1E},
    {0x00, 0x00, 0x14, 0x00, 0x00},
    {0x00, 0x40, 0x34, 0x00, 0x00},
    {0x00, 0x08, 0x14, 0x22, 0x41},
    {0x14, 0x14, 0x14, 0x14, 0x14},
    {0x00, 0x41, 0x22, 0x14, 0x08},
    {0x02, 0x01, 0x59, 0x09, 0x06},
    {0x3E, 0x41, 0x5D, 0x59, 0x4E},
    {0x7C, 0x12, 0x11, 0x12, 0x7C},
    {0x7F, 0x49, 0x49, 0x49, 0x36},
    {0x3E, 0x41, 0x41, 0x41, 0x22},
    {0x7F, 0x41, 0x41, 0x41, 0x3E},
    {0x7F, 0x49, 0x49, 0x49, 0x41},
    {0x7F, 0x09, 0x09, 0x09, 0x01},
    {0x3E, 0x41, 0x41, 0x51, 0x73},
    {0x7F, 0x08, 0x08, 0x08, 0x7F},
    {0x00, 0x41, 0x7F, 0x41, 0x00},
    {0x20, 0x40, 0x41, 0x3F, 0x01},
    {0x7F, 0x08, 0x14, 0x22, 0x41},
    {0x7F, 0x40, 0x40, 0x40, 0x40},
    {0x7F, 0x02, 0x1C, 0x02, 0x7F},
    {0x7F, 0x04, 0x08, 0x10, 0x7F},
    {0x3E, 0x41, 0x41, 0x41, 0x3E},
    {0x7F, 0x09, 0x09, 0x09, 0x06},
    {0x3E, 0x41, 0x51, 0x21, 0x5E},
    {0x7F, 0x09, 0x19, 0x29, 0x46},
    {0x26, 0x49, 0x49, 0x49, 0x32},
    {0x03, 0x01, 0x7F, 0x01, 0x03},
    {0x3F, 0x40, 0x40, 0x40, 0x3F},
    {0x1F, 0x20, 0x40, 0x20, 0x1F},
    {0x3F, 0x40, 0x38, 0x40, 0x3F},
    {0x63, 0x14, 0x08, 0x14, 0x63},
    {0x03, 0x04, 0x78, 0x04, 0x03},
    {0x61, 0x59, 0x49, 0x4D, 0x43},
    {0x00, 0x7F, 0x41, 0x41, 0x41},
    {0x02, 0x04, 0x08, 0x10, 0x20},
    {0x00, 0x41, 0x41, 0x41, 0x7F},
    {0x04, 0x02, 0x01, 0x02, 0x04},
    {0x40, 0x40, 0x40, 0x40, 0x40},
    {0x00, 0x03, 0x07, 0x08, 0x00},
    {0x20, 0x54, 0x54, 0x78, 0x40},
    {0x7F, 0x28, 0x44, 0x44, 0x38},
    {0x38, 0x44, 0x44, 0x44, 0x28},
    {0x38, 0x44, 0x44, 0x28, 0x7F},
    {0x38, 0x54, 0x54, 0x54, 0x18},
    {0x00, 0x08, 0x7E, 0x09, 0x02},
    {0x18, 0xA4, 0xA4, 0x9C, 0x78},
    {0x7F, 0x08, 0x04, 0x04, 0x78},
    {0x00, 0x44, 0x7D, 0x40, 0x00},
    {0x20, 0x40, 0x40, 0x3D, 0x00},
    {0x7F, 0x10, 0x28, 0x44, 0x00},
    {0x00, 0x41, 0x7F, 0x40, 0x00},
    {0x7C, 0x04, 0x78, 0x04, 0x78},
    {0x7C, 0x08, 0x04, 0x04, 0x78},
    {0x38, 0x44, 0x44, 0x44, 0x38},
    {0xFC, 0x18, 0x24, 0x24, 0x18},
    {0x18, 0x24, 0x24, 0x18, 0xFC},
    {0x7C, 0x08, 0x04, 0x04, 0x08},
    {0x48, 0x54, 0x54, 0x54, 0x24},
    {0x04, 0x04, 0x3F, 0x44, 0x24},
    {0x3C, 0x40, 0x40, 0x20, 0x7C},
    {0x1C, 0x20, 0x40, 0x20, 0x1C},
    {0x3C, 0x40, 0x30, 0x40, 0x3C},
    {0x44, 0x28, 0x10, 0x28, 0x44},
    {0x4C, 0x90, 0x90, 0x90, 0x7C},
    {0x44, 0x64, 0x54, 0x4C, 0x44},
    {0x00, 0x08, 0x36, 0x41, 0x00},
    {0x00, 0x00, 0x77, 0x00, 0x00},
    {0x00, 0x41, 0x36, 0x08, 0x00},
    {0x02, 0x01, 0x02, 0x04, 0x02},
};

static void
builtin_glyph (Glyph * g, u32 cp, int size)
{
    int k = max (1, (size + 4) / 10);
    if (cp == 0x2026) {        // ellipsis
        g->adv = (float) (6 * k);
        g->w = 5 * k, g->h = k, g->y = -k;
        g->cov = (u8 *) calloc ((size_t) (g->w * g->h), 1);
        if (!g->cov)
            die ("out of memory");
        for (int y = 0; y < k; y++)
            for (int x = 0; x < g->w; x++)
                g->cov[y * g->w + x] = (x / k) % 2 ? 0 : 255;
        return;
    }
    static const u8 box[5] = {0x7F, 0x41, 0x41, 0x41, 0x7F};
    const u8 *      col    = cp >= 32 && cp < 127 ? builtin[cp - 32] : box;
    g->adv                 = (float) (6 * k);
    g->w = 5 * k, g->h = 8 * k, g->x = 0, g->y = -7 * k;
    g->cov = (u8 *) malloc ((size_t) (g->w * g->h));
    if (!g->cov)
        die ("out of memory");
    for (int y = 0; y < g->h; y++)
        for (int x = 0; x < g->w; x++)
            g->cov[y * g->w + x] = col[x / k] >> (y / k) & 1 ? 255 : 0;
}

static const Glyph *
get_glyph (u32 cp, int size, int sub)
{
    u64 key = (u64) cp << 16 | (u64) (size & 0xfff) << 4 | (u64) sub << 1 | 1;
    if (cache_n * 2 >= cache_cap) {
        if (cache_n > 20000) {        // a directory of exotic names; start over
            for (u32 i = 0; i < cache_cap; i++)
                free (cache[i].cov);
            free (cache);
            cache   = nullptr;
            cache_n = cache_cap = 0;
        }
        u32     cap = cache_cap ? cache_cap * 2 : 1024;
        Glyph * t   = (Glyph *) calloc (cap, sizeof (Glyph));
        if (!t)
            die ("out of memory");
        for (u32 i = 0; i < cache_cap; i++) {
            if (!cache[i].key)
                continue;
            u32 h = (u32) (cache[i].key * 0x9E3779B97F4A7C15ull >> 40) & (cap - 1);
            while (t[h].key)
                h = (h + 1) & (cap - 1);
            t[h] = cache[i];
        }
        free (cache);
        cache     = t;
        cache_cap = cap;
    }
    u32 h = (u32) (key * 0x9E3779B97F4A7C15ull >> 40) & (cache_cap - 1);
    for (; cache[h].key; h = (h + 1) & (cache_cap - 1))
        if (cache[h].key == key)
            return &cache[h];
    Glyph * g = &cache[h];
    g->key    = key;
    cache_n++;
    if (!nfonts) {
        builtin_glyph (g, cp, size);
        return g;
    }
    const Font * f  = &fonts[0];
    u32          gi = 0;
    for (int i = 0; i < nfonts; i++) {
        gi = glyph_index (&fonts[i], cp);
        if (gi) {
            f = &fonts[i];
            break;
        }
    }
    float k      = (float) size / (float) f->upem;
    g->adv       = (float) r16 (f, f->hmtx + (u64) min (gi, f->hmetrics - 1) * 4) * k;
    Outline o    = {};
    float   m[6] = {k, 0, 0, -k, (float) sub / 4, 0};
    load_outline (f, gi, m, &o, 0);
    rasterise (g, &o);
    o.segs.release ();
    return g;
}

// ---------------------------------------------------------------- public

static bool
add_font (const char * path)
{
    if (nfonts == 4)
        return false;
    int fd = open (path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st;
    void *      m = MAP_FAILED;
    if (fstat (fd, &st) == 0 && S_ISREG (st.st_mode) && st.st_size > 64)
        m = mmap (nullptr, (size_t) st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close (fd);
    if (m == MAP_FAILED)
        return false;
    if (font_parse (&fonts[nfonts], (const u8 *) m, (size_t) st.st_size)) {
        nfonts++;
        return true;
    }
    munmap (m, (size_t) st.st_size);
    return false;
}

static void
drop_cache ()
{
    for (u32 i = 0; i < cache_cap; i++)
        free (cache[i].cov);
    free (cache);
    cache   = nullptr;
    cache_n = cache_cap = 0;
}

void
font_init ()
{
    drop_cache ();
    static const char * const main_fonts[] = {
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/OpenSans-Regular.ttf",
        "/usr/share/fonts/TTF/Roboto-Regular.ttf",
    };
    static const char * const extra[] = {
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf",
        "/usr/share/fonts/noto/NotoSansArabic-Regular.ttf",
    };
    const char * env = getenv ("CLEANER_FONT");
    if (env && !strcmp (env, "builtin"))
        return;
    if (!(env && *env && add_font (env)))
        for (const char * p : main_fonts)
            if (add_font (p))
                break;
    if (nfonts)
        for (const char * p : extra)
            add_font (p);
}

bool
font_use_memory (const u8 * data, size_t n)
{
    drop_cache ();
    nfonts = 0;
    if (!font_parse (&fonts[0], data, n))
        return false;
    nfonts = 1;
    return true;
}

TextMetrics
text_metrics (int size)
{
    if (!nfonts) {
        int k = max (1, (size + 4) / 10);
        return {7 * k, k};
    }
    float k = (float) size / (float) fonts[0].upem;
    return {(int) ((float) fonts[0].ascent * k + 0.5f), (int) ((float) fonts[0].descent * k + 0.5f)};
}

u32
utf8_next (const char * s, size_t n, size_t * i)
{
    u8 a = (u8) s[(*i)++];
    if (a < 0x80)
        return a < 32 || a == 127 ? 0xfffd : a;
    int more = a >= 0xf0 && a < 0xf5 ? 3 : a >= 0xe0 ? 2 :
                                       a >= 0xc2     ? 1 :
                                                       0;
    if (!more || a >= 0xf5)
        return 0xfffd;
    u32    cp = a & (0x3fu >> more);
    size_t at = *i;
    for (int k = 0; k < more; k++, at++) {
        if (at >= n || ((u8) s[at] & 0xc0) != 0x80)
            return 0xfffd;
        cp = cp << 6 | ((u8) s[at] & 0x3f);
    }
    if ((more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) || cp > 0x10ffff || (cp >= 0xd800 && cp < 0xe000))
        return 0xfffd;
    *i = at;
    // Direction overrides can make a name display as something else.
    if ((cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069))
        return 0xfffd;
    return cp;
}

int
text_width (const char * s, size_t n, int size)
{
    float x = 0;
    for (size_t i = 0; i < n;)
        x += get_glyph (utf8_next (s, n, &i), size, 0)->adv;
    return (int) ceilf (x);
}

int
text_at (Canvas * c, int x0, int y0, const char * s, size_t n, int size, u32 rgb)
{
    float pen = (float) x0;
    for (size_t i = 0; i < n;) {
        u32           cp  = utf8_next (s, n, &i);
        float         fl  = floorf (pen);
        int           sub = nfonts ? (int) ((pen - fl) * 4) & 3 : 0;
        const Glyph * g   = get_glyph (cp, size, sub);
        if (g->cov) {
            Rect full = {(int) fl + g->x, y0 + g->y, g->w, g->h}, r = intersect (full, c->clip);
            for (int y = r.y; y < r.y + r.h; y++) {
                const u8 * cv = g->cov + (size_t) (y - full.y) * (size_t) g->w + (r.x - full.x);
                u32 *      p  = c->px + (size_t) y * (size_t) c->w + r.x;
                for (int x = 0; x < r.w; x++)
                    if (cv[x])
                        p[x] = mix (p[x], rgb, cv[x]);
            }
        }
        pen += g->adv;
    }
    return (int) ceilf (pen) - x0;
}

int
text_in (Canvas * c, Rect r, const char * s, int size, u32 rgb, Align al, bool keep_end)
{
    if (r.w <= 0 || r.h <= 0)
        return 0;
    size_t      n    = strlen (s);
    TextMetrics m    = text_metrics (size);
    int         base = r.y + (r.h + m.ascent - m.descent) / 2;
    int         w    = text_width (s, n, size);
    Rect        old  = c->clip;
    c->clip          = intersect (old, r);
    if (w <= r.w) {
        int x = al == LEFT ? r.x : al == RIGHT ? r.x + r.w - w :
                                                 r.x + (r.w - w) / 2;
        text_at (c, x, base, s, n, size, rgb);
        c->clip = old;
        return w;
    }
    static const char dots[] = "\xe2\x80\xa6";
    int               dw = text_width (dots, 3, size), used = 0;
    if (dw <= r.w) {
        if (keep_end) {
            size_t from = 0;
            while (from < n && text_width (s + from, n - from, size) + dw > r.w) {
                // Long paths: jump, then refine one character at a time.
                size_t skip = (n - from) / 8;
                while (skip > 1 && text_width (s + from + skip, n - from - skip, size) + dw <= r.w)
                    skip /= 2;
                from += max (skip, (size_t) 1);
                while (from < n && ((u8) s[from] & 0xc0) == 0x80)
                    from++;
            }
            used = text_at (c, r.x, base, dots, 3, size, rgb);
            used += text_at (c, r.x + used, base, s + from, n - from, size, rgb);
        } else {
            float  x = 0;
            size_t i = 0, cut = 0;
            while (i < n) {
                x += get_glyph (utf8_next (s, n, &i), size, 0)->adv;
                if (x + (float) dw > (float) r.w)
                    break;
                cut = i;
            }
            used = text_at (c, r.x, base, s, cut, size, rgb);
            used += text_at (c, r.x + used, base, dots, 3, size, rgb);
        }
    }
    c->clip = old;
    return used;
}
