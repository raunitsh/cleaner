// The whole interface, drawn and handled in one pass over the window: every
// widget draws itself and checks the input of the current pass on the spot.
#include "ui.h"
#include "scan.h"
#include "trash.h"
#include "treemap.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

extern char ** environ;

// ---------------------------------------------------------------- look

static const u32 C_BG = 0x131312, C_PANEL = 0x1a1a19, C_RAISED = 0x2a2a28, C_HOVER = 0x242422, C_LINE = 0x33332f, C_INK = 0xf0efec,
                 C_INK2 = 0xc3c2b7, C_MUTED = 0x93928a, C_ACCENT = 0x3987e5, C_SELECT = 0x1f3c5f, C_DANGER = 0xd03b3b,
                 C_WARN = 0xfab219, C_FOLDER = 0x4a4a46;
// Seven hues in an order that stays apart for colour-blind readers, plus grey
// for everything else. Tiles also carry labels and a tooltip.
static const u32 cat_color[CAT_COUNT] = {0x3987e5, 0xd95926, 0x199e70, 0xc98500, 0xd55181, 0x0ca30c, 0x9085e9, 0x75746d};

// ---------------------------------------------------------------- state

enum View : u8 { V_DRIVES,
                 V_SCANNING,
                 V_MAIN };
enum Focus : u8 { FOCUS_TREE,
                  FOCUS_PATH,
                  FOCUS_SEARCH };
enum Drag : u8 { DRAG_NONE,
                 DRAG_SPLIT_X,
                 DRAG_SPLIT_Y,
                 DRAG_TREE,
                 DRAG_LIST,
                 DRAG_EXT };
enum Tab : u8 { TAB_FILES,
                TAB_TYPES,
                TAB_SKIPPED };
enum JobKind : u8 { JOB_NONE,
                    JOB_RESORT,
                    JOB_REFRESH,
                    JOB_CHECK,
                    JOB_TRASH,
                    JOB_DELETE };
enum MenuKind : u8 { MENU_NONE,
                     MENU_NODE,
                     MENU_SIZE,
                     MENU_AGE,
                     MENU_CAT };

struct Edit {
    char s[4096];
    u32  n, cur;
    bool all;        // everything selected
};

struct Row {
    u32 node;
    u32 depth;
};

struct Drive {
    char mount[256], dev[128], type[32];
    u64  total, used, avail;
};

struct Input {
    int   mx, my;
    bool  inside;
    u8    down, up;        // button that changed in this pass
    bool  dbl, held;
    float wheel;
};

struct Ui {
    Canvas   cv;
    float    scale;
    Window * win;
    int      notify_fd;
    bool     dirty;
    Cursor   cursor;

    Input in;
    int   press_x, press_y;
    u8    press_button;
    bool  press_modal;        // pressed while a menu or dialog was open
    u64   last_down;
    int   last_x, last_y;
    Drag  drag;
    float drag_off;
    bool  on_top;        // drawing a menu or dialog, which alone receives input

    View       view;
    Focus      focus;
    Edit       path, search;
    char       error[640];
    Vec<Drive> drives;

    Scan      scan;
    Vec<char> tmp;

    u32      sel, zoom;
    Vec<Row> rows;
    bool     rows_stale, reveal;
    float    tree_y;

    Vec<Tile> tiles;
    Canvas    map;
    bool      map_stale;
    u32       map_zoom;

    Tab      tab;
    float    split_x, split_y;
    bool     folded;        // bottom panel shows only its tabs; split_y keeps its height
    Vec<u32> found;
    u32      job_at;
    bool     searching;
    int      f_size, f_age, f_cat;        // f_cat: 0 = all, else category + 1
    float    list_y, ext_y;

    MenuKind menu;
    int      menu_x, menu_y;
    u32      menu_node;
    bool     confirm;
    u32      confirm_node;
    char     confirm_err[512];
    bool     permanent;            // the question is about deleting, not the trash
    Ident    confirm_id;           // the item as it was when the numbers were read
    u64      confirm_frees;        // space that going ahead gives back

    char toast[704];
    u64  toast_until;

    JobKind    job;
    u32        job_node;
    int        job_done;        // atomic
    pthread_t  job_thread;
    RefreshJob refresh;
    Deletion   del;
    char       job_msg[704];        // shown when the job is done
    bool       job_asks;            // open the question when the job is done

    char tip[96];        // one-line hint beside the pointer, set during a pass
};

static const u32          FOUND_MAX    = 2000;
static const u64          size_steps[] = {0, 1ull << 20, 10ull << 20, 100ull << 20, 1ull << 30};
static const char * const size_names[] = {"Any size", "Over 1 MiB", "Over 10 MiB", "Over 100 MiB", "Over 1 GiB"};
static const int          age_steps[]  = {0, 30, 182, 365, 730};
static const char * const age_names[]  = {"Any age", "Older than a month", "Older than 6 months", "Older than a year", "Older than 2 years"};

static int
sc (const Ui * ui, float v)
{
    return (int) (v * ui->scale + 0.5f);
}
static int
font (const Ui * ui)
{
    return max (9, sc (ui, 13));
}
static int
small (const Ui * ui)
{
    return max (8, sc (ui, 11.5f));
}
static Tree *
tr (Ui * ui)
{
    return &ui->scan.tree;
}

static void
toast (Ui * ui, const char * msg)
{
    snprintf (ui->toast, sizeof ui->toast, "%s", msg);
    ui->toast_until = now_ns () + 5000000000ull;
    ui->dirty       = true;
}

static const char *
node_path (Ui * ui, u32 i)
{
    tree_path (tr (ui), i, &ui->tmp);
    return ui->tmp.d;
}

static const char *
fmt_age (u32 mtime, char buf[32])
{
    i64 d = ((i64) time (nullptr) - (i64) mtime) / 86400;
    if (d < 0)
        return "in the future";
    if (d == 0)
        return "today";
    if (d < 60)
        snprintf (buf, 32, "%lld day%s ago", (long long) d, d == 1 ? "" : "s");
    else if (d < 730)
        snprintf (buf, 32, "%lld months ago", (long long) (d / 30));
    else
        snprintf (buf, 32, "%lld years ago", (long long) (d / 365));
    return buf;
}

static void
triangle (Canvas * c, float x0, float y0, float x1, float y1, float x2, float y2, u32 rgb)
{
    const float p[3][2] = {{x0, y0}, {x1, y1}, {x2, y2}};

    poly (c, p, 3, rgb);
}

// ---------------------------------------------------------------- input helpers

static bool
modal (const Ui * ui)
{
    return ui->menu != MENU_NONE || ui->confirm;
}
static bool
over (const Ui * ui, Rect r)
{
    return ui->in.inside && ui->drag == DRAG_NONE && modal (ui) == ui->on_top && intersect (r, ui->cv.clip).has (ui->in.mx, ui->in.my);
}
static bool
pressed (const Ui * ui, Rect r, u8 button = 1)
{
    return ui->in.down == button && over (ui, r);
}
// Pressed and released over the same widget.
static bool
clicked (const Ui * ui, Rect r, u8 button = 1)
{
    return ui->in.up == button && over (ui, r) && ui->press_button == button && ui->press_modal == ui->on_top &&
           r.has (ui->press_x, ui->press_y);
}

static bool
button (Ui * ui, Rect r, const char * label, bool enabled = true, u32 bg = C_RAISED, bool on = false)
{
    bool hot = enabled && over (ui, r);
    u32  c;

    if (hot)
        ui->cursor = CUR_HAND;
    c = on ? C_SELECT : bg;
    round_rect (&ui->cv, r, sc (ui, 5), hot ? mix (c, 0xffffff, 22) : c);
    text_in (&ui->cv, r.inset (sc (ui, 4)), label, font (ui), enabled ? (bg == C_RAISED ? C_INK : 0xffffff) : C_MUTED, CENTER);
    return enabled && clicked (ui, r);
}

static int
label_w (Ui * ui, const char * s)
{
    return text_width (s, strlen (s), font (ui));
}

static void
edit_set (Edit * e, const char * s)
{
    e->n = (u32) min (strlen (s), sizeof e->s - 1);
    memcpy (e->s, s, e->n);
    e->s[e->n] = 0;
    e->cur     = e->n;
    e->all     = false;
}
static void
edit_cut (Edit * e, u32 from, u32 to)
{
    memmove (e->s + from, e->s + to, e->n - to + 1);
    e->n -= to - from;
    e->cur = from;
}
static u32
edit_prev (const Edit * e, u32 i)
{
    if (i)
        i--;
    while (i && ((u8) e->s[i] & 0xc0) == 0x80)
        i--;
    return i;
}
static u32
edit_next (const Edit * e, u32 i)
{
    if (i < e->n)
        i++;
    while (i < e->n && ((u8) e->s[i] & 0xc0) == 0x80)
        i++;
    return i;
}
// True if the text changed.
static bool
edit_key (Edit * e, const Event & k)
{
    bool ctrl = k.mods & MOD_CTRL;
    char b[4];
    u32  c, n, was, at, from;

    if (ctrl && lower ((char) k.key) == 'a' && k.key < 128)
        return e->all = e->n > 0, false;
    if (k.text) {
        c = k.text;
        if (c < 0x80)
            b[0] = (char) c, n = 1;
        else if (c < 0x800)
            b[0] = (char) (0xc0 | c >> 6), b[1] = (char) (0x80 | (c & 63)), n = 2;
        else if (c < 0x10000)
            b[0] = (char) (0xe0 | c >> 12), b[1] = (char) (0x80 | (c >> 6 & 63)), b[2] = (char) (0x80 | (c & 63)), n = 3;
        else
            b[0] = (char) (0xf0 | (c >> 18 & 7)), b[1] = (char) (0x80 | (c >> 12 & 63)), b[2] = (char) (0x80 | (c >> 6 & 63)), b[3] = (char) (0x80 | (c & 63)), n = 4;
        if (e->all)
            edit_cut (e, 0, e->n);
        e->all = false;
        if (e->n + n >= sizeof e->s)
            return false;
        memmove (e->s + e->cur + n, e->s + e->cur, e->n - e->cur + 1);
        memcpy (e->s + e->cur, b, n);
        e->n += n;
        e->cur += n;
        return true;
    }
    was = e->n;
    if (k.key == KEY_BACKSPACE || k.key == KEY_DELETE) {
        if (e->all)
            edit_cut (e, 0, e->n);
        else if (k.key == KEY_DELETE) {
            at = e->cur;
            edit_cut (e, at, edit_next (e, at));
        } else {
            from = edit_prev (e, e->cur);
            if (ctrl)        // back over one word or path component
                while (from && e->s[from - 1] != ' ' && e->s[from - 1] != '/')
                    from--;
            edit_cut (e, from, e->cur);
        }
        e->all = false;
        return e->n != was;
    }
    if (k.key == KEY_LEFT)
        e->cur = e->all ? 0 : edit_prev (e, e->cur);
    else if (k.key == KEY_RIGHT)
        e->cur = e->all ? e->n : edit_next (e, e->cur);
    else if (k.key == KEY_HOME)
        e->cur = 0;
    else if (k.key == KEY_END)
        e->cur = e->n;
    else
        return false;
    e->all = false;
    return false;
}

static void
text_field (Ui * ui, Rect r, Edit * e, Focus f, const char * hint)
{
    Canvas *    c     = &ui->cv;
    bool        focus = ui->focus == f && !modal (ui);
    int         size = font (ui), pad = sc (ui, 8);
    Rect        in, old;
    int         caret, shift, a, b, base;
    bool        first;
    u32         nx;
    TextMetrics m;

    round_rect (c, r, sc (ui, 5), focus ? C_ACCENT : C_LINE);
    round_rect (c, r.inset (max (1, sc (ui, 1))), sc (ui, 4), C_BG);
    in = {r.x + pad, r.y, r.w - 2 * pad, r.h};
    if (over (ui, r))
        ui->cursor = CUR_TEXT;
    caret = text_width (e->s, e->cur, size);
    shift = focus ? max (0, caret - in.w + 2) : 0;
    if (pressed (ui, r)) {
        first     = ui->focus != f;
        ui->focus = f;
        e->all    = (first || ui->in.dbl) && e->n;
        e->cur    = e->n;
        if (!e->all) {
            e->cur = 0;
            while (e->cur < e->n) {
                nx = edit_next (e, e->cur);
                a  = text_width (e->s, e->cur, size);
                b  = text_width (e->s, nx, size);
                if (in.x - shift + (a + b) / 2 > ui->in.mx)
                    break;
                e->cur = nx;
            }
        }
    }
    if (!e->n)
        text_in (c, in, hint, size, C_MUTED);
    if (!focus) {
        if (e->n)
            text_in (c, in, e->s, size, C_INK, LEFT, f == FOCUS_PATH);
        return;
    }
    old     = c->clip;
    c->clip = intersect (old, in);
    m       = text_metrics (size);
    base    = r.y + (r.h + m.ascent - m.descent) / 2;
    if (e->all)
        fill (c, {in.x - shift, base - m.ascent, text_width (e->s, e->n, size), m.ascent + m.descent}, 0x2c5687);
    text_at (c, in.x - shift, base, e->s, e->n, size, C_INK);
    if (!e->all)
        fill (c, {in.x - shift + caret, base - m.ascent, max (1, sc (ui, 1)), m.ascent + m.descent}, C_INK);
    c->clip = old;
}

