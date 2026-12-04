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
rnd ()
{
    return rng = rng * 1664525u + 1013904223u, rng >> 8;
}

static void
put (const char * rel, size_t size)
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
        w = write (fd, block, min (left, sizeof block));
        if (w <= 0)
            break;
        left -= (size_t) w;
    }
    close (fd);
}
static void
dir (const char * rel)
{
    char p[512];
    snprintf (p, sizeof p, "%s/%s", tmp, rel);
    mkdir (p, 0700);
}

static u32
child (const Tree * t, u32 d, const char * name)
{
    u32 i;

    for (i = 0; i < t->nodes[d].count; i++)
        if (!strcmp (t->name (t->nodes[d].first + i), name))
            return t->nodes[d].first + i;
    return NONE;
}

// Every link and every total in the tree agrees with its neighbours.
static bool
consistent (const Tree * t, u32 d)
{
    const Node & n    = t->nodes[d];
    u64          disk = 0, bytes = 0;
    u32          files = 0;
    u32          i, c;

    for (i = 0; i < n.count; i++) {
        c = n.first + i;
        if (t->nodes[c].parent != d || (t->nodes[c].flags & F_STALE) || (t->nodes[c].flags & F_GONE))
            return false;
        if (i && t->size (c) > t->size (c - 1))
            return false;
        if (t->nodes[c].kind == K_DIR && !consistent (t, c))
            return false;
        disk += t->nodes[c].disk;
        bytes += t->nodes[c].bytes;
        files += t->nodes[c].files;
    }
    return disk <= n.disk && bytes == n.bytes && files == n.files;
}

