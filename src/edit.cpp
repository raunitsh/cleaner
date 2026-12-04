#include "edit.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

Ident
IdentOf (const struct stat * st)
{
    return {(u64) st->st_dev, (u64) st->st_ino, (u64) st->st_size, st->st_mtim.tv_sec, st->st_mtim.tv_nsec, st->st_mode};
}
bool
IdentSame (const Ident & a, const Ident & b)
{
    return a.dev == b.dev && a.ino == b.ino && a.size == b.size && a.sec == b.sec && a.nsec == b.nsec && (a.mode & S_IFMT) == (b.mode & S_IFMT);
}

// ---------------------------------------------------------------- pieces

// Adds to a directory and everything above it. Differences wrap as intended.
static void
Bump (Tree * t, u32 dir, u64 disk, u64 bytes, u32 files, u32 errs)
{
    u32    p;
    Node * n;

    for (p = dir; p != NONE; p = t->nodes[p].parent) {
        n = &t->nodes[p];
        n->disk += disk;
        n->bytes += bytes;
        n->files += files;
        n->errs += errs;
        n->flags |= F_STALE;
    }
}

// Sorts only the directories that Bump touched.
static void
Resort (Tree * t, u32 ** track, int ntrack)
{
    Vec<u32>     todo = {};
    u32          d, i;
    const Node * n;

    if (t->nodes[0].flags & F_STALE)
        todo.Push (0);
    while (todo.n) {
        d = todo[--todo.n];
        t->nodes[d].flags &= (u8) ~F_STALE;
        TreeSortBlock (t, d, track, ntrack);
        n = &t->nodes[d];
        for (i = n->first; i < n->first + n->count; i++)
            if (t->nodes[i].flags & F_STALE)
                todo.Push (i);
    }
    todo.Release ();
}

static void
MarkBelow (Tree * t, u32 i)
{
    Vec<u32> todo = {};
    Node     n;
    u32      k;

    todo.Push (i);
    while (todo.n) {
        n = t->nodes[todo[--todo.n]];
        for (k = n.first; k < n.first + n.count; k++) {
            t->nodes[k].flags |= F_GONE;
            if (t->nodes[k].count)
                todo.Push (k);
        }
    }
    todo.Release ();
}

static void
MoveSlot (Tree * t, u32 from, u32 to, u32 ** track, int ntrack)
{
    const Node * n;
    u32          k;
    int          tk;

    t->nodes[to] = t->nodes[from];
    n            = &t->nodes[to];
    for (k = 0; k < n->count; k++)
        t->nodes[n->first + k].parent = to;
    for (tk = 0; tk < ntrack; tk++)
        if (*track[tk] == from)
            *track[tk] = to;
}

static void
KillSlot (Tree * t, u32 i)
{
    t->nodes[i]        = Node{};
    t->nodes[i].parent = NONE;
    t->nodes[i].flags  = F_GONE;
}

// Unhooks a node and returns it. What is below it is left as it was.
static Node
Detach (Tree * t, u32 i, u32 ** track, int ntrack)
{
    Node   gone = t->nodes[i];
    int    k;
    Node * p;
    u32    last, j;

    for (k = 0; k < ntrack; k++)
        if (*track[k] != NONE && TreeIsInside (t, *track[k], i))
            *track[k] = gone.parent;
    Bump (t, gone.parent, -gone.disk, -gone.bytes, -gone.files, -gone.errs);
    p    = &t->nodes[gone.parent];
    last = p->first + p->count - 1;
    for (j = i; j < last; j++)
        MoveSlot (t, j + 1, j, track, ntrack);
    p->count--;
    KillSlot (t, last);
    return gone;
}