// Wheel, scrollbar and clamping for a list. Returns the first visible pixel.
static int
scroller (Ui * ui, Rect r, float * y, float content, Drag id)
{
    float most = max (0.f, content - (float) r.h);
    int   w;
    Rect  track;
    float len, room, at, my;
    bool  hot;

    if (over (ui, r) && ui->in.wheel != 0) {
        *y += ui->in.wheel * ui->scale;
        ui->in.wheel = 0;
    }
    if (most > 0) {
        w     = sc (ui, 9);
        track = {r.x + r.w - w, r.y, w, r.h};
        len   = max ((float) sc (ui, 28), (float) r.h * (float) r.h / content);
        room  = (float) r.h - len;
        at    = clamp (*y, 0.f, most) / most * room;
        if (pressed (ui, track)) {
            my           = (float) (ui->in.my - r.y);
            ui->drag     = id;
            ui->drag_off = my >= at && my < at + len ? my - at : len / 2;
        }
        if (ui->drag == id)
            *y = ((float) (ui->in.my - r.y) - ui->drag_off) / max (room, 1.f) * most;
        *y  = clamp (*y, 0.f, most);
        at  = *y / most * room;
        hot = ui->drag == id || over (ui, track);
        round_rect (&ui->cv, {track.x + sc (ui, 2), r.y + (int) at, w - sc (ui, 3), (int) len}, sc (ui, 3), hot ? C_MUTED : 0x55554f);
    }
    *y = clamp (*y, 0.f, most);
    return (int) *y;
}

// ---------------------------------------------------------------- drives

static void
load_drives (Ui * ui)
{
    FILE *         f;
    char *         save, *dev, *mnt, *type;
    struct statvfs v;
    bool           dup;
    size_t         i;
    Drive          d;
    char *         line = nullptr;
    size_t         cap  = 0;

    ui->drives.clear ();
    f = fopen ("/proc/self/mounts", "re");
    if (!f)
        return;
    while (getline (&line, &cap, f) > 0) {
        dev  = strtok_r (line, " ", &save);
        mnt  = strtok_r (nullptr, " ", &save);
        type = strtok_r (nullptr, " ", &save);
        if (!type || (strncmp (dev, "/dev/", 5) != 0 && strcmp (type, "zfs") != 0) || !strncmp (dev, "/dev/loop", 9))
            continue;
        mount_unescape (mnt);
        if (statvfs (mnt, &v) < 0 || !v.f_blocks)
            continue;
        dup = false;        // subvolumes and bind mounts show the same drive again
        for (i = 0; i < ui->drives.n; i++)
            dup |= !strcmp (ui->drives[i].dev, dev);
        if (dup)
            continue;
        d = {};
        snprintf (d.mount, sizeof d.mount, "%s", mnt);
        snprintf (d.dev, sizeof d.dev, "%s", dev);
        snprintf (d.type, sizeof d.type, "%s", type);
        d.total = (u64) v.f_blocks * v.f_frsize;
        d.used  = (u64) (v.f_blocks - v.f_bfree) * v.f_frsize;
        d.avail = (u64) v.f_bavail * v.f_frsize;
        ui->drives.push (d);
    }
    free (line);
    fclose (f);
}

static void
show_drives (Ui * ui)
{
    scan_reset (&ui->scan);
    ui->view = V_DRIVES;
    ui->sel = ui->zoom = 0;
    ui->rows.clear ();
    ui->tiles.clear ();
    ui->found.clear ();
    ui->searching = false;
    load_drives (ui);
    ui->focus = FOCUS_PATH;
    ui->dirty = true;
}

// ---------------------------------------------------------------- actions

void
ui_scan (Ui * ui, const char * path)
{
    char         buf[PATH_MAX];
    const char * h;

    if (ui->job)
        return;        // it is using the tree
    h = getenv ("HOME");
    if (path[0] == '~' && (path[1] == '/' || !path[1]) && h) {
        snprintf (buf, sizeof buf, "%s%s", h, path + 1);
        path = buf;
    } else if (path != buf) {
        snprintf (buf, sizeof buf, "%s", path);        // may point into the tree being freed
        path = buf;
    }
    ui->dirty = true;
    if (!path[0])
        return;
    ui->error[0] = 0;
    if (!scan_start (&ui->scan, path, ui->notify_fd, ui->error, sizeof ui->error)) {
        if (ui->view == V_MAIN && tr (ui)->nodes)
            toast (ui, ui->error), ui->error[0] = 0;
        else if (ui->view != V_DRIVES)
            show_drives (ui);
        return;
    }
    ui->view  = V_SCANNING;
    ui->focus = FOCUS_TREE;
    edit_set (&ui->path, tr (ui)->names);
    ui->sel = ui->zoom = 0;
    ui->tree_y = ui->list_y = ui->ext_y = 0;
    ui->rows.clear ();
    ui->tiles.clear ();
    ui->found.clear ();
    ui->searching = false;
}

static void
start_search (Ui * ui)
{
    ui->job_at    = 0;
    ui->searching = true;
    ui->found.clear ();
    ui->list_y = 0;
    ui->dirty  = true;
}

static void
tree_changed (Ui * ui)
{
    float keep;

    ui->rows_stale = ui->map_stale = true;
    keep                           = ui->list_y;
    start_search (ui);
    ui->list_y = keep;
}

static void
select_node (Ui * ui, u32 i)
{
    Tree * t = tr (ui);
    u32    p;

    ui->sel = i;
    for (p = i; p != 0;) {
        p = t->nodes[p].parent;
        if (!(t->nodes[p].flags & F_OPEN))
            t->nodes[p].flags |= F_OPEN, ui->rows_stale = true;
    }
    if (!tree_is_inside (t, i, ui->zoom)) {
        ui->zoom      = t->nodes[i].kind == K_DIR && t->nodes[i].count ? i : t->nodes[i].parent;
        ui->map_stale = true;
    }
    ui->reveal = true;
    ui->dirty  = true;
}

static void
zoom_to (Ui * ui, u32 i)
{
    Tree * t = tr (ui);
    while (i != 0 && (t->nodes[i].kind != K_DIR || !t->nodes[i].count))
        i = t->nodes[i].parent;
    ui->zoom      = i;
    ui->map_stale = true;
    select_node (ui, tree_is_inside (t, ui->sel, i) ? ui->sel : i);
}

static void
job_delete (Ui * ui, u32 ** track, int ntrack)
{
    Tree *     t = tr (ui);
    char       b1[32], b2[32], name[256];
    bool       all;
    RefreshJob again = {};

    snprintf (name, sizeof name, "%s", t->name (ui->job_node));
    all = delete_forever (t, ui->job_node, ui->confirm_id, &ui->del);
    if (all)
        tree_remove (t, ui->job_node, track, ntrack);
    else if (ui->del.removed) {        // something is left: find out what
        tree_refresh (t, ui->job_node, &again, track, ntrack);
    }
    if (ui->del.info.n)
        tree_note (t, ui->del.info.d, track, ntrack);
    tree_refresh_space (t);
    if (ui->del.failed) {
        snprintf (ui->job_msg, sizeof ui->job_msg, "Deleted %s item%s, but not everything. %.250s", fmt_count (ui->del.removed, b1), ui->del.removed == 1 ? "" : "s", ui->del.err);
        if (!ui->del.removed)
            snprintf (ui->job_msg, sizeof ui->job_msg, "Nothing was deleted. %.250s", ui->del.err);
    } else if (!all) {
        snprintf (ui->job_msg, sizeof ui->job_msg, "Stopped. %s item%s had already been deleted.", fmt_count (ui->del.removed, b1), ui->del.removed == 1 ? "" : "s");
    } else {
        snprintf (ui->job_msg, sizeof ui->job_msg, "Deleted \"%.200s\". The drive now has %s free.", name, fmt_size (t->fs_avail, b2));
    }
}

static void
job_trash (Ui * ui, u32 ** track, int ntrack)
{
    Tree *    t = tr (ui);
    char      b[32], name[256];
    TrashedTo to = {};

    snprintf (name, sizeof name, "%s", t->name (ui->job_node));
    if (trash_move (t, ui->job_node, ui->confirm_id, &to, ui->confirm_err, sizeof ui->confirm_err)) {
        tree_move (t, ui->job_node, to.file.d, track, ntrack);
        tree_note (t, to.info.d, track, ntrack);
        snprintf (ui->job_msg, sizeof ui->job_msg, "Moved \"%.200s\" to the trash. Empty the trash to free %s.", name, fmt_size (ui->confirm_frees, b));
    } else {
        ui->job_asks = true;        // with the reason
    }
    to.file.release ();
    to.info.release ();
    tree_refresh_space (t);
}

static void
job_refresh (Ui * ui, u32 ** track, int ntrack)
{
    Tree *       t = tr (ui);
    char         name[256];
    Refresh      r;
    const char * no;

    snprintf (name, sizeof name, "%s", t->name (ui->job_node));
    r = tree_refresh (t, ui->job_node, &ui->refresh, track, ntrack);
    tree_refresh_space (t);
    if (r == REFRESH_GONE)
        snprintf (ui->job_msg, sizeof ui->job_msg, "\"%.200s\" no longer exists.", name);
    else if (r == REFRESH_FAILED)
        snprintf (ui->job_msg, sizeof ui->job_msg, "%s", ui->refresh.err);
    if (r != REFRESH_OK || ui->job != JOB_CHECK)
        return;
    // The fresh look may have turned up something that forbids it.
    no = removal_refusal (t, ui->job_node, ui->permanent);
    if (no) {
        snprintf (ui->job_msg, sizeof ui->job_msg, "%s", no);
        return;
    }
    ui->confirm_id    = ui->refresh.id;
    ui->confirm_frees = tree_frees (t, ui->job_node);
    ui->job_asks      = true;
}

static void *
job_main (void * arg)
{
    Ui *  ui      = (Ui *) arg;
    u32 * track[] = {&ui->sel, &ui->zoom, &ui->job_node};
    u64   one     = 1;

    if (ui->job == JOB_RESORT)
        tree_sort_all (tr (ui), track, 3);
    else if (ui->job == JOB_DELETE)
        job_delete (ui, track, 3);
    else if (ui->job == JOB_TRASH)
        job_trash (ui, track, 3);
    else
        job_refresh (ui, track, 3);
    tree_summary (tr (ui), &ui->scan.sum);
    __atomic_store_n (&ui->job_done, 1, __ATOMIC_RELEASE);
    if (ui->notify_fd >= 0 && write (ui->notify_fd, &one, 8) < 0) {
    }
    return nullptr;
}

static void
finish_job (Ui * ui)
{
    ui->job = JOB_NONE;
    tree_changed (ui);
    ui->reveal = true;
    if (ui->job_msg[0])
        toast (ui, ui->job_msg);
    if (ui->job_asks) {
        ui->confirm      = true;
        ui->confirm_node = ui->job_node;
    }
}

// Work on a big tree or on the disk takes a moment, so it happens off the
// window's thread. Until it is finished nothing else touches the tree.
static void
start_job (Ui * ui, JobKind kind, u32 node)
{
    ui->job        = kind;
    ui->job_node   = node;
    ui->job_done   = 0;
    ui->job_msg[0] = 0;
    ui->job_asks   = false;
    ui->refresh    = RefreshJob{};
    ui->del.info.release ();
    ui->del            = Deletion{};
    ui->searching      = false;
    ui->menu           = MENU_NONE;
    ui->confirm        = false;
    ui->confirm_err[0] = 0;
    ui->dirty          = true;
    if (pthread_create (&ui->job_thread, nullptr, job_main, ui) != 0) {
        job_main (ui);
        finish_job (ui);
    }
}

static void
stop_job (Ui * ui)
{
    __atomic_store_n (&ui->refresh.cancel, 1, __ATOMIC_RELAXED);
    __atomic_store_n (&ui->del.cancel, 1, __ATOMIC_RELAXED);
}

static void
set_measure (Ui * ui, bool by_length)
{
    if (tr (ui)->by_length == by_length)
        return;
    tr (ui)->by_length = by_length;
    if (ui->view == V_MAIN)
        start_job (ui, JOB_RESORT, 0);
}

