#include "window.h"
#include "scan.h"        // NowNs
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// What each object id refers to, for routing events.
enum Obj : u8 {
    OB_NONE,
    OB_DISPLAY,
    OB_REGISTRY,
    OB_SYNC,
    OB_FRAME,
    OB_BUFFER,
    OB_SURFACE,
    OB_SEAT,
    OB_POINTER,
    OB_KEYBOARD,
    OB_WM,
    OB_XDG_SURFACE,
    OB_TOPLEVEL,
    OB_DECORATION,
    OB_FRACTION,
    OB_DATA_DEVICE,
    OB_DATA_SOURCE,
    OB_SILENT,
};

struct Buffer {
    u32    id;
    u32 *  px;
    size_t bytes;
    int    w, h;
    bool   busy;
};

struct Wl {
    Window   win;        // must stay first
    int      sock;
    u8       in[1 << 17];
    size_t   in_n;
    int      fds[64];
    int      nfds;
    Vec<u8>  kinds;
    Vec<u32> free_ids;
    bool     synced;

    u32 registry, compositor, shm, seat, wm, deco_mgr, viewporter, fraction_mgr, shape_mgr, data_mgr;
    u32 seat_ver, compositor_ver;
    u32 surface, xdg_surface, toplevel, viewport, pointer, keyboard, shape_dev, data_dev, source;
    u32 cursor_surface, cursor_buffer;

    Buffer buf[3];
    int    lw, lh;        // logical size
    int    next_w, next_h;
    int    scale120;
    int    int_scale;
    bool   configured, frame_pending, maximized;
    u32    serial, enter_serial;
    Cursor cursor;
    int    mx, my;

    float axis;
    float axis120;
    bool  axis_wheel;

    u32 syms[256][4][4];        // keycode, group, level
    u32 mods, group;
    int rep_rate, rep_delay;
    u32 rep_key;
    u64 rep_at;

    char * clip;
};

// ---------------------------------------------------------------- sending

struct Msg {
    u8     b[4096];
    size_t n;
    int    fd;
};
static Msg
NewMsg (u32 obj, u32 op)
{
    Msg m;
    memcpy (m.b, &obj, 4);
    memcpy (m.b + 4, &op, 4);
    m.n  = 8;
    m.fd = -1;
    return m;
}
static Msg &
AddU32 (Msg & m, u32 v)
{
    memcpy (m.b + m.n, &v, 4);
    m.n += 4;
    return m;
}
static Msg &
AddStr (Msg & m, const char * s)
{
    size_t len = Min (strlen (s) + 1, (size_t) 2048);
    AddU32 (m, (u32) len);
    memset (m.b + m.n, 0, (len + 3) & ~3ull);
    memcpy (m.b + m.n, s, len - 1);
    m.n += (len + 3) & ~3ull;
    return m;
}
static void
Send (Wl * w, Msg & m)
{
    u32                           op;
    struct iovec                  io;
    struct msghdr                 h;
    alignas (struct cmsghdr) char ctl[CMSG_SPACE (sizeof (int))];
    struct cmsghdr *              c;
    ssize_t                       r;
    size_t                        off = 0;

    memcpy (&op, m.b + 4, 4);
    op |= (u32) m.n << 16;
    memcpy (m.b + 4, &op, 4);
    while (off < m.n && !w->win.closed) {
        io           = {m.b + off, m.n - off};
        h            = {};
        h.msg_iov    = &io;
        h.msg_iovlen = 1;
        memset (ctl, 0, sizeof ctl);
        if (m.fd >= 0 && off == 0) {
            h.msg_control    = ctl;
            h.msg_controllen = sizeof ctl;
            c                = CMSG_FIRSTHDR (&h);
            c->cmsg_level    = SOL_SOCKET;
            c->cmsg_type     = SCM_RIGHTS;
            c->cmsg_len      = CMSG_LEN (sizeof (int));
            memcpy (CMSG_DATA (c), &m.fd, sizeof (int));
        }
        r = sendmsg (w->sock, &h, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            w->win.closed = true;
            return;
        }
        off += (size_t) r;
    }
}
static void
Request (Wl * w, u32 obj, u32 op)
{
    Msg m = NewMsg (obj, op);
    Send (w, m);
}
static void
Request1 (Wl * w, u32 obj, u32 op, u32 a)
{
    Msg m = NewMsg (obj, op);
    Send (w, AddU32 (m, a));
}
static void
Request2 (Wl * w, u32 obj, u32 op, u32 a, u32 b)
{
    Msg m = NewMsg (obj, op);
    Send (w, AddU32 (AddU32 (m, a), b));
}
static void
Request3 (Wl * w, u32 obj, u32 op, u32 a, u32 b, u32 c)
{
    Msg m = NewMsg (obj, op);
    Send (w, AddU32 (AddU32 (AddU32 (m, a), b), c));
}
static void
Request4 (Wl * w, u32 obj, u32 op, u32 a, u32 b, u32 c, u32 d)
{
    Msg m = NewMsg (obj, op);
    Send (w, AddU32 (AddU32 (AddU32 (AddU32 (m, a), b), c), d));
}

