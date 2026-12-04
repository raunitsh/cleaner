#include "draw.h"
#include <math.h>

Rect
intersect (Rect a, Rect b)
{
    int x = max (a.x, b.x), y = max (a.y, b.y);
    int r = min (a.x + a.w, b.x + b.w), d = min (a.y + a.h, b.y + b.h);
    return {x, y, max (0, r - x), max (0, d - y)};
}

void
canvas_resize (Canvas * c, int w, int h)
{
    if (w != c->w || h != c->h || !c->px) {
        free (c->px);
        c->px = (u32 *) calloc ((size_t) w * (size_t) h, 4);
        if (!c->px)
            die ("out of memory");
        c->w = w;
        c->h = h;
    }
    c->clip = {0, 0, w, h};
}

u32
mix (u32 a, u32 b, int t)
{
    u32 s  = (u32) (t + (t >> 7));        // 0..256
    u32 rb = ((a & 0xff00ff) * (256 - s) + (b & 0xff00ff) * s) >> 8 & 0xff00ff;
    u32 g  = ((a & 0x00ff00) * (256 - s) + (b & 0x00ff00) * s) >> 8 & 0x00ff00;
    return rb | g;
}

void
fill (Canvas * c, Rect r, u32 rgb)
{
    int   y, x;
    u32 * p;

    r = intersect (r, c->clip);
    for (y = r.y; y < r.y + r.h; y++) {
        p = c->px + (size_t) y * (size_t) c->w + r.x;
        for (x = 0; x < r.w; x++)
            p[x] = rgb;
    }
}

void
blend (Canvas * c, Rect r, u32 rgb, int alpha)
{
    int   y, x;
    u32 * p;

    r = intersect (r, c->clip);
    for (y = r.y; y < r.y + r.h; y++) {
        p = c->px + (size_t) y * (size_t) c->w + r.x;
        for (x = 0; x < r.w; x++)
            p[x] = mix (p[x], rgb, alpha);
    }
}

static void
dot (Canvas * c, int x, int y, u32 rgb, int alpha)
{
    u32 * p;

    if (!c->clip.has (x, y) || alpha <= 0)
        return;
    p  = c->px + (size_t) y * (size_t) c->w + x;
    *p = mix (*p, rgb, min (alpha, 255));
}

void
round_rect (Canvas * c, Rect r, int rad, u32 rgb, int alpha)
{
    int   y, x, a;
    float dx, dy, cov;

    if (r.w <= 0 || r.h <= 0)
        return;
    rad = min (rad, min (r.w, r.h) / 2);
    if (alpha >= 255) {
        fill (c, {r.x, r.y + rad, r.w, r.h - 2 * rad}, rgb);
        fill (c, {r.x + rad, r.y, r.w - 2 * rad, rad}, rgb);
        fill (c, {r.x + rad, r.y + r.h - rad, r.w - 2 * rad, rad}, rgb);
    } else {
        blend (c, {r.x, r.y + rad, r.w, r.h - 2 * rad}, rgb, alpha);
        blend (c, {r.x + rad, r.y, r.w - 2 * rad, rad}, rgb, alpha);
        blend (c, {r.x + rad, r.y + r.h - rad, r.w - 2 * rad, rad}, rgb, alpha);
    }
    for (y = 0; y < rad; y++)
        for (x = 0; x < rad; x++) {
            dx  = (float) rad - (float) x - 0.5f;
            dy  = (float) rad - (float) y - 0.5f;
            cov = clamp ((float) rad - sqrtf (dx * dx + dy * dy) + 0.5f, 0.f, 1.f);
            a   = (int) (cov * (float) alpha);
            dot (c, r.x + x, r.y + y, rgb, a);
            dot (c, r.x + r.w - 1 - x, r.y + y, rgb, a);
            dot (c, r.x + x, r.y + r.h - 1 - y, rgb, a);
            dot (c, r.x + r.w - 1 - x, r.y + r.h - 1 - y, rgb, a);
        }
}

void
outline (Canvas * c, Rect r, int t, u32 rgb)
{
    t = min (t, max (1, min (r.w, r.h) / 2));
    fill (c, {r.x, r.y, r.w, t}, rgb);
    fill (c, {r.x, r.y + r.h - t, r.w, t}, rgb);
    fill (c, {r.x, r.y + t, t, r.h - 2 * t}, rgb);
    fill (c, {r.x + r.w - t, r.y + t, t, r.h - 2 * t}, rgb);
}

void
poly (Canvas * c, const float (*p)[2], int n, u32 rgb)
{
    float x0 = p[0][0], x1 = x0, y0 = p[0][1], y1 = y0, area = 0;
    int   i, j, y, x, hit, s;
    float sign, px, py;
    bool  in;

    for (i = 0; i < n; i++) {
        j  = (i + 1) % n;
        x0 = min (x0, p[i][0]), x1 = max (x1, p[i][0]);
        y0 = min (y0, p[i][1]), y1 = max (y1, p[i][1]);
        area += p[i][0] * p[j][1] - p[j][0] * p[i][1];
    }
    sign = area < 0 ? -1.f : 1.f;
    for (y = (int) floorf (y0); y < (int) ceilf (y1); y++)
        for (x = (int) floorf (x0); x < (int) ceilf (x1); x++) {
            hit = 0;
            for (s = 0; s < 16; s++) {
                px = (float) x + ((float) (s & 3) + 0.5f) / 4;
                py = (float) y + ((float) (s >> 2) + 0.5f) / 4;
                in = true;
                for (i = 0; i < n && in; i++) {
                    j  = (i + 1) % n;
                    in = sign * ((p[j][0] - p[i][0]) * (py - p[i][1]) - (p[j][1] - p[i][1]) * (px - p[i][0])) >= 0;
                }
                hit += in;
            }
            dot (c, x, y, rgb, hit * 255 / 16);
        }
}
