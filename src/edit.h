// Brings the tree up to date after something changed on disk, so that one change
// never needs a whole new scan. Functions taking track keep those node indices
// pointing at the same items; an item that is gone becomes its folder. At most
// six indices may be tracked.
#pragma once
#include "scan.h"

// Enough of an item's identity to notice that it was replaced or modified.
struct Ident {
    u64 dev, ino, size;
    i64 sec, nsec;
    u32 mode;
};
Ident IdentOf (const struct stat * st);
bool  IdentSame (const Ident & a, const Ident & b);

// Reads one item again, with everything below it.
enum Refresh { REFRESH_OK,
               REFRESH_GONE,
               REFRESH_STOPPED,
               REFRESH_FAILED };
struct RefreshJob {
    int   cancel;        // atomic, set from outside
    u64   seen;          // atomic, files read so far
    Ident id;            // filled in on REFRESH_OK
    char  err[256];
};
Refresh TreeRefresh (Tree * t, u32 i, RefreshJob * job, u32 ** track, int ntrack);

// The item no longer exists.
void TreeRemove (Tree * t, u32 i, u32 ** track, int ntrack);
// The item was renamed to this absolute path. It leaves the tree if that is
// outside the scan; folders on the way that the tree lacks are added.
void TreeMove (Tree * t, u32 i, const char * to, u32 ** track, int ntrack);
// Adds, updates or removes the one entry at path to match the disk, without
// looking inside. Paths outside the scan are ignored.
void TreeNote (Tree * t, const char * path, u32 ** track, int ntrack);
// Space on the drive.
void TreeRefreshSpace (Tree * t);

// What deleting an item gives back: less than its size if files in it have
// further hard links elsewhere.
u64 TreeFrees (Tree * t, u32 i);

// For the scanner: Link::node is valid, totals are not summed up yet.
void LinksSettleFresh (Tree * t);
