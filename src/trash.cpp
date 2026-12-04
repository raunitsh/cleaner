#include "trash.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// path is dir itself or lies below it. "/" contains everything.
static bool
under (const char * path, const char * dir)
{
    size_t n = strlen (dir);
    while (n > 1 && dir[n - 1] == '/')
        n--;
    if (n == 1 && dir[0] == '/')
        return path[0] == '/';
    return !strncmp (path, dir, n) && (path[n] == 0 || path[n] == '/');
}

static bool
get_home (char out[PATH_MAX])
{
    const char * h = getenv ("HOME");
    return h && h[0] == '/' && realpath (h, out) && strcmp (out, "/") != 0;
}

static bool
home_trash (char out[PATH_MAX])
{
    const char *x = getenv ("XDG_DATA_HOME"), *h = getenv ("HOME");
    char        base[PATH_MAX];
    int         n;
    char        real[PATH_MAX];        // paths from a scan are resolved, so compare resolved

    if (x && x[0] == '/')
        n = snprintf (base, sizeof base, "%s", x);
    else if (h && h[0] == '/')
        n = snprintf (base, sizeof base, "%s/.local/share", h);
    else
        return false;
    if (n >= (int) sizeof base)
        return false;
    return snprintf (out, PATH_MAX, "%s/Trash", realpath (base, real) ? real : base) < PATH_MAX;
}

// Length of "<trash>" if path is an item inside "<trash>/files/", else 0.
static size_t
trash_of (const char * path)
{
    char home[PATH_MAX];
    auto inside = [&] (size_t n) {
        return !strncmp (path + n, "/files/", 7) && path[n + 7] ? n : 0;
    };
    const char * p;
    size_t       n;

    if (home_trash (home) && under (path, home))
        return inside (strlen (home));
    // On other drives: <top>/.Trash-<uid>/files and <top>/.Trash/<uid>/files
    for (p = path; (p = strstr (p, "/.Trash")); p++) {
        n = (size_t) (p - path) + 7;
        if (path[n] == '-')
            return inside (n + strcspn (path + n, "/"));
        if (path[n] == '/')
            return inside (n + 1 + strcspn (path + n + 1, "/"));
    }
    return 0;
}

void
mount_unescape (char * s)
{        // \040 and friends in /proc/self/mounts
    char * o = s;
    for (; *s; s++) {
        if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3' && s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
            *o++ = (char) ((s[1] - '0') << 6 | (s[2] - '0') << 3 | (s[3] - '0'));
            s += 3;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

// The tree knows mounts of other drives. A folder of the same drive mounted a
// second time looks like any other folder, so ask the system as well.
static bool
mount_below (const Tree * t, u32 node, const char * path)
{
    bool         mounted = false;
    FILE *       f;
    char *       save, *mnt;
    const Node * n;
    u32          i;
    char *       line  = nullptr;
    size_t       cap   = 0;
    Vec<u32>     todo  = {};
    bool         found = false;

    if ((f = fopen ("/proc/self/mounts", "re"))) {
        while (!mounted && getline (&line, &cap, f) > 0) {
            mnt = strtok_r (line, " ", &save) ? strtok_r (nullptr, " ", &save) : nullptr;
            if (!mnt)
                continue;
            mount_unescape (mnt);
            mounted = under (mnt, path);
        }
        free (line);
        fclose (f);
    }
    if (mounted)
        return true;
    todo.push (node);
    while (todo.n && !found) {
        n = &t->nodes[todo[--todo.n]];
        for (i = n->first; i < n->first + n->count && !found; i++) {
            found = t->nodes[i].flags & F_MOUNT;
            if (t->nodes[i].count)
                todo.push (i);
        }
    }
    todo.release ();
    return found;
}

static const char *
refusal (const Tree * t, u32 node, const char * path, bool permanent)
{
    char        home[PATH_MAX], trash[PATH_MAX];
    bool        have_home, have_trash, trashed;
    const char *p, *const *s;
    static const char * const system[] = {"/usr", "/etc", "/boot", "/efi", "/bin", "/sbin", "/lib", "/lib32", "/lib64", "/var", "/proc",
                                          "/sys", "/dev", "/run", "/opt", "/srv", "/root", "/nix", "/snap", "/lost+found"};

    if (geteuid () == 0)
        return "Removing things is turned off when running as root.";
    if (node == 0)
        return "This is the folder that was scanned.";
    if (t->nodes[node].flags & F_MOUNT)
        return "Another drive is mounted here.";
    if (!strchr (path + 1, '/'))
        return "Top-level folders are protected.";
    have_home = get_home (home);
    if (have_home && under (home, path))
        return "This contains your home folder.";
    have_trash = home_trash (trash);
    if (have_trash) {
        if (under (trash, path))
            return "This contains the trash itself.";
    }
    trashed = have_trash && under (path, trash);
    for (p = path; (p = strstr (p, "/.Trash")); p++)
        trashed |= !p[7] || p[7] == '/' || p[7] == '-';
    if (trashed && !permanent)
        return "This is already in the trash.";
    if (trashed && !trash_of (path))
        return "This belongs to the trash itself. Delete the items in its \"files\" folder instead.";
    if (mount_below (t, node, path))
        return "Something is mounted inside this folder. Unmount it first.";
    if (have_home && under (path, home))
        return nullptr;
    if (under (path, "/run/media"))
        return nullptr;
    for (s = system; s < array_end (system); s++)
        if (under (path, *s))
            return "This belongs to the system. Use your package manager instead.";
    return nullptr;
}

const char *
removal_refusal (const Tree * t, u32 node, bool permanent)
{
    Vec<char>    p = {};
    const char * r;

    tree_path (t, node, &p);
    r = refusal (t, node, p.d, permanent);
    p.release ();
    return r;
}

static bool
make_dirs (const char * path)
{
    char   p[PATH_MAX];
    char * s;

    snprintf (p, sizeof p, "%s", path);
    for (s = p + 1; *s; s++) {
        if (*s != '/')
            continue;
        *s = 0;
        if (mkdir (p, 0700) < 0 && errno != EEXIST)
            return false;
        *s = '/';
    }
    return mkdir (p, 0700) == 0 || errno == EEXIST;
}

// A trash directory we may use: a real directory that belongs to us.
static int
open_own_dir (const char * path)
{
    int         fd = open (path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat (fd, &st) < 0 || st.st_uid != geteuid ())) {
        close (fd);
        errno = EPERM;
        return -1;
    }
    return fd;
}

static void
percent (Vec<char> * out, const char * s)
{
    static const char hex[] = "0123456789ABCDEF";
    u8                c;

    for (; *s; s++) {
        c = (u8) *s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr ("/-_.~", c)) {
            out->push ((char) c);
        } else {
            out->push ('%');
            out->push (hex[c >> 4]);
            out->push (hex[c & 15]);
        }
    }
}