static void
run_xdg_open (Ui * ui, const char * path)
{
    char              prog[] = "xdg-open";
    char *            argv[] = {prog, (char *) path, nullptr};
    posix_spawnattr_t at;
    sigset_t          def;
    pid_t             pid;

    if (!ui->win)
        return;
    posix_spawnattr_init (&at);
    sigemptyset (&def);
    sigaddset (&def, SIGCHLD);        // ignored by us so children need no reaping
    sigaddset (&def, SIGPIPE);
    posix_spawnattr_setsigdefault (&at, &def);
    posix_spawnattr_setflags (&at, POSIX_SPAWN_SETSIGDEF);
    if (posix_spawnp (&pid, prog, nullptr, &at, argv, environ) != 0)
        toast (ui, "xdg-open is not installed, so this cannot be opened.");
    posix_spawnattr_destroy (&at);
}

static void
copy_path (Ui * ui, u32 i)
{
    if (ui->win)
        ui->win->copy (ui->win, node_path (ui, i));
    toast (ui, "Path copied");
}

// Looks at the item on disk first, so the question shows what is there now.
static void
ask_remove (Ui * ui, u32 i, bool permanent)
{
    const char * no = removal_refusal (tr (ui), i, permanent);
    if (no) {
        toast (ui, no);
        return;
    }
    ui->permanent = permanent;
    start_job (ui, JOB_CHECK, i);
}

// ---------------------------------------------------------------- search

static bool
contains_ci (const char * s, u32 n, const char * q, u32 qn)
{
    u32 i, k;

    if (qn > n)
        return false;
    for (i = 0; i + qn <= n; i++) {
        if (lower (s[i]) != q[0])
            continue;
        k = 1;
        while (k < qn && lower (s[i + k]) == q[k])
            k++;
        if (k == qn)
            return true;
    }
    return false;
}

// Looks through a slice of the tree, keeping the largest matches in a heap.
static void
search_slice (Ui * ui)
{
    Tree *       t = tr (ui);
    char         q[256];
    u32          qn = 0;
    u64          least, size;
    i64          before;
    u32          end, i, k;
    Vec<u32> *   f;
    const Node * n;
    const char * nm;
    size_t       heap_at;
    auto         bigger = [t] (u32 a, u32 b) {
        return t->size (a) != t->size (b) ? t->size (a) > t->size (b) : a < b;
    };

    for (; qn < ui->search.n && qn < sizeof q; qn++)
        q[qn] = lower (ui->search.s[qn]);
    least  = size_steps[ui->f_size];
    before = ui->f_age ? (i64) time (nullptr) - (i64) age_steps[ui->f_age] * 86400 : (i64) 1 << 40;
    end    = (u32) min ((u64) ui->job_at + 300000, (u64) t->n);
    f      = &ui->found;
    for (i = ui->job_at; i < end; i++) {
        n    = &t->nodes[i];
        size = t->size (i);
        if (i == 0 || (n->flags & F_GONE) || size < least || (i64) n->mtime > before)
            continue;
        if (f->n == FOUND_MAX && size <= t->size ((*f)[0]))
            continue;
        if (n->kind == K_DIR && (!qn || ui->f_cat))
            continue;        // folders only when searching by name
        if (ui->f_cat && n->cat != ui->f_cat - 1)
            continue;
        if (qn) {
            nm = t->name (i);
            if (q[0] == '.') {        // ".iso" means the ending
                k = 0;
                while (k < qn && k < n->len && lower (nm[n->len - qn + k]) == q[k])
                    k++;
                if (n->len < qn || k < qn)
                    continue;
            } else if (!contains_ci (nm, n->len, q, qn)) {
                continue;
            }
        }
        if (f->n < FOUND_MAX) {
            f->push (i);
            if (f->n == FOUND_MAX)
                for (heap_at = FOUND_MAX / 2; heap_at-- > 0;)
                    sift_down (f->d, heap_at, f->n, bigger);
        } else {
            (*f)[0] = i;
            sift_down (f->d, 0, f->n, bigger);
        }
    }
    ui->job_at = end;
    if (end == t->n) {
        sort (f->d, f->n, bigger);
        ui->searching = false;
        ui->dirty     = true;
    }
}

// ---------------------------------------------------------------- folder view

static void
build_rows (Ui * ui)
{
    Tree *      t = tr (ui);
    const Node *n, *p;
    u32         i = 0, depth = 0;

    ui->rows.clear ();
    for (;;) {
        ui->rows.push ({i, depth});
        n = &t->nodes[i];
        if ((n->flags & F_OPEN) && n->count) {
            i = n->first;
            depth++;
            continue;
        }
        while (i != 0) {
            p = &t->nodes[t->nodes[i].parent];
            if (i + 1 < p->first + p->count) {
                i++;
                break;
            }
            i = t->nodes[i].parent;
            depth--;
        }
        if (i == 0)
            break;
    }
    ui->rows_stale = false;
}

static void
open_menu (Ui * ui, u32 node)
{
    ui->menu      = MENU_NODE;
    ui->menu_node = node;
    ui->menu_x    = ui->in.mx;
    ui->menu_y    = ui->in.my;
    ui->dirty     = true;
}

static void
draw_tree (Ui * ui, Rect r)
{
    Canvas *     c = &ui->cv;
    Tree *       t = tr (ui);
    int          rh, head, pad, fs, ss, w_size, w_bar, w_files, bar_w, x_files, x_size, x_bar, y0, y, x;
    int          d, nx;
    Rect         body, old, hit, row, arrow, sw, bar;
    size_t       k;
    float        top, cx, cy, s, part;
    char         b[32];
    u32          i;
    const Node * n;
    bool         hot, dim;
    u64          whole;
    const char * size;

    fill (c, r, C_PANEL);
    if (ui->rows_stale)
        build_rows (ui);
    rh      = sc (ui, 24);
    head    = sc (ui, 26);
    pad     = sc (ui, 8);
    fs      = font (ui);
    ss      = small (ui);
    w_size  = sc (ui, 76);
    w_bar   = r.w > sc (ui, 330) ? sc (ui, 74) : 0;
    w_files = r.w > sc (ui, 420) ? sc (ui, 74) : 0;
    bar_w   = sc (ui, 10);
    x_files = r.x + r.w - bar_w - w_files;
    x_size  = x_files - w_size;
    x_bar   = x_size - w_bar;
    text_in (c, {r.x + pad, r.y, x_bar - r.x - pad, head}, "Name", ss, C_MUTED);
    if (w_bar)
        text_in (c, {x_bar, r.y, w_bar, head}, "Of parent", ss, C_MUTED);
    text_in (c, {x_size, r.y, w_size - pad, head}, "Size", ss, C_MUTED, RIGHT);
    if (w_files)
        text_in (c, {x_files, r.y, w_files - pad, head}, "Files", ss, C_MUTED, RIGHT);
    fill (c, {r.x, r.y + head - 1, r.w, 1}, C_LINE);

    body    = {r.x, r.y + head, r.w, r.h - head};
    old     = c->clip;
    c->clip = intersect (old, body);
    if (ui->reveal) {
        for (k = 0; k < ui->rows.n; k++) {
            if (ui->rows[k].node != ui->sel)
                continue;
            top = (float) k * (float) rh;
            if (top < ui->tree_y)
                ui->tree_y = top - (float) (body.h / 4);
            else if (top + (float) rh > ui->tree_y + (float) body.h)
                ui->tree_y = top - (float) (body.h - rh) + (float) (body.h / 4);
            break;
        }
        ui->reveal = false;
    }
    y0  = scroller (ui, body, &ui->tree_y, (float) ui->rows.n * (float) rh, DRAG_TREE);
    hit = {body.x, body.y, body.w - bar_w, body.h};
    for (k = (size_t) (y0 / rh); k < ui->rows.n; k++) {
        y = body.y + (int) ((i64) k * rh - y0);
        if (y >= body.y + body.h)
            break;
        i   = ui->rows[k].node;
        n   = &t->nodes[i];
        row = {r.x, y, r.w - bar_w, rh};
        hot = over (ui, intersect (row, hit));
        if (i == ui->sel)
            fill (c, row, C_SELECT);
        else if (hot)
            fill (c, row, C_HOVER);
        x     = r.x + pad + min ((int) ui->rows[k].depth * sc (ui, 14), max (0, x_bar - r.x - sc (ui, 120)));
        arrow = {x - sc (ui, 3), y, sc (ui, 16), rh};
        if (n->kind == K_DIR && n->count) {
            cx = (float) (x + sc (ui, 5));
            cy = (float) y + (float) rh / 2;
            s  = 3.6f * ui->scale;
            if (n->flags & F_OPEN)
                triangle (c, cx - s, cy - s * 0.6f, cx + s, cy - s * 0.6f, cx, cy + s * 0.8f, C_INK2);
            else
                triangle (c, cx - s * 0.6f, cy - s, cx + s * 0.8f, cy, cx - s * 0.6f, cy + s, C_INK2);
        }
        d  = sc (ui, 9);
        sw = {x + sc (ui, 14), y + (rh - d) / 2, d, d};
        if (n->kind == K_DIR) {
            fill (c, {sw.x, sw.y, d / 2, d / 3}, 0x8d8c82);
            fill (c, {sw.x, sw.y + d / 5, d, d - d / 5}, 0x8d8c82);
        } else {
            round_rect (c, sw, sc (ui, 2), cat_color[n->cat]);
        }
        nx  = sw.x + d + sc (ui, 6);
        dim = n->flags & (F_DENIED | F_MOUNT | F_DUP);
        text_in (c, {nx, y, x_bar - nx - pad, rh}, t->name (i), fs, dim ? C_MUTED : C_INK, LEFT, i == 0);
        if (w_bar) {
            whole = i ? t->size (n->parent) : t->size (0);
            part  = whole ? (float) ((double) t->size (i) / (double) whole) : 0;
            bar   = {x_bar, y + rh / 2 - sc (ui, 3), w_bar - sc (ui, 6), sc (ui, 6)};
            round_rect (c, bar, sc (ui, 3), 0x33332f);
            if (part > 0)
                round_rect (c, {bar.x, bar.y, max (2, (int) (part * (float) bar.w)), bar.h}, sc (ui, 3), 0x6da7ec);
        }
        size = n->flags & F_DENIED && !n->count ? "unreadable" : n->flags & F_MOUNT ? "other drive" :
                                                             n->flags & F_DUP       ? "hard link" :
                                                                                      fmt_size (t->size (i), b);
        text_in (c, {x_size, y, w_size - pad, rh}, size, n->flags & (F_DENIED | F_MOUNT | F_DUP) ? ss : fs, dim ? C_MUTED : C_INK, RIGHT);
        if (w_files && n->kind == K_DIR)
            text_in (c, {x_files, y, w_files - pad, rh}, fmt_count (n->files, b), fs, C_INK2, RIGHT);

        if (!hot)
            continue;
        if (ui->in.down == 1 || ui->in.down == 3) {
            ui->focus = FOCUS_TREE;
            if (ui->in.down == 1 && n->count && over (ui, arrow)) {
                t->nodes[i].flags ^= F_OPEN;
                ui->rows_stale = true;
            } else if (ui->in.dbl && ui->in.down == 1) {
                if (n->kind == K_DIR)
                    zoom_to (ui, i);
                else
                    run_xdg_open (ui, node_path (ui, i));
            } else {
                select_node (ui, i);
                if (ui->in.down == 3)
                    open_menu (ui, i);
            }
            ui->dirty = true;
            break;        // rows may have moved
        }
    }
    c->clip = old;
}

// ---------------------------------------------------------------- treemap

static float
luminance (u32 c)
{
    float   v[3] = {(float) (c >> 16 & 255) / 255, (float) (c >> 8 & 255) / 255, (float) (c & 255) / 255};
    float * x;

    for (x = v; x < array_end (v); x++)
        *x = *x <= 0.04045f ? *x / 12.92f : powf ((*x + 0.055f) / 1.055f, 2.4f);
    return 0.2126f * v[0] + 0.7152f * v[1] + 0.0722f * v[2];
}
static u32
ink_on (u32 c)
{
    return (luminance (c) + 0.05f) * (luminance (c) + 0.05f) > 0.05f * 1.05f ? 0x0b0b0b : 0xffffff;
}