// Adds a child. Children are contiguous, so the whole block moves to the end.
static u32
Insert (Tree * t, u32 dir, Node n, const char * name, u32 ** track, int ntrack)
{
    Node * p    = &t->nodes[dir];
    u32    base = t->n, count = p->count;
    u32    k, at;

    for (k = 0; k < count; k++) {
        MoveSlot (t, p->first + k, base + k, track, ntrack);
        KillSlot (t, p->first + k);
    }
    at       = base + count;
    n.parent = dir;
    n.name   = (u32) t->names_n;
    n.len    = (u8) Min (strlen (name), (size_t) 255);
    memcpy (t->names + t->names_n, name, n.len);
    t->names[t->names_n + n.len] = 0;
    t->names_n += n.len + 1u;
    t->nodes[at] = n;
    for (k = 0; k < n.count; k++)
        t->nodes[n.first + k].parent = at;
    t->n += count + 1;
    p->first = base;
    p->count = count + 1;
    Bump (t, dir, n.disk, n.bytes, n.files, n.errs);
    return at;
}

static u32
FindChild (const Tree * t, u32 dir, const char * name, size_t len)
{
    const Node & d = t->nodes[dir];
    u32          i;

    for (i = d.first; i < d.first + d.count; i++)
        if (t->nodes[i].len == len && !memcmp (t->Name (i), name, len))
            return i;
    return NONE;
}

static bool
StatNode (const Tree * t, u32 i, struct stat * st)
{
    int  fd, e;
    bool ok;

    if (i == 0)
        return stat (t->names, st) == 0;
    fd = TreeOpenParent (t, i);
    if (fd < 0)
        return false;
    ok = fstatat (fd, t->Name (i), st, AT_SYMLINK_NOFOLLOW) == 0;
    e  = errno;
    close (fd);
    errno = e;
    return ok;
}

// A directory's own space and time stamp change as entries come and go.
static void
Restat (Tree * t, u32 dir)
{
    struct stat st;
    Node *      n = &t->nodes[dir];
    u64         own;
    u32         i;

    if (n->kind != K_DIR || !StatNode (t, dir, &st) || !S_ISDIR (st.st_mode) || (u64) st.st_dev != t->dev)
        return;
    own = n->disk;
    for (i = n->first; i < n->first + n->count; i++)
        own -= t->nodes[i].disk;
    n->mtime = (u32) Clamp<i64> (st.st_mtime, 0, 0xffffffffll);
    Bump (t, dir, (u64) st.st_blocks * 512 - own, 0, 0, 0);
}

// ---------------------------------------------------------------- hard links

static bool
PathLess (const Tree * t, u32 a, u32 b)
{
    u32 da = 0, db = 0;
    u32 i, ea, eb;

    for (i = a; i; i = t->nodes[i].parent)
        da++;
    for (i = b; i; i = t->nodes[i].parent)
        db++;
    ea = da;
    eb = db;
    for (; ea > eb; ea--)
        a = t->nodes[a].parent;
    for (; eb > ea; eb--)
        b = t->nodes[b].parent;
    if (a == b)
        return da < db;
    while (t->nodes[a].parent != t->nodes[b].parent)
        a = t->nodes[a].parent, b = t->nodes[b].parent;
    return strcmp (t->Name (a), t->Name (b)) < 0;
}

struct ByName {
    bool
    Less (const Link & a, const Link & b) const
    {
        return a.name < b.name;
    }
};

// Orders indices into a list of links.
struct ByInode {
    const Link * l;

    bool
    Less (u32 a, u32 b) const
    {
        return l[a].ino != l[b].ino ? l[a].ino < l[b].ino : l[a].name < l[b].name;
    }
};

// Finds each link's node; NONE for names that have left the tree.
static void
MapLinks (Tree * t)
{
    Vec<Link> &  l = t->links;
    size_t       i, lo, hi, m;
    u32          at;
    const Node * n;

    if (!l.n)
        return;
    Sort (l.d, l.n, ByName{});
    for (i = 0; i < l.n; i++)
        l[i].node = NONE;
    for (at = 0; at < t->n; at++) {
        n = &t->nodes[at];
        if ((n->flags & (F_HARD | F_GONE)) != F_HARD)
            continue;
        lo = 0;
        hi = l.n;
        while (lo < hi) {
            m = (lo + hi) / 2;
            if (l[m].name < n->name)
                lo = m + 1;
            else
                hi = m;
        }
        if (lo < l.n && l[lo].name == n->name)
            l[lo].node = at;
    }
}