bool
trash_move (const Tree * t, u32 node, const Ident & seen, TrashedTo * to, char * err, size_t errn)
{
    Vec<char> path = {}, info = {};
    char      top[PATH_MAX], dir[PATH_MAX];
    int       pfd = -1, tfd = -1, ffd = -1, ifd = -1;
    bool      ok   = false;
    auto      fail = [&] (const char * what) {
        snprintf (err, errn, "%s: %s", what, strerror (errno));
    };
    const char * name = t->name (node);
    const Node   n    = t->nodes[node];
    char         real[PATH_MAX];        // as a scan would see it
    const char * why, *rel, *base_dir;
    struct stat  st, ts, x;
    bool         home, wrote;
    size_t       cut, base;
    char         up[PATH_MAX], when[32], as[NAME_MAX + 1], ti[NAME_MAX + 1];
    char *       s;
    time_t       now;
    struct tm    tm;
    int          i, f, r, e, fds[4];
    const int *  fd;

    tree_path (t, node, &path);
    do {
        if ((why = refusal (t, node, path.d, false))) {
            snprintf (err, errn, "%s", why);
            break;
        }
        pfd = tree_open_parent (t, node);
        if (pfd < 0 || fstatat (pfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            fail ("Cannot find it any more");
            break;
        }
        if (!ident_same (ident_of (&st), seen)) {
            snprintf (err, errn, "It changed just now. Close this and try again.");
            break;
        }
        // The home trash if it is on the same filesystem, otherwise one at the
        // top of the filesystem the item lives on.
        rel  = path.d;
        home = home_trash (dir) && make_dirs (dir) && stat (dir, &ts) == 0 && ts.st_dev == st.st_dev;
        if (!home) {
            if (path.n > sizeof top) {
                snprintf (err, errn, "The path is too long.");
                break;
            }
            memcpy (top, path.d, path.n);
            cut = path.n - 1;
            for (;;) {        // shorten top while its parent is on the same filesystem
                memcpy (up, top, cut + 1);
                s = strrchr (up, '/');
                if (!s)
                    break;
                if (s == up)
                    s++;
                *s = 0;
                if (stat (up, &ts) < 0 || ts.st_dev != st.st_dev)
                    break;
                cut = strlen (up);
                memcpy (top, up, cut + 1);
                if (cut == 1)
                    break;
            }
            rel = path.d + cut + (cut > 1);
            if (snprintf (dir, sizeof dir, "%s/.Trash-%u", cut == 1 ? "" : top, geteuid ()) >= (int) sizeof dir) {
                snprintf (err, errn, "The path is too long.");
                break;
            }
            if (mkdir (dir, 0700) < 0 && errno != EEXIST) {
                fail ("This drive has no trash, and one cannot be created");
                break;
            }
        }
        tfd = open_own_dir (dir);
        if (tfd < 0) {
            fail ("Cannot use the trash folder");
            break;
        }
        mkdirat (tfd, "files", 0700);
        mkdirat (tfd, "info", 0700);
        ffd = openat (tfd, "files", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ifd = openat (tfd, "info", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (ffd < 0 || ifd < 0) {
            fail ("Cannot use the trash folder");
            break;
        }
        now = time (nullptr);
        localtime_r (&now, &tm);
        strftime (when, sizeof when, "%Y-%m-%dT%H:%M:%S", &tm);
        info.append ("[Trash Info]\nPath=", 18);
        percent (&info, rel);
        info.append ("\nDeletionDate=", 14);
        info.append (when, strlen (when));
        info.push ('\n');

        base = min ((size_t) n.len, (size_t) 225);
        while (base < n.len && base && ((u8) name[base] & 0xc0) == 0x80)
            base--;        // keep characters whole
        for (i = 1; i < 10000 && !ok; i++) {
            if (i == 1)
                snprintf (as, sizeof as, "%.*s", (int) base, name);
            else
                snprintf (as, sizeof as, "%.*s.%d", (int) base, name, i);
            snprintf (ti, sizeof ti, "%.*s.trashinfo", 240, as);
            f = openat (ifd, ti, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (f < 0 && errno == EEXIST)
                continue;
            if (f < 0) {
                fail ("Cannot write to the trash");
                break;
            }
            wrote = write (f, info.d, info.n) == (ssize_t) info.n;
            wrote = close (f) == 0 && wrote;
            if (!wrote) {
                fail ("Cannot write to the trash");
                unlinkat (ifd, ti, 0);
                break;
            }
            r = renameat2 (pfd, name, ffd, as, RENAME_NOREPLACE);
            if (r < 0 && (errno == EINVAL || errno == ENOSYS)) {        // filesystem lacks NOREPLACE
                if (fstatat (ffd, as, &x, AT_SYMLINK_NOFOLLOW) == 0)
                    errno = EEXIST;
                else
                    r = renameat (pfd, name, ffd, as);
            }
            if (r == 0) {
                ok       = true;
                base_dir = realpath (dir, real) ? real : dir;
                to->file.clear ();
                to->info.clear ();
                to->file.append (base_dir, strlen (base_dir));
                to->info.append (base_dir, strlen (base_dir));
                to->file.append ("/files/", 7);
                to->info.append ("/info/", 6);
                to->file.append (as, strlen (as) + 1);
                to->info.append (ti, strlen (ti) + 1);
                break;
            }
            e = errno;
            unlinkat (ifd, ti, 0);
            errno = e;
            if (e == EEXIST || e == ENOTEMPTY)
                continue;
            fail ("Cannot move it to the trash");
            break;
        }
    } while (false);
    fds[0] = pfd;
    fds[1] = tfd;
    fds[2] = ffd;
    fds[3] = ifd;
    for (fd = fds; fd < array_end (fds); fd++)
        if (*fd >= 0)
            close (*fd);
    path.release ();
    info.release ();
    return ok;
}

// ---------------------------------------------------------------- deleting

static void
problem (Deletion * d, const char * name, int e)
{
    if (!d->failed++)
        snprintf (d->err, sizeof d->err, "%.120s: %s", name, e == EXDEV ? "something is mounted here" : strerror (e));
}

// Opens a directory entry without following a symlink or crossing a mount, bind
// mounts included.
static int
open_inside (int dir, const char * name, u64 dev)
{
    struct open_how how = {};
    int             fd;
    struct stat     st;

    how.flags   = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    how.resolve = RESOLVE_NO_XDEV | RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH;
    fd          = (int) syscall (SYS_openat2, dir, name, &how, sizeof how);
    if (fd < 0 && (errno == ENOSYS || errno == EPERM))
        fd = openat (dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0 && (fstat (fd, &st) < 0 || (u64) st.st_dev != dev)) {
        close (fd);
        errno = EXDEV;
        return -1;
    }
    return fd;
}

static bool remove_entry (int dir, const char * name, u8 type, u64 dev, Deletion * d);

// Empties an open directory and closes it. True if everything went.
static bool
remove_contents (int fd, u64 dev, Deletion * d)
{
    // Read the whole list first: deleting while reading may skip entries.
    Vec<char>         names = {};
    char *            buf   = (char *) malloc (65536);
    ssize_t           got, off;
    struct dirent64 * e;
    const char *      nm;
    size_t            i;
    bool              ok = true;

    if (!buf)
        die ("out of memory");
    for (;;) {
        got = getdents64 (fd, buf, 65536);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            problem (d, "folder", errno);
            ok = false;
        }
        if (got <= 0)
            break;
        for (off = 0; off < got;) {
            e = (struct dirent64 *) (buf + off);
            off += e->d_reclen;
            nm = e->d_name;
            if (nm[0] == '.' && (!nm[1] || (nm[1] == '.' && !nm[2])))
                continue;
            names.push ((char) e->d_type);
            names.append (nm, strlen (nm) + 1);
        }
    }
    free (buf);
    for (i = 0; i < names.n; i += strlen (names.d + i + 1) + 2)
        if (!remove_entry (fd, names.d + i + 1, (u8) names[i], dev, d))
            ok = false;
    names.release ();
    close (fd);
    return ok;
}

static bool
remove_entry (int dir, const char * name, u8 type, u64 dev, Deletion * d)
{
    struct stat st;
    int         fd;
    int         flag = 0, denied = 0;

    if (__atomic_load_n (&d->cancel, __ATOMIC_RELAXED))
        return false;
    if (type == DT_UNKNOWN) {
        if (fstatat (dir, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            if (errno == ENOENT)
                return true;
            return problem (d, name, errno), false;
        }
        type = S_ISDIR (st.st_mode) ? DT_DIR : DT_REG;
    }
    if (type == DT_DIR) {
        fd = open_inside (dir, name, dev);
        if (fd >= 0) {
            if (!remove_contents (fd, dev, d))
                return false;
        } else if (errno == EXDEV || errno == EMFILE || errno == ELOOP) {
            return problem (d, name, errno), false;
        } else {
            denied = errno;        // it can still go if it is empty
        }
        flag = AT_REMOVEDIR;
    }
    if (unlinkat (dir, name, flag) < 0 && errno != ENOENT)
        return problem (d, name, denied ? denied : errno), false;
    __atomic_add_fetch (&d->removed, 1, __ATOMIC_RELAXED);
    return true;
}

bool
delete_forever (const Tree * t, u32 node, const Ident & seen, Deletion * d)
{
    Vec<char>   path = {};
    const char *no, *name;
    int         pfd, fd;
    struct stat st, op;
    size_t      n;
    bool        ok = false;

    tree_path (t, node, &path);
    no   = refusal (t, node, path.d, true);
    name = t->name (node);
    pfd  = no ? -1 : tree_open_parent (t, node);
    if (no) {
        snprintf (d->err, sizeof d->err, "%s", no);
        d->failed++;
    } else if (pfd < 0 || fstatat (pfd, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        problem (d, name, errno);
    } else if (!ident_same (ident_of (&st), seen)) {
        snprintf (d->err, sizeof d->err, "It changed just now. Close this and try again.");
        d->failed++;
    } else if (S_ISDIR (st.st_mode)) {
        fd = open_inside (pfd, name, (u64) st.st_dev);
        if (fd >= 0 && (fstat (fd, &op) < 0 || op.st_ino != st.st_ino)) {        // swapped in between
            close (fd);
            fd    = -1;
            errno = ESTALE;
        }
        if (fd < 0 && errno != EACCES)
            problem (d, name, errno);
        else if (fd < 0 || remove_contents (fd, (u64) st.st_dev, d)) {
            ok = unlinkat (pfd, name, AT_REMOVEDIR) == 0 || errno == ENOENT;
            if (!ok)
                problem (d, name, errno);
        }
    } else {
        ok = unlinkat (pfd, name, 0) == 0 || errno == ENOENT;
        if (!ok)
            problem (d, name, errno);
    }
    if (ok) {
        __atomic_add_fetch (&d->removed, 1, __ATOMIC_RELAXED);
        // A trashed item has a record beside it that would now be an orphan.
        n = trash_of (path.d);
        if (n && !strchr (path.d + n + 7, '/')) {
            d->info.append (path.d, n);
            d->info.append ("/info/", 6);
            d->info.append (path.d + n + 7, strlen (path.d + n + 7));
            d->info.append (".trashinfo", 11);
            if (unlink (d->info.d) < 0 && errno != ENOENT)
                problem (d, "trash record", errno);
        }
    }
    if (pfd >= 0)
        close (pfd);
    path.release ();
    return ok;
}
