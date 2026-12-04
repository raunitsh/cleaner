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
Read8 (const Font * f, u64 o)
{
    return o < f->n ? f->d[o] : 0;
}
static u32
Read16 (const Font * f, u64 o)
{
    return o + 2 <= f->n ? (u32) f->d[o] << 8 | f->d[o + 1] : 0;
}
static i32
ReadS16 (const Font * f, u64 o)
{
    return (i16) Read16 (f, o);
}
static u32
Read32 (const Font * f, u64 o)
{
    return Read16 (f, o) << 16 | Read16 (f, o + 2);
}

static bool
FindTable (const Font * f, const char * tag, u32 * off, u32 * len)
{
    u32 count = Read16 (f, 4);
    u32 i;
    u64 e;

    for (i = 0; i < count; i++) {
        e = 12 + (u64) i * 16;
        if (e + 16 > f->n || memcmp (f->d + e, tag, 4) != 0)
            continue;
        *off = Read32 (f, e + 8);
        *len = Read32 (f, e + 12);
        return *off < f->n && *len <= f->n - *off;
    }
    return false;
}

static bool
FontParse (Font * f, const u8 * d, size_t n)
{
    u32 ver, head, hhea, maxp, cm, len, subs, i, plat, off;
    u64 at;
    int fmt;

    *f   = Font{};
    f->d = d;
    f->n = n;
    ver  = Read32 (f, 0);
    if (ver != 0x00010000 && ver != 0x74727565)
        return false;
    if (!FindTable (f, "head", &head, &len) || !FindTable (f, "hhea", &hhea, &len) || !FindTable (f, "maxp", &maxp, &len) ||
        !FindTable (f, "cmap", &cm, &len) || !FindTable (f, "glyf", &f->glyf, &f->glyf_n) ||
        !FindTable (f, "loca", &f->loca, &f->loca_n) || !FindTable (f, "hmtx", &f->hmtx, &f->hmtx_n))
        return false;
    f->upem      = (int) Read16 (f, head + 18);
    f->long_loca = Read16 (f, head + 50) != 0;
    f->ascent    = ReadS16 (f, hhea + 4);
    f->descent   = -ReadS16 (f, hhea + 6);
    f->hmetrics  = Read16 (f, hhea + 34);
    f->glyphs    = Read16 (f, maxp + 4);
    if (f->upem < 16 || f->upem > 16384 || !f->hmetrics || f->ascent <= 0 || f->ascent > 4 * f->upem || f->descent < 0 ||
        f->descent > 4 * f->upem)
        return false;
    subs = Read16 (f, cm + 2);
    for (i = 0; i < subs; i++) {
        plat = Read16 (f, cm + 4 + (u64) i * 8);
        off  = Read32 (f, cm + 8 + (u64) i * 8);
        if (plat != 0 && plat != 3)
            continue;
        at = (u64) cm + off;
        if (at + 8 > f->n)
            continue;
        fmt = (int) Read16 (f, at);
        if ((fmt == 4 && !f->cmap_fmt) || fmt == 12) {
            f->cmap     = (u32) at;
            f->cmap_fmt = fmt;
        }
    }
    return f->cmap_fmt != 0;
}

