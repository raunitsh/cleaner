#include "edit.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

Ident
ident_of (const struct stat * st)
{
    return {(u64) st->st_dev, (u64) st->st_ino, (u64) st->st_size, st->st_mtim.tv_sec, st->st_mtim.tv_nsec, st->st_mode};
}
bool
ident_same (const Ident & a, const Ident & b)
{
    return a.dev == b.dev && a.ino == b.ino && a.size == b.size && a.sec == b.sec && a.nsec == b.nsec && (a.mode & S_IFMT) == (b.mode & S_IFMT);
}

// ---------------------------------------------------------------- pieces

// Adds to a directory and everything above it. Differences wrap as intended.
static void
bump (Tree * t, u32 dir, u64 disk, u64 bytes, u32 files, u32 errs)
{
    for (u32 p = dir; p != NONE; p = t->nodes[p].parent) {
        Node * n = &t->nodes[p];
        n->disk += disk;
        n->bytes += bytes;
        n->files += files;
        n->errs += errs;
        n->flags |= F_STALE;
    }
}

// Sorts only the directories that bump touched.
static void
resort (Tree * t, u32 ** track, int ntrack)
{
    Vec<u32> todo = {};
    if (t->nodes[0].flags & F_STALE)
        todo.push (0);
    while (todo.n) {
        u32 d = todo[--todo.n];
        t->nodes[d].flags &= (u8) ~F_STALE;
        tree_sort_block (t, d, track, ntrack);
        const Node & n = t->nodes[d];
        for (u32 i = n.first; i < n.first + n.count; i++)
            if (t->nodes[i].flags & F_STALE)
                todo.push (i);
    }
    todo.release ();
}

static void
mark_below (Tree * t, u32 i)
{
    Vec<u32> todo = {};
    todo.push (i);
    while (todo.n) {
        const Node n = t->nodes[todo[--todo.n]];
        for (u32 k = n.first; k < n.first + n.count; k++) {
            t->nodes[k].flags |= F_GONE;
            if (t->nodes[k].count)
                todo.push (k);
        }
    }
    todo.release ();
}

static void
move_slot (Tree * t, u32 from, u32 to, u32 ** track, int ntrack)
{
    t->nodes[to]   = t->nodes[from];
    const Node & n = t->nodes[to];
    for (u32 k = 0; k < n.count; k++)
        t->nodes[n.first + k].parent = to;
    for (int k = 0; k < ntrack; k++)
        if (*track[k] == from)
            *track[k] = to;
}

static void
kill_slot (Tree * t, u32 i)
{
    t->nodes[i]        = Node{};
    t->nodes[i].parent = NONE;
    t->nodes[i].flags  = F_GONE;
}

// Unhooks a node and returns it. What is below it is left as it was.
static Node
detach (Tree * t, u32 i, u32 ** track, int ntrack)
{
    Node gone = t->nodes[i];
    for (int k = 0; k < ntrack; k++)
        if (*track[k] != NONE && tree_is_inside (t, *track[k], i))
            *track[k] = gone.parent;
    bump (t, gone.parent, -gone.disk, -gone.bytes, -gone.files, -gone.errs);
    Node * p    = &t->nodes[gone.parent];
    u32    last = p->first + p->count - 1;
    for (u32 j = i; j < last; j++)
        move_slot (t, j + 1, j, track, ntrack);
    p->count--;
    kill_slot (t, last);
    return gone;
}

// Adds a child. Children are contiguous, so the whole block moves to the end.
static u32
insert (Tree * t, u32 dir, Node n, const char * name, u32 ** track, int ntrack)
{
    Node * p    = &t->nodes[dir];
    u32    base = t->n, count = p->count;
    for (u32 k = 0; k < count; k++) {
        move_slot (t, p->first + k, base + k, track, ntrack);
        kill_slot (t, p->first + k);
    }
    u32 at   = base + count;
    n.parent = dir;
    n.name   = (u32) t->names_n;
    n.len    = (u8) min (strlen (name), (size_t) 255);
    memcpy (t->names + t->names_n, name, n.len);
    t->names[t->names_n + n.len] = 0;
    t->names_n += n.len + 1u;
    t->nodes[at] = n;
    for (u32 k = 0; k < n.count; k++)
        t->nodes[n.first + k].parent = at;
    t->n += count + 1;
    p->first = base;
    p->count = count + 1;
    bump (t, dir, n.disk, n.bytes, n.files, n.errs);
    return at;
}

