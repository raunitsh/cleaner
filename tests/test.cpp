// Unit tests. Everything on disk happens inside a fresh mkdtemp directory.
#include "draw.h"
#include "scan.h"
#include "edit.h"
#include "trash.h"
#include "window.h"
#include "treemap.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(x) (checks++, (x) ? (void) 0 : (void) (fails++, printf ("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x)))

static char tmp[64];
static u32  rng = 12345;
static u32
Random ()
{
    return rng = rng * 1664525u + 1013904223u, rng >> 8;
}

static void
MakeFile (const char * rel, size_t size)
{
    char        p[512];
    int         fd;
    size_t      left;
    ssize_t     w;
    static char block[4096];

    snprintf (p, sizeof p, "%s/%s", tmp, rel);
    fd = open (p, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    memset (block, 'x', sizeof block);
    for (left = size; left;) {
        w = write (fd, block, Min (left, sizeof block));
        if (w <= 0)
            break;
        left -= (size_t) w;
    }
    close (fd);
}
static void
MakeDir (const char * rel)
{
    char p[512];
    snprintf (p, sizeof p, "%s/%s", tmp, rel);
    mkdir (p, 0700);
}

static u32
Child (const Tree * t, u32 d, const char * name)
{
    u32 i;

    for (i = 0; i < t->nodes[d].count; i++)
        if (!strcmp (t->Name (t->nodes[d].first + i), name))
            return t->nodes[d].first + i;
    return NONE;
}

// Every link and every total in the tree agrees with its neighbours.
static bool
Consistent (const Tree * t, u32 d)
{
    const Node & n    = t->nodes[d];
    u64          disk = 0, bytes = 0;
    u32          files = 0;
    u32          i, c;

    for (i = 0; i < n.count; i++) {
        c = n.first + i;
        if (t->nodes[c].parent != d || (t->nodes[c].flags & F_STALE) || (t->nodes[c].flags & F_GONE))
            return false;
        if (i && t->Size (c) > t->Size (c - 1))
            return false;
        if (t->nodes[c].kind == K_DIR && !Consistent (t, c))
            return false;
        disk += t->nodes[c].disk;
        bytes += t->nodes[c].bytes;
        files += t->nodes[c].files;
    }
    return disk <= n.disk && bytes == n.bytes && files == n.files;
}

struct Ascending {
    bool
    Less (u32 x, u32 y) const
    {
        return x < y;
    }
};

struct LargestFirst {
    bool
    Less (const Node & a, const Node & b) const
    {
        return a.disk > b.disk;
    }
};

static void
TestSort ()
{
    int   round;
    u32   n, range, i;
    u32 * a;
    u64   sum, after;
    bool  ok;

    for (round = 0; round < 300; round++) {
        n     = Random () % 3000;
        range = round % 3 == 0 ? 3 : 100000;
        a     = (u32 *) malloc ((n + 1) * 4);
        sum   = 0;
        after = 0;
        for (i = 0; i < n; i++)
            sum += a[i] = round % 5 == 0 ? i : round % 5 == 1 ? n - i :
                                                                Random () % range;
        Sort (a, n, Ascending{});
        ok = true;
        for (i = 0; i < n; i++) {
            after += a[i];
            if (i && a[i] < a[i - 1])
                ok = false;
        }
        CHECK (ok && sum == after);
        free (a);
    }
}

static const char *
ExtInto (char e[16], const char * name)
{
    ExtOf (name, (u32) strlen (name), e);
    return e;
}

static void
TestNames ()
{
    char e[16], b[32];

    CHECK (!strcmp (ExtInto (e, "a.MP4"), "mp4"));
    CHECK (!strcmp (ExtInto (e, ".bashrc"), ""));
    CHECK (!strcmp (ExtInto (e, "noext"), ""));
    CHECK (!strcmp (ExtInto (e, "dot."), ""));
    CHECK (!strcmp (ExtInto (e, "libc.so.6.1"), "so"));
    CHECK (!strcmp (ExtInto (e, "a.tar.gz"), "gz"));
    CHECK (!strcmp (ExtInto (e, "x.thisisfartoolong"), ""));
    CHECK (CatOfExt ("mp4") == CAT_VIDEO && CatOfExt ("cpp") == CAT_CODE && CatOfExt ("") == CAT_OTHER);
    CHECK (!strcmp (FmtSize (1023, b), "1023 B"));
    CHECK (!strcmp (FmtSize (1536, b), "1.5 KiB"));
    CHECK (!strcmp (FmtSize (1048575, b), "1.0 MiB"));
    CHECK (!strcmp (FmtCount (1234567, b), "1,234,567"));
    CHECK (!strcmp (FmtCount (12, b), "12"));
}

static void
TestScan ()
{
    char        a[512], b[512], err[512];
    int         fd;
    Tree *      t;
    u32         locked, sparse, big, small, m1, m2, in, ac;
    u64         before, was;
    static Scan s;
    Vec<char>   p       = {};
    u32 *       track[] = {&sparse, &ac};

    MakeDir ("big");
    MakeDir ("small");
    MakeDir ("small/in");
    MakeDir ("locked");
    MakeDir ("empty");
    MakeFile ("big/movie.mkv", 3000000);
    MakeFile ("big/b.txt", 5000);
    MakeFile ("small/in/a.c", 100000);
    MakeFile ("locked/secret", 4096);
    snprintf (a, sizeof a, "%s/big/movie.mkv", tmp);
    snprintf (b, sizeof b, "%s/small/hard.mkv", tmp);
    CHECK (link (a, b) == 0);
    snprintf (b, sizeof b, "%s/small/loop", tmp);
    CHECK (symlink ("..", b) == 0);
    snprintf (b, sizeof b, "%s/sparse.img", tmp);
    fd = open (b, O_CREAT | O_WRONLY, 0600);
    CHECK (ftruncate (fd, 1 << 30) == 0);
    close (fd);
    snprintf (b, sizeof b, "%s/locked", tmp);
    chmod (b, 0);

    CHECK (!ScanStart (&s, "/definitely/not/here", -1, err, sizeof err) && strstr (err, "No such file"));
    CHECK (ScanStart (&s, tmp, -1, err, sizeof err));
    ScanWait (&s);
    t = &s.tree;
    CHECK (GetScanState (&s) == SCAN_DONE && !t->partial && Consistent (t, 0));
    CHECK (t->nodes[0].files == 6);        // movie, b.txt, a.c, hard, loop, sparse
    CHECK (s.sum.dirs == 6);
    locked = Child (t, 0, "locked");
    if (getuid () != 0)
        CHECK ((t->nodes[locked].flags & F_DENIED) && t->nodes[0].errs == 1 && s.sum.skipped.n == 1);
    sparse = Child (t, 0, "sparse.img");
    CHECK (t->nodes[sparse].bytes == 1u << 30 && t->nodes[sparse].disk < 65536);
    CHECK (t->nodes[0].bytes < (1u << 30) + 4000000u && t->nodes[0].bytes > (1u << 30) + 3000000u);        // movie once
    big   = Child (t, 0, "big");
    small = Child (t, 0, "small");
    m1    = Child (t, big, "movie.mkv");
    m2    = Child (t, small, "hard.mkv");
    CHECK (!(t->nodes[m1].flags & F_DUP) && (t->nodes[m2].flags & F_DUP));        // first path in name order counts
    CHECK (t->nodes[m1].cat == CAT_VIDEO);

    in = Child (t, small, "in");
    ac = Child (t, in, "a.c");
    TreePath (t, ac, &p);
    snprintf (b, sizeof b, "%s/small/in/a.c", tmp);
    CHECK (!strcmp (p.d, b) && p.n == strlen (b) + 1);
    CHECK (TreeIsInside (t, ac, small) && !TreeIsInside (t, ac, big) && TreeIsInside (t, small, small));

    // Switching the measure reorders but keeps tracked nodes.
    t->by_length = true;
    TreeSortAll (t, track, 2);
    CHECK (Consistent (t, 0) && sparse == t->nodes[0].first && !strcmp (t->Name (ac), "a.c"));
    t->by_length = false;
    TreeSortAll (t, track, 2);

    // Removing a subtree moves tracked nodes inside it to its parent.
    before = t->nodes[0].disk;
    small  = Child (t, 0, "small");
    was    = t->nodes[small].disk;
    snprintf (b, sizeof b, "rm -rf '%s/small'", tmp);
    CHECK (system (b) == 0);
    TreeRemove (t, small, track, 2);
    CHECK (Consistent (t, 0) && ac == 0 && !strcmp (t->Name (sparse), "sparse.img"));
    CHECK (t->nodes[0].disk <= before - was && Child (t, 0, "small") == NONE);
    TreeSummary (t, &s.sum);
    CHECK (s.sum.dirs == 4 && s.sum.cat_files[CAT_CODE] == 0);
    p.Release ();
    ScanReset (&s);
    snprintf (b, sizeof b, "%s/locked", tmp);
    chmod (b, 0700);
}

static void
TestRootPath ()
{
    static Scan s;
    char        err[256];
    Vec<char>   p = {};

    CHECK (ScanStart (&s, "/", -1, err, sizeof err));
    ScanStop (&s);        // cancels quickly and still yields a valid tree
    ScanWait (&s);
    CHECK (s.tree.partial && s.tree.is_mount && Consistent (&s.tree, 0));
    TreePath (&s.tree, 0, &p);
    CHECK (!strcmp (p.d, "/"));
    if (s.tree.nodes[0].count) {
        TreePath (&s.tree, s.tree.nodes[0].first, &p);
        CHECK (p.d[0] == '/' && p.d[1] != '/');
    }
    p.Release ();
    ScanReset (&s);
}

// Nests far past PATH_MAX.
static void
TestDeep ()
{
    char        name[201];
    int         fd, at, i, nx, f;
    char        err[256], p[128];
    static Scan s;

    memset (name, 'd', 200);
    name[200] = 0;
    fd        = open (tmp, O_PATH | O_DIRECTORY);
    mkdirat (fd, "deep", 0700);
    at = openat (fd, "deep", O_PATH | O_DIRECTORY);
    for (i = 0; i < 50; i++) {
        mkdirat (at, name, 0700);
        nx = openat (at, name, O_PATH | O_DIRECTORY);
        close (at);
        at = nx;
    }
    f = openat (at, "bottom", O_CREAT | O_WRONLY, 0600);
    CHECK (f >= 0 && write (f, "hi", 2) == 2);
    close (f);
    close (at);
    close (fd);
    snprintf (p, sizeof p, "%s/deep", tmp);
    CHECK (ScanStart (&s, p, -1, err, sizeof err));
    ScanWait (&s);
    CHECK (s.tree.nodes[0].files == 1 && s.tree.nodes[0].bytes == 2 && s.tree.nodes[0].errs == 0 && s.sum.dirs == 51);
    ScanReset (&s);
}

static char *
Slurp (const char * path)
{
    static char b[4096];
    FILE *      f = fopen (path, "rb");
    size_t      n = f ? fread (b, 1, sizeof b - 1, f) : 0;
    if (f)
        fclose (f);
    b[n] = 0;
    return b;
}
static bool
Exists (const char * p)
{
    struct stat st;
    return lstat (p, &st) == 0;
}

static Ident
ReadIdent (const Tree * t, u32 i)
{
    struct stat st = {};
    Vec<char>   p  = {};
    TreePath (t, i, &p);
    if (lstat (p.d, &st) < 0)
        st = {};
    p.Release ();
    return IdentOf (&st);
}

static bool
Toss (Tree * t, u32 i, char * err, size_t n)
{
    TrashedTo to = {};
    bool      ok = TrashMove (t, i, ReadIdent (t, i), &to, err, n);
    if (ok) {
        TreeMove (t, i, to.file.d, nullptr, 0);
        TreeNote (t, to.info.d, nullptr, 0);
    }
    to.file.Release ();
    to.info.Release ();
    return ok;
}

// Compares two trees entry by entry, whatever order their arrays are in.
static bool
SameTree (const Tree * a, u32 x, const Tree * b, u32 y)
{
    const Node &m = a->nodes[x], &n = b->nodes[y];
    bool        ok = m.disk == n.disk && m.bytes == n.bytes && m.files == n.files && m.errs == n.errs && m.count == n.count && m.kind == n.kind &&
                     m.mtime == n.mtime && m.cat == n.cat && (m.flags & (F_DUP | F_HARD | F_DENIED)) == (n.flags & (F_DUP | F_HARD | F_DENIED));
    u32         i, other;

    if (!ok)
        printf ("  differs: %s disk %llu/%llu count %u/%u files %u/%u flags %x/%x\n", a->Name (x), (unsigned long long) m.disk,
                (unsigned long long) n.disk, m.count, n.count, m.files, n.files, m.flags, n.flags);
    for (i = 0; ok && i < m.count; i++) {
        other = Child (b, y, a->Name (m.first + i));
        ok    = other != NONE && SameTree (a, m.first + i, b, other);
    }
    return ok;
}

// After any edit the tree must equal what a new scan would find.
static bool
LikeNew (Tree * t)
{
    static Scan    f;
    char           err[256];
    bool           ok;
    int            c;
    static Summary s;

    f.tree.by_length = t->by_length;
    if (!Consistent (t, 0) || !ScanStart (&f, t->names, -1, err, sizeof err))
        return false;
    ScanWait (&f);
    ok = SameTree (t, 0, &f.tree, 0);
    TreeSummary (t, &s);
    for (c = 0; c < CAT_COUNT; c++)
        ok &= s.cat_disk[c] == f.sum.cat_disk[c] && s.cat_files[c] == f.sum.cat_files[c];
    ok &= s.dirs == f.sum.dirs && t->links.n == f.tree.links.n;
    s.exts.Release ();
    s.skipped.Release ();
    ScanReset (&f);
    return ok;
}

// HOME and the trash both point into the temporary directory.
static const bool perms[] = {false, true};

// home/user/<folder>/<file>
static u32
UserFile (const Tree * t, const char * folder, const char * file)
{
    return Child (t, Child (t, Child (t, Child (t, 0, "home"), "user"), folder), file);
}

static void
TestTrash ()
{
    char                  home[128], p[512], err[512];
    Tree *                t;
    u32                   h, u, ch, local, share, trash, files, in_trash;
    char *                info;
    struct stat           st;
    Ident                 seen;
    const bool *          perm;
    const struct timespec old[2] = {{1000000000, 0}, {1000000000, 0}};
    static Scan           s;
    TrashedTo             to = {};
    RefreshJob            rj = {};
    Deletion              d  = {};

    if (getuid () == 0)
        return puts ("skipping trash tests as root"), (void) 0;
    MakeDir ("home");
    MakeDir ("home/user");
    MakeDir ("home/user/docs");
    MakeDir ("home/user/a");
    MakeDir ("home/user/b");
    MakeDir ("outside");
    snprintf (home, sizeof home, "%s/home/user", tmp);
    setenv ("HOME", home, 1);
    unsetenv ("XDG_DATA_HOME");
    MakeFile ("home/user/a/caf\xc3\xa9 100%.txt", 9000);
    MakeFile ("home/user/b/same", 100);
    MakeFile ("home/user/a/same", 200);
    MakeFile ("home/user/docs/changing", 50);
    MakeFile ("outside/file", 10);
    // Creating the trash in here must also update the folder's own date.
    CHECK (utimensat (AT_FDCWD, home, old, 0) == 0);
    CHECK (ScanStart (&s, tmp, -1, err, sizeof err));
    ScanWait (&s);
    t = &s.tree;
    h = Child (t, 0, "home");
    u = Child (t, h, "user");
    CHECK (RemovalRefusal (t, 0, true) && RemovalRefusal (t, h, false) && RemovalRefusal (t, u, false));
    CHECK (!RemovalRefusal (t, UserFile (t, "a", "same"), false) && !RemovalRefusal (t, Child (t, 0, "outside"), false));

    CHECK (Toss (t, UserFile (t, "a", "caf\xc3\xa9 100%.txt"), err, sizeof err));
    snprintf (p, sizeof p, "%s/a/caf\xc3\xa9 100%%.txt", home);
    CHECK (!Exists (p));
    snprintf (p, sizeof p, "%s/.local/share/Trash/files/caf\xc3\xa9 100%%.txt", home);
    CHECK (Exists (p));
    snprintf (p, sizeof p, "%s/.local/share/Trash/info/caf\xc3\xa9 100%%.txt.trashinfo", home);
    info = Slurp (p);
    CHECK (!strncmp (info, "[Trash Info]\nPath=/", 19) && strstr (info, "/a/caf%C3%A9%20100%25.txt\nDeletionDate=20"));

    // Equal names must not overwrite each other.
    CHECK (Toss (t, UserFile (t, "a", "same"), err, sizeof err) && Toss (t, UserFile (t, "b", "same"), err, sizeof err));
    snprintf (p, sizeof p, "%s/.local/share/Trash/files/same", home);
    CHECK (stat (p, &st) == 0 && st.st_size == 200);
    snprintf (p, sizeof p, "%s/.local/share/Trash/files/same.2", home);
    CHECK (stat (p, &st) == 0 && st.st_size == 100);

    CHECK (LikeNew (t));

    // Changed since the user looked, or vanished: refuse.
    ch   = UserFile (t, "docs", "changing");
    seen = ReadIdent (t, ch);
    MakeFile ("home/user/docs/changing", 60);
    CHECK (!TrashMove (t, ch, seen, &to, err, sizeof err) && strstr (err, "changed just now"));
    snprintf (p, sizeof p, "%s/docs/changing", home);
    CHECK (Exists (p) && unlink (p) == 0);
    CHECK (!TrashMove (t, ch, seen, &to, err, sizeof err) && strstr (err, "find it any more"));
    CHECK (TreeRefresh (t, ch, &rj, nullptr, 0) == REFRESH_GONE && LikeNew (t));

    // A folder; its contents stay known under the trash.
    CHECK (Toss (t, Child (t, 0, "outside"), err, sizeof err) && LikeNew (t));
    u     = Child (t, Child (t, 0, "home"), "user");
    local = Child (t, u, ".local");
    share = Child (t, local, "share");
    trash = Child (t, share, "Trash");
    files = Child (t, trash, "files");
    for (perm = perms; perm < ArrayEnd (perms); perm++) {
        CHECK (RemovalRefusal (t, local, *perm) && RemovalRefusal (t, share, *perm) && RemovalRefusal (t, trash, *perm) && RemovalRefusal (t, files, *perm));
        CHECK (RemovalRefusal (t, Child (t, trash, "info"), *perm));
    }
    in_trash = Child (t, files, "same");
    CHECK (RemovalRefusal (t, in_trash, false) && !RemovalRefusal (t, in_trash, true));
    CHECK (Child (t, files, "outside") != NONE && Child (t, Child (t, files, "outside"), "file") != NONE && Child (t, 0, "outside") == NONE);

    // Deleting from the trash takes the record along.
    CHECK (DeleteForever (t, in_trash, ReadIdent (t, in_trash), &d) && d.info.n && !Exists (d.info.d));
    TreeRemove (t, in_trash, nullptr, 0);
    TreeNote (t, d.info.d, nullptr, 0);
    CHECK (LikeNew (t));
    d.info.Release ();

    CHECK (ScanStart (&s, "/usr/lib", -1, err, sizeof err));
    ScanStop (&s);
    ScanWait (&s);
    if (t->nodes[0].count)
        CHECK (RemovalRefusal (t, t->nodes[0].first, false) && strstr (RemovalRefusal (t, t->nodes[0].first, false), "system"));
    ScanReset (&s);
}

static char *
PathTo (const char * rel)
{
    static char bufs[4][512];        // several may be in use in one call
    static int  turn;
    char *      p = bufs[turn++ & 3];
    snprintf (p, sizeof bufs[0], "%s/%s", tmp, rel);
    return p;
}

static void
TestDelete ()
{
    char        err[512], a[512];
    Tree *      t;
    u32         v, sel, keep, z;
    Ident       seen;
    static Scan s;
    u32 *       track[] = {&v, &sel};
    RefreshJob  rj      = {};
    Deletion    d       = {};

    if (getuid () == 0)
        return;
    MakeDir ("del");
    MakeDir ("del/victim");
    MakeDir ("del/victim/sub");
    MakeDir ("del/victim/stuck");
    MakeDir ("del/precious");
    MakeDir ("del/keep");
    MakeFile ("del/precious/data", 5000);
    MakeFile ("del/victim/one", 70000);
    MakeFile ("del/victim/sub/two", 9000);
    MakeFile ("del/victim/stuck/three", 8000);
    snprintf (a, sizeof a, "%s", PathTo ("del/precious"));
    CHECK (symlink (a, PathTo ("del/victim/link-to-dir")) == 0);
    snprintf (a, sizeof a, "%s", PathTo ("del/victim/one"));
    CHECK (link (a, PathTo ("del/keep/one")) == 0);        // sorts before victim, so this copy is counted
    snprintf (a, sizeof a, "%s", PathTo ("del/victim/sub/two"));
    CHECK (link (a, PathTo ("del/victim/zz-two")) == 0);        // both names inside
    CHECK (ScanStart (&s, PathTo ("del"), -1, err, sizeof err));
    ScanWait (&s);
    t   = &s.tree;
    v   = Child (t, 0, "victim");
    sel = Child (t, v, "one");
    CHECK (TreeFrees (t, v) == t->nodes[v].disk);

    // With the link elsewhere gone from counting first place, the size moves.
    CHECK (rename (PathTo ("del/keep"), PathTo ("del/zkeep")) == 0);
    keep = Child (t, 0, "keep");
    CHECK (TreeRefresh (t, keep, &rj, track, 2) == REFRESH_GONE);
    TreeNote (t, PathTo ("del/zkeep"), track, 2);        // known, but not looked into
    CHECK (TreeRefresh (t, Child (t, 0, "zkeep"), &rj, track, 2) == REFRESH_OK && LikeNew (t));
    CHECK (!(t->nodes[sel].flags & F_DUP) && TreeFrees (t, v) + 70000 <= t->nodes[v].disk);

    // New, changed and vanished files are picked up, and expansion is kept.
    MakeFile ("del/victim/new.mp4", 123456);
    MakeFile ("del/victim/stuck/three", 800000);
    t->nodes[v].flags |= F_OPEN;
    t->nodes[Child (t, v, "sub")].flags |= F_OPEN;
    CHECK (TreeRefresh (t, v, &rj, track, 2) == REFRESH_OK && LikeNew (t));
    CHECK (!strcmp (t->Name (sel), "one") && (t->nodes[Child (t, v, "sub")].flags & F_OPEN));
    rj.cancel = 1;
    CHECK (TreeRefresh (t, v, &rj, track, 2) == REFRESH_STOPPED && LikeNew (t));
    rj.cancel = 0;

    // A protected folder inside: everything else goes, the rest is reported.
    chmod (PathTo ("del/victim/stuck"), 0500);
    CHECK (!DeleteForever (t, v, ReadIdent (t, v), &d) && d.failed == 1 && strstr (d.err, "three") && strstr (d.err, "Permission"));
    CHECK (Exists (PathTo ("del/victim/stuck/three")) && !Exists (PathTo ("del/victim/one")) && !Exists (PathTo ("del/victim/sub")));
    CHECK (Exists (PathTo ("del/precious/data")) && !Exists (PathTo ("del/victim/link-to-dir")));        // the link went, not its target
    CHECK (TreeRefresh (t, v, &rj, track, 2) == REFRESH_OK && LikeNew (t) && sel == v);
    z = Child (t, Child (t, 0, "zkeep"), "one");
    CHECK (t->nodes[z].disk >= 70000 && !(t->nodes[z].flags & (F_DUP | F_HARD)) && !t->links.n);
    chmod (PathTo ("del/victim/stuck"), 0700);

    // Replaced by something else after the question was asked.
    seen = ReadIdent (t, v);
    CHECK (rename (PathTo ("del/victim"), PathTo ("del/moved")) == 0);
    MakeDir ("del/victim");
    MakeFile ("del/victim/innocent", 10);
    d = {};
    CHECK (!DeleteForever (t, v, seen, &d) && !d.removed && Exists (PathTo ("del/victim/innocent")));
    d        = {};
    d.cancel = 1;
    CHECK (!DeleteForever (t, v, ReadIdent (t, v), &d) && !d.removed && !d.failed && Exists (PathTo ("del/victim/innocent")));
    d = {};
    CHECK (DeleteForever (t, v, ReadIdent (t, v), &d) && d.removed == 2 && !Exists (PathTo ("del/victim")));
    TreeRemove (t, v, track, 2);
    TreeNote (t, PathTo ("del/moved"), track, 2);
    CHECK (TreeRefresh (t, Child (t, 0, "moved"), &rj, track, 2) == REFRESH_OK && LikeNew (t));

    // Rules hold for deleting too.
    CHECK (RemovalRefusal (t, 0, true));
    d = {};
    CHECK (!DeleteForever (t, 0, ReadIdent (t, 0), &d) && Exists (PathTo ("del/precious/data")));
    ScanReset (&s);
}

// Random edits on disk, each followed by the matching update. The tree has to
// equal a fresh scan every time.
static void
TestEdits ()
{
    int         i, j, k, round, fd;
    char        p[64], err[256], a[600], b[600];
    Tree *      t;
    u32         n, m, into;
    Vec<char>   pn, pm;
    RefreshJob  rj;
    static Scan s;
    u32         x       = 0;
    u32 *       track[] = {&x};
    bool        ok      = true;

    MakeDir ("ed");
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            snprintf (p, sizeof p, "ed/d%d", i);
            MakeDir (p);
            snprintf (p, sizeof p, "ed/d%d/e%d", i, j);
            MakeDir (p);
            for (k = 0; k < 4; k++) {
                snprintf (p, sizeof p, "ed/d%d/e%d/f%d.txt", i, j, k);
                MakeFile (p, Random () % 60000);
            }
        }
    CHECK (ScanStart (&s, PathTo ("ed"), -1, err, sizeof err));
    ScanWait (&s);
    t = &s.tree;
    for (round = 0; round < 400 && ok; round++) {
        // any two live nodes
        do
            n = Random () % t->n;
        while (!n || (t->nodes[n].flags & F_GONE));
        do
            m = Random () % t->n;
        while (!m || (t->nodes[m].flags & F_GONE));
        pn = {};
        pm = {};
        TreePath (t, n, &pn);
        TreePath (t, m, &pm);
        rj   = {};
        into = t->nodes[m].kind == K_DIR ? m : t->nodes[m].parent;
        TreePath (t, into, &pm);
        snprintf (a, sizeof a, "%s/r%d.mp4", pm.d, round);
        x = n;
        switch (Random () % 5) {
            case 0:        // hard link
                if (t->nodes[n].kind == K_DIR || link (pn.d, a) < 0)
                    break;
                TreeNote (t, a, track, 1);
                ok = TreeRefresh (t, x, &rj, track, 1) == REFRESH_OK;
                break;
            case 1:        // move
                if (TreeIsInside (t, into, n) || rename (pn.d, a) < 0)
                    break;
                TreeMove (t, n, a, track, 1);
                break;
            case 2:        // delete, sometimes
                if (Random () % 3 || t->nodes[n].parent == 0)
                    break;        // the picks above need something left
                snprintf (b, sizeof b, "rm -rf '%s'", pn.d);
                ok = system (b) == 0;
                TreeRemove (t, n, track, 1);
                break;
            case 3: {        // write a new file
                fd = open (a, O_CREAT | O_WRONLY, 0600);
                ok = fd >= 0 && write (fd, a, Random () % 500) >= 0 && posix_fallocate (fd, 0, 1 + Random () % 90000) == 0;
                close (fd);
                TreeNote (t, a, track, 1);
                break;
            }
            default:
                ok = TreeRefresh (t, n, &rj, track, 1) == REFRESH_OK;
        }
        ok = ok && (x == 0 || !(t->nodes[x].flags & F_GONE)) && LikeNew (t);
        pn.Release ();
        pm.Release ();
    }
    CHECK (ok);
    ScanReset (&s);
}