static void
test_sort ()
{
    int   round;
    u32   n, range, i;
    u32 * a;
    u64   sum, after;
    bool  ok;

    for (round = 0; round < 300; round++) {
        n     = rnd () % 3000;
        range = round % 3 == 0 ? 3 : 100000;
        a     = (u32 *) malloc ((n + 1) * 4);
        sum   = 0;
        after = 0;
        for (i = 0; i < n; i++)
            sum += a[i] = round % 5 == 0 ? i : round % 5 == 1 ? n - i :
                                                                rnd () % range;
        sort (a, n, [] (u32 x, u32 y) {
            return x < y;
        });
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

static void
test_names ()
{
    char e[16], b[32];
    auto ext = [&] (const char * n) {
        return ext_of (n, (u32) strlen (n), e), e;
    };
    CHECK (!strcmp (ext ("a.MP4"), "mp4"));
    CHECK (!strcmp (ext (".bashrc"), ""));
    CHECK (!strcmp (ext ("noext"), ""));
    CHECK (!strcmp (ext ("dot."), ""));
    CHECK (!strcmp (ext ("libc.so.6.1"), "so"));
    CHECK (!strcmp (ext ("a.tar.gz"), "gz"));
    CHECK (!strcmp (ext ("x.thisisfartoolong"), ""));
    CHECK (cat_of_ext ("mp4") == CAT_VIDEO && cat_of_ext ("cpp") == CAT_CODE && cat_of_ext ("") == CAT_OTHER);
    CHECK (!strcmp (fmt_size (1023, b), "1023 B"));
    CHECK (!strcmp (fmt_size (1536, b), "1.5 KiB"));
    CHECK (!strcmp (fmt_size (1048575, b), "1.0 MiB"));
    CHECK (!strcmp (fmt_count (1234567, b), "1,234,567"));
    CHECK (!strcmp (fmt_count (12, b), "12"));
}

static void
test_scan ()
{
    char        a[512], b[512], err[512];
    int         fd;
    Tree *      t;
    u32         locked, sparse, big, small, m1, m2, in, ac;
    u64         before, was;
    static Scan s;
    Vec<char>   p       = {};
    u32 *       track[] = {&sparse, &ac};

    dir ("big");
    dir ("small");
    dir ("small/in");
    dir ("locked");
    dir ("empty");
    put ("big/movie.mkv", 3000000);
    put ("big/b.txt", 5000);
    put ("small/in/a.c", 100000);
    put ("locked/secret", 4096);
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

    CHECK (!scan_start (&s, "/definitely/not/here", -1, err, sizeof err) && strstr (err, "No such file"));
    CHECK (scan_start (&s, tmp, -1, err, sizeof err));
    scan_wait (&s);
    t = &s.tree;
    CHECK (scan_state (&s) == SCAN_DONE && !t->partial && consistent (t, 0));
    CHECK (t->nodes[0].files == 6);        // movie, b.txt, a.c, hard, loop, sparse
    CHECK (s.sum.dirs == 6);
    locked = child (t, 0, "locked");
    if (getuid () != 0)
        CHECK ((t->nodes[locked].flags & F_DENIED) && t->nodes[0].errs == 1 && s.sum.skipped.n == 1);
    sparse = child (t, 0, "sparse.img");
    CHECK (t->nodes[sparse].bytes == 1u << 30 && t->nodes[sparse].disk < 65536);
    CHECK (t->nodes[0].bytes < (1u << 30) + 4000000u && t->nodes[0].bytes > (1u << 30) + 3000000u);        // movie once
    big   = child (t, 0, "big");
    small = child (t, 0, "small");
    m1    = child (t, big, "movie.mkv");
    m2    = child (t, small, "hard.mkv");
    CHECK (!(t->nodes[m1].flags & F_DUP) && (t->nodes[m2].flags & F_DUP));        // first path in name order counts
    CHECK (t->nodes[m1].cat == CAT_VIDEO);

    in = child (t, small, "in");
    ac = child (t, in, "a.c");
    tree_path (t, ac, &p);
    snprintf (b, sizeof b, "%s/small/in/a.c", tmp);
    CHECK (!strcmp (p.d, b) && p.n == strlen (b) + 1);
    CHECK (tree_is_inside (t, ac, small) && !tree_is_inside (t, ac, big) && tree_is_inside (t, small, small));

    // Switching the measure reorders but keeps tracked nodes.
    t->by_length = true;
    tree_sort_all (t, track, 2);
    CHECK (consistent (t, 0) && sparse == t->nodes[0].first && !strcmp (t->name (ac), "a.c"));
    t->by_length = false;
    tree_sort_all (t, track, 2);

    // Removing a subtree moves tracked nodes inside it to its parent.
    before = t->nodes[0].disk;
    small  = child (t, 0, "small");
    was    = t->nodes[small].disk;
    snprintf (b, sizeof b, "rm -rf '%s/small'", tmp);
    CHECK (system (b) == 0);
    tree_remove (t, small, track, 2);
    CHECK (consistent (t, 0) && ac == 0 && !strcmp (t->name (sparse), "sparse.img"));
    CHECK (t->nodes[0].disk <= before - was && child (t, 0, "small") == NONE);
    tree_summary (t, &s.sum);
    CHECK (s.sum.dirs == 4 && s.sum.cat_files[CAT_CODE] == 0);
    p.release ();
    scan_reset (&s);
    snprintf (b, sizeof b, "%s/locked", tmp);
    chmod (b, 0700);
}

static void
test_root_path ()
{
    static Scan s;
    char        err[256];
    Vec<char>   p = {};

    CHECK (scan_start (&s, "/", -1, err, sizeof err));
    scan_stop (&s);        // cancels quickly and still yields a valid tree
    scan_wait (&s);
    CHECK (s.tree.partial && s.tree.is_mount && consistent (&s.tree, 0));
    tree_path (&s.tree, 0, &p);
    CHECK (!strcmp (p.d, "/"));
    if (s.tree.nodes[0].count) {
        tree_path (&s.tree, s.tree.nodes[0].first, &p);
        CHECK (p.d[0] == '/' && p.d[1] != '/');
    }
    p.release ();
    scan_reset (&s);
}

// Nests far past PATH_MAX.
static void
test_deep ()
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
    CHECK (scan_start (&s, p, -1, err, sizeof err));
    scan_wait (&s);
    CHECK (s.tree.nodes[0].files == 1 && s.tree.nodes[0].bytes == 2 && s.tree.nodes[0].errs == 0 && s.sum.dirs == 51);
    scan_reset (&s);
}

static char *
slurp (const char * path)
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
exists (const char * p)
{
    struct stat st;
    return lstat (p, &st) == 0;
}

static Ident
ident (const Tree * t, u32 i)
{
    struct stat st = {};
    Vec<char>   p  = {};
    tree_path (t, i, &p);
    if (lstat (p.d, &st) < 0)
        st = {};
    p.release ();
    return ident_of (&st);
}

static bool
toss (Tree * t, u32 i, char * err, size_t n)
{
    TrashedTo to = {};
    bool      ok = trash_move (t, i, ident (t, i), &to, err, n);
    if (ok) {
        tree_move (t, i, to.file.d, nullptr, 0);
        tree_note (t, to.info.d, nullptr, 0);
    }
    to.file.release ();
    to.info.release ();
    return ok;
}

// Compares two trees entry by entry, whatever order their arrays are in.
static bool
same_tree (const Tree * a, u32 x, const Tree * b, u32 y)
{
    const Node &m = a->nodes[x], &n = b->nodes[y];
    bool        ok = m.disk == n.disk && m.bytes == n.bytes && m.files == n.files && m.errs == n.errs && m.count == n.count && m.kind == n.kind &&
                     m.mtime == n.mtime && m.cat == n.cat && (m.flags & (F_DUP | F_HARD | F_DENIED)) == (n.flags & (F_DUP | F_HARD | F_DENIED));
    u32         i, other;

    if (!ok)
        printf ("  differs: %s disk %llu/%llu count %u/%u files %u/%u flags %x/%x\n", a->name (x), (unsigned long long) m.disk,
                (unsigned long long) n.disk, m.count, n.count, m.files, n.files, m.flags, n.flags);
    for (i = 0; ok && i < m.count; i++) {
        other = child (b, y, a->name (m.first + i));
        ok    = other != NONE && same_tree (a, m.first + i, b, other);
    }
    return ok;
}

// After any edit the tree must equal what a new scan would find.
static bool
like_new (Tree * t)
{
    static Scan    f;
    char           err[256];
    bool           ok;
    int            c;
    static Summary s;

    f.tree.by_length = t->by_length;
    if (!consistent (t, 0) || !scan_start (&f, t->names, -1, err, sizeof err))
        return false;
    scan_wait (&f);
    ok = same_tree (t, 0, &f.tree, 0);
    tree_summary (t, &s);
    for (c = 0; c < CAT_COUNT; c++)
        ok &= s.cat_disk[c] == f.sum.cat_disk[c] && s.cat_files[c] == f.sum.cat_files[c];
    ok &= s.dirs == f.sum.dirs && t->links.n == f.tree.links.n;
    s.exts.release ();
    s.skipped.release ();
    scan_reset (&f);
    return ok;
}

// HOME and the trash both point into the temporary directory.
static const bool perms[] = {false, true};

static void
test_trash ()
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
    auto                  in = [&] (const char * folder, const char * file) {
        return child (t, child (t, child (t, child (t, 0, "home"), "user"), folder), file);
    };

    if (getuid () == 0)
        return puts ("skipping trash tests as root"), (void) 0;
    dir ("home");
    dir ("home/user");
    dir ("home/user/docs");
    dir ("home/user/a");
    dir ("home/user/b");
    dir ("outside");
    snprintf (home, sizeof home, "%s/home/user", tmp);
    setenv ("HOME", home, 1);
    unsetenv ("XDG_DATA_HOME");
    put ("home/user/a/caf\xc3\xa9 100%.txt", 9000);
    put ("home/user/b/same", 100);
    put ("home/user/a/same", 200);
    put ("home/user/docs/changing", 50);
    put ("outside/file", 10);
    // Creating the trash in here must also update the folder's own date.
    CHECK (utimensat (AT_FDCWD, home, old, 0) == 0);
    CHECK (scan_start (&s, tmp, -1, err, sizeof err));
    scan_wait (&s);
    t = &s.tree;
    h = child (t, 0, "home");
    u = child (t, h, "user");
    CHECK (removal_refusal (t, 0, true) && removal_refusal (t, h, false) && removal_refusal (t, u, false));
    CHECK (!removal_refusal (t, in ("a", "same"), false) && !removal_refusal (t, child (t, 0, "outside"), false));

    CHECK (toss (t, in ("a", "caf\xc3\xa9 100%.txt"), err, sizeof err));
    snprintf (p, sizeof p, "%s/a/caf\xc3\xa9 100%%.txt", home);
    CHECK (!exists (p));
    snprintf (p, sizeof p, "%s/.local/share/Trash/files/caf\xc3\xa9 100%%.txt", home);
    CHECK (exists (p));
    snprintf (p, sizeof p, "%s/.local/share/Trash/info/caf\xc3\xa9 100%%.txt.trashinfo", home);
    info = slurp (p);
    CHECK (!strncmp (info, "[Trash Info]\nPath=/", 19) && strstr (info, "/a/caf%C3%A9%20100%25.txt\nDeletionDate=20"));

    // Equal names must not overwrite each other.
    CHECK (toss (t, in ("a", "same"), err, sizeof err) && toss (t, in ("b", "same"), err, sizeof err));
    snprintf (p, sizeof p, "%s/.local/share/Trash/files/same", home);
    CHECK (stat (p, &st) == 0 && st.st_size == 200);
    snprintf (p, sizeof p, "%s/.local/share/Trash/files/same.2", home);
    CHECK (stat (p, &st) == 0 && st.st_size == 100);

    CHECK (like_new (t));

    // Changed since the user looked, or vanished: refuse.
    ch   = in ("docs", "changing");
    seen = ident (t, ch);
    put ("home/user/docs/changing", 60);
    CHECK (!trash_move (t, ch, seen, &to, err, sizeof err) && strstr (err, "changed just now"));
    snprintf (p, sizeof p, "%s/docs/changing", home);
    CHECK (exists (p) && unlink (p) == 0);
    CHECK (!trash_move (t, ch, seen, &to, err, sizeof err) && strstr (err, "find it any more"));
    CHECK (tree_refresh (t, ch, &rj, nullptr, 0) == REFRESH_GONE && like_new (t));

    // A folder; its contents stay known under the trash.
    CHECK (toss (t, child (t, 0, "outside"), err, sizeof err) && like_new (t));
    u     = child (t, child (t, 0, "home"), "user");
    local = child (t, u, ".local");
    share = child (t, local, "share");
    trash = child (t, share, "Trash");
    files = child (t, trash, "files");
    for (perm = perms; perm < array_end (perms); perm++) {
        CHECK (removal_refusal (t, local, *perm) && removal_refusal (t, share, *perm) && removal_refusal (t, trash, *perm) && removal_refusal (t, files, *perm));
        CHECK (removal_refusal (t, child (t, trash, "info"), *perm));
    }
    in_trash = child (t, files, "same");
    CHECK (removal_refusal (t, in_trash, false) && !removal_refusal (t, in_trash, true));
    CHECK (child (t, files, "outside") != NONE && child (t, child (t, files, "outside"), "file") != NONE && child (t, 0, "outside") == NONE);

    // Deleting from the trash takes the record along.
    CHECK (delete_forever (t, in_trash, ident (t, in_trash), &d) && d.info.n && !exists (d.info.d));
    tree_remove (t, in_trash, nullptr, 0);
    tree_note (t, d.info.d, nullptr, 0);
    CHECK (like_new (t));
    d.info.release ();

    CHECK (scan_start (&s, "/usr/lib", -1, err, sizeof err));
    scan_stop (&s);
    scan_wait (&s);
    if (t->nodes[0].count)
        CHECK (removal_refusal (t, t->nodes[0].first, false) && strstr (removal_refusal (t, t->nodes[0].first, false), "system"));
    scan_reset (&s);
}