static u32
find_child (const Tree * t, u32 dir, const char * name, size_t len)
{
    const Node & d = t->nodes[dir];
    for (u32 i = d.first; i < d.first + d.count; i++)
        if (t->nodes[i].len == len && !memcmp (t->name (i), name, len))
            return i;
    return NONE;
}

static bool
stat_node (const Tree * t, u32 i, struct stat * st)
{
    if (i == 0)
        return stat (t->names, st) == 0;
    int fd = tree_open_parent (t, i);
    if (fd < 0)
        return false;
    bool ok = fstatat (fd, t->name (i), st, AT_SYMLINK_NOFOLLOW) == 0;
    int  e  = errno;
    close (fd);
    errno = e;
    return ok;
}

// A directory's own space and time stamp change as entries come and go.
static void
restat (Tree * t, u32 dir)
{
    struct stat st;
    Node *      n = &t->nodes[dir];
    if (n->kind != K_DIR || !stat_node (t, dir, &st) || !S_ISDIR (st.st_mode) || (u64) st.st_dev != t->dev)
        return;
    u64 own = n->disk;
    for (u32 i = n->first; i < n->first + n->count; i++)
        own -= t->nodes[i].disk;
    n->mtime = (u32) clamp<i64> (st.st_mtime, 0, 0xffffffffll);
    bump (t, dir, (u64) st.st_blocks * 512 - own, 0, 0, 0);
}

// ---------------------------------------------------------------- hard links

static bool
path_less (const Tree * t, u32 a, u32 b)
{
    u32 da = 0, db = 0;
    for (u32 i = a; i; i = t->nodes[i].parent)
        da++;
    for (u32 i = b; i; i = t->nodes[i].parent)
        db++;
    u32 ea = da, eb = db;
    for (; ea > eb; ea--)
        a = t->nodes[a].parent;
    for (; eb > ea; eb--)
        b = t->nodes[b].parent;
    if (a == b)
        return da < db;
    while (t->nodes[a].parent != t->nodes[b].parent)
        a = t->nodes[a].parent, b = t->nodes[b].parent;
    return strcmp (t->name (a), t->name (b)) < 0;
}

// Finds each link's node; NONE for names that have left the tree.
static void
map_links (Tree * t)
{
    Vec<Link> & l = t->links;
    if (!l.n)
        return;
    sort (l.d, l.n, [] (const Link & a, const Link & b) {
        return a.name < b.name;
    });
    for (size_t i = 0; i < l.n; i++)
        l[i].node = NONE;
    for (u32 i = 0; i < t->n; i++) {
        const Node & n = t->nodes[i];
        if ((n.flags & (F_HARD | F_GONE)) != F_HARD)
            continue;
        size_t lo = 0, hi = l.n;
        while (lo < hi) {
            size_t m = (lo + hi) / 2;
            if (l[m].name < n.name)
                lo = m + 1;
            else
                hi = m;
        }
        if (lo < l.n && l[lo].name == n.name)
            l[lo].node = i;
    }
}

static void
by_inode (const Tree * t, Vec<u32> * order)
{
    for (size_t i = 0; i < t->links.n; i++)
        order->push ((u32) i);
    const Link * l = t->links.d;
    sort (order->d, order->n, [l] (u32 a, u32 b) {
        return l[a].ino != l[b].ino ? l[a].ino < l[b].ino : l[a].name < l[b].name;
    });
}

