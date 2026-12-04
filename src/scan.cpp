#include "scan.h"
#include "edit.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

static const u64 NODE_CAP = 1ull << 27;              // address space only; pages are
static const u64 NAME_CAP = (1ull << 32) - 1;        // committed as they are touched

// ---------------------------------------------------------------- formatting

const char *
FmtSize (u64 b, char * buf)
{
    static const char * unit[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double              v;
    int                 u = 0;

    if (b < 1024) {
        snprintf (buf, 16, "%u B", (unsigned) b);
        return buf;
    }
    v = (double) b;
    while (v >= 1023.95 && u < 6)
        v /= 1024, u++;
    snprintf (buf, 16, v < 99.95 ? "%.1f %s" : "%.0f %s", v, unit[u]);
    return buf;
}

const char *
FmtCount (u64 v, char * buf)
{
    char tmp[24];
    int  n = snprintf (tmp, sizeof tmp, "%llu", (unsigned long long) v), o = 0;
    int  i;

    for (i = 0; i < n; i++) {
        if (i && (n - i) % 3 == 0)
            buf[o++] = ',';
        buf[o++] = tmp[i];
    }
    buf[o] = 0;
    return buf;
}

u64
NowNs ()
{
    struct timespec ts;
    clock_gettime (CLOCK_MONOTONIC, &ts);
    return (u64) ts.tv_sec * 1000000000ull + (u64) ts.tv_nsec;
}

// ---------------------------------------------------------------- file types

const char * const cat_names[CAT_COUNT] = {"Video", "Archives", "Images", "Documents", "Audio", "Programs", "Code", "Other"};

static const char * const cat_exts[CAT_COUNT] = {
    "mp4 mkv avi mov webm wmv flv m4v mpg mpeg ts m2ts vob ogv 3gp",
    "zip tar gz xz bz2 zst 7z rar tgz txz tbz lz4 lzma cab iso img qcow2 vdi vmdk vhd vhdx wim squashfs sfs pack deb rpm apk "
    "crate whl dmg bak",
    "jpg jpeg png gif webp bmp tif tiff svg svgz ico heic heif avif raw cr2 cr3 nef arw dng psd xcf kra blend exr hdr tga dds jxl",
    "pdf doc docx odt xls xlsx ods ppt pptx odp txt md rst epub mobi djvu tex csv tsv rtf log ps",
    "mp3 flac wav ogg opus m4a aac wma aiff aif mid midi ape mka",
    "so a o exe dll bin elf appimage jar class pyc pyo wasm node ko lib pdb rlib rmeta dylib msi sys jmod asar debug bc",
    "c h cpp hpp cc cxx hh rs go py js mjs cjs jsx tsx java kt cs rb php pl lua sh bash zsh fish html htm css scss sass less json "
    "xml yaml yml toml ini conf cfg sql vue svelte swift asm s cmake mk gradle ipynb map lock patch diff qml",
    "",
};

struct ExtSlot {
    u64 key;
    u8  cat;
};
static ExtSlot        ext_table[1024];
static pthread_once_t ext_once = PTHREAD_ONCE_INIT;

static u64
ExtKey (const char * s, size_t n)
{
    size_t i;
    u64    k = 0;

    if (!n || n > 8)
        return 0;
    for (i = 0; i < n; i++)
        k = k << 8 | (u8) s[i];
    return k;
}
static u32
ExtHash (u64 k)
{
    return (u32) ((k * 0x9E3779B97F4A7C15ull) >> 54);
}

static void
ExtInit ()
{
    int          c;
    const char * p;
    size_t       n;
    u64          k;
    u32          h;

    for (c = 0; c < CAT_COUNT; c++) {
        for (p = cat_exts[c]; *p;) {
            n = strcspn (p, " ");
            k = ExtKey (p, n);
            h = ExtHash (k);
            while (ext_table[h].key && ext_table[h].key != k)
                h = (h + 1) & 1023;
            ext_table[h] = {k, (u8) c};
            p += n;
            while (*p == ' ')
                p++;
        }
    }
}

Cat
CatOfExt (const char * ext)
{
    u64 k;
    u32 h;

    pthread_once (&ext_once, ExtInit);
    k = ExtKey (ext, strlen (ext));
    if (!k)
        return CAT_OTHER;
    for (h = ExtHash (k); ext_table[h].key; h = (h + 1) & 1023)
        if (ext_table[h].key == k)
            return (Cat) ext_table[h].cat;
    return CAT_OTHER;
}

void
ExtOf (const char * name, u32 len, char out[16])
{
    u32          dot, n, i;
    const char * so;
    char         c;
    bool         digits = true;

    out[0] = 0;
    dot    = len;
    while (dot > 1 && name[dot - 1] != '.')
        dot--;
    if (dot <= 1 || dot == len)
        return;        // none, hidden file, or trailing dot
    n = len - dot;
    for (i = dot; i < len; i++)
        digits &= name[i] >= '0' && name[i] <= '9';
    if (digits) {        // libfoo.so.1.2.3
        so = (const char *) memmem (name, len, ".so.", 4);
        if (so && so != name)
            memcpy (out, "so", 3);
        return;
    }
    if (n > 12)
        return;
    for (i = 0; i < n; i++) {
        c = Lower (name[dot + i]);
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '+')) {
            out[0] = 0;
            return;
        }
        out[i] = c;
    }
    out[n] = 0;
}