static void
paint_map (Ui * ui, int w, int h)
{
    Tree *       t = tr (ui);
    Canvas *     c;
    int          head, gap, ss, sw, nw, lh;
    char         b[32];
    size_t       k;
    const Tile * tl;
    const Node * n;
    Rect         r, hr, tr_;
    u32          bg, col, ink;

    canvas_resize (&ui->map, w, h);
    c = &ui->map;
    fill (c, c->clip, C_BG);
    head = sc (ui, 18);
    gap  = max (1, sc (ui, 1));
    ss   = small (ui);
    treemap_layout (t, ui->zoom, {0, 0, w, h}, head, gap, &ui->tiles);
    for (k = 0; k < ui->tiles.n; k++) {
        tl = &ui->tiles[k];
        n  = &t->nodes[tl->node];
        r  = tl->r;
        if (n->kind == K_DIR) {
            bg = tl->leaf ? C_FOLDER : mix (0x2b2b29, 0x3d3d39, (tl->depth % 2) * 160);
            fill (c, r, bg);
            if (tl->header) {
                hr = {r.x + sc (ui, 5), r.y, r.w - sc (ui, 10), tl->header};
                fmt_size (t->size (tl->node), b);
                sw = text_width (b, strlen (b), ss);
                nw = text_width (t->name (tl->node), n->len, ss);
                if (nw + sw + sc (ui, 10) <= hr.w)
                    text_in (c, hr, b, ss, C_INK2, RIGHT);
                text_in (c, hr, t->name (tl->node), ss, C_INK);
            }
            continue;
        }
        col = cat_color[n->cat];
        fill (c, r, col);
        if (r.w < sc (ui, 44) || r.h < sc (ui, 17))
            continue;
        ink = ink_on (col);
        lh  = sc (ui, 16);
        tr_ = {r.x + sc (ui, 4), r.y + sc (ui, 1), r.w - sc (ui, 8), lh};
        text_in (c, tr_, t->name (tl->node), ss, ink);
        if (r.h >= 2 * lh + sc (ui, 4)) {
            tr_.y += lh;
            text_in (c, tr_, fmt_size (t->size (tl->node), b), ss, ink);
        }
    }
    ui->map_stale = false;
    ui->map_zoom  = ui->zoom;
}

static int
draw_map (Ui * ui, Rect r)
{        // returns the hovered tile
    Canvas * c = &ui->cv;
    Tree *   t = tr (ui);
    Rect     v, s;
    int      y, hit;
    size_t   k;
    u32      node;

    if (r.w < 8 || r.h < 8)
        return -1;
    if (ui->map_stale || ui->map.w != r.w || ui->map.h != r.h || ui->map_zoom != ui->zoom)
        paint_map (ui, r.w, r.h);
    v = intersect (r, c->clip);
    for (y = 0; y < v.h; y++)
        memcpy (c->px + (size_t) (v.y + y) * (size_t) c->w + v.x,
                ui->map.px + (size_t) (v.y - r.y + y) * (size_t) r.w + (v.x - r.x), (size_t) v.w * 4);
    if (!ui->tiles.n)
        text_in (c, r, "Nothing here takes up space", font (ui), C_MUTED, CENTER);
    for (k = 0; k < ui->tiles.n; k++) {
        if (ui->tiles[k].node != ui->sel)
            continue;
        s = ui->tiles[k].r;
        s.x += r.x, s.y += r.y;
        outline (c, s, max (2, sc (ui, 2)), 0xffffff);
    }
    if (!over (ui, r))
        return -1;
    hit = treemap_hit (&ui->tiles, ui->in.mx - r.x, ui->in.my - r.y);
    if (hit < 0)
        return -1;
    s    = ui->tiles[(size_t) hit].r;
    node = ui->tiles[(size_t) hit].node;
    s.x += r.x, s.y += r.y;
    if (node != ui->sel)
        outline (c, s, max (1, sc (ui, 1)), 0xffffff);
    if (ui->in.down == 1 || ui->in.down == 3) {
        ui->focus = FOCUS_TREE;
        if (ui->in.dbl && ui->in.down == 1) {
            zoom_to (ui, t->nodes[node].kind == K_DIR ? node : t->nodes[node].parent);
        } else {
            select_node (ui, node);
            if (ui->in.down == 3)
                open_menu (ui, node);
        }
        return -1;
    }
    return hit;
}

static void
tooltip (Ui * ui, u32 i)
{
    Canvas *     c = &ui->cv;
    Tree *       t = tr (ui);
    const Node & n = t->nodes[i];
    char         b1[32], b2[32], line2[160], line3[160];
    double       of = t->size (0) ? 100.0 * (double) t->size (i) / (double) t->size (0) : 0;
    const char * path;
    int          fs, ss, pad, lh, w, h, x, y;
    Rect         l;

    if (of < 0.1)
        snprintf (line2, sizeof line2, "%s  ·  under 0.1%% of the scan", fmt_size (t->size (i), b1));
    else
        snprintf (line2, sizeof line2, "%s  ·  %.*f%% of the scan", fmt_size (t->size (i), b1), of < 10 ? 1 : 0, of);
    if (n.kind == K_DIR)
        snprintf (line3, sizeof line3, "Folder  ·  %s file%s", fmt_count (n.files, b1), n.files == 1 ? "" : "s");
    else
        snprintf (line3, sizeof line3, "%s  ·  changed %s", cat_names[n.cat], fmt_age (n.mtime, b2));
    path = node_path (ui, i);
    fs   = font (ui);
    ss   = small (ui);
    pad  = sc (ui, 9);
    lh   = sc (ui, 19);
    w    = max (text_width (t->name (i), strlen (t->name (i)), fs), max (text_width (line2, strlen (line2), fs), text_width (line3, strlen (line3), ss)));
    w    = clamp (max (w, min (text_width (path, strlen (path), ss), sc (ui, 420))), sc (ui, 120), sc (ui, 420)) + 2 * pad + 2;
    h    = 4 * lh + 2 * pad - sc (ui, 4);
    x    = ui->in.mx + sc (ui, 14);
    y    = ui->in.my + sc (ui, 18);
    if (x + w > c->w)
        x = ui->in.mx - w - sc (ui, 8);
    if (y + h > c->h)
        y = ui->in.my - h - sc (ui, 8);
    x = max (0, x), y = max (0, y);
    round_rect (c, {x - 1, y - 1, w + 2, h + 2}, sc (ui, 7), 0x55554f);
    round_rect (c, {x, y, w, h}, sc (ui, 6), 0x0d0d0d);
    l = {x + pad, y + pad - sc (ui, 2), w - 2 * pad, lh};
    text_in (c, l, t->name (i), fs, C_INK);
    l.y += lh;
    text_in (c, l, line2, fs, C_INK);
    l.y += lh;
    text_in (c, l, line3, ss, C_INK2);
    l.y += lh;
    text_in (c, l, path, ss, C_MUTED, LEFT, true);
}

static void
draw_legend (Ui * ui, Rect r)
{
    int          x = r.x, ss = small (ui), d = sc (ui, 9);
    int          k, w;
    const char * s;

    for (k = 0; k <= CAT_COUNT; k++) {
        s = k < CAT_COUNT ? cat_names[k] : "Small folders";
        w = text_width (s, strlen (s), ss);
        if (x + d + sc (ui, 5) + w > r.x + r.w)
            break;
        round_rect (&ui->cv, {x, r.y + (r.h - d) / 2, d, d}, sc (ui, 2), k < CAT_COUNT ? cat_color[k] : C_FOLDER);
        x += d + sc (ui, 5);
        text_in (&ui->cv, {x, r.y, w + 2, r.h}, s, ss, C_INK2);
        x += w + sc (ui, 14);
    }
}

static void
draw_crumbs (Ui * ui, Rect r)
{
    Canvas * c = &ui->cv;
    Tree *   t = tr (ui);
    u32      chain[256];
    int      n = 0;
    u32      i;
    int      fs, gap, pad, first, total, k, x;
    Rect     b;
    bool     hot;
    float    cx, cy, s;
    auto     width = [&] (int at) {
        return min (text_width (t->name (chain[at]), strlen (t->name (chain[at])), fs), sc (ui, 240)) + 2 * pad;
    };

    for (i = ui->zoom; n < 255; i = t->nodes[i].parent) {
        chain[n++] = i;
        if (i == 0)
            break;
    }
    fs    = font (ui);
    gap   = sc (ui, 16);
    pad   = sc (ui, 5);
    first = n - 1;
    total = 0;        // drop leading parts that do not fit
    for (k = 0; k < n; k++) {
        total += width (k) + gap;
        if (total > r.w && k)
            break;
        first = k;
    }
    x = r.x;
    for (k = first; k >= 0; k--) {
        b   = {x, r.y + sc (ui, 3), min (width (k), r.x + r.w - x), r.h - sc (ui, 6)};
        hot = over (ui, b);
        if (hot && k)
            ui->cursor = CUR_HAND, round_rect (c, b, sc (ui, 4), C_RAISED);
        text_in (c, {b.x + pad, b.y, b.w - 2 * pad, b.h}, t->name (chain[k]), fs, k ? C_INK2 : C_INK, LEFT, chain[k] == 0);
        x += b.w;
        if (k) {
            cx = (float) x + (float) gap / 2;
            cy = (float) r.y + (float) r.h / 2;
            s  = 3 * ui->scale;
            triangle (c, cx - s * 0.5f, cy - s, cx + s * 0.7f, cy, cx - s * 0.5f, cy + s, C_MUTED);
            x += gap;
        }
        if (k && clicked (ui, b)) {
            ui->sel = chain[k];
            zoom_to (ui, chain[k]);
            return;
        }
    }
}

// ---------------------------------------------------------------- bottom panel

static int
list_head (Ui * ui, Rect r, const char * label, Align al)
{
    text_in (&ui->cv, r, label, small (ui), C_MUTED, al);
    return r.w;
}

static bool
dropdown (Ui * ui, int * x, int y, int h, const char * label, bool active, MenuKind kind)
{
    int   w   = label_w (ui, label) + sc (ui, 30);
    Rect  r   = {*x, y, w, h};
    bool  hot = over (ui, r);
    float cx, cy, s;

    if (hot)
        ui->cursor = CUR_HAND;
    round_rect (&ui->cv, r, sc (ui, 5), active ? C_SELECT : hot ? mix (C_RAISED, 0xffffff, 22) :
                                                                  C_RAISED);
    text_in (&ui->cv, {r.x + sc (ui, 8), r.y, r.w - sc (ui, 24), r.h}, label, font (ui), C_INK);
    cx = (float) (r.x + r.w - sc (ui, 12));
    cy = (float) r.y + (float) r.h / 2;
    s  = 3.2f * ui->scale;
    triangle (&ui->cv, cx - s, cy - s * 0.5f, cx + s, cy - s * 0.5f, cx, cy + s * 0.7f, C_INK2);
    *x += w + sc (ui, 6);
    if (!clicked (ui, r))
        return false;
    ui->menu   = kind;
    ui->menu_x = r.x;
    ui->menu_y = r.y + r.h + sc (ui, 2);
    ui->dirty  = true;
    return true;
}