// A hard-linked file takes up space once. It is counted at its first path in
// name order, so the result does not depend on how the tree came about. When a
// name has left the tree it may have been deleted or only moved, so a remaining
// one is asked how many there are now.
// Limit: a file that had one name when it was read is not recognised here if it
// gets a second one later, until its own folder is read again.
static void
settle (Tree * t, bool fresh)
{
    Vec<u32>    order = {};
    Vec<Link> & l     = t->links;
    if (!l.n)
        return;
    if (!fresh)
        map_links (t);
    by_inode (t, &order);
    for (size_t i = 0, j; i < order.n; i = j) {
        u32 newest = 0, live = 0, lost = 0, keep = NONE;
        for (j = i; j < order.n && l[order[j]].ino == l[order[i]].ino; j++)
            newest = max (newest, l[order[j]].stamp);
        Link now = {};
        for (size_t k = i; k < j; k++) {
            const Link & x = l[order[k]];
            if (x.stamp == newest)
                now = x;
            if (x.node == NONE) {
                lost++;
                continue;
            }
            live++;
            if (keep == NONE || path_less (t, x.node, keep))
                keep = x.node;
        }
        if (!live)
            continue;
        struct stat st;
        if (lost && stat_node (t, keep, &st) && (u64) st.st_ino == now.ino) {
            now.nlink = (u32) st.st_nlink;
            now.disk  = (u64) st.st_blocks * 512;
            now.bytes = (u64) st.st_size;
        }
        u32 nlink = max (now.nlink, live);
        for (size_t k = i; k < j; k++) {
            Link & x = l[order[k]];
            if (x.node == NONE)
                continue;
            Node * n    = &t->nodes[x.node];
            u64    disk = x.node == keep ? now.disk : 0, bytes = x.node == keep ? now.bytes : 0;
            if (!fresh && (n->disk != disk || n->bytes != bytes))
                bump (t, n->parent, disk - n->disk, bytes - n->bytes, 0, 0);
            n->disk  = disk;
            n->bytes = bytes;
            n->flags = (u8) ((n->flags & ~(F_DUP | F_HARD)) | (nlink > 1 ? F_HARD : 0) | (x.node == keep ? 0 : F_DUP));
            x.disk   = now.disk;
            x.bytes  = now.bytes;
            x.nlink  = nlink;
            x.stamp  = newest;
            if (nlink < 2)
                x.node = NONE;        // an ordinary file again
        }
    }
    order.release ();
    size_t o = 0;
    for (size_t i = 0; i < l.n; i++)
        if (l[i].node != NONE)
            l[o++] = l[i];
    l.n = o;
}

void
links_settle_fresh (Tree * t)
{
    settle (t, true);
}

u64
tree_frees (Tree * t, u32 i)
{
    u64 frees = t->nodes[i].disk;
    if (!t->links.n)
        return frees;
    Vec<u32> order = {};
    map_links (t);
    by_inode (t, &order);
    const Vec<Link> & l = t->links;
    for (size_t a = 0, b; a < order.n; a = b) {
        u32  in      = 0;
        bool counted = false;
        for (b = a; b < order.n && l[order[b]].ino == l[order[a]].ino; b++) {
            u32 n = l[order[b]].node;
            if (n == NONE || !tree_is_inside (t, n, i))
                continue;
            in++;
            counted |= !(t->nodes[n].flags & F_DUP);
        }
        const Link & x = l[order[a]];
        if (counted && in < x.nlink)
            frees -= min (frees, x.disk);
        if (!counted && in && in >= x.nlink)
            frees += x.disk;
    }
    order.release ();
    return frees;
}

static void
finish (Tree * t, u32 ** track, int ntrack)
{
    settle (t, false);
    resort (t, track, ntrack);
}

// Remembers what stat said about one name, replacing what was known.
static void
note_link (Tree * t, u32 i, const struct stat * st)
{
    const Node & n = t->nodes[i];
    for (size_t k = 0; k < t->links.n; k++)
        if (t->links[k].name == n.name) {
            t->links[k] = t->links[--t->links.n];
            break;
        }
    if (n.flags & F_HARD)
        t->links.push ({(u64) st->st_ino, (u64) st->st_blocks * 512, (u64) st->st_size, n.name, (u32) st->st_nlink, t->stamp, NONE});
}

// ---------------------------------------------------------------- edits

void
tree_remove (Tree * t, u32 i, u32 ** track, int ntrack)
{
    if (i == 0 || i >= t->n || (t->nodes[i].flags & F_GONE))
        return;
    u32   dir = t->nodes[i].parent;
    u32 * tr[9];
    for (int k = 0; k < ntrack; k++)
        tr[k] = track[k];
    tr[ntrack] = &dir;
    mark_below (t, i);
    detach (t, i, tr, ntrack + 1);
    restat (t, dir);
    finish (t, tr, ntrack + 1);
}

// Replaces one node's own values, leaving its place and children alone.
static void
overwrite (Tree * t, u32 i, const Node & v)
{
    Node * n = &t->nodes[i];
    bump (t, n->parent, v.disk - n->disk, v.bytes - n->bytes, v.files - n->files, v.errs - n->errs);
    u32 parent = n->parent, name = n->name;
    u8  len = n->len, open = n->flags & F_OPEN;
    *n        = v;
    n->parent = parent;
    n->name   = name;
    n->len    = len;
    n->flags |= open;
}

// Carries expanded folders over to the new version of a subtree.
static void
copy_open (Tree * t, u32 from, u32 to)
{
    const Node a = t->nodes[from];
    for (u32 i = a.first; i < a.first + a.count; i++) {
        if (!(t->nodes[i].flags & F_OPEN) || !t->nodes[i].count)
            continue;
        u32 m = find_child (t, to, t->name (i), t->nodes[i].len);
        if (m == NONE)
            continue;
        t->nodes[m].flags |= F_OPEN;
        copy_open (t, i, m);
    }
}

