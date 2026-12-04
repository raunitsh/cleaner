// Software canvas and text. Colours are 0xRRGGBB.
#pragma once
#include "base.h"

struct Rect {
    int x, y, w, h;
    bool
    Has (int px, int py) const
    {
        return px >= x && py >= y && px < x + w && py < y + h;
    }
    Rect
    Inset (int d) const
    {
        return {x + d, y + d, w - 2 * d, h - 2 * d};
    }
};
Rect Intersect (Rect a, Rect b);

struct Canvas {
    u32 * px;
    int   w, h;
    Rect  clip;
};

void CanvasResize (Canvas * c, int w, int h);
void Fill (Canvas * c, Rect r, u32 rgb);
void Blend (Canvas * c, Rect r, u32 rgb, int alpha);
void RoundRect (Canvas * c, Rect r, int radius, u32 rgb, int alpha = 255);
void DrawOutline (Canvas * c, Rect r, int t, u32 rgb);
// Filled convex polygon, antialiased. At most 8 points.
void Poly (Canvas * c, const float (*pts)[2], int n, u32 rgb);
u32  Mix (u32 a, u32 b, int t);        // t = 0 gives a, 255 gives b

// Loads a system font; falls back to a built-in bitmap font. $CLEANER_FONT may
// name a .ttf file, or "builtin".
void FontInit ();
// Exposed for tests: takes ownership of nothing, data must outlive the font.
bool FontUseMemory (const u8 * data, size_t n);

struct TextMetrics {
    int ascent, descent;
};
TextMetrics GetTextMetrics (int size);
int         TextWidth (const char * s, size_t n, int size);
// Draws with the baseline at y; returns the advance.
int TextAt (Canvas * c, int x, int y, const char * s, size_t n, int size, u32 rgb);

enum Align { LEFT,
             RIGHT,
             CENTER };
// Vertically centred in r and clipped to it. Text that is too long loses its
// end, or its beginning when keep_end is set. Returns the drawn width.
int TextIn (Canvas * c, Rect r, const char * s, int size, u32 rgb, Align al = LEFT, bool keep_end = false);

// Decodes one character and advances *i. Invalid bytes give U+FFFD.
u32 Utf8Next (const char * s, size_t n, size_t * i);