static void
LinksByInode (const Tree * t, Vec<u32> * order)
{
    size_t i;

    for (i = 0; i < t->links.n; i++)
        order->Push ((u32) i);
    Sort (order->d, order->n, ByInode{t->links.d});
}

// A hard-linked file takes up space once. It is counted at its first path in
// name order, so the result does not depend on how the tree came about. When a
// name has left the tree it may have been deleted or only moved, so a remaining
// one is asked how many there are now.
// Limit: a file that had one name when it was read is not recognised here if it
// gets a second one later, until its own folder is read again.
static void
Settle (Tree * t, bool fresh)
{
    Vec<u32>     order = {};
    Vec<Link> &  l     = t->links;
    size_t       i, j, k;
    u32          newest, live, lost, keep, nlink;
    Link         now;
    const Link * seen;
    struct stat  st;
    Link *       x;
    Node *       n;
    u64          disk, bytes;
    size_t       o = 0;

    if (!l.n)
        return;
    if (!fresh)
        MapLinks (t);
    LinksByInode (t, &order);
    for (i = 0; i < order.n; i = j) {
        newest = 0;
        live   = 0;
        lost   = 0;
        keep   = NONE;
        for (j = i; j < order.n && l[order[j]].ino == l[order[i]].ino; j++)
            newest = Max (newest, l[order[j]].stamp);
        now = {};
        for (k = i; k < j; k++) {
            seen = &l[order[k]];
            if (seen->stamp == newest)
                now = *seen;
            if (seen->node == NONE) {
                lost++;
                continue;
            }
            live++;
            if (keep == NONE || PathLess (t, seen->node, keep))
                keep = seen->node;
        }
        if (!live)
            continue;
        if (lost && StatNode (t, keep, &st) && (u64) st.st_ino == now.ino) {
            now.nlink = (u32) st.st_nlink;
            now.disk  = (u64) st.st_blocks * 512;
            now.bytes = (u64) st.st_size;
        }
        nlink = Max (now.nlink, live);
        for (k = i; k < j; k++) {
            x = &l[order[k]];
            if (x->node == NONE)
                continue;
            n     = &t->nodes[x->node];
            disk  = x->node == keep ? now.disk : 0;
            bytes = x->node == keep ? now.bytes : 0;
            if (!fresh && (n->disk != disk || n->bytes != bytes))
                Bump (t, n->parent, disk - n->disk, bytes - n->bytes, 0, 0);
            n->disk  = disk;
            n->bytes = bytes;
            n->flags = (u8) ((n->flags & ~(F_DUP | F_HARD)) | (nlink > 1 ? F_HARD : 0) | (x->node == keep ? 0 : F_DUP));
            x->disk  = now.disk;
            x->bytes = now.bytes;
            x->nlink = nlink;
            x->stamp = newest;
            if (nlink < 2)
                x->node = NONE;        // an ordinary file again
        }
    }
    order.Release ();
    for (i = 0; i < l.n; i++)
        if (l[i].node != NONE)
            l[o++] = l[i];
    l.n = o;
}

void
LinksSettleFresh (Tree * t)
{
    Settle (t, true);
}

u64
TreeFrees (Tree * t, u32 i)
{
    u64               frees = t->nodes[i].disk;
    const Vec<Link> * l;
    size_t            a, b;
    u32               in, n;
    bool              counted;
    const Link *      x;
    Vec<u32>          order = {};

    if (!t->links.n)
        return frees;
    MapLinks (t);
    LinksByInode (t, &order);
    l = &t->links;
    for (a = 0; a < order.n; a = b) {
        in      = 0;
        counted = false;
        for (b = a; b < order.n && (*l)[order[b]].ino == (*l)[order[a]].ino; b++) {
            n = (*l)[order[b]].node;
            if (n == NONE || !TreeIsInside (t, n, i))
                continue;
            in++;
            counted |= !(t->nodes[n].flags & F_DUP);
        }
        x = &(*l)[order[a]];
        if (counted && in < x->nlink)
            frees -= Min (frees, x->disk);
        if (!counted && in && in >= x->nlink)
            frees += x->disk;
    }
    order.Release ();
    return frees;
}