static void
draw_files (Ui * ui, Rect r)
{
    Canvas *     c   = &ui->cv;
    Tree *       t   = tr (ui);
    int          pad = sc (ui, 10), bh = sc (ui, 26), x = r.x + pad, fs = font (ui), ss = small (ui);
    Rect         box = {x, r.y + sc (ui, 6), min (sc (ui, 260), r.w / 3), bh};
    Rect         clear, hr, body, old, row;
    char         b[32], info[96];
    int          rh, head, sb, w_size, w_age, w_type, rest, w_name, xs[5], y0, y, d;
    size_t       k;
    u32          i;
    const Node * n;
    bool         hot;

    text_field (ui, box, &ui->search, FOCUS_SEARCH, "Search names, or .iso for a type");
    x += box.w + sc (ui, 8);
    dropdown (ui, &x, box.y, bh, size_names[ui->f_size], ui->f_size, MENU_SIZE);
    dropdown (ui, &x, box.y, bh, age_names[ui->f_age], ui->f_age, MENU_AGE);
    dropdown (ui, &x, box.y, bh, ui->f_cat ? cat_names[ui->f_cat - 1] : "All types", ui->f_cat, MENU_CAT);
    if (ui->search.n || ui->f_size || ui->f_age || ui->f_cat) {
        clear = {x, box.y, label_w (ui, "Clear") + sc (ui, 18), bh};
        if (button (ui, clear, "Clear")) {
            edit_set (&ui->search, "");
            ui->f_size = ui->f_age = ui->f_cat = 0;
            start_search (ui);
        }
        x += clear.w + sc (ui, 8);
    }
    if (ui->searching)
        snprintf (info, sizeof info, "Searching…");
    else
        snprintf (info, sizeof info, ui->found.n == FOUND_MAX ? "largest %s shown" : "%s found", fmt_count (ui->found.n, b));
    text_in (c, {x, box.y, r.x + r.w - pad - x, bh}, info, ss, C_MUTED, RIGHT);

    rh     = sc (ui, 24);
    head   = sc (ui, 22);
    sb     = sc (ui, 10);
    w_size = sc (ui, 84);
    w_age  = r.w > sc (ui, 760) ? sc (ui, 110) : 0;
    w_type = r.w > sc (ui, 900) ? sc (ui, 92) : 0;
    hr     = {r.x + pad, box.y + bh + sc (ui, 4), r.w - pad - sb, head};
    rest   = hr.w - w_size - w_age - w_type;
    w_name = rest * 2 / 5;
    xs[0]  = hr.x;
    xs[1]  = hr.x + w_name;
    xs[2]  = hr.x + rest;
    xs[3]  = hr.x + rest + w_type;
    xs[4]  = hr.x + rest + w_type + w_age;
    list_head (ui, {xs[0] + sc (ui, 16), hr.y, w_name - sc (ui, 16), head}, "Name", LEFT);
    list_head (ui, {xs[1], hr.y, rest - w_name, head}, "Folder", LEFT);
    if (w_type)
        list_head (ui, {xs[2], hr.y, w_type, head}, "Type", LEFT);
    if (w_age)
        list_head (ui, {xs[3], hr.y, w_age, head}, "Changed", LEFT);
    list_head (ui, {xs[4], hr.y, w_size - pad, head}, "Size", RIGHT);
    body = {r.x, hr.y + head, r.w, r.y + r.h - hr.y - head};
    fill (c, {r.x, body.y - 1, r.w, 1}, C_LINE);
    if (body.h <= 0 || ui->searching)
        return;
    if (!ui->found.n)
        text_in (c, body, "Nothing matches", fs, C_MUTED, CENTER);
    old     = c->clip;
    c->clip = intersect (old, body);
    y0      = scroller (ui, body, &ui->list_y, (float) ui->found.n * (float) rh, DRAG_LIST);
    for (k = (size_t) (y0 / rh); k < ui->found.n; k++) {
        y = body.y + (int) ((i64) k * rh - y0);
        if (y >= body.y + body.h)
            break;
        i   = ui->found[k];
        n   = &t->nodes[i];
        row = {r.x, y, r.w - sb, rh};
        hot = over (ui, row);
        if (i == ui->sel)
            fill (c, row, C_SELECT);
        else if (hot)
            fill (c, row, C_HOVER);
        d = sc (ui, 9);
        round_rect (c, {xs[0], y + (rh - d) / 2, d, d}, sc (ui, 2), n->kind == K_DIR ? 0x8d8c82u : cat_color[n->cat]);
        text_in (c, {xs[0] + sc (ui, 16), y, w_name - sc (ui, 26), rh}, t->name (i), fs, C_INK);
        text_in (c, {xs[1], y, rest - w_name - pad, rh}, node_path (ui, n->parent), fs, C_INK2, LEFT, true);
        if (w_type)
            text_in (c, {xs[2], y, w_type - pad, rh}, n->kind == K_DIR ? "Folder" : cat_names[n->cat], fs, C_INK2);
        if (w_age)
            text_in (c, {xs[3], y, w_age - pad, rh}, fmt_age (n->mtime, b), fs, C_INK2);
        text_in (c, {xs[4], y, w_size - pad, rh}, fmt_size (t->size (i), b), fs, C_INK, RIGHT);
        if (hot && (ui->in.down == 1 || ui->in.down == 3)) {
            ui->focus = FOCUS_TREE;
            select_node (ui, i);
            if (ui->in.down == 3)
                open_menu (ui, i);
        }
    }
    c->clip = old;
}

static void
show_files (Ui * ui, int cat, const char * query)
{
    ui->f_cat = cat;
    edit_set (&ui->search, query);
    ui->f_size = ui->f_age = 0;
    ui->tab                = TAB_FILES;
    ui->folded             = false;
    start_search (ui);
}

static void
draw_types (Ui * ui, Rect r)
{
    Canvas *        c   = &ui->cv;
    Tree *          t   = tr (ui);
    const Summary & s   = ui->scan.sum;
    int             pad = sc (ui, 10), fs = font (ui), rh = sc (ui, 24), head = sc (ui, 24), half = r.w / 2;
    char            b[32], e[32];
    u64             top = 1;
    int             k, lw, sw, cw, kh, bx, room, bw, sb, right, y0, y, d;
    Rect            old, row, bar, q, body;
    u64             v;
    bool            hot;
    size_t          n, ext_at;
    const ExtStat * x;

    for (k = 0; k < CAT_COUNT; k++)
        top = max (top, t->by_length ? s.cat_bytes[k] : s.cat_disk[k]);
    lw = sc (ui, 92);
    sw = sc (ui, 80);
    cw = sc (ui, 80);
    list_head (ui, {r.x + pad, r.y, lw, head}, "Kind", LEFT);
    list_head (ui, {r.x + half - pad - sw - cw, r.y, sw, head}, "Size", RIGHT);
    list_head (ui, {r.x + half - pad - cw, r.y, cw, head}, "Files", RIGHT);
    old = c->clip;
    kh  = clamp ((r.h - head) / CAT_COUNT, sc (ui, 17), rh);        // all kinds stay visible in a short panel
    for (k = 0; k < CAT_COUNT; k++) {
        v       = t->by_length ? s.cat_bytes[k] : s.cat_disk[k];
        row     = {r.x, r.y + head + k * kh, half - sc (ui, 2), kh};
        c->clip = intersect (old, intersect (r, row));
        hot     = over (ui, row);
        if (hot)
            fill (c, row, C_HOVER), ui->cursor = CUR_HAND;
        text_in (c, {row.x + pad, row.y, lw, kh}, cat_names[k], fs, C_INK);
        bx   = row.x + pad + lw;
        room = half - 2 * pad - lw - sw - cw - sc (ui, 8);
        if (room > 8 && v) {
            bw  = max (2, (int) ((double) v / (double) top * room));
            bar = {bx, row.y + sc (ui, 4), bw, kh - sc (ui, 8)};
            round_rect (c, bar, sc (ui, 4), cat_color[k]);
            fill (c, {bar.x, bar.y, min (bar.w, sc (ui, 4)), bar.h}, cat_color[k]);        // square at the baseline
        }
        text_in (c, {r.x + half - pad - sw - cw, row.y, sw, kh}, fmt_size (v, b), fs, C_INK, RIGHT);
        text_in (c, {r.x + half - pad - cw, row.y, cw, kh}, fmt_count (s.cat_files[k], b), fs, C_INK2, RIGHT);
        if (clicked (ui, row))
            show_files (ui, k + 1, "");
    }
    c->clip = old;
    q       = {r.x + half, r.y, r.w - half, r.h};
    fill (c, {q.x, q.y, 1, q.h}, C_LINE);
    sb    = sc (ui, 10);
    right = q.x + q.w - sb;
    list_head (ui, {q.x + pad + sc (ui, 16), q.y, lw, head}, "Extension", LEFT);
    list_head (ui, {right - sw - cw, q.y, sw, head}, "Size", RIGHT);
    list_head (ui, {right - cw, q.y, cw - pad, head}, "Files", RIGHT);
    body    = {q.x + 1, q.y + head, q.w - 1, q.h - head};
    c->clip = intersect (old, body);
    n       = min (s.exts.n, (size_t) 500);
    y0      = scroller (ui, body, &ui->ext_y, (float) n * (float) rh, DRAG_EXT);
    for (ext_at = (size_t) (y0 / rh); ext_at < n; ext_at++) {
        y = body.y + (int) ((i64) ext_at * rh - y0);
        if (y >= body.y + body.h)
            break;
        x   = &s.exts[ext_at];
        row = {body.x, y, body.w - sb, rh};
        if (over (ui, row)) {
            fill (c, row, C_HOVER);
            if (x->ext[0])
                ui->cursor = CUR_HAND;
        }
        d = sc (ui, 9);
        round_rect (c, {q.x + pad, y + (rh - d) / 2, d, d}, sc (ui, 2), cat_color[x->cat]);
        snprintf (e, sizeof e, x->ext[0] ? ".%s" : "no extension", x->ext);
        text_in (c, {q.x + pad + sc (ui, 16), y, sc (ui, 130), rh}, e, fs, x->ext[0] ? C_INK : C_INK2);
        text_in (c, {right - sw - cw, y, sw, rh}, fmt_size (t->by_length ? x->bytes : x->disk, b), fs, C_INK, RIGHT);
        text_in (c, {right - cw, y, cw - pad, rh}, fmt_count (x->files, b), fs, C_INK2, RIGHT);
        if (x->ext[0] && clicked (ui, row)) {
            show_files (ui, 0, e);
            break;
        }
    }
    c->clip = old;
}

static void
draw_skipped (Ui * ui, Rect r)
{
    Canvas *         c   = &ui->cv;
    Tree *           t   = tr (ui);
    const Vec<u32> & s   = ui->scan.sum.skipped;
    int              pad = sc (ui, 10), rh = sc (ui, 24), head = sc (ui, 28), fs = font (ui), sb = sc (ui, 10);
    Rect             body, old, row;
    int              y0, y;
    size_t           k;
    bool             hot;

    text_in (c, {r.x + pad, r.y, r.w - 2 * pad, head}, "These were left out, so their contents are missing from every total.", small (ui), C_MUTED);
    body    = {r.x, r.y + head, r.w, r.h - head};
    old     = c->clip;
    c->clip = intersect (old, body);
    if (!s.n)
        text_in (c, body, "Everything could be read", fs, C_MUTED, CENTER);
    y0 = scroller (ui, body, &ui->ext_y, (float) s.n * (float) rh, DRAG_EXT);
    for (k = (size_t) (y0 / rh); k < s.n; k++) {
        y = body.y + (int) ((i64) k * rh - y0);
        if (y >= body.y + body.h)
            break;
        row = {r.x, y, r.w - sb, rh};
        hot = over (ui, row);
        if (s[k] == ui->sel)
            fill (c, row, C_SELECT);
        else if (hot)
            fill (c, row, C_HOVER);
        text_in (c, {r.x + pad, y, sc (ui, 130), rh}, t->nodes[s[k]].flags & F_MOUNT ? "Other drive" : "No permission", fs, C_INK2);
        text_in (c, {r.x + pad + sc (ui, 130), y, r.w - sb - 2 * pad - sc (ui, 130), rh}, node_path (ui, s[k]), fs, C_INK, LEFT, true);
        if (hot && ui->in.down == 1) {
            ui->focus = FOCUS_TREE;
            select_node (ui, s[k]);
        }
    }
    c->clip = old;
}

static void
draw_bottom (Ui * ui, Rect r)
{
    Canvas *           c = &ui->cv;
    int                th, x, k, w;
    char               skipped[48], b[32];
    size_t             sk;
    Rect               tab, fold, body;
    bool               on;
    float              cx, cy, s, d;
    const char * const names[] = {"Largest files", "File types", skipped};

    fill (c, r, C_PANEL);
    th = sc (ui, 30);
    x  = r.x + sc (ui, 6);
    sk = ui->scan.sum.skipped.n;
    snprintf (skipped, sizeof skipped, sk ? "Left out (%s)" : "Left out", fmt_count (sk, b));
    for (k = 0; k < 3; k++) {
        w   = label_w (ui, names[k]) + sc (ui, 22);
        tab = {x, r.y, w, th};
        on  = ui->tab == k && !ui->folded;
        if (over (ui, tab))
            ui->cursor = CUR_HAND;
        text_in (c, tab, names[k], font (ui), on ? C_INK : over (ui, tab) ? C_INK2 :
                                                                            C_MUTED,
                 CENTER);
        if (on)
            fill (c, {tab.x + sc (ui, 8), r.y + th - sc (ui, 2), w - sc (ui, 16), sc (ui, 2)}, C_ACCENT);
        if (clicked (ui, tab) && !on) {
            if (ui->tab != k)
                ui->ext_y = 0;
            ui->tab    = (Tab) k;
            ui->folded = false;
            ui->dirty  = true;
        }
        x += w;
    }
    fold = {r.x + r.w - sc (ui, 36), r.y + sc (ui, 3), sc (ui, 30), th - sc (ui, 6)};
    if (over (ui, fold)) {
        ui->cursor = CUR_HAND;
        round_rect (c, fold, sc (ui, 4), C_RAISED);
        snprintf (ui->tip, sizeof ui->tip, ui->folded ? "Show the panel" : "Hide the panel");
    }
    cx = (float) fold.x + (float) fold.w / 2;
    cy = (float) fold.y + (float) fold.h / 2;
    s  = 4 * ui->scale;
    d  = ui->folded ? -s : s;
    triangle (c, cx - s, cy - d * 0.5f, cx + s, cy - d * 0.5f, cx, cy + d * 0.7f, C_INK2);
    if (clicked (ui, fold)) {
        ui->folded = !ui->folded;
        if (ui->focus == FOCUS_SEARCH)
            ui->focus = FOCUS_TREE;        // its field is hidden now
        ui->dirty = true;
        return;
    }
    if (r.h <= th)
        return;
    fill (c, {r.x, r.y + th, r.w, 1}, C_LINE);
    body = {r.x, r.y + th + 1, r.w, r.h - th - 1};
    if (ui->tab == TAB_FILES)
        draw_files (ui, body);
    else if (ui->tab == TAB_TYPES)
        draw_types (ui, body);
    else
        draw_skipped (ui, body);
}

// ---------------------------------------------------------------- screens