static char *
at (const char * rel)
{
    static char bufs[4][512];        // several may be in use in one call
    static int  turn;
    char *      p = bufs[turn++ & 3];
    snprintf (p, sizeof bufs[0], "%s/%s", tmp, rel);
    return p;
}

static void
test_delete ()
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
    dir ("del");
    dir ("del/victim");
    dir ("del/victim/sub");
    dir ("del/victim/stuck");
    dir ("del/precious");
    dir ("del/keep");
    put ("del/precious/data", 5000);
    put ("del/victim/one", 70000);
    put ("del/victim/sub/two", 9000);
    put ("del/victim/stuck/three", 8000);
    snprintf (a, sizeof a, "%s", at ("del/precious"));
    CHECK (symlink (a, at ("del/victim/link-to-dir")) == 0);
    snprintf (a, sizeof a, "%s", at ("del/victim/one"));
    CHECK (link (a, at ("del/keep/one")) == 0);        // sorts before victim, so this copy is counted
    snprintf (a, sizeof a, "%s", at ("del/victim/sub/two"));
    CHECK (link (a, at ("del/victim/zz-two")) == 0);        // both names inside
    CHECK (scan_start (&s, at ("del"), -1, err, sizeof err));
    scan_wait (&s);
    t   = &s.tree;
    v   = child (t, 0, "victim");
    sel = child (t, v, "one");
    CHECK (tree_frees (t, v) == t->nodes[v].disk);

    // With the link elsewhere gone from counting first place, the size moves.
    CHECK (rename (at ("del/keep"), at ("del/zkeep")) == 0);
    keep = child (t, 0, "keep");
    CHECK (tree_refresh (t, keep, &rj, track, 2) == REFRESH_GONE);
    tree_note (t, at ("del/zkeep"), track, 2);        // known, but not looked into
    CHECK (tree_refresh (t, child (t, 0, "zkeep"), &rj, track, 2) == REFRESH_OK && like_new (t));
    CHECK (!(t->nodes[sel].flags & F_DUP) && tree_frees (t, v) + 70000 <= t->nodes[v].disk);

    // New, changed and vanished files are picked up, and expansion is kept.
    put ("del/victim/new.mp4", 123456);
    put ("del/victim/stuck/three", 800000);
    t->nodes[v].flags |= F_OPEN;
    t->nodes[child (t, v, "sub")].flags |= F_OPEN;
    CHECK (tree_refresh (t, v, &rj, track, 2) == REFRESH_OK && like_new (t));
    CHECK (!strcmp (t->name (sel), "one") && (t->nodes[child (t, v, "sub")].flags & F_OPEN));
    rj.cancel = 1;
    CHECK (tree_refresh (t, v, &rj, track, 2) == REFRESH_STOPPED && like_new (t));
    rj.cancel = 0;

    // A protected folder inside: everything else goes, the rest is reported.
    chmod (at ("del/victim/stuck"), 0500);
    CHECK (!delete_forever (t, v, ident (t, v), &d) && d.failed == 1 && strstr (d.err, "three") && strstr (d.err, "Permission"));
    CHECK (exists (at ("del/victim/stuck/three")) && !exists (at ("del/victim/one")) && !exists (at ("del/victim/sub")));
    CHECK (exists (at ("del/precious/data")) && !exists (at ("del/victim/link-to-dir")));        // the link went, not its target
    CHECK (tree_refresh (t, v, &rj, track, 2) == REFRESH_OK && like_new (t) && sel == v);
    z = child (t, child (t, 0, "zkeep"), "one");
    CHECK (t->nodes[z].disk >= 70000 && !(t->nodes[z].flags & (F_DUP | F_HARD)) && !t->links.n);
    chmod (at ("del/victim/stuck"), 0700);

    // Replaced by something else after the question was asked.
    seen = ident (t, v);
    CHECK (rename (at ("del/victim"), at ("del/moved")) == 0);
    dir ("del/victim");
    put ("del/victim/innocent", 10);
    d = {};
    CHECK (!delete_forever (t, v, seen, &d) && !d.removed && exists (at ("del/victim/innocent")));
    d        = {};
    d.cancel = 1;
    CHECK (!delete_forever (t, v, ident (t, v), &d) && !d.removed && !d.failed && exists (at ("del/victim/innocent")));
    d = {};
    CHECK (delete_forever (t, v, ident (t, v), &d) && d.removed == 2 && !exists (at ("del/victim")));
    tree_remove (t, v, track, 2);
    tree_note (t, at ("del/moved"), track, 2);
    CHECK (tree_refresh (t, child (t, 0, "moved"), &rj, track, 2) == REFRESH_OK && like_new (t));

    // Rules hold for deleting too.
    CHECK (removal_refusal (t, 0, true));
    d = {};
    CHECK (!delete_forever (t, 0, ident (t, 0), &d) && exists (at ("del/precious/data")));
    scan_reset (&s);
}