static void
TestKeymap ()
{
    static u32                k[256][4][4];
    const char * const *      b;
    static const char * const bad[] = {"", "xkb_keycodes {", "xkb_keycodes { <A", "xkb_keycodes { <AD01> = 24; } xkb_symbols { key <AD01> { [ a,",
                                       "xkb_keycodes {} xkb_symbols { key <AD01> { symbols[", "xkb_keycodes {} xkb_symbols { key <AD01> { \"", "xkb_symbols"};

    XkbParse ("xkb_keymap {\nxkb_keycodes \"x\" {\n <AD01> = 24;\n <AE02>=11;\n <UP> = 111;\n alias <AA> = <AD01>;\n};\n"
              "xkb_types { type \"A\" { }; };\nxkb_symbols \"pc\" {\n"
              "key <AD01> { type= \"FOUR [LEVEL\", symbols[Group1]= [ q, Q, at, NoSymbol ], symbols[Group2]= [ Cyrillic_x, U0419 ] };\n"
              "key <AE02> { [ 2, quotedbl ], [ eacute, Eacute ] };\n"
              "key <UP> { type[1]=\"T\", symbols[1]= [ Up ], actions[1]= [ { A(x=1), B() }, C() ] };\n};\n};",
              k);
    CHECK (k[24][0][0] == 'q' && k[24][0][1] == 'Q' && k[24][0][2] == '@' && KeysymChar (k[24][1][1]) == 0x419);
    CHECK (k[11][0][0] == '2' && k[11][0][1] == '"' && k[11][1][0] == 0xe9 && k[111][0][0] == KEY_UP && !k[111][0][1]);
    XkbParse ("xkb_keycodes { <AD01> = 24; <KP7> = 79; }; xkb_types { }; xkb_symbols { key <AD01> { [ 0x71, 0x51 ] }; "
              "key <KP7> { [ 0xff95, 0xffb7 ] }; };",
              k);
    CHECK (k[24][0][0] == 'q' && k[24][0][1] == 'Q' && k[79][0][0] == KEY_HOME && KeysymChar (k[79][0][1]) == '7');
    CHECK (KeysymChar (0x6c1) == 0x430 && KeysymChar (0x6e1) == 0x410 && KeysymChar (KEY_UP) == 0);
    for (b = bad; b < ArrayEnd (bad); b++)
        XkbParse (*b, k);
}