static void
draw_toolbar (Ui * ui, Rect r)
{
    Canvas *           c = &ui->cv;
    Tree *             t = tr (ui);
    int                pad, bh, y, x, right, w, uw, hw, k;
    Rect               b, g, bar;
    u64                used, held;
    char               b1[16], b2[16], b3[16], s[96];
    u32                col;
    const char *       go;
    const char * const m[] = {"On disk", "File size"};

    fill (c, r, C_PANEL);
    fill (c, {r.x, r.y + r.h - 1, r.w, 1}, C_LINE);
    pad = sc (ui, 8);
    bh  = sc (ui, 28);
    y   = r.y + (r.h - bh) / 2;
    x   = r.x + pad;
    b   = {x, y, label_w (ui, "Drives") + sc (ui, 20), bh};
    if (button (ui, b, "Drives", ui->view != V_DRIVES))
        return show_drives (ui);
    x += b.w + sc (ui, 6);

    right = r.x + r.w - pad;
    if (ui->view == V_MAIN && t->fs_total) {
        // Space on the drive: used, reserved for the system, free.
        w    = sc (ui, 250);
        g    = {right - w, y, w, bh};
        used = t->fs_total - t->fs_free;
        held = t->fs_free - min (t->fs_free, t->fs_avail);
        snprintf (s, sizeof s, "%s used  ·  %s free", fmt_size (used, b1), fmt_size (t->fs_avail, b2));
        text_in (c, {g.x, g.y - sc (ui, 2), g.w, sc (ui, 18)}, s, small (ui), C_INK2, RIGHT);
        bar = {g.x, g.y + bh - sc (ui, 9), g.w, sc (ui, 7)};
        round_rect (c, bar, sc (ui, 3), 0x3b3b37);
        uw  = (int) ((double) used / (double) t->fs_total * bar.w);
        hw  = (int) ((double) held / (double) t->fs_total * bar.w);
        col = (double) t->fs_avail < 0.05 * (double) t->fs_total ? C_DANGER : C_ACCENT;
        round_rect (c, {bar.x, bar.y, uw, bar.h}, sc (ui, 3), col);
        if (hw > 2)
            fill (c, {bar.x + uw + sc (ui, 2), bar.y, hw - sc (ui, 2), bar.h}, 0x75746d);
        if (over (ui, g) && held)
            snprintf (ui->tip, sizeof ui->tip, "Grey: %s reserved for the system", fmt_size (held, b3));
        right -= w + sc (ui, 14);
    }
    for (k = 1; k >= 0; k--) {
        w = label_w (ui, m[k]) + sc (ui, 18);
        right -= w;
        if (button (ui, {right, y, w, bh}, m[k], ui->view != V_SCANNING, C_RAISED, t->by_length == (k == 1)))
            set_measure (ui, k == 1);
        right -= sc (ui, 2);
    }
    right -= sc (ui, 10);
    go = ui->view == V_SCANNING ? "Stop" : "Scan";
    if (ui->view == V_MAIN && !strcmp (ui->path.s, t->names))
        go = "Rescan";
    w = label_w (ui, "Rescan") + sc (ui, 22);
    right -= w;
    if (button (ui, {right, y, w, bh}, go, true, ui->view == V_SCANNING ? C_DANGER : 0x256abf)) {
        if (ui->view == V_SCANNING)
            scan_stop (&ui->scan);
        else
            ui_scan (ui, ui->path.s);
        return;
    }
    right -= sc (ui, 6);
    if (ui->view == V_SCANNING)
        text_in (c, {x + pad, y, right - x - pad, bh}, ui->path.s, font (ui), C_INK2, LEFT, true);
    else
        text_field (ui, {x, y, right - x, bh}, &ui->path, FOCUS_PATH, "Folder to scan, for example ~/Downloads");
}

static void
draw_drives (Ui * ui, Rect r)
{
    Canvas *      c = &ui->cv;
    int           w = min (r.w - sc (ui, 40), sc (ui, 620)), x = r.x + (r.w - w) / 2, y = r.y + sc (ui, 36), fs = font (ui), ss = small (ui);
    int           h;
    const char *  home;
    Rect          card, bar;
    bool          hot;
    size_t        k;
    const Drive * d;
    char          b1[16], b2[16], s[192];
    char          pick[PATH_MAX] = {};

    text_in (c, {x, y, w, sc (ui, 30)}, "What should be scanned?", sc (ui, 20), C_INK);
    y += sc (ui, 40);
    if (ui->error[0]) {
        text_in (c, {x, y, w, sc (ui, 24)}, ui->error, fs, 0xec835a);
        y += sc (ui, 30);
    }
    h    = sc (ui, 64);
    home = getenv ("HOME");
    if (home) {
        card = {x, y, w, sc (ui, 44)};
        hot  = over (ui, card);
        if (hot)
            ui->cursor = CUR_HAND;
        round_rect (c, card, sc (ui, 7), hot ? C_RAISED : C_PANEL);
        text_in (c, {x + sc (ui, 14), y, sc (ui, 130), card.h}, "Home folder", fs, C_INK);
        text_in (c, {x + sc (ui, 144), y, w - sc (ui, 158), card.h}, home, fs, C_MUTED, RIGHT, true);
        if (clicked (ui, card))
            snprintf (pick, sizeof pick, "%s", home);
        y += card.h + sc (ui, 8);
    }
    for (k = 0; k < ui->drives.n && y + h < r.y + r.h; k++) {
        d    = &ui->drives[k];
        card = {x, y, w, h};
        hot  = over (ui, card);
        if (hot)
            ui->cursor = CUR_HAND;
        round_rect (c, card, sc (ui, 7), hot ? C_RAISED : C_PANEL);
        text_in (c, {x + sc (ui, 14), y + sc (ui, 8), w / 2, sc (ui, 22)}, d->mount, fs, C_INK, LEFT, true);
        snprintf (s, sizeof s, "%s free of %s", fmt_size (d->avail, b1), fmt_size (d->total, b2));
        text_in (c, {x + w / 2, y + sc (ui, 8), w / 2 - sc (ui, 14), sc (ui, 22)}, s, fs, C_INK2, RIGHT);
        bar = {x + sc (ui, 14), y + sc (ui, 33), w - sc (ui, 28), sc (ui, 7)};
        round_rect (c, bar, sc (ui, 3), 0x3b3b37);
        round_rect (c, {bar.x, bar.y, (int) ((double) d->used / (double) d->total * bar.w), bar.h}, sc (ui, 3),
                    (double) d->avail < 0.05 * (double) d->total ? C_DANGER : C_ACCENT);
        snprintf (s, sizeof s, "%s  ·  %s", d->dev, d->type);
        text_in (c, {x + sc (ui, 14), y + sc (ui, 42), w - sc (ui, 28), sc (ui, 18)}, s, ss, C_MUTED);
        if (clicked (ui, card))
            snprintf (pick, sizeof pick, "%s", d->mount);
        y += h + sc (ui, 8);
    }
    if (pick[0])
        ui_scan (ui, pick);
}

static void
draw_scanning (Ui * ui, Rect r)
{
    Canvas * c = &ui->cv;
    Scan *   s = &ui->scan;
    Tree *   t = tr (ui);
    char     b1[32], b2[32], b3[32], line[160];
    int      w = min (r.w - sc (ui, 60), sc (ui, 520)), x = r.x + (r.w - w) / 2, y = r.y + r.h / 2 - sc (ui, 80);
    u64      disk = __atomic_load_n (&s->disk, __ATOMIC_RELAXED), files = __atomic_load_n (&s->files, __ATOMIC_RELAXED);
    bool     sorting = scan_state (s) == SCAN_FINISHING;
    Rect     bar;
    double   part;
    char     cur[256];

    text_in (c, {x, y, w, sc (ui, 44)}, fmt_size (disk, b1), sc (ui, 34), C_INK, CENTER);
    y += sc (ui, 46);
    snprintf (line, sizeof line, "%s files in %s folders  ·  %.0f s", fmt_count (files, b2),
              fmt_count (__atomic_load_n (&s->dirs, __ATOMIC_RELAXED), b3), (double) (now_ns () - s->started_ns) / 1e9);
    text_in (c, {x, y, w, sc (ui, 22)}, line, font (ui), C_INK2, CENTER);
    y += sc (ui, 34);
    if (t->is_mount && t->fs_total > t->fs_free) {        // only a whole drive has a known end
        bar  = {x, y, w, sc (ui, 8)};
        part = sorting ? 1 : min (1.0, (double) disk / (double) (t->fs_total - t->fs_free));
        round_rect (c, bar, sc (ui, 4), 0x3b3b37);
        round_rect (c, {x, y, max (sc (ui, 8), (int) (part * w)), bar.h}, sc (ui, 4), C_ACCENT);
        y += sc (ui, 22);
    }
    pthread_mutex_lock (&s->current_lock);
    memcpy (cur, s->current, sizeof cur);
    pthread_mutex_unlock (&s->current_lock);
    text_in (c, {x, y, w, sc (ui, 20)}, sorting ? "Adding everything up…" : cur, small (ui), C_MUTED, sorting ? CENTER : LEFT, true);
}

static void
draw_status (Ui * ui, Rect r)
{
    Canvas * c = &ui->cv;
    Tree *   t = tr (ui);
    int      pad, ss, n, w, sw, used;
    char     b1[32], b2[32], s[200];
    u32      errs;
    Rect     rr, l;

    fill (c, r, C_PANEL);
    fill (c, {r.x, r.y, r.w, 1}, C_LINE);
    pad = sc (ui, 10);
    ss  = small (ui);
    n   = snprintf (s, sizeof s, "%s files  ·  scanned in %.1f s", fmt_count (t->nodes[0].files, b1),
                    (double) (ui->scan.ended_ns - ui->scan.started_ns) / 1e9);
    if (t->partial)
        n += snprintf (s + n, sizeof s - (size_t) n, "  ·  stopped early, so incomplete");
    errs = t->nodes[0].errs;
    if (errs)
        snprintf (s + n, sizeof s - (size_t) n, "  ·  %s folder%s unreadable", fmt_count (errs, b2), errs == 1 ? "" : "s");
    w  = text_width (s, strlen (s), ss) + sc (ui, 4);
    rr = {r.x + r.w - pad - w, r.y, w, r.h};
    text_in (c, rr, s, ss, t->partial ? C_WARN : C_MUTED, RIGHT);
    if (errs && over (ui, rr))
        ui->cursor = CUR_HAND;
    if (errs && clicked (ui, rr))
        ui->tab = TAB_SKIPPED, ui->folded = false, ui->ext_y = 0, ui->dirty = true;
    l = {r.x + pad, r.y, r.w - 3 * pad - w, r.h};
    fmt_size (t->size (ui->sel), b1);
    sw   = text_width (b1, strlen (b1), ss);
    used = text_in (c, {l.x, l.y, l.w - sw - pad, l.h}, node_path (ui, ui->sel), ss, C_INK2, LEFT, true);
    text_in (c, {l.x + used + pad, l.y, sw + 4, l.h}, b1, ss, C_INK);
}

static void
draw_main (Ui * ui, Rect r)
{
    int  sh = sc (ui, 26), grip = max (4, sc (ui, 5));
    Rect status = {r.x, r.y + r.h - sh, r.w, sh};
    int  want, left, bottom, ch, lh, hit;
    Rect gx, gy, m;

    r.h -= sh;
    if (ui->drag == DRAG_SPLIT_X)
        ui->split_x = (float) (ui->in.mx - r.x) / (float) max (r.w, 1);
    if (ui->drag == DRAG_SPLIT_Y) {
        want        = r.y + r.h - ui->in.my;
        ui->folded  = want < sc (ui, 75);        // dragged (almost) shut
        ui->split_y = ui->folded ? ui->drag_off : (float) want / (float) max (r.h, 1);
        if (ui->folded && ui->focus == FOCUS_SEARCH)
            ui->focus = FOCUS_TREE;
    }
    left   = clamp ((int) (ui->split_x * (float) r.w), min (sc (ui, 240), r.w / 2), max (r.w - sc (ui, 260), r.w / 2));
    bottom = clamp ((int) (ui->split_y * (float) r.h), min (sc (ui, 120), r.h / 2), max (r.h - sc (ui, 180), r.h / 2));
    if (ui->folded)
        bottom = min (sc (ui, 30), r.h / 2);        // the tabs alone
    gx = {r.x + left, r.y, grip, r.h - bottom - grip};
    gy = {r.x, r.y + r.h - bottom - grip, r.w, grip};
    if (over (ui, gx) || ui->drag == DRAG_SPLIT_X)
        ui->cursor = CUR_EW;
    if (over (ui, gy) || ui->drag == DRAG_SPLIT_Y)
        ui->cursor = CUR_NS;
    if (pressed (ui, gx))
        ui->drag = DRAG_SPLIT_X;
    if (pressed (ui, gy))
        ui->drag = DRAG_SPLIT_Y, ui->drag_off = ui->split_y;

    draw_tree (ui, {r.x, r.y, left, r.h - bottom - grip});
    m  = {r.x + left + grip, r.y, r.w - left - grip, r.h - bottom - grip};
    ch = sc (ui, 30);
    lh = sc (ui, 24);
    draw_crumbs (ui, {m.x + sc (ui, 2), m.y, m.w - sc (ui, 8), ch});
    draw_legend (ui, {m.x + sc (ui, 4), m.y + m.h - lh, m.w - sc (ui, 8), lh});
    hit = draw_map (ui, {m.x, m.y + ch, m.w - sc (ui, 4), m.h - ch - lh});
    draw_bottom (ui, {r.x, r.y + r.h - bottom, r.w, bottom});
    draw_status (ui, status);
    if (hit >= 0 && (size_t) hit < ui->tiles.n && !ui->map_stale)
        tooltip (ui, ui->tiles[(size_t) hit].node);
}