static void
Finish (Tree * t, u32 ** track, int ntrack)
{
    Settle (t, false);
    Resort (t, track, ntrack);
}

// Remembers what stat said about one name, replacing what was known.
static void
NoteLink (Tree * t, u32 i, const struct stat * st)
{
    const Node & n = t->nodes[i];
    size_t       k;

    for (k = 0; k < t->links.n; k++)
        if (t->links[k].name == n.name) {
            t->links[k] = t->links[--t->links.n];
            break;
        }
    if (n.flags & F_HARD)
        t->links.Push ({(u64) st->st_ino, (u64) st->st_blocks * 512, (u64) st->st_size, n.name, (u32) st->st_nlink, t->stamp, NONE});
}

// ---------------------------------------------------------------- edits

void
TreeRemove (Tree * t, u32 i, u32 ** track, int ntrack)
{
    u32   dir;
    u32 * tr[9];
    int   k;

    if (i == 0 || i >= t->n || (t->nodes[i].flags & F_GONE))
        return;
    dir = t->nodes[i].parent;
    for (k = 0; k < ntrack; k++)
        tr[k] = track[k];
    tr[ntrack] = &dir;
    MarkBelow (t, i);
    Detach (t, i, tr, ntrack + 1);
    Restat (t, dir);
    Finish (t, tr, ntrack + 1);
}

// Replaces one node's own values, leaving its place and children alone.
static void
Overwrite (Tree * t, u32 i, const Node & v)
{
    Node * n = &t->nodes[i];
    u32    parent, name;
    u8     len, open;

    Bump (t, n->parent, v.disk - n->disk, v.bytes - n->bytes, v.files - n->files, v.errs - n->errs);
    parent    = n->parent;
    name      = n->name;
    len       = n->len;
    open      = n->flags & F_OPEN;
    *n        = v;
    n->parent = parent;
    n->name   = name;
    n->len    = len;
    n->flags |= open;
}

// Carries expanded folders over to the new version of a subtree.
static void
CopyOpen (Tree * t, u32 from, u32 to)
{
    const Node a = t->nodes[from];
    u32        i, m;

    for (i = a.first; i < a.first + a.count; i++) {
        if (!(t->nodes[i].flags & F_OPEN) || !t->nodes[i].count)
            continue;
        m = FindChild (t, to, t->Name (i), t->nodes[i].len);
        if (m == NONE)
            continue;
        t->nodes[m].flags |= F_OPEN;
        CopyOpen (t, i, m);
    }
}

// The new counterpart of node i, which lies below from; the nearest surviving
// folder if it is gone.
static u32
Counterpart (const Tree * t, u32 i, u32 from, u32 to)
{
    u32 p, m;

    if (i == from)
        return to;
    p = Counterpart (t, t->nodes[i].parent, from, to);
    m = FindChild (t, p, t->Name (i), t->nodes[i].len);
    return m == NONE ? p : m;
}