static void
Sheet (Canvas * c)
{
    const int *  size;
    const char * line      = "The quick brown fox: 1,234.5 GiB /home/user (Ag\u00e9ncy) \u0416\u03a9 \u2192 \xff \u6f22";
    int          y         = 24;
    const int    sizes[]   = {11, 13, 15, 20, 28};
    float        tri[3][2] = {{600, 204}, {600, 236}, {620, 220}};

    CanvasResize (c, 760, 330);
    Fill (c, c->clip, 0x1a1a19);
    for (size = sizes; size < ArrayEnd (sizes); size++) {
        TextAt (c, 12, y, line, strlen (line), *size, 0xf0efec);
        y += *size * 2;
    }
    TextIn (c, {12, 200, 200, 24}, "/home/someone/projects/long/path/file.txt", 13, 0xffffff, LEFT, true);
    TextIn (c, {12, 224, 200, 24}, "/home/someone/projects/long/path/file.txt", 13, 0xffffff);
    RoundRect (c, {240, 200, 120, 40}, 8, 0x3987e5);
    RoundRect (c, {370, 200, 120, 40}, 20, 0xd95926, 128);
    DrawOutline (c, {500, 200, 60, 40}, 2, 0xffffff);
    Poly (c, tri, 3, 0xffffff);
}