// ---------------------------------------------------------------- menus and dialogs

static void
draw_menu (Ui * ui)
{
    Canvas *             c = &ui->cv;
    Tree *               t = tr (ui);
    const char *         items[CAT_COUNT + 1];
    int                  n = 0, on = -1;
    bool                 off[CAT_COUNT + 1] = {};
    const Node *         nd;
    const char * const * cat;
    const char * const * src;
    int                  rh, w, pad, k, h, x, y;
    Rect                 row;
    bool                 outside;
    MenuKind             kind;
    u32                  i;
    int                  pick = -1;

    if (ui->menu == MENU_NODE) {
        nd         = &t->nodes[ui->menu_node];
        items[n++] = "Open";
        items[n++] = "Show in file manager";
        items[n++] = "Copy path";
        off[n]     = nd->kind != K_DIR || !nd->count;
        items[n++] = "Zoom treemap here";
        off[n]     = ui->zoom == 0;
        items[n++] = "Zoom out one level";
        off[n]     = nd->kind != K_DIR || (nd->flags & F_MOUNT);
        items[n++] = "Rescan this folder";
        items[n++] = "Move to trash…";
        items[n++] = "Delete permanently…";
    } else if (ui->menu == MENU_CAT) {
        items[n++] = "All types";
        for (cat = cat_names; cat < array_end (cat_names); cat++)
            items[n++] = *cat;
        on = ui->f_cat;
    } else {
        src = ui->menu == MENU_SIZE ? size_names : age_names;
        for (; n < 5; n++)
            items[n] = src[n];
        on = ui->menu == MENU_SIZE ? ui->f_size : ui->f_age;
    }
    rh  = sc (ui, 27);
    w   = 0;
    pad = sc (ui, 5);
    for (k = 0; k < n; k++)
        w = max (w, label_w (ui, items[k]));
    w += sc (ui, 30);
    h = n * rh + 2 * pad;
    x = clamp (ui->menu_x, 0, max (0, c->w - w - 2));
    y = ui->menu_y;
    if (y + h > c->h)
        y = max (0, (ui->menu == MENU_NODE ? ui->menu_y : ui->menu_y - sc (ui, 30)) - h);
    round_rect (c, {x - 1, y - 1, w + 2, h + 2}, sc (ui, 7), 0x55554f);
    round_rect (c, {x, y, w, h}, sc (ui, 6), 0x20201e);
    for (k = 0; k < n; k++) {
        row = {x + pad, y + pad + k * rh, w - 2 * pad, rh};
        if (!off[k] && over (ui, row))
            round_rect (c, row, sc (ui, 4), C_SELECT);
        text_in (c, {row.x + sc (ui, 10), row.y, row.w - sc (ui, 12), rh}, items[k], font (ui), off[k] ? C_MUTED : ui->menu == MENU_NODE && k == 7 ? 0xff8a80 :
                                                                                                                                                     C_INK);
        if (ui->menu == MENU_NODE && k == 5)
            fill (c, {row.x, row.y, row.w, 1}, C_LINE);
        if (k == on)
            fill (c, {row.x + sc (ui, 2), row.y + rh / 4, sc (ui, 3), rh / 2}, C_ACCENT);
        if (!off[k] && ui->in.up == 1 && over (ui, row) && ui->press_modal)
            pick = k;
    }
    outside = ui->in.down && !Rect{x, y, w, h}.has (ui->in.mx, ui->in.my);
    if (pick < 0 && !outside)
        return;
    kind      = ui->menu;
    ui->menu  = MENU_NONE;
    ui->dirty = true;
    if (pick < 0)
        return;
    if (kind != MENU_NODE) {
        (kind == MENU_SIZE ? ui->f_size : kind == MENU_AGE ? ui->f_age :
                                                             ui->f_cat) = pick;
        start_search (ui);
        return;
    }
    i = ui->menu_node;
    if (pick == 0)
        run_xdg_open (ui, node_path (ui, i));
    else if (pick == 1)
        run_xdg_open (ui, node_path (ui, i ? t->nodes[i].parent : 0));
    else if (pick == 2)
        copy_path (ui, i);
    else if (pick == 3)
        zoom_to (ui, i);
    else if (pick == 4)
        zoom_to (ui, t->nodes[ui->zoom].parent);
    else if (pick == 5)
        i ? start_job (ui, JOB_REFRESH, i) : ui_scan (ui, t->names);
    else
        ask_remove (ui, i, pick == 7);
}

static void
draw_confirm (Ui * ui)
{
    Canvas *     c    = &ui->cv;
    Tree *       t    = tr (ui);
    u32          i    = ui->confirm_node;
    const Node & n    = t->nodes[i];
    bool         perm = ui->permanent, err = ui->confirm_err[0];
    const char * what = n.kind == K_DIR ? "folder" : n.kind == K_LINK ? "link" :
                                                                        "file";
    char         b1[32], b2[32], title[64], size[96], part[128], unread[128];
    struct {
        const char * s;
        u32          color;
    } line[8];
    int          lines = 0;
    int          w, pad, fs, lh, h, x, y, k, bw, cw, bh, by;
    Rect         l;
    const char * go;

    snprintf (title, sizeof title, perm ? "Delete this %s permanently?" : "Move this %s to the trash?", what);
    if (n.kind == K_DIR)
        snprintf (size, sizeof size, "%s in %s file%s", fmt_size (n.disk, b1), fmt_count (n.files, b2), n.files == 1 ? "" : "s");
    else
        snprintf (size, sizeof size, "%s", fmt_size (n.disk, b1));
    line[lines++] = {size, C_INK};
    if (perm)
        line[lines++] = {"This cannot be undone. Nothing goes to the trash.", 0xff8a80};
    else
        line[lines++] = {"The space is only freed once you empty the trash.", C_MUTED};
    if (n.kind == K_LINK)
        line[lines++] = {"Only the link goes, not what it points to.", C_MUTED};
    if (ui->confirm_frees < n.disk) {
        snprintf (part, sizeof part, "Only %s of it is freed: the rest has hard links elsewhere.", fmt_size (ui->confirm_frees, b1));
        line[lines++] = {part, C_WARN};
    }
    if (n.errs) {
        snprintf (unread, sizeof unread, "%s folder%s inside could not be read, so there may be more.", fmt_count (n.errs, b1), n.errs == 1 ? "" : "s");
        line[lines++] = {unread, C_WARN};
    }
    if (err)
        line[lines++] = {ui->confirm_err, 0xec835a};

    blend (c, {0, 0, c->w, c->h}, 0x000000, 130);
    w   = min (c->w - sc (ui, 30), sc (ui, 480));
    pad = sc (ui, 20);
    fs  = font (ui);
    lh  = sc (ui, 22);
    h   = sc (ui, 132) + lines * lh;
    x   = (c->w - w) / 2;
    y   = max (0, (c->h - h) / 2);
    round_rect (c, {x - 1, y - 1, w + 2, h + 2}, sc (ui, 10), 0x55554f);
    round_rect (c, {x, y, w, h}, sc (ui, 9), 0x20201e);
    l = {x + pad, y + sc (ui, 14), w - 2 * pad, sc (ui, 28)};
    text_in (c, l, title, sc (ui, 16), C_INK);
    l.y += sc (ui, 32), l.h = lh;
    text_in (c, l, node_path (ui, i), fs, C_INK2, LEFT, true);
    for (k = 0; k < lines; k++) {
        l.y += lh;
        text_in (c, l, line[k].s, fs, line[k].color);
    }
    go = perm ? "Delete permanently" : "Move to trash";
    bw = label_w (ui, go) + sc (ui, 30);
    cw = sc (ui, 100);
    bh = sc (ui, 30);
    by = y + h - bh - sc (ui, 16);
    if (button (ui, {x + w - pad - bw, by, bw, bh}, go, !err, perm ? C_DANGER : 0x256abf))
        return start_job (ui, perm ? JOB_DELETE : JOB_TRASH, i);
    if (button (ui, {x + w - pad - bw - cw - sc (ui, 8), by, cw, bh}, err ? "Close" : "Cancel"))
        ui->confirm = false, ui->dirty = true;
}

// Shown over the last picture while a job has the tree.
static void
draw_job (Ui * ui)
{
    Canvas * c = &ui->cv;
    char     b[32], s[96];
    bool     can_stop = ui->job == JOB_DELETE || ui->job == JOB_CHECK || ui->job == JOB_REFRESH;
    u64      n        = ui->job == JOB_DELETE ? __atomic_load_n (&ui->del.removed, __ATOMIC_RELAXED) : __atomic_load_n (&ui->refresh.seen, __ATOMIC_RELAXED);
    int      w, h, bw;
    Rect     r;

    if (ui->job == JOB_DELETE)
        snprintf (s, sizeof s, "Deleting…  %s items gone", fmt_count (n, b));
    else if (can_stop)
        snprintf (s, sizeof s, "Reading the folder…  %s files", fmt_count (n, b));
    else
        snprintf (s, sizeof s, "Updating…");
    w  = min (sc (ui, 360), c->w);
    h  = sc (ui, 52);
    bw = sc (ui, 64);
    r  = {(c->w - w) / 2, (c->h - h) / 2, w, h};
    round_rect (c, {r.x - 1, r.y - 1, w + 2, h + 2}, sc (ui, 8), 0x55554f);
    round_rect (c, r, sc (ui, 7), 0x0d0d0d);
    text_in (c, {r.x + sc (ui, 16), r.y, w - bw - sc (ui, 40), h}, s, font (ui), C_INK);
    if (can_stop && button (ui, {r.x + w - bw - sc (ui, 12), r.y + sc (ui, 12), bw, h - sc (ui, 24)}, "Stop"))
        stop_job (ui);
}

static void
draw_toast (Ui * ui)
{
    Canvas * c;
    int      w, h;
    Rect     r;

    if (!ui->toast[0] || now_ns () > ui->toast_until) {
        ui->toast[0] = 0;
        return;
    }
    c = &ui->cv;
    w = min (label_w (ui, ui->toast) + sc (ui, 32), c->w - sc (ui, 20));
    h = sc (ui, 34);
    r = {(c->w - w) / 2, c->h - h - sc (ui, 40), w, h};
    round_rect (c, {r.x - 1, r.y - 1, w + 2, h + 2}, sc (ui, 8), 0x55554f);
    round_rect (c, r, sc (ui, 7), 0x0d0d0d);
    text_in (c, {r.x + sc (ui, 14), r.y, w - sc (ui, 28), h}, ui->toast, font (ui), C_INK, CENTER);
}

// The X of the close button: two strokes of half-length s and half-width t.
static void
close_cross (Canvas * c, float cx, float cy, float s, float t)
{
    const float a[4][2] = {{cx - s - t, cy - s + t}, {cx - s + t, cy - s - t}, {cx + s + t, cy + s - t}, {cx + s - t, cy + s + t}};
    const float d[4][2] = {{cx + s - t, cy - s - t}, {cx + s + t, cy - s + t}, {cx - s + t, cy + s + t}, {cx - s - t, cy + s - t}};

    poly (c, a, 4, C_INK);
    poly (c, d, 4, C_INK);
}