// Ids must be dense, so ones the server has released are reused.
static u32
NewId (Wl * w, Obj kind)
{
    u32 id;

    if (w->free_ids.n) {
        id           = w->free_ids[--w->free_ids.n];
        w->kinds[id] = kind;
        return id;
    }
    w->kinds.Push (kind);
    return (u32) w->kinds.n - 1;
}

// ---------------------------------------------------------------- buffers

static u32
MakeBuffer (Wl * w, int bw, int bh, u32 format, Obj kind, u32 ** px)
{
    size_t bytes = (size_t) bw * (size_t) bh * 4;
    int    fd    = memfd_create ("cleaner", MFD_CLOEXEC);
    void * p;
    u32    pool, id;
    Msg    m, b;

    if (fd < 0 || ftruncate (fd, (off_t) bytes) < 0)
        Die ("cannot allocate window memory");
    p = mmap (nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        Die ("cannot map window memory");
    *px  = (u32 *) p;
    pool = NewId (w, OB_SILENT);
    m    = NewMsg (w->shm, 0);
    AddU32 (AddU32 (m, pool), (u32) bytes);
    m.fd = fd;
    Send (w, m);
    id = NewId (w, kind);
    b  = NewMsg (pool, 0);
    AddU32 (AddU32 (AddU32 (AddU32 (AddU32 (AddU32 (b, id), 0), (u32) bw), (u32) bh), (u32) bw * 4), format);
    Send (w, b);
    Request (w, pool, 1);
    close (fd);
    return id;
}

static Buffer *
TakeBuffer (Wl * w)
{
    Buffer * b;

    for (b = w->buf; b < ArrayEnd (w->buf); b++) {
        if (b->busy)
            continue;
        if (b->id && (b->w != w->win.w || b->h != w->win.h)) {
            Request (w, b->id, 0);
            munmap (b->px, b->bytes);
            *b = Buffer{};
        }
        if (!b->id) {
            b->w     = w->win.w;
            b->h     = w->win.h;
            b->bytes = (size_t) b->w * (size_t) b->h * 4;
            b->id    = MakeBuffer (w, b->w, b->h, 1, OB_BUFFER, &b->px);
        }
        return b;
    }
    return nullptr;
}

static bool
WlReady (Window * win)
{
    Wl *     w = (Wl *) win;
    Buffer * b;

    if (!w->configured || w->frame_pending)
        return false;
    for (b = w->buf; b < ArrayEnd (w->buf); b++)
        if (!b->busy)
            return true;
    return false;
}

static void
WlPresent (Window * win, const Canvas * c)
{
    Wl *     w = (Wl *) win;
    Buffer * b;

    if (c->w != win->w || c->h != win->h)
        return;
    b = TakeBuffer (w);
    if (!b)
        return;
    memcpy (b->px, c->px, b->bytes);
    b->busy = true;
    if (w->viewport)
        Request2 (w, w->viewport, 2, (u32) w->lw, (u32) w->lh);
    else if (w->compositor_ver >= 3)
        Request1 (w, w->surface, 8, (u32) w->int_scale);
    Request3 (w, w->surface, 1, b->id, 0, 0);
    if (w->compositor_ver >= 4)
        Request4 (w, w->surface, 9, 0, 0, (u32) b->w, (u32) b->h);
    else
        Request4 (w, w->surface, 2, 0, 0, (u32) w->lw, (u32) w->lh);
    Request1 (w, w->surface, 3, NewId (w, OB_FRAME));
    w->frame_pending = true;
    Request (w, w->surface, 6);
}

// ---------------------------------------------------------------- cursor

static void
ApplyCursor (Wl * w)
{
    u32 *            px;
    int              i;
    static const u32 shape[CUR_COUNT] = {1, 4, 9, 26, 27};
    Canvas           c                = {};
    const float      big[7][2]        = {{1, 1}, {1, 19}, {5.5f, 15}, {14, 14}};
    const float      small[7][2]      = {{2.5f, 4.5f}, {2.5f, 15.8f}, {5.2f, 13.3f}, {10.5f, 12.6f}};

    if (!w->pointer || !w->enter_serial)
        return;
    if (w->shape_dev) {
        Request2 (w, w->shape_dev, 1, w->enter_serial, shape[w->cursor]);
        return;
    }
    if (!w->cursor_surface) {        // no themed cursors: draw one arrow ourselves
        w->cursor_buffer = MakeBuffer (w, 24, 24, 0, OB_SILENT, &px);
        CanvasResize (&c, 24, 24);
        Poly (&c, big, 4, 0xffffff);
        for (i = 0; i < 24 * 24; i++)
            px[i] = (c.px[i] & 0xff) * 0x01010101u;        // premultiplied white
        memset (c.px, 0, 24 * 24 * 4);
        Poly (&c, small, 4, 0xffffff);
        for (i = 0; i < 24 * 24; i++)
            px[i] = (px[i] & 0xff000000) | Mix (px[i] & 0xffffff, 0x101010, (int) (c.px[i] & 0xff));
        free (c.px);
        munmap (px, 24 * 24 * 4);
        w->cursor_surface = NewId (w, OB_SILENT);
        Request1 (w, w->compositor, 0, w->cursor_surface);
        Request3 (w, w->cursor_surface, 1, w->cursor_buffer, 0, 0);
        Request4 (w, w->cursor_surface, 2, 0, 0, 24, 24);
        Request (w, w->cursor_surface, 6);
    }
    Request4 (w, w->pointer, 0, w->enter_serial, w->cursor_surface, 1, 1);
}

static void
WlSetCursor (Window * win, Cursor c)
{
    Wl * w = (Wl *) win;
    if (w->cursor == c)
        return;
    w->cursor = c;
    ApplyCursor (w);
}

// ---------------------------------------------------------------- keyboard

static void
KeyEvent (Wl * w, u32 code)
{
    u32         g, lv, base, sym, ch, k;
    const u32 * s;
    bool        shift, caps, altgr;
    Event       e = {};

    if (code > 255)
        return;
    g     = w->group < 4 && (w->syms[code][w->group][0]) ? w->group : 0;
    s     = w->syms[code][g];
    shift = w->mods & 1;
    caps  = w->mods & 2;
    altgr = w->mods & 0x80;
    lv    = altgr ? 2 : 0;
    base  = s[0];
    sym   = s[lv + (shift ? 1 : 0)];
    ch    = KeysymChar (s[0]);
    if (caps && !altgr && KeysymChar (s[1]) != ch && ch != 0 && (Lower ((char) ch) >= 'a' && Lower ((char) ch) <= 'z') && ch < 128)
        sym = s[shift ? 0 : 1];
    if (!sym)
        sym = s[shift ? 1 : 0];
    if (!sym)
        sym = base;
    if ((w->mods & 0x10) && s[1] >= 0xffaa && s[1] <= 0xffb9)
        base = sym = s[1];        // Num Lock
    if (!base)
        return;
    e.type = EV_KEY;
    e.mods = ModsFrom (w->mods);
    // On a layout without Latin letters, shortcuts use another group's letter.
    e.key = base;
    if (e.mods & MOD_CTRL)
        for (k = 0; k < 4 && !(e.key < 128 && e.key); k++)
            if (w->syms[code][k][0])
                e.key = w->syms[code][k][0];
    e.text = e.mods & (MOD_CTRL | MOD_ALT) ? 0 : KeysymChar (sym);
    w->win.events.Push (e);
}

// ---------------------------------------------------------------- receiving

static void
PointerEvent (Wl * w, EventType t, u32 button = 0, float wheel = 0)
{
    Event e  = {};
    e.type   = t;
    e.button = (u8) button;
    e.x      = w->mx;
    e.y      = w->my;
    e.wheel  = wheel;
    e.mods   = ModsFrom (w->mods);
    w->win.events.Push (e);
}

static void
Resized (Wl * w)
{
    int   s  = w->viewport ? w->scale120 : w->int_scale * 120;
    int   nw = (w->lw * s + 60) / 120, nh = (w->lh * s + 60) / 120;
    float sc = (float) s / 120;
    Event e  = {};

    if (nw == w->win.w && nh == w->win.h && sc == w->win.scale)
        return;
    w->win.w     = nw;
    w->win.h     = nh;
    w->win.scale = sc;
    e.type       = EV_RESIZE;
    w->win.events.Push (e);
}

static void
FlushAxis (Wl * w)
{
    float px;

    if (w->axis == 0 && w->axis120 == 0)
        return;
    px = w->axis120 != 0 ? w->axis120 / 120 * 60 : w->axis_wheel ? w->axis * 4 :
                                                                   w->axis;
    PointerEvent (w, EV_WHEEL, 0, px);
    w->axis = w->axis120 = 0;
    w->axis_wheel        = false;
}

static u32
Bind (Wl * w, u32 name, const char * iface, u32 ver, Obj kind)
{
    u32 id = NewId (w, kind);
    Msg m  = NewMsg (w->registry, 0);
    AddStr (AddU32 (m, name), iface);
    Send (w, AddU32 (AddU32 (m, ver), id));
    return id;
}

static int
TakeFd (Wl * w)
{
    int fd;

    if (!w->nfds)
        return -1;
    fd = w->fds[0];
    w->nfds--;
    memmove (w->fds, w->fds + 1, (size_t) w->nfds * sizeof (int));
    return fd;
}

static bool
SameText (const char * a, const char * b)
{
    return !strcmp (a, b);
}

// Takes a position in the protocol's 24.8 fixed-point format.
static void
PlacePointer (Wl * w, u32 fx, u32 fy)
{
    w->mx = (int) ((float) (i32) fx / 256 * w->win.scale);
    w->my = (int) ((float) (i32) fy / 256 * w->win.scale);
}

static void
OnMessage (Wl * w, u32 obj, u32 op, const u8 * b, size_t n)
{
    u32           a[8] = {};
    Obj           kind;
    const char *  iface;
    u32           ver, st, btn, code;
    Buffer *      bf;
    size_t        i, before, len, off;
    int           fd;
    char *        m, *text;
    ssize_t       r;
    struct pollfd pf;
    Event         e = {};        // every acknowledged configure needs a commit

    memcpy (a, b, Min (n, sizeof a));
    // Events on ids the server made (clipboard offers) are of no interest.
    kind = obj < w->kinds.n ? (Obj) w->kinds[obj] : OB_NONE;
    switch (kind) {
        case OB_DISPLAY:
            if (op == 0) {
                fprintf (stderr, "cleaner: wayland error on object %u, code %u: %.*s\n", a[0], a[1], (int) (n > 12 ? n - 12 : 0), b + 12);
                w->win.closed = true;
            } else if (op == 1 && a[0] < w->kinds.n) {
                w->kinds[a[0]] = OB_NONE;
                w->free_ids.Push (a[0]);
            }
            break;
        case OB_REGISTRY: {
            if (op != 0 || n < 12 || a[1] == 0 || a[1] > n - 12)
                break;
            iface = (const char *) b + 8;
            if (iface[a[1] - 1])
                break;
            memcpy (&ver, b + 8 + ((a[1] + 3) & ~3u), 4);
            if (SameText (iface, "wl_compositor"))
                w->compositor = Bind (w, a[0], iface, w->compositor_ver = Min (ver, 6u), OB_SILENT);
            else if (SameText (iface, "wl_shm"))
                w->shm = Bind (w, a[0], iface, 1, OB_SILENT);
            else if (SameText (iface, "wl_seat") && !w->seat)
                w->seat = Bind (w, a[0], iface, w->seat_ver = Min (ver, 8u), OB_SEAT);
            else if (SameText (iface, "xdg_wm_base"))
                w->wm = Bind (w, a[0], iface, 1, OB_WM);
            else if (SameText (iface, "zxdg_decoration_manager_v1"))
                w->deco_mgr = Bind (w, a[0], iface, 1, OB_SILENT);
            else if (SameText (iface, "wp_viewporter"))
                w->viewporter = Bind (w, a[0], iface, 1, OB_SILENT);
            else if (SameText (iface, "wp_fractional_scale_manager_v1"))
                w->fraction_mgr = Bind (w, a[0], iface, 1, OB_SILENT);
            else if (SameText (iface, "wp_cursor_shape_manager_v1"))
                w->shape_mgr = Bind (w, a[0], iface, 1, OB_SILENT);
            else if (SameText (iface, "wl_data_device_manager"))
                w->data_mgr = Bind (w, a[0], iface, 1, OB_SILENT);
            break;
        }
        case OB_SYNC:
            w->synced = true;
            break;
        case OB_FRAME:
            w->frame_pending = false;
            break;
        case OB_BUFFER:
            for (bf = w->buf; bf < ArrayEnd (w->buf); bf++)
                if (bf->id == obj)
                    bf->busy = false;
            break;
        case OB_SURFACE:
            if (op == 2 && a[0] >= 1 && a[0] <= 8 && !w->viewport) {
                w->int_scale = (int) a[0];
                if (w->configured)
                    Resized (w);
            }
            break;
        case OB_FRACTION:
            if (op == 0 && a[0] >= 30 && a[0] <= 1200) {
                w->scale120 = (int) a[0];
                if (w->configured)
                    Resized (w);
            }
            break;
        case OB_WM:
            if (op == 0)
                Request1 (w, w->wm, 3, a[0]);
            break;
        case OB_TOPLEVEL:
            if (op == 0) {
                w->next_w    = (int) a[0];
                w->next_h    = (int) a[1];
                w->maximized = false;
                for (i = 12; i + 4 <= n; i += 4) {
                    memcpy (&st, b + i, 4);
                    if (st == 1)
                        w->maximized = true;
                }
            } else if (op == 1) {
                w->win.closed = true;
            }
            break;
        case OB_XDG_SURFACE:
            if (op == 0) {
                Request1 (w, w->xdg_surface, 4, a[0]);
                if (w->next_w > 0 && w->next_h > 0)
                    w->lw = Min (w->next_w, 16384), w->lh = Min (w->next_h, 16384);
                w->configured = true;
                Resized (w);
                e.type = EV_RESIZE;
                w->win.events.Push (e);
            }
            break;
        case OB_DECORATION:
            if (op == 0)
                w->win.needs_bar = a[0] != 2;
            break;
        case OB_SEAT:
            if (op == 0) {
                if ((a[0] & 1) && !w->pointer) {
                    w->pointer = NewId (w, OB_POINTER);
                    Request1 (w, w->seat, 0, w->pointer);
                    if (w->shape_mgr) {
                        w->shape_dev = NewId (w, OB_SILENT);
                        Request2 (w, w->shape_mgr, 1, w->shape_dev, w->pointer);
                    }
                }
                if ((a[0] & 2) && !w->keyboard) {
                    w->keyboard = NewId (w, OB_KEYBOARD);
                    Request1 (w, w->seat, 1, w->keyboard);
                }
            }
            break;
        case OB_POINTER: {
            if (op == 0) {
                w->enter_serial = a[0];
                PlacePointer (w, a[2], a[3]);
                ApplyCursor (w);
                PointerEvent (w, EV_MOVE);
            } else if (op == 1) {
                PointerEvent (w, EV_LEAVE);
            } else if (op == 2) {
                PlacePointer (w, a[1], a[2]);
                PointerEvent (w, EV_MOVE);
            } else if (op == 3) {
                w->serial = a[0];
                btn       = a[2] == 0x110 ? 1 : a[2] == 0x111 ? 3 :
                                            a[2] == 0x112     ? 2 :
                                                                0;
                if (btn)
                    PointerEvent (w, a[3] ? EV_DOWN : EV_UP, btn);
            } else if (op == 4 && a[1] == 0) {
                w->axis += (float) (i32) a[2] / 256;
                if (w->seat_ver < 5)
                    w->axis_wheel = true, FlushAxis (w);
            } else if (op == 5) {
                FlushAxis (w);
            } else if (op == 6) {
                w->axis_wheel = a[0] == 0;
            } else if (op == 9 && a[0] == 0) {
                w->axis120 += (float) (i32) a[1];
            }
            break;
        }
        case OB_KEYBOARD:
            if (op == 0) {
                fd = TakeFd (w);
                if (fd < 0)
                    break;
                if (a[0] == 1 && a[1] > 1 && a[1] < (16u << 20)) {
                    m = (char *) mmap (nullptr, a[1], PROT_READ, MAP_PRIVATE, fd, 0);
                    if (m != MAP_FAILED) {
                        text = (char *) malloc (a[1] + 1);
                        if (!text)
                            Die ("out of memory");
                        memcpy (text, m, a[1]);
                        text[a[1]] = 0;
                        XkbParse (text, w->syms);
                        free (text);
                        munmap (m, a[1]);
                    }
                }
                close (fd);
            } else if (op == 2) {
                w->rep_key = 0;
                w->mods    = 0;
            } else if (op == 3) {
                w->serial = a[0];
                code      = a[2] + 8;
                if (a[3]) {
                    before = w->win.events.n;
                    KeyEvent (w, code);
                    if (w->win.events.n > before && w->rep_rate > 0) {
                        w->rep_key = code;
                        w->rep_at  = NowNs () + (u64) w->rep_delay * 1000000;
                    }
                } else if (w->rep_key == code) {
                    w->rep_key = 0;
                }
            } else if (op == 4) {
                w->mods  = a[1] | a[2] | a[3];
                w->group = a[4];
            } else if (op == 5) {
                w->rep_rate  = (int) a[0];
                w->rep_delay = (int) a[1];
            }
            break;
        case OB_DATA_DEVICE:
            if (op == 5 && a[0])
                Request (w, a[0], 2);        // we never paste; drop the offer
            break;
        case OB_DATA_SOURCE:
            if (op == 1) {
                fd = TakeFd (w);
                if (fd < 0)
                    break;
                len = w->clip && obj == w->source ? strlen (w->clip) : 0;
                off = 0;
                fcntl (fd, F_SETFL, O_NONBLOCK);
                while (off < len) {
                    r = write (fd, w->clip + off, len - off);
                    if (r > 0) {
                        off += (size_t) r;
                        continue;
                    }
                    pf = {fd, POLLOUT, 0};
                    if (r < 0 && errno == EAGAIN && poll (&pf, 1, 200) > 0)
                        continue;
                    break;
                }
                close (fd);
            } else if (op == 2) {
                Request (w, obj, 1);
                if (w->source == obj)
                    w->source = 0;
            }
            break;
        default:
            break;
    }
}

static void
Pump (Wl * w, bool block)
{
    struct iovec                  io;
    alignas (struct cmsghdr) char ctl[CMSG_SPACE (sizeof (int) * 28)];
    struct msghdr                 h;
    ssize_t                       r;
    struct cmsghdr *              c;
    size_t                        k, i, at, len;
    int                           fd;
    u32                           hd[2];

    while (!w->win.closed) {
        io               = {w->in + w->in_n, sizeof w->in - w->in_n};
        h                = {};
        h.msg_iov        = &io;
        h.msg_iovlen     = 1;
        h.msg_control    = ctl;
        h.msg_controllen = sizeof ctl;
        r                = recvmsg (w->sock, &h, MSG_CMSG_CLOEXEC | (block ? 0 : MSG_DONTWAIT));
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno == EAGAIN)
            return;
        if (r <= 0) {
            w->win.closed = true;
            return;
        }
        for (c = CMSG_FIRSTHDR (&h); c; c = CMSG_NXTHDR (&h, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
                continue;
            k = (c->cmsg_len - CMSG_LEN (0)) / sizeof (int);
            for (i = 0; i < k; i++) {
                memcpy (&fd, CMSG_DATA (c) + i * sizeof (int), sizeof (int));
                if (w->nfds < 64)
                    w->fds[w->nfds++] = fd;
                else
                    close (fd);
            }
        }
        w->in_n += (size_t) r;
        at = 0;
        while (w->in_n - at >= 8) {
            memcpy (hd, w->in + at, 8);
            len = hd[1] >> 16;
            if (len < 8 || (len & 3)) {
                w->win.closed = true;
                return;
            }
            if (w->in_n - at < len)
                break;
            OnMessage (w, hd[0], hd[1] & 0xffff, w->in + at + 8, len - 8);
            at += len;
        }
        memmove (w->in, w->in + at, w->in_n - at);
        w->in_n -= at;
        if (block)
            return;
    }
}

static void
WlDispatch (Window * win)
{
    Wl * w = (Wl *) win;
    u64  now;

    Pump (w, false);
    now = NowNs ();
    if (w->rep_key && w->rep_rate > 0 && now >= w->rep_at) {
        KeyEvent (w, w->rep_key);
        w->rep_at = Max<u64> (w->rep_at + 1000000000ull / (u64) w->rep_rate, now);
    }
}

static int
WlTimeout (Window * win)
{
    Wl * w = (Wl *) win;
    u64  now;

    if (!w->rep_key || w->rep_rate <= 0)
        return -1;
    now = NowNs ();
    return w->rep_at <= now ? 0 : (int) ((w->rep_at - now) / 1000000) + 1;
}

static bool
Roundtrip (Wl * w)
{
    w->synced = false;
    Request1 (w, 1, 0, NewId (w, OB_SYNC));
    while (!w->synced && !w->win.closed)
        Pump (w, true);
    return !w->win.closed;
}

// ---------------------------------------------------------------- requests from the UI

static void
WlCopy (Window * win, const char * text)
{
    Wl *                      w = (Wl *) win;
    const char * const *      t;
    Msg                       m;
    static const char * const mime[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT"};

    if (!w->data_dev || !w->serial)
        return;
    free (w->clip);
    w->clip   = strdup (text);
    w->source = NewId (w, OB_DATA_SOURCE);
    Request1 (w, w->data_mgr, 0, w->source);
    for (t = mime; t < ArrayEnd (mime); t++) {
        m = NewMsg (w->source, 0);
        Send (w, AddStr (m, *t));
    }
    Request2 (w, w->data_dev, 1, w->source, w->serial);
}
static void
WlMove (Window * win)
{
    Wl * w = (Wl *) win;
    Request2 (w, w->toplevel, 5, w->seat, w->serial);
}
static void
WlResize (Window * win, int edges)
{
    Wl * w = (Wl *) win;
    Request3 (w, w->toplevel, 6, w->seat, w->serial, (u32) edges);
}
static void
WlMinimize (Window * win)
{
    Request (((Wl *) win), ((Wl *) win)->toplevel, 13);
}
static void
WlMaximize (Window * win)
{
    Wl * w = (Wl *) win;
    Request (w, w->toplevel, w->maximized ? 10 : 9);
}

Window *
WaylandOpen (const char * title, int width, int height)
{
    const char *       name = getenv ("WAYLAND_DISPLAY"), *run = getenv ("XDG_RUNTIME_DIR");
    int                n, s;
    Wl *               w;
    Msg                t, a;
    u32                d;
    struct sockaddr_un sa = {};

    if (!name || !*name || (name[0] != '/' && !run))
        return nullptr;
    sa.sun_family = AF_UNIX;
    n             = name[0] == '/' ? snprintf (sa.sun_path, sizeof sa.sun_path, "%s", name) : snprintf (sa.sun_path, sizeof sa.sun_path, "%s/%s", run, name);
    if (n >= (int) sizeof sa.sun_path)
        return nullptr;
    s = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return nullptr;
    if (connect (s, (struct sockaddr *) &sa, sizeof sa) < 0) {
        close (s);
        return nullptr;
    }
    w = (Wl *) calloc (1, sizeof (Wl));
    if (!w)
        Die ("out of memory");
    w->sock = s;
    w->kinds.Push (OB_NONE);
    w->kinds.Push (OB_DISPLAY);
    w->scale120  = 120;
    w->int_scale = 1;
    w->lw        = width;
    w->lh        = height;
    w->rep_rate  = 25;
    w->rep_delay = 600;
    w->win       = {"wayland", s, 0, 0, 1, false, true, {}, WlDispatch, WlTimeout, WlReady, WlPresent, WlSetCursor, WlCopy, WlMove, WlResize, WlMinimize, WlMaximize};

    w->registry = NewId (w, OB_REGISTRY);
    Request1 (w, 1, 1, w->registry);
    if (!Roundtrip (w) || !w->compositor || !w->shm || !w->wm) {
        close (s);
        free (w);
        return nullptr;
    }
    if (w->data_mgr && w->seat) {
        w->data_dev = NewId (w, OB_DATA_DEVICE);
        Request2 (w, w->data_mgr, 1, w->data_dev, w->seat);
    }
    w->surface = NewId (w, OB_SURFACE);
    Request1 (w, w->compositor, 0, w->surface);
    if (w->viewporter && w->fraction_mgr) {
        w->viewport = NewId (w, OB_SILENT);
        Request2 (w, w->viewporter, 1, w->viewport, w->surface);
        Request2 (w, w->fraction_mgr, 1, NewId (w, OB_FRACTION), w->surface);
    }
    w->xdg_surface = NewId (w, OB_XDG_SURFACE);
    Request2 (w, w->wm, 2, w->xdg_surface, w->surface);
    w->toplevel = NewId (w, OB_TOPLEVEL);
    Request1 (w, w->xdg_surface, 1, w->toplevel);
    t = NewMsg (w->toplevel, 2);
    Send (w, AddStr (t, title));
    a = NewMsg (w->toplevel, 3);
    Send (w, AddStr (a, "cleaner"));
    Request2 (w, w->toplevel, 8, 720, 480);
    if (w->deco_mgr) {
        d = NewId (w, OB_DECORATION);
        Request2 (w, w->deco_mgr, 1, d, w->toplevel);
        Request1 (w, d, 1, 2);
    }
    Request (w, w->surface, 6);
    while (!w->configured && !w->win.closed)
        Pump (w, true);
    return &w->win;
}