static u32
GlyphIndex (const Font * f, u32 cp)
{
    u64 c = f->cmap;
    u32 lo, hi, m, segx2, start, delta, ro, gid;
    u64 g, sc, ro_at;

    if (f->cmap_fmt == 12) {
        lo = 0;
        hi = Read32 (f, c + 12);
        while (lo < hi) {
            m = lo + (hi - lo) / 2;
            g = c + 16 + (u64) m * 12;
            if (cp > Read32 (f, g + 4))
                lo = m + 1;
            else if (cp < Read32 (f, g))
                hi = m;
            else
                return Read32 (f, g + 8) + (cp - Read32 (f, g));
        }
        return 0;
    }
    if (cp > 0xffff)
        return 0;
    segx2 = Read16 (f, c + 6) & ~1u;
    lo    = 0;
    hi    = segx2 / 2;
    while (lo < hi) {
        m = (lo + hi) / 2;
        if (cp > Read16 (f, c + 14 + (u64) m * 2))
            lo = m + 1;
        else
            hi = m;
    }
    if (lo >= segx2 / 2)
        return 0;
    sc    = c + 16 + segx2 + (u64) lo * 2;
    start = Read16 (f, sc);
    delta = Read16 (f, sc + segx2);
    ro_at = sc + 2ull * segx2;
    ro    = Read16 (f, ro_at);
    if (cp < start)
        return 0;
    if (!ro)
        return (cp + delta) & 0xffff;
    gid = Read16 (f, ro_at + ro + 2ull * (cp - start));
    return gid ? (gid + delta) & 0xffff : 0;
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
AddLine (Outline * o, float x0, float y0, float x1, float y1)
{
    if (o->segs.n < 100000)
        o->segs.Push ({x0, y0, x1, y1});
}
static void
AddQuad (Outline * o, float x0, float y0, float cx, float cy, float x1, float y1)
{
    const int steps = 6;
    float     px = x0, py = y0;
    int       i;
    float     t, u, x, y;

    for (i = 1; i <= steps; i++) {
        t = (float) i / steps;
        u = 1 - t;
        x = u * u * x0 + 2 * u * t * cx + t * t * x1;
        y = u * u * y0 + 2 * u * t * cy + t * t * y1;
        AddLine (o, px, py, x, y);
        px = x, py = y;
    }
}

struct Pt {
    float x, y;
    bool  on;
};

// m maps font units to pixels: x' = m0 x + m2 y + m4, y' = m1 x + m3 y + m5.
static void
LoadOutline (const Font * f, u32 g, const float m[6], Outline * o, int depth)
{
    u64        a, b, p, end, ends;
    int        contours, ki, ci;
    u32        part, sub, npts, i, rep, last, cn;
    float      e, h, k[4], c[6], x, y;
    Pt *       pt;
    u8 *       fl;
    u8         bits;
    const Pt * q;
    Pt         first, cur, ctl, n, mid;
    bool       have;
    int        v     = 0;
    u32        start = 0;

    if (g >= f->glyphs || depth > 5 || o->parts++ > 64)
        return;
    if (f->long_loca)
        a = Read32 (f, f->loca + (u64) g * 4), b = Read32 (f, f->loca + (u64) g * 4 + 4);
    else
        a = Read16 (f, f->loca + (u64) g * 2) * 2ull, b = Read16 (f, f->loca + (u64) g * 2 + 2) * 2ull;
    if (b <= a || b > f->glyf_n || b - a < 10)
        return;
    p        = f->glyf + a;
    end      = f->glyf + b;
    contours = ReadS16 (f, p);
    p += 10;
    if (contours < 0) {
        for (;;) {
            if (p + 4 > end)
                return;
            part = Read16 (f, p);
            sub  = Read16 (f, p + 2);
            p += 4;
            e    = 0;
            h    = 0;
            k[0] = k[3] = 1;
            k[1] = k[2] = 0;
            if (part & 1)
                e = (float) ReadS16 (f, p), h = (float) ReadS16 (f, p + 2), p += 4;
            else
                e = (float) (signed char) Read8 (f, p), h = (float) (signed char) Read8 (f, p + 1), p += 2;
            if (!(part & 2))
                e = h = 0;        // point-matching: rare, not supported
            if (part & 8)
                k[0] = k[3] = (float) ReadS16 (f, p) / 16384, p += 2;
            else if (part & 0x40)
                k[0] = (float) ReadS16 (f, p) / 16384, k[3] = (float) ReadS16 (f, p + 2) / 16384, p += 4;
            else if (part & 0x80) {
                for (ki = 0; ki < 4; ki++)
                    k[ki] = (float) ReadS16 (f, p + (u64) ki * 2) / 16384;
                p += 8;
            }
            c[0] = m[0] * k[0] + m[2] * k[1];
            c[1] = m[1] * k[0] + m[3] * k[1];
            c[2] = m[0] * k[2] + m[2] * k[3];
            c[3] = m[1] * k[2] + m[3] * k[3];
            c[4] = m[0] * e + m[2] * h + m[4];
            c[5] = m[1] * e + m[3] * h + m[5];
            LoadOutline (f, sub, c, o, depth + 1);
            if (!(part & 0x20))
                return;
        }
    }
    if (!contours)
        return;
    ends = p;
    npts = Read16 (f, ends + (u64) (contours - 1) * 2) + 1;
    p += (u64) contours * 2;
    p += 2 + Read16 (f, p);
    if (p >= end || npts > 20000)
        return;
    pt = (Pt *) calloc (npts, sizeof (Pt));
    fl = (u8 *) calloc (npts, 1);
    if (!pt || !fl)
        Die ("out of memory");
    for (i = 0; i < npts && p < end;) {
        bits = (u8) Read8 (f, p++);
        rep  = bits & 8 ? Read8 (f, p++) + 1 : 1;
        while (rep-- && i < npts)
            fl[i++] = bits;
    }
    for (i = 0; i < npts; i++) {
        if (fl[i] & 2)
            v += fl[i] & 16 ? (int) Read8 (f, p) : -(int) Read8 (f, p), p++;
        else if (!(fl[i] & 16))
            v += ReadS16 (f, p), p += 2;
        pt[i].x  = (float) v;
        pt[i].on = fl[i] & 1;
    }
    v = 0;
    for (i = 0; i < npts; i++) {
        if (fl[i] & 4)
            v += fl[i] & 32 ? (int) Read8 (f, p) : -(int) Read8 (f, p), p++;
        else if (!(fl[i] & 32))
            v += ReadS16 (f, p), p += 2;
        x       = pt[i].x;
        y       = (float) v;
        pt[i].x = m[0] * x + m[2] * y + m[4];
        pt[i].y = m[1] * x + m[3] * y + m[5];
    }
    for (ci = 0; ci < contours; ci++) {
        last = Read16 (f, ends + (u64) ci * 2);
        if (last >= npts || last < start)
            break;
        cn = last - start + 1;
        q  = pt + start;
        // Begin on a curve point, inventing one between two control points.
        first = q[0].on ? q[0] : q[cn - 1].on ? q[cn - 1] :
                                                Pt{(q[0].x + q[cn - 1].x) / 2, (q[0].y + q[cn - 1].y) / 2, true};
        cur   = first;
        ctl   = {};
        have  = false;
        for (i = 0; i < cn; i++) {
            n = q[i];
            if (n.on) {
                if (have)
                    AddQuad (o, cur.x, cur.y, ctl.x, ctl.y, n.x, n.y);
                else
                    AddLine (o, cur.x, cur.y, n.x, n.y);
                cur  = n;
                have = false;
            } else {
                if (have) {
                    mid = {(ctl.x + n.x) / 2, (ctl.y + n.y) / 2, true};
                    AddQuad (o, cur.x, cur.y, ctl.x, ctl.y, mid.x, mid.y);
                    cur = mid;
                }
                ctl  = n;
                have = true;
            }
        }
        if (have)
            AddQuad (o, cur.x, cur.y, ctl.x, ctl.y, first.x, first.y);
        else
            AddLine (o, cur.x, cur.y, first.x, first.y);
        start = last + 1;
    }
    free (pt);
    free (fl);
}

// ---------------------------------------------------------------- rasterising

// Adds one edge to a signed-area accumulation buffer; a running sum along each
// row then gives exact coverage.
static void
Edge (float * acc, int w, int h, Seg s)
{
    float   slope, x, dy, nx, d, a, b, mid, inv, af, bf, a0, am, a1;
    int     y, ai, bi, k;
    float * row;
    float   dir = 1;

    if (s.y0 == s.y1)
        return;
    if (s.y0 > s.y1) {
        Swap (s.x0, s.x1);
        Swap (s.y0, s.y1);
        dir = -1;
    }
    slope = (s.x1 - s.x0) / (s.y1 - s.y0);
    x     = s.x0;
    for (y = Max (0, (int) s.y0); y < h && (float) y < s.y1; y++) {
        row = acc + (size_t) y * (size_t) w;
        dy  = Min ((float) (y + 1), s.y1) - Max ((float) y, s.y0);
        if (dy <= 0)
            continue;
        nx = x + slope * dy;
        d  = dy * dir;
        a  = Clamp (Min (x, nx), 0.f, (float) (w - 2));
        b  = Clamp (Max (x, nx), 0.f, (float) (w - 2));
        ai = (int) a;
        bi = (int) ceilf (b);
        if (bi <= ai + 1) {
            mid = (a + b) / 2 - (float) ai;
            row[ai] += d - d * mid;
            row[ai + 1] += d * mid;
        } else {
            inv = 1 / (b - a);
            af  = a - (float) ai;
            bf  = b - (float) bi + 1;
            a0  = 0.5f * inv * (1 - af) * (1 - af);
            am  = 0.5f * inv * bf * bf;
            row[ai] += d * a0;
            if (bi == ai + 2) {
                row[ai + 1] += d * (1 - a0 - am);
            } else {
                a1 = inv * (1.5f - af);
                row[ai + 1] += d * (a1 - a0);
                for (k = ai + 2; k < bi - 1; k++)
                    row[k] += d * inv;
                row[bi - 1] += d * (1 - (a1 + (float) (bi - ai - 3) * inv) - am);
            }
            row[bi] += d * am;
        }
        x = nx;
    }
}

static void
Rasterise (Glyph * g, Outline * o)
{
    size_t  i, n, k;
    Seg     s;
    float * acc;
    int     y, x;
    float   sum;
    float   x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;

    if (!o->segs.n)
        return;
    for (i = 0; i < o->segs.n; i++) {
        s  = o->segs[i];
        x0 = Min (x0, Min (s.x0, s.x1)), x1 = Max (x1, Max (s.x0, s.x1));
        y0 = Min (y0, Min (s.y0, s.y1)), y1 = Max (y1, Max (s.y0, s.y1));
    }
    if (!(x0 > -2000 && y0 > -2000 && x1 < 2000 && y1 < 2000))
        return;        // also rejects NaN
    g->x   = (int) floorf (x0);
    g->y   = (int) floorf (y0);
    g->w   = (int) ceilf (x1) - g->x + 2;
    g->h   = (int) ceilf (y1) - g->y + 1;
    n      = (size_t) g->w * (size_t) g->h;
    acc    = (float *) calloc (n, sizeof (float));
    g->cov = (u8 *) malloc (n);
    if (!acc || !g->cov)
        Die ("out of memory");
    for (i = 0; i < o->segs.n; i++) {
        s = o->segs[i];
        s.x0 -= (float) g->x, s.x1 -= (float) g->x, s.y0 -= (float) g->y, s.y1 -= (float) g->y;
        Edge (acc, g->w, g->h, s);
    }
    for (y = 0; y < g->h; y++) {
        sum = 0;
        for (x = 0; x < g->w; x++) {
            k = (size_t) y * (size_t) g->w + (size_t) x;
            sum += acc[k];
            g->cov[k] = (u8) (Min (fabsf (sum), 1.f) * 255 + 0.5f);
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
BuiltinGlyph (Glyph * g, u32 cp, int size)
{
    int             k = Max (1, (size + 4) / 10);
    int             y, x;
    const u8 *      col;
    static const u8 box[5] = {0x7F, 0x41, 0x41, 0x41, 0x7F};

    if (cp == 0x2026) {        // ellipsis
        g->adv = (float) (6 * k);
        g->w = 5 * k, g->h = k, g->y = -k;
        g->cov = (u8 *) calloc ((size_t) (g->w * g->h), 1);
        if (!g->cov)
            Die ("out of memory");
        for (y = 0; y < k; y++)
            for (x = 0; x < g->w; x++)
                g->cov[y * g->w + x] = (x / k) % 2 ? 0 : 255;
        return;
    }
    col    = cp >= 32 && cp < 127 ? builtin[cp - 32] : box;
    g->adv = (float) (6 * k);
    g->w = 5 * k, g->h = 8 * k, g->x = 0, g->y = -7 * k;
    g->cov = (u8 *) malloc ((size_t) (g->w * g->h));
    if (!g->cov)
        Die ("out of memory");
    for (y = 0; y < g->h; y++)
        for (x = 0; x < g->w; x++)
            g->cov[y * g->w + x] = col[x / k] >> (y / k) & 1 ? 255 : 0;
}

static const Glyph *
GetGlyph (u32 cp, int size, int sub)
{
    u64          key = (u64) cp << 16 | (u64) (size & 0xfff) << 4 | (u64) sub << 1 | 1;
    u32          i, cap, h;
    Glyph *      t, *g;
    const Font * f;
    int          fi;
    float        k;
    u32          gi   = 0;
    Outline      o    = {};
    float        m[6] = {};

    if (cache_n * 2 >= cache_cap) {
        if (cache_n > 20000) {        // a directory of exotic names; start over
            for (i = 0; i < cache_cap; i++)
                free (cache[i].cov);
            free (cache);
            cache   = nullptr;
            cache_n = cache_cap = 0;
        }
        cap = cache_cap ? cache_cap * 2 : 1024;
        t   = (Glyph *) calloc (cap, sizeof (Glyph));
        if (!t)
            Die ("out of memory");
        for (i = 0; i < cache_cap; i++) {
            if (!cache[i].key)
                continue;
            h = (u32) (cache[i].key * 0x9E3779B97F4A7C15ull >> 40) & (cap - 1);
            while (t[h].key)
                h = (h + 1) & (cap - 1);
            t[h] = cache[i];
        }
        free (cache);
        cache     = t;
        cache_cap = cap;
    }
    h = (u32) (key * 0x9E3779B97F4A7C15ull >> 40) & (cache_cap - 1);
    for (; cache[h].key; h = (h + 1) & (cache_cap - 1))
        if (cache[h].key == key)
            return &cache[h];
    g      = &cache[h];
    g->key = key;
    cache_n++;
    if (!nfonts) {
        BuiltinGlyph (g, cp, size);
        return g;
    }
    f = &fonts[0];
    for (fi = 0; fi < nfonts; fi++) {
        gi = GlyphIndex (&fonts[fi], cp);
        if (gi) {
            f = &fonts[fi];
            break;
        }
    }
    k      = (float) size / (float) f->upem;
    g->adv = (float) Read16 (f, f->hmtx + (u64) Min (gi, f->hmetrics - 1) * 4) * k;
    m[0]   = k;
    m[3]   = -k;
    m[4]   = (float) sub / 4;
    LoadOutline (f, gi, m, &o, 0);
    Rasterise (g, &o);
    o.segs.Release ();
    return g;
}

// ---------------------------------------------------------------- public

static bool
AddFont (const char * path)
{
    int         fd;
    struct stat st;
    void *      m = MAP_FAILED;

    if (nfonts == 4)
        return false;
    fd = open (path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    if (fstat (fd, &st) == 0 && S_ISREG (st.st_mode) && st.st_size > 64)
        m = mmap (nullptr, (size_t) st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close (fd);
    if (m == MAP_FAILED)
        return false;
    if (FontParse (&fonts[nfonts], (const u8 *) m, (size_t) st.st_size)) {
        nfonts++;
        return true;
    }
    munmap (m, (size_t) st.st_size);
    return false;
}

static void
DropCache ()
{
    u32 i;

    for (i = 0; i < cache_cap; i++)
        free (cache[i].cov);
    free (cache);
    cache   = nullptr;
    cache_n = cache_cap = 0;
}

void
FontInit ()
{
    const char *env, *const *p;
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

    DropCache ();
    env = getenv ("CLEANER_FONT");
    if (env && !strcmp (env, "builtin"))
        return;
    if (!(env && *env && AddFont (env)))
        for (p = main_fonts; p < ArrayEnd (main_fonts); p++)
            if (AddFont (*p))
                break;
    if (nfonts)
        for (p = extra; p < ArrayEnd (extra); p++)
            AddFont (*p);
}

bool
FontUseMemory (const u8 * data, size_t n)
{
    DropCache ();
    nfonts = 0;
    if (!FontParse (&fonts[0], data, n))
        return false;
    nfonts = 1;
    return true;
}

TextMetrics
GetTextMetrics (int size)
{
    int   cell;
    float k;

    if (!nfonts) {
        cell = Max (1, (size + 4) / 10);
        return {7 * cell, cell};
    }
    k = (float) size / (float) fonts[0].upem;
    return {(int) ((float) fonts[0].ascent * k + 0.5f), (int) ((float) fonts[0].descent * k + 0.5f)};
}

u32
Utf8Next (const char * s, size_t n, size_t * i)
{
    u8     a = (u8) s[(*i)++];
    int    more, k;
    u32    cp;
    size_t at;

    if (a < 0x80)
        return a < 32 || a == 127 ? 0xfffd : a;
    more = a >= 0xf0 && a < 0xf5 ? 3 : a >= 0xe0 ? 2 :
                                   a >= 0xc2     ? 1 :
                                                   0;
    if (!more || a >= 0xf5)
        return 0xfffd;
    cp = a & (0x3fu >> more);
    at = *i;
    for (k = 0; k < more; k++, at++) {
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
TextWidth (const char * s, size_t n, int size)
{
    float  x = 0;
    size_t i;

    for (i = 0; i < n;)
        x += GetGlyph (Utf8Next (s, n, &i), size, 0)->adv;
    return (int) ceilf (x);
}

int
TextAt (Canvas * c, int x0, int y0, const char * s, size_t n, int size, u32 rgb)
{
    float         pen = (float) x0;
    size_t        i;
    u32           cp;
    float         fl;
    int           sub, y, x;
    const Glyph * g;
    Rect          full, r;
    const u8 *    cv;
    u32 *         p;

    for (i = 0; i < n;) {
        cp  = Utf8Next (s, n, &i);
        fl  = floorf (pen);
        sub = nfonts ? (int) ((pen - fl) * 4) & 3 : 0;
        g   = GetGlyph (cp, size, sub);
        if (g->cov) {
            full = {(int) fl + g->x, y0 + g->y, g->w, g->h};
            r    = Intersect (full, c->clip);
            for (y = r.y; y < r.y + r.h; y++) {
                cv = g->cov + (size_t) (y - full.y) * (size_t) g->w + (r.x - full.x);
                p  = c->px + (size_t) y * (size_t) c->w + r.x;
                for (x = 0; x < r.w; x++)
                    if (cv[x])
                        p[x] = Mix (p[x], rgb, cv[x]);
            }
        }
        pen += g->adv;
    }
    return (int) ceilf (pen) - x0;
}

int
TextIn (Canvas * c, Rect r, const char * s, int size, u32 rgb, Align al, bool keep_end)
{
    size_t            n, skip;
    TextMetrics       m;
    int               base, w, x, dw, used;
    Rect              old;
    static const char dots[] = "\xe2\x80\xa6";
    size_t            from   = 0;
    float             pen    = 0;
    size_t            i = 0, cut = 0;

    if (r.w <= 0 || r.h <= 0)
        return 0;
    n       = strlen (s);
    m       = GetTextMetrics (size);
    base    = r.y + (r.h + m.ascent - m.descent) / 2;
    w       = TextWidth (s, n, size);
    old     = c->clip;
    c->clip = Intersect (old, r);
    if (w <= r.w) {
        x = al == LEFT ? r.x : al == RIGHT ? r.x + r.w - w :
                                             r.x + (r.w - w) / 2;
        TextAt (c, x, base, s, n, size, rgb);
        c->clip = old;
        return w;
    }
    dw   = TextWidth (dots, 3, size);
    used = 0;
    if (dw <= r.w) {
        if (keep_end) {
            while (from < n && TextWidth (s + from, n - from, size) + dw > r.w) {
                // Long paths: jump, then refine one character at a time.
                skip = (n - from) / 8;
                while (skip > 1 && TextWidth (s + from + skip, n - from - skip, size) + dw <= r.w)
                    skip /= 2;
                from += Max (skip, (size_t) 1);
                while (from < n && ((u8) s[from] & 0xc0) == 0x80)
                    from++;
            }
            used = TextAt (c, r.x, base, dots, 3, size, rgb);
            used += TextAt (c, r.x + used, base, s + from, n - from, size, rgb);
        } else {
            while (i < n) {
                pen += GetGlyph (Utf8Next (s, n, &i), size, 0)->adv;
                if (pen + (float) dw > (float) r.w)
                    break;
                cut = i;
            }
            used = TextAt (c, r.x, base, s, cut, size, rgb);
            used += TextAt (c, r.x + used, base, dots, 3, size, rgb);
        }
    }
    c->clip = old;
    return used;
}
