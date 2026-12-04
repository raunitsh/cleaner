// Squarified treemap layout.
#pragma once
#include "draw.h"
#include "scan.h"

struct Tile {
    Rect r;
    u32  node;
    u16  depth;
    u8   header;        // pixels reserved on top for the folder's name, 0 if none
    u8   leaf;          // 1: nothing is drawn inside it
};

// Lays out everything below dir into area. Parents come before their children.
void treemap_layout (const Tree * t, u32 dir, Rect area, int header, int gap, Vec<Tile> * out);
// Innermost tile under a point, or -1.
int treemap_hit (const Vec<Tile> * tiles, int x, int y);