Refresh
TreeRefresh (Tree * t, u32 i, RefreshJob * job, u32 ** track, int ntrack)
{
    u32 *        tr[9];
    int          tk;
    struct stat  st, again;
    Node         n, v;
    bool         started;
    const Tree * s;
    u32          base, names, k, old, was, up;
    size_t       lk;
    Link         x;
    Scan         sub  = {};
    Vec<char>    path = {};
    Refresh      r    = REFRESH_OK;

    for (tk = 0; tk < ntrack; tk++)
        tr[tk] = track[tk];
    job->err[0] = 0;
    if (!StatNode (t, i, &st)) {
        if (i && (errno == ENOENT || errno == ENOTDIR)) {
            TreeRemove (t, i, track, ntrack);
            return REFRESH_GONE;
        }
        snprintf (job->err, sizeof job->err, "Cannot read it: %s", strerror (errno));
        return REFRESH_FAILED;
    }
    t->stamp++;
    job->id = IdentOf (&st);
    n       = i ? NodeFromStat (t->Name (i), &st, t->dev) : t->nodes[0];
    if (n.kind != K_DIR || (n.flags & F_MOUNT)) {
        for (tk = 0; tk < ntrack; tk++)
            if (*tr[tk] != NONE && TreeIsInside (t, *tr[tk], i))
                *tr[tk] = i;
        MarkBelow (t, i);
        Overwrite (t, i, n);
        NoteLink (t, i, &st);
        Finish (t, tr, ntrack);
        return REFRESH_OK;
    }

    // Scan the folder on its own, then put the result in place of the old one.
    sub.tree.by_length = t->by_length;
    TreePath (t, i, &path);
    started = ScanStart (&sub, path.d, -1, job->err, sizeof job->err);
    path.Release ();
    if (!started)
        return REFRESH_FAILED;
    while (GetScanState (&sub) != SCAN_DONE) {
        if (__atomic_load_n (&job->cancel, __ATOMIC_RELAXED))
            ScanStop (&sub);
        __atomic_store_n (&job->seen, __atomic_load_n (&sub.files, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        usleep (1000);
    }
    ScanWait (&sub);
    s = &sub.tree;
    if (__atomic_load_n (&job->cancel, __ATOMIC_RELAXED)) {
        r = REFRESH_STOPPED;
    } else if (s->partial || !TreeHasRoom (t, s->n, s->names_n)) {
        snprintf (job->err, sizeof job->err, "There is no room left in memory for more entries. Start a new scan.");
        r = REFRESH_FAILED;
    } else if (s->dev != (u64) st.st_dev || s->ino != (u64) st.st_ino) {
        snprintf (job->err, sizeof job->err, "It was replaced while being read. Try again.");
        r = REFRESH_FAILED;
    } else {
        base  = t->n - 1;
        names = (u32) t->names_n;        // sub's node k becomes base + k
        memcpy (t->names + names, s->names, s->names_n);
        for (k = 1; k < s->n; k++) {
            v        = s->nodes[k];
            v.parent = v.parent ? v.parent + base : i;
            v.first += v.count ? base : 0;
            v.name += names;
            t->nodes[base + k] = v;
        }
        t->n += s->n - 1;
        t->names_n += s->names_n;
        for (lk = 0; lk < s->links.n; lk++) {
            x = s->links[lk];
            x.name += names;
            x.stamp = t->stamp;
            t->links.Push (x);
        }
        v = s->nodes[0];
        v.first += v.count ? base : 0;
        // Compare old and new while both exist: the old one moves to a spare slot.
        old           = t->n++;
        t->nodes[old] = t->nodes[i];
        Overwrite (t, i, v);
        CopyOpen (t, old, i);
        for (tk = 0; tk < ntrack; tk++) {
            was = *tr[tk];
            if (was == NONE || was == i)
                continue;
            up = was;        // old children still name i as their parent
            while (up != NONE && up != i)
                up = t->nodes[up].parent;
            if (up == i)
                *tr[tk] = Counterpart (t, was, i, i);
        }
        MarkBelow (t, old);
        KillSlot (t, old);
        if (StatNode (t, i, &again))
            job->id = IdentOf (&again);
        Finish (t, tr, ntrack);
    }
    ScanReset (&sub);
    return r;
}

// Walks down to path, adding what is missing; the last part only with make_last.
static u32
Ensure (Tree * t, const char * path, bool make_last, u32 ** track, int ntrack)
{
    size_t      rl = t->root_len == 1 ? 0 : t->root_len;
    const char *p, *nm;
    size_t      len;
    bool        last;
    u32         next;
    struct stat st;
    u32         cur  = 0;
    Vec<char>   part = {};

    if (strncmp (path, t->names, rl) != 0 || path[rl] != '/')
        return NONE;
    p = path + rl;
    while (cur != NONE && *p == '/') {
        p++;
        len  = strcspn (p, "/");
        last = !p[len];
        if (!len)
            break;
        if (t->nodes[cur].kind != K_DIR || (t->nodes[cur].flags & F_MOUNT)) {
            cur = NONE;
            break;
        }
        next = FindChild (t, cur, p, len);
        if (next == NONE && (!last || make_last)) {
            part.Clear ();
            part.Append (path, (size_t) (p - path) + len);
            part.Push (0);
            nm = part.d + (p - path);
            if (lstat (part.d, &st) == 0 && (u64) st.st_dev == t->dev && len <= 255 && TreeHasRoom (t, t->nodes[cur].count + 1ull, len + 1)) {
                next = Insert (t, cur, NodeFromStat (nm, &st, t->dev), nm, track, ntrack);
                NoteLink (t, next, &st);
                Restat (t, cur);
            }
        }
        cur = next;
        p += len;
    }
    part.Release ();
    return cur;
}

void
TreeMove (Tree * t, u32 i, const char * to, u32 ** track, int ntrack)
{
    const char * name = strrchr (to, '/') + 1;
    Vec<char>    dir  = {};
    u32          from, dst, stale, was, at;
    u32 *        tr[9];
    int          tk;
    Node         n;
    struct stat  st;
    size_t       k;

    dir.Append (to, (size_t) (name - to) - 1);
    dir.Push (0);
    t->stamp++;
    from = t->nodes[i].parent;
    dst  = NONE;
    for (tk = 0; tk < ntrack; tk++)
        tr[tk] = track[tk];
    tr[ntrack]     = &i;
    tr[ntrack + 1] = &from;
    tr[ntrack + 2] = &dst;
    dst            = Ensure (t, dir.d, true, tr, ntrack + 2);
    dir.Release ();
    if (dst != NONE && (t->nodes[dst].kind != K_DIR || !TreeHasRoom (t, t->nodes[dst].count + 1ull, 256)))
        dst = NONE;
    if (dst == NONE) {
        MarkBelow (t, i);
        Detach (t, i, tr, ntrack + 3);
        Restat (t, from);
        Finish (t, tr, ntrack + 3);
        return;
    }
    stale = FindChild (t, dst, name, strlen (name));        // known here, but since replaced on disk
    if (stale != NONE && stale != i) {
        MarkBelow (t, stale);
        Detach (t, stale, tr, ntrack + 3);
    }
    was = t->nodes[i].name;
    n   = Detach (t, i, tr, ntrack + 3);
    n.flags &= (u8) ~F_OPEN;
    if (n.kind == K_FILE && lstat (to, &st) == 0)
        n.cat = NodeFromStat (name, &st, t->dev).cat;        // goes by the name
    at = Insert (t, dst, n, name, tr, ntrack + 3);
    for (k = 0; k < t->links.n; k++)
        if (t->links[k].name == was)
            t->links[k].name = t->nodes[at].name;
    Restat (t, from);
    Restat (t, dst);
    Finish (t, tr, ntrack + 3);
}

void
TreeNote (Tree * t, const char * path, u32 ** track, int ntrack)
{
    u32 *       tr[9];
    int         k;
    struct stat st;
    bool        there;
    u32         i, dir;

    for (k = 0; k < ntrack; k++)
        tr[k] = track[k];
    t->stamp++;
    there = lstat (path, &st) == 0;
    i     = Ensure (t, path, there, tr, ntrack);
    if (i == NONE || i == 0)
        return;
    if (!there)
        return TreeRemove (t, i, track, ntrack);
    dir        = t->nodes[i].parent;
    tr[ntrack] = &dir;
    if (t->nodes[i].kind != K_DIR && !S_ISDIR (st.st_mode)) {
        Overwrite (t, i, NodeFromStat (t->Name (i), &st, t->dev));
        NoteLink (t, i, &st);
    }
    Restat (t, dir);
    Finish (t, tr, ntrack + 1);
}

void
TreeRefreshSpace (Tree * t)
{
    struct statvfs v;
    if (statvfs (t->names, &v) != 0)
        return;
    t->fs_total = (u64) v.f_blocks * v.f_frsize;
    t->fs_free  = (u64) v.f_bfree * v.f_frsize;
    t->fs_avail = (u64) v.f_bavail * v.f_frsize;
}
