#include "treemap.h"

struct Layout {
    const Tree * t;
    Vec<Tile> *  out;
    int          header, gap;
};

static void place (Layout * l, u32 node, Rect r, int depth);

// Fills r with dir's children. Sizes are cut on whole pixels from running sums,
// so rows always meet exactly.
static void
squarify (Layout * l, u32 dir, Rect r, int depth)
{
    const Tree * t    = l->t;
    const Node & d    = t->nodes[dir];
    double       left = 0;
    u32          i, j, k;
    double       scale, side, row, worst, biggest, a, sum, ratio, run;
    bool         tall;
    int          thick, at, len, to;
    Rect         c;

    for (i = 0; i < d.count; i++)
        left += (double) t->size (d.first + i);
    i = 0;
    while (i < d.count && r.w > 0 && r.h > 0 && left >= 1) {
        scale = (double) r.w * r.h / left;        // pixels per byte
        if ((double) t->size (d.first + i) * scale < 6)
            return;        // sorted: the rest is smaller still
        side    = min (r.w, r.h);
        row     = 0;
        worst   = 1e300;
        biggest = (double) t->size (d.first + i) * scale;
        j       = i;
        for (; j < d.count; j++) {
            a = (double) t->size (d.first + j) * scale;
            if (a <= 0)
                break;
            sum   = row + a;
            ratio = max (side * side * biggest / (sum * sum), sum * sum / (side * side * a));
            if (j > i && ratio > worst)
                break;
            worst = ratio;
            row   = sum;
        }
        tall  = r.w >= r.h;        // the row is a column on the left
        thick = (int) (row / side + 0.5);
        thick = clamp (thick, 1, tall ? r.w : r.h);
        if (j == d.count)
            thick = tall ? r.w : r.h;
        run = 0;
        at  = 0;
        len = (int) side;
        for (k = i; k < j; k++) {
            run += (double) t->size (d.first + k) * scale;
            to = k + 1 == j ? len : min (len, (int) (run / row * len + 0.5));
            c  = tall ? Rect{r.x, r.y + at, thick, to - at} : Rect{r.x + at, r.y, to - at, thick};
            place (l, d.first + k, c, depth);
            at = to;
        }
        left -= row / scale;
        if (tall)
            r.x += thick, r.w -= thick;
        else
            r.y += thick, r.h -= thick;
        i = j;
    }
}

static void
place (Layout * l, u32 node, Rect r, int depth)
{
    const Node * n;
    Tile         tile;
    size_t       me, before;
    int          pad, head;
    Rect         in;

    // The gap sits on the right and bottom, so neighbours share one.
    r.w -= l->gap;
    r.h -= l->gap;
    if (r.w <= 0 || r.h <= 0)
        return;
    n    = &l->t->nodes[node];
    tile = {r, node, (u16) min (depth, 65535), 0, 1};
    me   = l->out->n;
    l->out->push (tile);
    if (n->kind != K_DIR || !n->count || r.w < 8 || r.h < 8)
        return;
    pad  = min (r.w, r.h) > 24 ? 2 * l->gap : l->gap;
    head = r.h > l->header * 2 && r.w > l->header * 2 ? l->header : 0;
    in   = {r.x + pad, r.y + (head ? head : pad), r.w - 2 * pad + l->gap, r.h - pad - (head ? head : pad) + l->gap};
    if (in.w <= 2 || in.h <= 2)
        return;
    before = l->out->n;
    squarify (l, node, in, depth + 1);
    if (l->out->n > before || head)
        (*l->out)[me].leaf = 0;
    (*l->out)[me].header = (u8) min (head, 255);
}

void
treemap_layout (const Tree * t, u32 dir, Rect area, int header, int gap, Vec<Tile> * out)
{
    Layout l;

    out->clear ();
    if (area.w < 4 || area.h < 4)
        return;
    l = {t, out, header, gap};
    if (t->nodes[dir].kind == K_DIR)
        squarify (&l, dir, {area.x, area.y, area.w + gap, area.h + gap}, 0);
    else
        place (&l, dir, area, 0);
}

int
treemap_hit (const Vec<Tile> * tiles, int x, int y)
{
    size_t i;

    for (i = tiles->n; i-- > 0;)
        if ((*tiles)[i].r.has (x, y))
            return (int) i;
    return -1;
}