// Random edits on disk, each followed by the matching update. The tree has to
// equal a fresh scan every time.
static void
test_edits ()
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

    dir ("ed");
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            snprintf (p, sizeof p, "ed/d%d", i);
            dir (p);
            snprintf (p, sizeof p, "ed/d%d/e%d", i, j);
            dir (p);
            for (k = 0; k < 4; k++) {
                snprintf (p, sizeof p, "ed/d%d/e%d/f%d.txt", i, j, k);
                put (p, rnd () % 60000);
            }
        }
    CHECK (scan_start (&s, at ("ed"), -1, err, sizeof err));
    scan_wait (&s);
    t = &s.tree;
    for (round = 0; round < 400 && ok; round++) {
        // any two live nodes
        do
            n = rnd () % t->n;
        while (!n || (t->nodes[n].flags & F_GONE));
        do
            m = rnd () % t->n;
        while (!m || (t->nodes[m].flags & F_GONE));
        pn = {};
        pm = {};
        tree_path (t, n, &pn);
        tree_path (t, m, &pm);
        rj   = {};
        into = t->nodes[m].kind == K_DIR ? m : t->nodes[m].parent;
        tree_path (t, into, &pm);
        snprintf (a, sizeof a, "%s/r%d.mp4", pm.d, round);
        x = n;
        switch (rnd () % 5) {
            case 0:        // hard link
                if (t->nodes[n].kind == K_DIR || link (pn.d, a) < 0)
                    break;
                tree_note (t, a, track, 1);
                ok = tree_refresh (t, x, &rj, track, 1) == REFRESH_OK;
                break;
            case 1:        // move
                if (tree_is_inside (t, into, n) || rename (pn.d, a) < 0)
                    break;
                tree_move (t, n, a, track, 1);
                break;
            case 2:        // delete, sometimes
                if (rnd () % 3 || t->nodes[n].parent == 0)
                    break;        // the picks above need something left
                snprintf (b, sizeof b, "rm -rf '%s'", pn.d);
                ok = system (b) == 0;
                tree_remove (t, n, track, 1);
                break;
            case 3: {        // write a new file
                fd = open (a, O_CREAT | O_WRONLY, 0600);
                ok = fd >= 0 && write (fd, a, rnd () % 500) >= 0 && posix_fallocate (fd, 0, 1 + rnd () % 90000) == 0;
                close (fd);
                tree_note (t, a, track, 1);
                break;
            }
            default:
                ok = tree_refresh (t, n, &rj, track, 1) == REFRESH_OK;
        }
        ok = ok && (x == 0 || !(t->nodes[x].flags & F_GONE)) && like_new (t);
        pn.release ();
        pm.release ();
    }
    CHECK (ok);
    scan_reset (&s);
}