static void
TestFont ()
{
    Canvas       c = {};
    const char * ppm;
    FILE *       f;
    int          i, round;
    u8           rgb[3];
    size_t       n, len, at;
    u8 *         good, *bad;
    u32          k, m;
    size_t       pos      = 0;
    int          accepted = 0;

    Sheet (&c);        // built-in font
    ppm = getenv ("SHEET");
    FontInit ();
    Sheet (&c);
    if (ppm) {
        f = fopen (ppm, "wb");
        fprintf (f, "P6 %d %d 255\n", c.w, c.h);
        for (i = 0; i < c.w * c.h; i++) {
            rgb[0] = (u8) (c.px[i] >> 16);
            rgb[1] = (u8) (c.px[i] >> 8);
            rgb[2] = (u8) c.px[i];
            fwrite (rgb, 3, 1, f);
        }
        fclose (f);
    }
    CHECK (Utf8Next ("\xc3\xa9", 2, &pos) == 0xe9 && pos == 2);
    pos = 0;
    CHECK (Utf8Next ("\xc3", 1, &pos) == 0xfffd && pos == 1);
    pos = 0;
    CHECK (Utf8Next ("\xe2\x80\xae", 3, &pos) == 0xfffd && pos == 3);        // right-to-left override

    // Damaged fonts must never read or write out of bounds (run under asan).
    f = fopen ("/usr/share/fonts/noto/NotoSans-Regular.ttf", "rb");
    if (!f)
        return puts ("skipping font fuzzing: no Noto Sans"), (void) 0;
    fseek (f, 0, SEEK_END);
    n = (size_t) ftell (f);
    rewind (f);
    good = (u8 *) malloc (n);
    CHECK (fread (good, 1, n, f) == n);
    fclose (f);
    CHECK (FontUseMemory (good, n));
    for (round = 0; round < 250; round++) {
        len = round % 4 == 0 ? Random () % n : n;
        bad = (u8 *) malloc (len + 1);
        memcpy (bad, good, len);
        for (k = 0, m = 1 + Random () % 2000; k < m && len; k++) {
            at      = round % 3 == 0 ? Random () % Min (len, (size_t) 400) : ((u64) Random () << 8 ^ Random ()) % len;
            bad[at] = (u8) Random ();
            if (round % 3 == 0 && k > 3)
                break;
        }
        if (FontUseMemory (bad, len))
            accepted++, Sheet (&c);
        FontUseMemory (good, n);
        free (bad);
    }
    CHECK (accepted > 50);
    free (good);
    free (c.px);
}