// The new counterpart of node i, which lies below from; the nearest surviving
// folder if it is gone.
static u32
counterpart (const Tree * t, u32 i, u32 from, u32 to)
{
    if (i == from)
        return to;
    u32 p = counterpart (t, t->nodes[i].parent, from, to);
    u32 m = find_child (t, p, t->name (i), t->nodes[i].len);
    return m == NONE ? p : m;
}

Refresh
tree_refresh (Tree * t, u32 i, RefreshJob * job, u32 ** track, int ntrack)
{
    u32 * tr[9];
    for (int k = 0; k < ntrack; k++)
        tr[k] = track[k];
    struct stat st, again;
    job->err[0] = 0;
    if (!stat_node (t, i, &st)) {
        if (i && (errno == ENOENT || errno == ENOTDIR)) {
            tree_remove (t, i, track, ntrack);
            return REFRESH_GONE;
        }
        snprintf (job->err, sizeof job->err, "Cannot read it: %s", strerror (errno));
        return REFRESH_FAILED;
    }
    t->stamp++;
    job->id = ident_of (&st);
    Node n  = i ? node_from_stat (t->name (i), &st, t->dev) : t->nodes[0];
    if (n.kind != K_DIR || (n.flags & F_MOUNT)) {
        for (int k = 0; k < ntrack; k++)
            if (*tr[k] != NONE && tree_is_inside (t, *tr[k], i))
                *tr[k] = i;
        mark_below (t, i);
        overwrite (t, i, n);
        note_link (t, i, &st);
        finish (t, tr, ntrack);
        return REFRESH_OK;
    }

    // Scan the folder on its own, then put the result in place of the old one.
    Scan sub           = {};
    sub.tree.by_length = t->by_length;
    Vec<char> path     = {};
    tree_path (t, i, &path);
    bool started = scan_start (&sub, path.d, -1, job->err, sizeof job->err);
    path.release ();
    if (!started)
        return REFRESH_FAILED;
    while (scan_state (&sub) != SCAN_DONE) {
        if (__atomic_load_n (&job->cancel, __ATOMIC_RELAXED))
            scan_stop (&sub);
        __atomic_store_n (&job->seen, __atomic_load_n (&sub.files, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
        usleep (1000);
    }
    scan_wait (&sub);
    const Tree * s = &sub.tree;
    Refresh      r = REFRESH_OK;
    if (__atomic_load_n (&job->cancel, __ATOMIC_RELAXED)) {
        r = REFRESH_STOPPED;
    } else if (s->partial || !tree_has_room (t, s->n, s->names_n)) {
        snprintf (job->err, sizeof job->err, "There is no room left in memory for more entries. Start a new scan.");
        r = REFRESH_FAILED;
    } else if (s->dev != (u64) st.st_dev || s->ino != (u64) st.st_ino) {
        snprintf (job->err, sizeof job->err, "It was replaced while being read. Try again.");
        r = REFRESH_FAILED;
    } else {
        u32 base = t->n - 1, names = (u32) t->names_n;        // sub's node k becomes base + k
        memcpy (t->names + names, s->names, s->names_n);
        for (u32 k = 1; k < s->n; k++) {
            Node v   = s->nodes[k];
            v.parent = v.parent ? v.parent + base : i;
            v.first += v.count ? base : 0;
            v.name += names;
            t->nodes[base + k] = v;
        }
        t->n += s->n - 1;
        t->names_n += s->names_n;
        for (size_t k = 0; k < s->links.n; k++) {
            Link x = s->links[k];
            x.name += names;
            x.stamp = t->stamp;
            t->links.push (x);
        }
        Node v = s->nodes[0];
        v.first += v.count ? base : 0;
        // Compare old and new while both exist: the old one moves to a spare slot.
        u32 old       = t->n++;
        t->nodes[old] = t->nodes[i];
        overwrite (t, i, v);
        copy_open (t, old, i);
        for (int k = 0; k < ntrack; k++) {
            u32 x = *tr[k];
            if (x == NONE || x == i)
                continue;
            u32 up = x;        // old children still name i as their parent
            while (up != NONE && up != i)
                up = t->nodes[up].parent;
            if (up == i)
                *tr[k] = counterpart (t, x, i, i);
        }
        mark_below (t, old);
        kill_slot (t, old);
        if (stat_node (t, i, &again))
            job->id = ident_of (&again);
        finish (t, tr, ntrack);
    }
    scan_reset (&sub);
    return r;
}

// Walks down to path, adding what is missing; the last part only with make_last.
static u32
ensure (Tree * t, const char * path, bool make_last, u32 ** track, int ntrack)
{
    size_t rl = t->root_len == 1 ? 0 : t->root_len;
    if (strncmp (path, t->names, rl) != 0 || path[rl] != '/')
        return NONE;
    u32          cur  = 0;
    const char * p    = path + rl;
    Vec<char>    part = {};
    while (cur != NONE && *p == '/') {
        p++;
        size_t len  = strcspn (p, "/");
        bool   last = !p[len];
        if (!len)
            break;
        if (t->nodes[cur].kind != K_DIR || (t->nodes[cur].flags & F_MOUNT)) {
            cur = NONE;
            break;
        }
        u32 next = find_child (t, cur, p, len);
        if (next == NONE && (!last || make_last)) {
            part.clear ();
            part.append (path, (size_t) (p - path) + len);
            part.push (0);
            struct stat  st;
            const char * nm = part.d + (p - path);
            if (lstat (part.d, &st) == 0 && (u64) st.st_dev == t->dev && len <= 255 && tree_has_room (t, t->nodes[cur].count + 1ull, len + 1)) {
                next = insert (t, cur, node_from_stat (nm, &st, t->dev), nm, track, ntrack);
                note_link (t, next, &st);
                restat (t, cur);
            }
        }
        cur = next;
        p += len;
    }
    part.release ();
    return cur;
}

void
tree_move (Tree * t, u32 i, const char * to, u32 ** track, int ntrack)
{
    const char * name = strrchr (to, '/') + 1;
    Vec<char>    dir  = {};
    dir.append (to, (size_t) (name - to) - 1);
    dir.push (0);
    t->stamp++;
    u32   from = t->nodes[i].parent, dst = NONE;
    u32 * tr[9];
    for (int k = 0; k < ntrack; k++)
        tr[k] = track[k];
    tr[ntrack]     = &i;
    tr[ntrack + 1] = &from;
    tr[ntrack + 2] = &dst;
    dst            = ensure (t, dir.d, true, tr, ntrack + 2);
    dir.release ();
    if (dst != NONE && (t->nodes[dst].kind != K_DIR || !tree_has_room (t, t->nodes[dst].count + 1ull, 256)))
        dst = NONE;
    if (dst == NONE) {
        mark_below (t, i);
        detach (t, i, tr, ntrack + 3);
        restat (t, from);
        finish (t, tr, ntrack + 3);
        return;
    }
    u32 stale = find_child (t, dst, name, strlen (name));        // known here, but since replaced on disk
    if (stale != NONE && stale != i) {
        mark_below (t, stale);
        detach (t, stale, tr, ntrack + 3);
    }
    u32  was = t->nodes[i].name;
    Node n   = detach (t, i, tr, ntrack + 3);
    n.flags &= (u8) ~F_OPEN;
    struct stat st;
    if (n.kind == K_FILE && lstat (to, &st) == 0)
        n.cat = node_from_stat (name, &st, t->dev).cat;        // goes by the name
    u32 at = insert (t, dst, n, name, tr, ntrack + 3);
    for (size_t k = 0; k < t->links.n; k++)
        if (t->links[k].name == was)
            t->links[k].name = t->nodes[at].name;
    restat (t, from);
    restat (t, dst);
    finish (t, tr, ntrack + 3);
}

void
tree_note (Tree * t, const char * path, u32 ** track, int ntrack)
{
    u32 * tr[9];
    for (int k = 0; k < ntrack; k++)
        tr[k] = track[k];
    struct stat st;
    t->stamp++;
    bool there = lstat (path, &st) == 0;
    u32  i     = ensure (t, path, there, tr, ntrack);
    if (i == NONE || i == 0)
        return;
    if (!there)
        return tree_remove (t, i, track, ntrack);
    u32 dir    = t->nodes[i].parent;
    tr[ntrack] = &dir;
    if (t->nodes[i].kind != K_DIR && !S_ISDIR (st.st_mode)) {
        overwrite (t, i, node_from_stat (t->name (i), &st, t->dev));
        note_link (t, i, &st);
    }
    restat (t, dir);
    finish (t, tr, ntrack + 1);
}

void
tree_refresh_space (Tree * t)
{
    struct statvfs v;
    if (statvfs (t->names, &v) != 0)
        return;
    t->fs_total = (u64) v.f_blocks * v.f_frsize;
    t->fs_free  = (u64) v.f_bfree * v.f_frsize;
    t->fs_avail = (u64) v.f_bavail * v.f_frsize;
}