static void
test_keymap ()
{
    static u32                k[256][4][4];
    const char * const *      b;
    static const char * const bad[] = {"", "xkb_keycodes {", "xkb_keycodes { <A", "xkb_keycodes { <AD01> = 24; } xkb_symbols { key <AD01> { [ a,",
                                       "xkb_keycodes {} xkb_symbols { key <AD01> { symbols[", "xkb_keycodes {} xkb_symbols { key <AD01> { \"", "xkb_symbols"};

    xkb_parse ("xkb_keymap {\nxkb_keycodes \"x\" {\n <AD01> = 24;\n <AE02>=11;\n <UP> = 111;\n alias <AA> = <AD01>;\n};\n"
               "xkb_types { type \"A\" { }; };\nxkb_symbols \"pc\" {\n"
               "key <AD01> { type= \"FOUR [LEVEL\", symbols[Group1]= [ q, Q, at, NoSymbol ], symbols[Group2]= [ Cyrillic_x, U0419 ] };\n"
               "key <AE02> { [ 2, quotedbl ], [ eacute, Eacute ] };\n"
               "key <UP> { type[1]=\"T\", symbols[1]= [ Up ], actions[1]= [ { A(x=1), B() }, C() ] };\n};\n};",
               k);
    CHECK (k[24][0][0] == 'q' && k[24][0][1] == 'Q' && k[24][0][2] == '@' && keysym_char (k[24][1][1]) == 0x419);
    CHECK (k[11][0][0] == '2' && k[11][0][1] == '"' && k[11][1][0] == 0xe9 && k[111][0][0] == KEY_UP && !k[111][0][1]);
    xkb_parse ("xkb_keycodes { <AD01> = 24; <KP7> = 79; }; xkb_types { }; xkb_symbols { key <AD01> { [ 0x71, 0x51 ] }; "
               "key <KP7> { [ 0xff95, 0xffb7 ] }; };",
               k);
    CHECK (k[24][0][0] == 'q' && k[24][0][1] == 'Q' && k[79][0][0] == KEY_HOME && keysym_char (k[79][0][1]) == '7');
    CHECK (keysym_char (0x6c1) == 0x430 && keysym_char (0x6e1) == 0x410 && keysym_char (KEY_UP) == 0);
    for (b = bad; b < array_end (bad); b++)
        xkb_parse (*b, k);
}