// Tiles stay inside their parents, never overlap, and have the right area.
static void
TestTreemap ()
{
    Tree      t = {};
    const u32 N = 400;
    int       round, y, x;
    double    total, want;
    u32       i;
    Vec<Tile> out;
    Rect      area, r;
    u8 *      seen;
    bool      ok;
    size_t    at;

    t.nodes = (Node *) calloc (N + 1, sizeof (Node));
    t.n     = N + 1;
    for (round = 0; round < 50; round++) {
        t.nodes[0]       = {};
        t.nodes[0].kind  = K_DIR;
        t.nodes[0].first = 1;
        t.nodes[0].count = N;
        total            = 0;
        for (i = 1; i <= N; i++) {
            t.nodes[i]      = {};
            t.nodes[i].disk = round == 0 ? 0 : round == 1 ? 1 :
                                                            (u64) Random () << (Random () % 20);
            total += (double) t.nodes[i].disk;
        }
        Sort (t.nodes + 1, N, LargestFirst{});
        out  = {};
        area = {10, 20, 300 + (int) (Random () % 900), 200 + (int) (Random () % 600)};
        TreemapLayout (&t, 0, area, 18, 1, &out);
        seen = (u8 *) calloc ((size_t) area.w * (size_t) area.h, 1);
        ok   = round != 0 || out.n == 0;
        for (at = 0; at < out.n; at++) {
            r = out[at].r;
            ok &= r.w > 0 && r.h > 0 && r.x >= area.x && r.y >= area.y && r.x + r.w <= area.x + area.w && r.y + r.h <= area.y + area.h;
            if (!ok)
                break;
            for (y = 0; y < r.h; y++)
                for (x = 0; x < r.w; x++)
                    ok &= !seen[(size_t) (r.y - area.y + y) * (size_t) area.w + (size_t) (r.x - area.x + x)]++;
            want = (double) t.nodes[out[at].node].disk / total * area.w * area.h;
            if (want > 4000)
                ok &= (double) (r.w + 1) * (r.h + 1) > want * 0.85 && (double) (r.w + 1) * (r.h + 1) < want * 1.15;
        }
        CHECK (ok);
        if (out.n)
            CHECK (TreemapHit (&out, out[0].r.x, out[0].r.y) == 0);
        free (seen);
        out.Release ();
    }
    free (t.nodes);
}

int
main ()
{
    const char * base = getenv ("TMPDIR");
    char         cmd[128];

    snprintf (tmp, sizeof tmp, "/tmp/cleaner-test-XXXXXX");
    if (base && strlen (base) < 30)
        snprintf (tmp, sizeof tmp, "%s/cleaner-test-XXXXXX", base);
    if (!mkdtemp (tmp))
        return perror ("mkdtemp"), 1;
    TestSort ();
    TestNames ();
    TestScan ();
    TestRootPath ();
    TestDeep ();
    TestTrash ();
    TestDelete ();
    TestEdits ();
    TestKeymap ();
    TestTreemap ();
    TestFont ();
    snprintf (cmd, sizeof cmd, "rm -rf -- '%s'", tmp);
    if (system (cmd) != 0)
        fails++;
    printf ("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