// ---------------------------------------------------------------- paths

void
TreePath (const Tree * t, u32 i, Vec<char> * out)
{
    size_t total = 1;
    u32    k, rl;
    char * end;
    size_t n;

    for (k = i; k != 0; k = t->nodes[k].parent)
        total += t->nodes[k].len + 1u;
    total += t->root_len;
    out->Reserve (total);
    end  = out->d + total - 1;
    *end = 0;
    for (k = i; k != 0; k = t->nodes[k].parent) {
        end -= t->nodes[k].len;
        memcpy (end, t->Name (k), t->nodes[k].len);
        *--end = '/';
    }
    // "/" + "/usr" must not become "//usr"
    rl = t->root_len;
    if (i != 0 && rl == 1)
        rl = 0;
    end -= rl;
    memcpy (end, t->names + t->nodes[0].name, rl);
    n = (size_t) (out->d + total - end);
    memmove (out->d, end, n);
    out->n = n;
}

int
OpenLong (const char * path, int flags)
{
    size_t len = strlen (path);
    char   part[PATH_MAX];
    size_t cut;
    int    next, fd, e;
    int    dir = AT_FDCWD;

    if (len < PATH_MAX)
        return open (path, flags);
    while (len >= PATH_MAX) {
        cut = PATH_MAX - 1;
        while (cut > 0 && path[cut] != '/')
            cut--;
        if (!cut)
            break;
        memcpy (part, path, cut);
        part[cut] = 0;
        next      = openat (dir, part, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (dir != AT_FDCWD)
            close (dir);
        if (next < 0)
            return -1;
        dir = next;
        while (path[cut] == '/')
            cut++;
        path += cut;
        len -= cut;
    }
    fd = openat (dir, path, flags);
    e  = errno;
    if (dir != AT_FDCWD)
        close (dir);
    errno = e;
    return fd;
}

int
TreeOpenParent (const Tree * t, u32 i)
{
    int       fd;
    Vec<char> p = {};

    if (i == 0)
        return -1;
    TreePath (t, t->nodes[i].parent, &p);
    fd = OpenLong (p.d, O_PATH | O_DIRECTORY | O_CLOEXEC);
    p.Release ();
    return fd;
}

bool
TreeIsInside (const Tree * t, u32 i, u32 dir)
{
    while (i != NONE && i != dir)
        i = t->nodes[i].parent;
    return i == dir;
}

// ---------------------------------------------------------------- scanning

struct Crew {
    Scan *          s;
    u64             dev;
    pthread_mutex_t lock;
    pthread_cond_t  wake;
    Vec<u32>        queue;
    u32             busy;
    bool            full;
    Vec<Link>       links;
};

struct Worker {
    Crew *    c;
    Vec<Node> nodes;
    Vec<char> names;
    Vec<char> path;
    Vec<u32>  dirs;
    Vec<Link> links;
    char *    buf;
    u32       done;
};

static const size_t DENTS = 256 * 1024;

static u32
ClampTime (i64 t)
{
    return t < 0 ? 0 : t > 0xffffffffll ? 0xffffffffu :
                                          (u32) t;
}

Node
NodeFromStat (const char * nm, const struct stat * st, u64 dev)
{
    Node n = {};
    char ext[16];

    n.len   = (u8) Min (strlen (nm), (size_t) 255);
    n.mtime = ClampTime (st->st_mtime);
    n.cat   = CAT_OTHER;
    n.disk  = (u64) st->st_blocks * 512;
    if (S_ISDIR (st->st_mode)) {
        n.kind = K_DIR;
    } else {
        n.kind  = S_ISREG (st->st_mode) ? K_FILE : S_ISLNK (st->st_mode) ? K_LINK :
                                                                           K_SPECIAL;
        n.files = 1;
        if (n.kind == K_FILE || n.kind == K_LINK)
            n.bytes = (u64) st->st_size;
        if (n.kind == K_FILE) {
            ExtOf (nm, n.len, ext);
            n.cat = CatOfExt (ext);
            if (!ext[0] && (st->st_mode & 0111))
                n.cat = CAT_PROGRAM;        // plain executables
        }
        if (st->st_nlink > 1)
            n.flags = F_HARD;
    }
    if ((u64) st->st_dev != dev) {        // mounted directory, or a bind-mounted file
        n.flags = F_MOUNT;
        n.disk = n.bytes = 0;
    }
    return n;
}

static void
ReadDir (Worker * w, u32 dir)
{
    Crew *            c = w->c;
    Scan *            s = c->s;
    Tree *            t = &s->tree;
    int               fd;
    ssize_t           got, off;
    struct dirent64 * e;
    const char *      nm;
    struct stat       st;
    Node              n;
    u64               counted, base, nbase;
    size_t            i;
    u64               disk = 0, files = 0;
    bool              bad = false;

    TreePath (t, dir, &w->path);
    if ((w->done++ & 63) == 0 && pthread_mutex_trylock (&s->current_lock) == 0) {
        snprintf (s->current, sizeof s->current, "%s", w->path.d);
        pthread_mutex_unlock (&s->current_lock);
    }
    fd = OpenLong (w->path.d, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT) {
            t->nodes[dir].flags |= F_DENIED;
            __atomic_add_fetch (&s->errors, 1, __ATOMIC_RELAXED);
        }
        return;
    }
    w->nodes.Clear ();
    w->names.Clear ();
    w->dirs.Clear ();
    w->links.Clear ();
    for (;;) {
        if (__atomic_load_n (&s->cancel, __ATOMIC_RELAXED))
            break;
        got = getdents64 (fd, w->buf, DENTS);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            bad = true;
        if (got <= 0)
            break;
        for (off = 0; off < got;) {
            e = (struct dirent64 *) (w->buf + off);
            off += e->d_reclen;
            nm = e->d_name;
            if (nm[0] == '.' && (!nm[1] || (nm[1] == '.' && !nm[2])))
                continue;
            if (fstatat (fd, nm, &st, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT) < 0) {
                if (errno != ENOENT)
                    bad = true;
                continue;
            }
            n        = NodeFromStat (nm, &st, c->dev);
            n.parent = dir;
            n.name   = (u32) w->names.n;        // made absolute below
            files += n.files;
            counted = n.disk;        // for the live display only
            if (n.flags & F_HARD) {
                w->links.Push ({(u64) st.st_ino, n.disk, n.bytes, n.name, (u32) st.st_nlink, 0, (u32) w->nodes.n});        // likewise
                counted /= st.st_nlink;
            }
            disk += counted;
            w->nodes.Push (n);
            w->names.Append (nm, n.len);
            w->names.Push (0);
        }
    }
    close (fd);
    if (bad) {
        t->nodes[dir].flags |= F_DENIED;
        __atomic_add_fetch (&s->errors, 1, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch (&s->dirs, 1, __ATOMIC_RELAXED);
    if (!w->nodes.n)
        return;

    // Publish the whole directory as one contiguous block.
    pthread_mutex_lock (&c->lock);
    base  = t->n;
    nbase = t->names_n;
    if (c->full || base + w->nodes.n > NODE_CAP || nbase + w->names.n > NAME_CAP) {
        c->full = true;
        pthread_mutex_unlock (&c->lock);
        return;
    }
    t->n += (u32) w->nodes.n;
    t->names_n += w->names.n;
    pthread_mutex_unlock (&c->lock);

    for (i = 0; i < w->nodes.n; i++) {
        w->nodes[i].name += (u32) nbase;
        if (w->nodes[i].kind == K_DIR && !(w->nodes[i].flags & F_MOUNT))
            w->dirs.Push ((u32) (base + i));
    }
    memcpy ((void *) (t->nodes + base), (void *) w->nodes.d, w->nodes.n * sizeof (Node));
    memcpy (t->names + nbase, w->names.d, w->names.n);
    t->nodes[dir].first = (u32) base;
    t->nodes[dir].count = (u32) w->nodes.n;
    __atomic_add_fetch (&s->files, files, __ATOMIC_RELAXED);
    __atomic_add_fetch (&s->disk, disk, __ATOMIC_RELAXED);
    for (i = 0; i < w->links.n; i++)
        w->links[i].node += (u32) base, w->links[i].name += (u32) nbase;
    if (w->dirs.n || w->links.n) {
        pthread_mutex_lock (&c->lock);
        c->links.Append (w->links.d, w->links.n);
        c->queue.Append (w->dirs.d, w->dirs.n);
        pthread_mutex_unlock (&c->lock);
        if (w->dirs.n == 1)
            pthread_cond_signal (&c->wake);
        else if (w->dirs.n)
            pthread_cond_broadcast (&c->wake);
    }
}

static void *
WorkerMain (void * arg)
{
    Worker w = {};
    Crew * c;
    u32    dir;

    w.c   = (Crew *) arg;
    w.buf = (char *) malloc (DENTS);
    if (!w.buf)
        Die ("out of memory");
    c = w.c;
    pthread_mutex_lock (&c->lock);
    for (;;) {
        if (__atomic_load_n (&c->s->cancel, __ATOMIC_RELAXED))
            c->queue.Clear ();
        if (c->queue.n) {
            dir = c->queue[--c->queue.n];
            c->busy++;
            pthread_mutex_unlock (&c->lock);
            ReadDir (&w, dir);
            pthread_mutex_lock (&c->lock);
            c->busy--;
        } else if (!c->busy) {
            break;
        } else {
            pthread_cond_wait (&c->wake, &c->lock);
        }
    }
    pthread_cond_broadcast (&c->wake);
    pthread_mutex_unlock (&c->lock);
    w.nodes.Release ();
    w.names.Release ();
    w.path.Release ();
    w.dirs.Release ();
    w.links.Release ();
    free (w.buf);
    return nullptr;
}

static void *
ScanMain (void * arg)
{
    Scan *    s = (Scan *) arg;
    Tree *    t = &s->tree;
    Crew      c = {};
    pthread_t th[16];
    int       want, got, i;
    u32       at;
    Node *    n, *p;
    u64       one = 1;

    c.s   = s;
    c.dev = t->dev;
    pthread_mutex_init (&c.lock, nullptr);
    pthread_cond_init (&c.wake, nullptr);
    c.queue.Push (0);

    want = (int) Clamp (sysconf (_SC_NPROCESSORS_ONLN), 4l, 16l);
    got  = 0;
    while (got < want && pthread_create (&th[got], nullptr, WorkerMain, &c) == 0)
        got++;
    if (!got)
        WorkerMain (&c);
    for (i = 0; i < got; i++)
        pthread_join (th[i], nullptr);
    c.queue.Release ();
    t->links = c.links;
    LinksSettleFresh (t);
    t->partial = c.full || __atomic_load_n (&s->cancel, __ATOMIC_RELAXED);

    __atomic_store_n (&s->state, SCAN_FINISHING, __ATOMIC_RELEASE);
    for (at = t->n; at-- > 0;) {
        n = &t->nodes[at];
        if (n->flags & F_DENIED)
            n->errs++;
        if (!at)
            break;
        p = &t->nodes[n->parent];
        p->disk += n->disk;
        p->bytes += n->bytes;
        p->files += n->files;
        p->errs += n->errs;
    }
    TreeSortAll (t, nullptr, 0);
    TreeSummary (t, &s->sum);
    s->ended_ns = NowNs ();
    __atomic_store_n (&s->state, SCAN_DONE, __ATOMIC_RELEASE);
    if (s->notify_fd >= 0) {
        if (write (s->notify_fd, &one, 8) < 0) {
        }        // counter full still wakes
    }
    return nullptr;
}

bool
ScanStart (Scan * s, const char * path, int notify_fd, char * err, size_t errn)
{
    char *         real = realpath (path, nullptr);
    int            fd   = real ? open (real, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    struct stat    st, up;
    Tree *         t;
    void *         a, *b;
    Node *         r;
    struct statvfs vf;
    int            prot = PROT_READ | PROT_WRITE, fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;

    if (fd < 0 || fstat (fd, &st) < 0) {
        snprintf (err, errn, "Cannot scan %s: %s", path, strerror (errno));
        if (fd >= 0)
            close (fd);
        free (real);
        return false;
    }
    ScanReset (s);
    t = &s->tree;
    a = mmap (nullptr, NODE_CAP * sizeof (Node), prot, fl, -1, 0);
    b = mmap (nullptr, NAME_CAP, prot, fl, -1, 0);
    if (a == MAP_FAILED || b == MAP_FAILED) {
        if (a != MAP_FAILED)
            munmap (a, NODE_CAP * sizeof (Node));
        if (b != MAP_FAILED)
            munmap (b, NAME_CAP);
        snprintf (err, errn, "Cannot reserve memory for the scan");
        close (fd);
        free (real);
        return false;
    }
    t->nodes    = (Node *) a;
    t->names    = (char *) b;
    t->root_len = (u32) strlen (real);
    memcpy (t->names, real, t->root_len + 1);
    t->names_n  = t->root_len + 1;
    t->n        = 1;
    r           = &t->nodes[0];
    r->parent   = NONE;
    r->kind     = K_DIR;
    r->cat      = CAT_OTHER;
    r->flags    = F_OPEN;
    r->disk     = (u64) st.st_blocks * 512;
    t->dev      = (u64) st.st_dev;
    t->ino      = (u64) st.st_ino;
    r->mtime    = ClampTime (st.st_mtime);
    t->is_mount = strcmp (real, "/") == 0 || (fstatat (fd, "..", &up, 0) == 0 && up.st_dev != st.st_dev);
    if (fstatvfs (fd, &vf) == 0) {
        t->fs_total = (u64) vf.f_blocks * vf.f_frsize;
        t->fs_free  = (u64) vf.f_bfree * vf.f_frsize;
        t->fs_avail = (u64) vf.f_bavail * vf.f_frsize;
    }
    close (fd);
    free (real);

    s->notify_fd  = notify_fd;
    s->started_ns = NowNs ();
    pthread_mutex_init (&s->current_lock, nullptr);
    s->state = SCAN_RUNNING;
    if (pthread_create (&s->thread, nullptr, ScanMain, s) != 0) {
        s->state = SCAN_IDLE;
        ScanReset (s);
        snprintf (err, errn, "Cannot start a thread");
        return false;
    }
    s->joinable = true;
    return true;
}

int
GetScanState (Scan * s)
{
    return __atomic_load_n (&s->state, __ATOMIC_ACQUIRE);
}
void
ScanStop (Scan * s)
{
    __atomic_store_n (&s->cancel, 1, __ATOMIC_RELAXED);
}

void
ScanWait (Scan * s)
{
    if (s->joinable)
        pthread_join (s->thread, nullptr);
    s->joinable = false;
}

void
ScanReset (Scan * s)
{
    bool by_length;

    ScanStop (s);
    ScanWait (s);
    if (s->tree.nodes)
        munmap (s->tree.nodes, NODE_CAP * sizeof (Node));
    if (s->tree.names)
        munmap (s->tree.names, NAME_CAP);
    s->tree.links.Release ();
    s->sum.exts.Release ();
    s->sum.skipped.Release ();
    by_length         = s->tree.by_length;        // a user preference; outlives the scan
    *s                = Scan{};
    s->tree.by_length = by_length;
}

// ---------------------------------------------------------------- order

// Largest first; equal sizes by name.
struct ByDisk {
    const char * names;

    bool
    Less (const Node & a, const Node & b) const
    {
        return a.disk != b.disk ? a.disk > b.disk : strcmp (names + a.name, names + b.name) < 0;
    }
};

struct ByLength {
    const char * names;

    bool
    Less (const Node & a, const Node & b) const
    {
        return a.bytes != b.bytes ? a.bytes > b.bytes : strcmp (names + a.name, names + b.name) < 0;
    }
};

struct ByTotal {
    bool by_length;

    bool
    Less (const ExtStat & a, const ExtStat & b) const
    {
        u64 x = by_length ? a.bytes : a.disk, y = by_length ? b.bytes : b.disk;

        return x != y ? x > y : strcmp (a.ext, b.ext) < 0;
    }
};

void
TreeSortBlock (Tree * t, u32 dir, u32 ** track, int ntrack)
{
    u32          first = t->nodes[dir].first, count = t->nodes[dir].count;
    u32          ids[9], v, i, j;
    int          k;
    const Node * n;

    if (count < 2)
        return;
    for (k = 0; k < ntrack; k++) {
        v      = *track[k];
        ids[k] = v != NONE && v >= first && v < first + count ? t->nodes[v].name : NONE;
    }
    if (t->by_length)
        Sort (t->nodes + first, count, ByLength{t->names});
    else
        Sort (t->nodes + first, count, ByDisk{t->names});
    for (i = first; i < first + count; i++) {
        n = &t->nodes[i];
        for (k = 0; k < ntrack; k++)
            if (ids[k] == n->name)
                *track[k] = i;
        for (j = 0; j < n->count; j++)
            t->nodes[n->first + j].parent = i;
    }
}

void
TreeSortAll (Tree * t, u32 ** track, int ntrack)
{
    Vec<u32>     todo = {};
    u32          d, i;
    const Node * n;

    todo.Push (0);
    while (todo.n) {
        d = todo[--todo.n];
        t->nodes[d].flags &= (u8) ~F_STALE;
        TreeSortBlock (t, d, track, ntrack);
        n = &t->nodes[d];
        for (i = n->first; i < n->first + n->count; i++)
            if (t->nodes[i].count)
                todo.Push (i);
    }
    todo.Release ();
}

bool
TreeHasRoom (const Tree * t, u64 nodes, u64 names)
{
    return t->n + nodes <= NODE_CAP && t->names_n + names <= NAME_CAP;
}

// ---------------------------------------------------------------- summary

static u32
HashText (const char * text)
{
    u64 sum = 0xcbf29ce484222325ull;

    while (*text)
        sum = (sum ^ (u8) *text++) * 0x100000001b3ull;
    return (u32) (sum ^ sum >> 32);
}

void
TreeSummary (const Tree * t, Summary * out)
{
    Vec<ExtStat> ex = out->exts;
    Vec<u32>     sk = out->skipped;
    u32 *        map;
    u32          i, h, k, g;
    const Node * n;
    char         e[16];
    ExtStat      fresh;
    ExtStat *    st;
    u32          cap = 1024;

    ex.Clear ();
    sk.Clear ();
    *out = Summary{};
    map  = (u32 *) malloc (cap * sizeof (u32));
    if (!map)
        Die ("out of memory");
    memset (map, 0xff, cap * sizeof (u32));
    for (i = 0; i < t->n; i++) {
        n = &t->nodes[i];
        if (n->flags & F_GONE)
            continue;
        if ((n->flags & (F_DENIED | F_MOUNT)) && sk.n < 10000)
            sk.Push (i);
        if (n->kind == K_DIR) {
            out->dirs++;
            continue;
        }
        out->cat_disk[n->cat] += n->disk;
        out->cat_bytes[n->cat] += n->bytes;
        out->cat_files[n->cat]++;
        if (n->kind != K_FILE)
            continue;
        memset (e, 0, sizeof e);
        ExtOf (t->Name (i), n->len, e);
        h = HashText (e) & (cap - 1);
        while (map[h] != NONE && strcmp (ex[map[h]].ext, e) != 0)
            h = (h + 1) & (cap - 1);
        if (map[h] == NONE) {
            map[h] = (u32) ex.n;
            fresh  = {};
            memcpy (fresh.ext, e, sizeof fresh.ext);
            fresh.cat = n->cat;
            ex.Push (fresh);
        }
        st = &ex[map[h]];
        st->disk += n->disk;
        st->bytes += n->bytes;
        st->files++;
        if (ex.n * 2 > cap) {
            cap *= 2;
            free (map);
            map = (u32 *) malloc (cap * sizeof (u32));
            if (!map)
                Die ("out of memory");
            memset (map, 0xff, cap * sizeof (u32));
            for (k = 0; k < ex.n; k++) {
                g = HashText (ex[k].ext) & (cap - 1);
                while (map[g] != NONE)
                    g = (g + 1) & (cap - 1);
                map[g] = k;
            }
        }
    }
    free (map);
    Sort (ex.d, ex.n, ByTotal{t->by_length});
    out->exts    = ex;
    out->skipped = sk;
}