// Our own title bar, for desktops that leave it to the application.
static int
draw_titlebar (Ui * ui)
{
    Canvas * c = &ui->cv;
    int      h = sc (ui, 32), bw = sc (ui, 38), edge = sc (ui, 5);
    Rect     bar = {0, 0, c->w, h};
    int      k, mx, my, e;
    Rect     b;
    float    cx, cy, s, t;

    fill (c, bar, 0x20201e);
    text_in (c, bar, "Cleaner", font (ui), C_INK2, CENTER);
    for (k = 0; k < 3; k++) {
        b = {c->w - (k + 1) * bw, 0, bw, h};
        if (over (ui, b))
            fill (c, b, k ? C_LINE : C_DANGER);
        cx = (float) b.x + (float) bw / 2;
        cy = (float) h / 2;
        s  = 4.5f * ui->scale;
        t  = 0.8f * ui->scale;
        if (k == 0) {
            close_cross (c, cx, cy, s, t);
        } else if (k == 1) {
            outline (c, {(int) (cx - s), (int) (cy - s), (int) (2 * s), (int) (2 * s)}, max (1, sc (ui, 1)), C_INK);
        } else {
            fill (c, {(int) (cx - s), (int) cy, (int) (2 * s), max (1, sc (ui, 1))}, C_INK);
        }
        if (clicked (ui, b)) {
            if (k == 0)
                ui->win->closed = true;
            else if (k == 1)
                ui->win->maximize (ui->win);
            else
                ui->win->minimize (ui->win);
        }
    }
    mx = ui->in.mx;
    my = ui->in.my;
    e  = (my < edge ? EDGE_TOP : my >= c->h - edge ? EDGE_BOTTOM :
                                                     0) |
         (mx < edge ? EDGE_LEFT : mx >= c->w - edge ? EDGE_RIGHT :
                                                      0);
    if (e && over (ui, {0, 0, c->w, c->h})) {
        ui->cursor = e & (EDGE_LEFT | EDGE_RIGHT) ? CUR_EW : CUR_NS;
        if (ui->in.down == 1) {
            ui->win->start_resize (ui->win, e);
            ui->in.down      = 0;
            ui->press_button = 0;
        }
    } else if (pressed (ui, {0, 0, c->w - 3 * bw, h})) {
        if (ui->in.dbl)
            ui->win->maximize (ui->win);
        else
            ui->win->start_move (ui->win);
        ui->press_button = 0;
    }
    return h;
}

// One full pass: draws everything and acts on ui->in.
static void
pass (Ui * ui)
{
    Canvas * c = &ui->cv;
    int      top, th, w, h;
    View     v;
    Rect     body, r;

    c->clip    = {0, 0, c->w, c->h};
    ui->cursor = CUR_ARROW;
    ui->tip[0] = 0;
    if (ui->job) {
        ui->on_top = false;
        draw_job (ui);
        return;
    }
    fill (c, c->clip, C_BG);
    ui->on_top = false;
    top        = ui->win && ui->win->needs_bar ? draw_titlebar (ui) : 0;
    v          = ui->view;
    th         = sc (ui, 44);
    draw_toolbar (ui, {0, top, c->w, th});
    body = {0, top + th, c->w, c->h - top - th};
    if (ui->view == v && !ui->job) {        // the toolbar may have switched screens
        if (v == V_DRIVES)
            draw_drives (ui, body);
        else if (v == V_SCANNING)
            draw_scanning (ui, body);
        else
            draw_main (ui, body);
    }
    if (ui->job)
        return;
    if (modal (ui)) {
        // Whatever opened it in this pass must not also act inside it.
        ui->on_top = true;
        c->clip    = {0, 0, c->w, c->h};
        if (ui->view != V_MAIN)
            ui->menu = MENU_NONE, ui->confirm = false;
        else if (ui->confirm)
            draw_confirm (ui);
        else if (!(ui->in.down && !ui->press_modal))
            draw_menu (ui);
        ui->on_top = false;
    }
    if (ui->job)
        return;
    if (ui->tip[0]) {
        w = text_width (ui->tip, strlen (ui->tip), small (ui)) + sc (ui, 16);
        h = sc (ui, 24);
        r = {min (ui->in.mx, c->w - w - 2), ui->in.my + sc (ui, 20), w, h};
        round_rect (c, {r.x - 1, r.y - 1, w + 2, h + 2}, sc (ui, 5), 0x55554f);
        round_rect (c, r, sc (ui, 4), 0x0d0d0d);
        text_in (c, r, ui->tip, small (ui), C_INK, CENTER);
    }
    draw_toast (ui);
}

// ---------------------------------------------------------------- keyboard

static void
close_dir_or_up (Ui * ui)
{
    Tree * t = tr (ui);
    Node & n = t->nodes[ui->sel];
    if ((n.flags & F_OPEN) && n.count)
        n.flags &= (u8) ~F_OPEN, ui->rows_stale = true;
    else if (ui->sel)
        select_node (ui, n.parent);
}

static void
tree_key (Ui * ui, const Event & e)
{
    Tree * t = tr (ui);
    i64    to, page;
    Node * n;
    size_t at = 0;

    if (ui->rows_stale)
        build_rows (ui);
    while (at + 1 < ui->rows.n && ui->rows[at].node != ui->sel)
        at++;
    to   = -1;
    page = max (1, (int) ((float) ui->cv.h * (ui->folded ? 1 : 1 - ui->split_y)) / sc (ui, 24) - 6);
    switch (e.key) {
        case KEY_UP:
            to = (i64) at - 1;
            break;
        case KEY_DOWN:
            to = (i64) at + 1;
            break;
        case KEY_PGUP:
            to = max ((i64) 0, (i64) at - page);
            break;
        case KEY_PGDN:
            to = (i64) at + page;
            break;
        case KEY_HOME:
            to = 0;
            break;
        case KEY_END:
            to = (i64) ui->rows.n - 1;
            break;
        case KEY_LEFT:
            close_dir_or_up (ui);
            break;
        case KEY_RIGHT: {
            n = &t->nodes[ui->sel];
            if (!n->count)
                break;
            if (n->flags & F_OPEN)
                select_node (ui, n->first);
            else
                n->flags |= F_OPEN, ui->rows_stale = true;
            break;
        }
        case KEY_ENTER:
            zoom_to (ui, ui->sel);
            break;
        case KEY_BACKSPACE:
            if (ui->zoom) {
                ui->sel = ui->zoom;
                zoom_to (ui, t->nodes[ui->zoom].parent);
            }
            break;
        case KEY_DELETE:
            ask_remove (ui, ui->sel, false);
            break;
        case KEY_MENU:
            ui->menu      = MENU_NODE;
            ui->menu_node = ui->sel;
            ui->menu_x    = ui->cv.w / 4;
            ui->menu_y    = ui->cv.h / 3;
            break;
        default:
            if (e.text == '/') {
                ui->tab        = TAB_FILES;
                ui->folded     = false;
                ui->focus      = FOCUS_SEARCH;
                ui->search.all = ui->search.n > 0;
            }
    }
    if (to >= 0)
        select_node (ui, ui->rows[(size_t) min (to, (i64) ui->rows.n - 1)].node);
}

static void
key (Ui * ui, const Event & e)
{
    bool ctrl   = e.mods & MOD_CTRL;
    char letter = e.key < 128 ? lower ((char) e.key) : 0;
    if (ui->job) {
        if (e.key == KEY_ESC)
            stop_job (ui);
        return;
    }
    if (ui->confirm) {
        // Enter deliberately does not confirm.
        if (e.key == KEY_ESC)
            ui->confirm = false;
        return;
    }
    if (ui->menu) {
        if (e.key == KEY_ESC)
            ui->menu = MENU_NONE;
        return;
    }
    if (ctrl && letter == 'q' && ui->win)
        ui->win->closed = true;
    if (ctrl && letter == 'l' && ui->view != V_SCANNING) {
        ui->focus    = FOCUS_PATH;
        ui->path.all = ui->path.n > 0;
        return;
    }
    if (ui->view == V_SCANNING) {
        if (e.key == KEY_ESC)
            scan_stop (&ui->scan);
        return;
    }
    if (ui->focus == FOCUS_PATH) {
        if (e.key == KEY_ENTER)
            ui_scan (ui, ui->path.s);
        else if (e.key == KEY_ESC && ui->view == V_MAIN) {
            edit_set (&ui->path, tr (ui)->names);
            ui->focus = FOCUS_TREE;
        } else
            edit_key (&ui->path, e);
        return;
    }
    if (ui->view != V_MAIN)
        return;
    if (e.key == KEY_F5 || (ctrl && letter == 'r')) {
        ui_scan (ui, tr (ui)->names);
        return;
    }
    if (ctrl && letter == 'f') {
        ui->tab        = TAB_FILES;
        ui->folded     = false;
        ui->focus      = FOCUS_SEARCH;
        ui->search.all = ui->search.n > 0;
        return;
    }
    if (ui->focus == FOCUS_SEARCH) {
        if (e.key == KEY_ESC || e.key == KEY_ENTER)
            ui->focus = FOCUS_TREE;
        else if (edit_key (&ui->search, e))
            start_search (ui);
        return;
    }
    if (ctrl && letter == 'c')
        copy_path (ui, ui->sel);
    else if (!ctrl)
        tree_key (ui, e);
}

// ---------------------------------------------------------------- public

Ui *
ui_new (int notify_fd)
{
    Ui * ui = (Ui *) calloc (1, sizeof (Ui));
    if (!ui)
        die ("out of memory");
    ui->notify_fd = notify_fd;
    ui->scale     = 1;
    ui->split_x   = 0.38f;
    ui->split_y   = 0.33f;
    show_drives (ui);
    return ui;
}

void
ui_attach (Ui * ui, Window * win)
{
    ui->win = win;
}

void
ui_size (Ui * ui, int w, int h, float scale)
{
    w = max (w, 1), h = max (h, 1);
    if (w != ui->cv.w || h != ui->cv.h || scale != ui->scale)
        ui->map_stale = true;
    canvas_resize (&ui->cv, w, h);
    ui->scale = scale;
    ui->dirty = true;
}

void
ui_event (Ui * ui, const Event & e)
{
    u64 now;

    ui->dirty = true;
    if (e.type == EV_KEY)
        return key (ui, e);
    if (e.type == EV_RESIZE)
        return;
    ui->in.mx     = e.x;
    ui->in.my     = e.y;
    ui->in.inside = e.type != EV_LEAVE || ui->in.held;
    if (e.type == EV_LEAVE || e.type == EV_MOVE)
        return;
    if (e.type == EV_WHEEL) {
        ui->in.wheel += e.wheel;
        return;
    }
    if (e.type == EV_DOWN) {
        now           = now_ns ();
        ui->in.down   = e.button;
        ui->in.held   = true;
        ui->in.dbl    = e.button == 1 && now - ui->last_down < 400000000ull && abs (e.x - ui->last_x) < sc (ui, 5) && abs (e.y - ui->last_y) < sc (ui, 5);
        ui->last_down = ui->in.dbl || e.button != 1 ? 0 : now;
        ui->last_x = ui->press_x = e.x;
        ui->last_y = ui->press_y = e.y;
        ui->press_button         = e.button;
        ui->press_modal          = modal (ui);
        // A press outside a text field leaves it; the field itself takes it back.
        if (ui->view == V_MAIN && !modal (ui) && ui->focus == FOCUS_SEARCH)
            ui->focus = FOCUS_TREE;
    } else {
        ui->in.up   = e.button;
        ui->in.held = false;
    }
    pass (ui);
    if (e.type == EV_UP)
        ui->drag = DRAG_NONE;
    ui->in.down = ui->in.up = 0;
    ui->in.dbl              = false;
}

void
ui_tick (Ui * ui)
{
    u64 stop;

    if (ui->job && __atomic_load_n (&ui->job_done, __ATOMIC_ACQUIRE)) {
        pthread_join (ui->job_thread, nullptr);
        finish_job (ui);
    }
    if (ui->job)
        ui->dirty = true;        // progress
    if (ui->view == V_SCANNING) {
        ui->dirty = true;
        if (scan_state (&ui->scan) == SCAN_DONE) {
            scan_wait (&ui->scan);
            ui->view = V_MAIN;
            tree_changed (ui);
        }
    }
    if (ui->view == V_MAIN && !ui->job && ui->searching) {
        stop = now_ns () + 8000000;        // stay under one frame
        do
            search_slice (ui);
        while (ui->searching && now_ns () < stop);
    }
    if (ui->toast[0] && now_ns () > ui->toast_until)
        ui->dirty = true;
}

int
ui_timeout (const Ui * ui)
{
    u64 now;

    if (ui->searching && !ui->job && ui->view == V_MAIN)
        return 0;
    if (ui->view == V_SCANNING || ui->job)
        return 80;
    if (ui->toast[0]) {
        now = now_ns ();
        return ui->toast_until > now ? (int) ((ui->toast_until - now) / 1000000) + 1 : 0;
    }
    return -1;
}

bool
ui_dirty (const Ui * ui)
{
    return ui->dirty;
}
bool
ui_busy (const Ui * ui)
{
    return ui->view == V_SCANNING || ui->job || ui->searching;
}

const Canvas *
ui_draw (Ui * ui)
{
    ui->dirty = false;
    pass (ui);
    ui->in.wheel = 0;
    if (ui->win)
        ui->win->set_cursor (ui->win, ui->cursor);
    return &ui->cv;
}

void
ui_free (Ui * ui)
{
    if (ui->job) {
        stop_job (ui);
        pthread_join (ui->job_thread, nullptr);
    }
    ui->del.info.release ();
    scan_reset (&ui->scan);
    free (ui->cv.px);
    free (ui->map.px);
    ui->drives.release ();
    ui->tmp.release ();
    ui->rows.release ();
    ui->tiles.release ();
    ui->found.release ();
    free (ui);
}