static void
sheet (Canvas * c)
{
    const int *  size;
    const char * line      = "The quick brown fox: 1,234.5 GiB /home/user (Ag\u00e9ncy) \u0416\u03a9 \u2192 \xff \u6f22";
    int          y         = 24;
    const int    sizes[]   = {11, 13, 15, 20, 28};
    float        tri[3][2] = {{600, 204}, {600, 236}, {620, 220}};

    canvas_resize (c, 760, 330);
    fill (c, c->clip, 0x1a1a19);
    for (size = sizes; size < array_end (sizes); size++) {
        text_at (c, 12, y, line, strlen (line), *size, 0xf0efec);
        y += *size * 2;
    }
    text_in (c, {12, 200, 200, 24}, "/home/someone/projects/long/path/file.txt", 13, 0xffffff, LEFT, true);
    text_in (c, {12, 224, 200, 24}, "/home/someone/projects/long/path/file.txt", 13, 0xffffff);
    round_rect (c, {240, 200, 120, 40}, 8, 0x3987e5);
    round_rect (c, {370, 200, 120, 40}, 20, 0xd95926, 128);
    outline (c, {500, 200, 60, 40}, 2, 0xffffff);
    poly (c, tri, 3, 0xffffff);
}

static void
test_font ()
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

    sheet (&c);        // built-in font
    ppm = getenv ("SHEET");
    font_init ();
    sheet (&c);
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
    CHECK (utf8_next ("\xc3\xa9", 2, &pos) == 0xe9 && pos == 2);
    pos = 0;
    CHECK (utf8_next ("\xc3", 1, &pos) == 0xfffd && pos == 1);
    pos = 0;
    CHECK (utf8_next ("\xe2\x80\xae", 3, &pos) == 0xfffd && pos == 3);        // right-to-left override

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
    CHECK (font_use_memory (good, n));
    for (round = 0; round < 250; round++) {
        len = round % 4 == 0 ? rnd () % n : n;
        bad = (u8 *) malloc (len + 1);
        memcpy (bad, good, len);
        for (k = 0, m = 1 + rnd () % 2000; k < m && len; k++) {
            at      = round % 3 == 0 ? rnd () % min (len, (size_t) 400) : ((u64) rnd () << 8 ^ rnd ()) % len;
            bad[at] = (u8) rnd ();
            if (round % 3 == 0 && k > 3)
                break;
        }
        if (font_use_memory (bad, len))
            accepted++, sheet (&c);
        font_use_memory (good, n);
        free (bad);
    }
    CHECK (accepted > 50);
    free (good);
    free (c.px);
}

// Tiles stay inside their parents, never overlap, and have the right area.
static void
test_treemap ()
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
                                                            (u64) rnd () << (rnd () % 20);
            total += (double) t.nodes[i].disk;
        }
        sort (t.nodes + 1, N, [] (const Node & a, const Node & b) {
            return a.disk > b.disk;
        });
        out  = {};
        area = {10, 20, 300 + (int) (rnd () % 900), 200 + (int) (rnd () % 600)};
        treemap_layout (&t, 0, area, 18, 1, &out);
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
            CHECK (treemap_hit (&out, out[0].r.x, out[0].r.y) == 0);
        free (seen);
        out.release ();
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
    test_sort ();
    test_names ();
    test_scan ();
    test_root_path ();
    test_deep ();
    test_trash ();
    test_delete ();
    test_edits ();
    test_keymap ();
    test_treemap ();
    test_font ();
    snprintf (cmd, sizeof cmd, "rm -rf -- '%s'", tmp);
    if (system (cmd) != 0)
        fails++;
    printf ("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
