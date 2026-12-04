#include "window.h"
#include "scan.h"        // now_ns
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
msg (u32 obj, u32 op)
{
    Msg m;
    memcpy (m.b, &obj, 4);
    memcpy (m.b + 4, &op, 4);
    m.n  = 8;
    m.fd = -1;
    return m;
}
static Msg &
u (Msg & m, u32 v)
{
    memcpy (m.b + m.n, &v, 4);
    m.n += 4;
    return m;
}
static Msg &
str (Msg & m, const char * s)
{
    size_t len = min (strlen (s) + 1, (size_t) 2048);
    u (m, (u32) len);
    memset (m.b + m.n, 0, (len + 3) & ~3ull);
    memcpy (m.b + m.n, s, len - 1);
    m.n += (len + 3) & ~3ull;
    return m;
}
static void
send (Wl * w, Msg & m)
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
req (Wl * w, u32 obj, u32 op)
{
    Msg m = msg (obj, op);
    send (w, m);
}
static void
req1 (Wl * w, u32 obj, u32 op, u32 a)
{
    Msg m = msg (obj, op);
    send (w, u (m, a));
}
static void
req2 (Wl * w, u32 obj, u32 op, u32 a, u32 b)
{
    Msg m = msg (obj, op);
    send (w, u (u (m, a), b));
}
static void
req3 (Wl * w, u32 obj, u32 op, u32 a, u32 b, u32 c)
{
    Msg m = msg (obj, op);
    send (w, u (u (u (m, a), b), c));
}
static void
req4 (Wl * w, u32 obj, u32 op, u32 a, u32 b, u32 c, u32 d)
{
    Msg m = msg (obj, op);
    send (w, u (u (u (u (m, a), b), c), d));
}

// Ids must be dense, so ones the server has released are reused.
static u32
new_id (Wl * w, Obj kind)
{
    u32 id;

    if (w->free_ids.n) {
        id           = w->free_ids[--w->free_ids.n];
        w->kinds[id] = kind;
        return id;
    }
    w->kinds.push (kind);
    return (u32) w->kinds.n - 1;
}

// ---------------------------------------------------------------- buffers

static u32
make_buffer (Wl * w, int bw, int bh, u32 format, Obj kind, u32 ** px)
{
    size_t bytes = (size_t) bw * (size_t) bh * 4;
    int    fd    = memfd_create ("cleaner", MFD_CLOEXEC);
    void * p;
    u32    pool, id;
    Msg    m, b;

    if (fd < 0 || ftruncate (fd, (off_t) bytes) < 0)
        die ("cannot allocate window memory");
    p = mmap (nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        die ("cannot map window memory");
    *px  = (u32 *) p;
    pool = new_id (w, OB_SILENT);
    m    = msg (w->shm, 0);
    u (u (m, pool), (u32) bytes);
    m.fd = fd;
    send (w, m);
    id = new_id (w, kind);
    b  = msg (pool, 0);
    u (u (u (u (u (u (b, id), 0), (u32) bw), (u32) bh), (u32) bw * 4), format);
    send (w, b);
    req (w, pool, 1);
    close (fd);
    return id;
}

static Buffer *
take_buffer (Wl * w)
{
    Buffer * b;

    for (b = w->buf; b < array_end (w->buf); b++) {
        if (b->busy)
            continue;
        if (b->id && (b->w != w->win.w || b->h != w->win.h)) {
            req (w, b->id, 0);
            munmap (b->px, b->bytes);
            *b = Buffer{};
        }
        if (!b->id) {
            b->w     = w->win.w;
            b->h     = w->win.h;
            b->bytes = (size_t) b->w * (size_t) b->h * 4;
            b->id    = make_buffer (w, b->w, b->h, 1, OB_BUFFER, &b->px);
        }
        return b;
    }
    return nullptr;
}

static bool
wl_ready (Window * win)
{
    Wl *     w = (Wl *) win;
    Buffer * b;

    if (!w->configured || w->frame_pending)
        return false;
    for (b = w->buf; b < array_end (w->buf); b++)
        if (!b->busy)
            return true;
    return false;
}

static void
wl_present (Window * win, const Canvas * c)
{
    Wl *     w = (Wl *) win;
    Buffer * b;

    if (c->w != win->w || c->h != win->h)
        return;
    b = take_buffer (w);
    if (!b)
        return;
    memcpy (b->px, c->px, b->bytes);
    b->busy = true;
    if (w->viewport)
        req2 (w, w->viewport, 2, (u32) w->lw, (u32) w->lh);
    else if (w->compositor_ver >= 3)
        req1 (w, w->surface, 8, (u32) w->int_scale);
    req3 (w, w->surface, 1, b->id, 0, 0);
    if (w->compositor_ver >= 4)
        req4 (w, w->surface, 9, 0, 0, (u32) b->w, (u32) b->h);
    else
        req4 (w, w->surface, 2, 0, 0, (u32) w->lw, (u32) w->lh);
    req1 (w, w->surface, 3, new_id (w, OB_FRAME));
    w->frame_pending = true;
    req (w, w->surface, 6);
}

// ---------------------------------------------------------------- cursor

static void
apply_cursor (Wl * w)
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
        req2 (w, w->shape_dev, 1, w->enter_serial, shape[w->cursor]);
        return;
    }
    if (!w->cursor_surface) {        // no themed cursors: draw one arrow ourselves
        w->cursor_buffer = make_buffer (w, 24, 24, 0, OB_SILENT, &px);
        canvas_resize (&c, 24, 24);
        poly (&c, big, 4, 0xffffff);
        for (i = 0; i < 24 * 24; i++)
            px[i] = (c.px[i] & 0xff) * 0x01010101u;        // premultiplied white
        memset (c.px, 0, 24 * 24 * 4);
        poly (&c, small, 4, 0xffffff);
        for (i = 0; i < 24 * 24; i++)
            px[i] = (px[i] & 0xff000000) | mix (px[i] & 0xffffff, 0x101010, (int) (c.px[i] & 0xff));
        free (c.px);
        munmap (px, 24 * 24 * 4);
        w->cursor_surface = new_id (w, OB_SILENT);
        req1 (w, w->compositor, 0, w->cursor_surface);
        req3 (w, w->cursor_surface, 1, w->cursor_buffer, 0, 0);
        req4 (w, w->cursor_surface, 2, 0, 0, 24, 24);
        req (w, w->cursor_surface, 6);
    }
    req4 (w, w->pointer, 0, w->enter_serial, w->cursor_surface, 1, 1);
}

static void
wl_set_cursor (Window * win, Cursor c)
{
    Wl * w = (Wl *) win;
    if (w->cursor == c)
        return;
    w->cursor = c;
    apply_cursor (w);
}

// ---------------------------------------------------------------- keyboard

static void
key_event (Wl * w, u32 code)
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
    ch    = keysym_char (s[0]);
    if (caps && !altgr && keysym_char (s[1]) != ch && ch != 0 && (lower ((char) ch) >= 'a' && lower ((char) ch) <= 'z') && ch < 128)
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
    e.mods = mods_from (w->mods);
    // On a layout without Latin letters, shortcuts use another group's letter.
    e.key = base;
    if (e.mods & MOD_CTRL)
        for (k = 0; k < 4 && !(e.key < 128 && e.key); k++)
            if (w->syms[code][k][0])
                e.key = w->syms[code][k][0];
    e.text = e.mods & (MOD_CTRL | MOD_ALT) ? 0 : keysym_char (sym);
    w->win.events.push (e);
}

// ---------------------------------------------------------------- receiving

static void
pointer_event (Wl * w, EventType t, u32 button = 0, float wheel = 0)
{
    Event e  = {};
    e.type   = t;
    e.button = (u8) button;
    e.x      = w->mx;
    e.y      = w->my;
    e.wheel  = wheel;
    e.mods   = mods_from (w->mods);
    w->win.events.push (e);
}

static void
resized (Wl * w)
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
    w->win.events.push (e);
}

static void
flush_axis (Wl * w)
{
    float px;

    if (w->axis == 0 && w->axis120 == 0)
        return;
    px = w->axis120 != 0 ? w->axis120 / 120 * 60 : w->axis_wheel ? w->axis * 4 :
                                                                   w->axis;
    pointer_event (w, EV_WHEEL, 0, px);
    w->axis = w->axis120 = 0;
    w->axis_wheel        = false;
}

static u32
bind (Wl * w, u32 name, const char * iface, u32 ver, Obj kind)
{
    u32 id = new_id (w, kind);
    Msg m  = msg (w->registry, 0);
    str (u (m, name), iface);
    send (w, u (u (m, ver), id));
    return id;
}

static int
take_fd (Wl * w)
{
    int fd;

    if (!w->nfds)
        return -1;
    fd = w->fds[0];
    w->nfds--;
    memmove (w->fds, w->fds + 1, (size_t) w->nfds * sizeof (int));
    return fd;
}

static void
on_message (Wl * w, u32 obj, u32 op, const u8 * b, size_t n)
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
    Event         e  = {};        // every acknowledged configure needs a commit
    auto          is = [&] (const char * s) {
        return !strcmp (iface, s);
    };
    auto at = [&] (u32 fx, u32 fy) {
        w->mx = (int) ((float) (i32) fx / 256 * w->win.scale);
        w->my = (int) ((float) (i32) fy / 256 * w->win.scale);
    };

    memcpy (a, b, min (n, sizeof a));
    // Events on ids the server made (clipboard offers) are of no interest.
    kind = obj < w->kinds.n ? (Obj) w->kinds[obj] : OB_NONE;
    switch (kind) {
        case OB_DISPLAY:
            if (op == 0) {
                fprintf (stderr, "cleaner: wayland error on object %u, code %u: %.*s\n", a[0], a[1], (int) (n > 12 ? n - 12 : 0), b + 12);
                w->win.closed = true;
            } else if (op == 1 && a[0] < w->kinds.n) {
                w->kinds[a[0]] = OB_NONE;
                w->free_ids.push (a[0]);
            }
            break;
        case OB_REGISTRY: {
            if (op != 0 || n < 12 || a[1] == 0 || a[1] > n - 12)
                break;
            iface = (const char *) b + 8;
            if (iface[a[1] - 1])
                break;
            memcpy (&ver, b + 8 + ((a[1] + 3) & ~3u), 4);
            if (is ("wl_compositor"))
                w->compositor = bind (w, a[0], iface, w->compositor_ver = min (ver, 6u), OB_SILENT);
            else if (is ("wl_shm"))
                w->shm = bind (w, a[0], iface, 1, OB_SILENT);
            else if (is ("wl_seat") && !w->seat)
                w->seat = bind (w, a[0], iface, w->seat_ver = min (ver, 8u), OB_SEAT);
            else if (is ("xdg_wm_base"))
                w->wm = bind (w, a[0], iface, 1, OB_WM);
            else if (is ("zxdg_decoration_manager_v1"))
                w->deco_mgr = bind (w, a[0], iface, 1, OB_SILENT);
            else if (is ("wp_viewporter"))
                w->viewporter = bind (w, a[0], iface, 1, OB_SILENT);
            else if (is ("wp_fractional_scale_manager_v1"))
                w->fraction_mgr = bind (w, a[0], iface, 1, OB_SILENT);
            else if (is ("wp_cursor_shape_manager_v1"))
                w->shape_mgr = bind (w, a[0], iface, 1, OB_SILENT);
            else if (is ("wl_data_device_manager"))
                w->data_mgr = bind (w, a[0], iface, 1, OB_SILENT);
            break;
        }
        case OB_SYNC:
            w->synced = true;
            break;
        case OB_FRAME:
            w->frame_pending = false;
            break;
        case OB_BUFFER:
            for (bf = w->buf; bf < array_end (w->buf); bf++)
                if (bf->id == obj)
                    bf->busy = false;
            break;
        case OB_SURFACE:
            if (op == 2 && a[0] >= 1 && a[0] <= 8 && !w->viewport) {
                w->int_scale = (int) a[0];
                if (w->configured)
                    resized (w);
            }
            break;
        case OB_FRACTION:
            if (op == 0 && a[0] >= 30 && a[0] <= 1200) {
                w->scale120 = (int) a[0];
                if (w->configured)
                    resized (w);
            }
            break;
        case OB_WM:
            if (op == 0)
                req1 (w, w->wm, 3, a[0]);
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
                req1 (w, w->xdg_surface, 4, a[0]);
                if (w->next_w > 0 && w->next_h > 0)
                    w->lw = min (w->next_w, 16384), w->lh = min (w->next_h, 16384);
                w->configured = true;
                resized (w);
                e.type = EV_RESIZE;
                w->win.events.push (e);
            }
            break;
        case OB_DECORATION:
            if (op == 0)
                w->win.needs_bar = a[0] != 2;
            break;
        case OB_SEAT:
            if (op == 0) {
                if ((a[0] & 1) && !w->pointer) {
                    w->pointer = new_id (w, OB_POINTER);
                    req1 (w, w->seat, 0, w->pointer);
                    if (w->shape_mgr) {
                        w->shape_dev = new_id (w, OB_SILENT);
                        req2 (w, w->shape_mgr, 1, w->shape_dev, w->pointer);
                    }
                }
                if ((a[0] & 2) && !w->keyboard) {
                    w->keyboard = new_id (w, OB_KEYBOARD);
                    req1 (w, w->seat, 1, w->keyboard);
                }
            }
            break;
        case OB_POINTER: {
            if (op == 0) {
                w->enter_serial = a[0];
                at (a[2], a[3]);
                apply_cursor (w);
                pointer_event (w, EV_MOVE);
            } else if (op == 1) {
                pointer_event (w, EV_LEAVE);
            } else if (op == 2) {
                at (a[1], a[2]);
                pointer_event (w, EV_MOVE);
            } else if (op == 3) {
                w->serial = a[0];
                btn       = a[2] == 0x110 ? 1 : a[2] == 0x111 ? 3 :
                                            a[2] == 0x112     ? 2 :
                                                                0;
                if (btn)
                    pointer_event (w, a[3] ? EV_DOWN : EV_UP, btn);
            } else if (op == 4 && a[1] == 0) {
                w->axis += (float) (i32) a[2] / 256;
                if (w->seat_ver < 5)
                    w->axis_wheel = true, flush_axis (w);
            } else if (op == 5) {
                flush_axis (w);
            } else if (op == 6) {
                w->axis_wheel = a[0] == 0;
            } else if (op == 9 && a[0] == 0) {
                w->axis120 += (float) (i32) a[1];
            }
            break;
        }
        case OB_KEYBOARD:
            if (op == 0) {
                fd = take_fd (w);
                if (fd < 0)
                    break;
                if (a[0] == 1 && a[1] > 1 && a[1] < (16u << 20)) {
                    m = (char *) mmap (nullptr, a[1], PROT_READ, MAP_PRIVATE, fd, 0);
                    if (m != MAP_FAILED) {
                        text = (char *) malloc (a[1] + 1);
                        if (!text)
                            die ("out of memory");
                        memcpy (text, m, a[1]);
                        text[a[1]] = 0;
                        xkb_parse (text, w->syms);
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
                    key_event (w, code);
                    if (w->win.events.n > before && w->rep_rate > 0) {
                        w->rep_key = code;
                        w->rep_at  = now_ns () + (u64) w->rep_delay * 1000000;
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
                req (w, a[0], 2);        // we never paste; drop the offer
            break;
        case OB_DATA_SOURCE:
            if (op == 1) {
                fd = take_fd (w);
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
                req (w, obj, 1);
                if (w->source == obj)
                    w->source = 0;
            }
            break;
        default:
            break;
    }
}

static void
pump (Wl * w, bool block)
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
            on_message (w, hd[0], hd[1] & 0xffff, w->in + at + 8, len - 8);
            at += len;
        }
        memmove (w->in, w->in + at, w->in_n - at);
        w->in_n -= at;
        if (block)
            return;
    }
}

static void
wl_dispatch (Window * win)
{
    Wl * w = (Wl *) win;
    u64  now;

    pump (w, false);
    now = now_ns ();
    if (w->rep_key && w->rep_rate > 0 && now >= w->rep_at) {
        key_event (w, w->rep_key);
        w->rep_at = max<u64> (w->rep_at + 1000000000ull / (u64) w->rep_rate, now);
    }
}

static int
wl_timeout (Window * win)
{
    Wl * w = (Wl *) win;
    u64  now;

    if (!w->rep_key || w->rep_rate <= 0)
        return -1;
    now = now_ns ();
    return w->rep_at <= now ? 0 : (int) ((w->rep_at - now) / 1000000) + 1;
}

static bool
roundtrip (Wl * w)
{
    w->synced = false;
    req1 (w, 1, 0, new_id (w, OB_SYNC));
    while (!w->synced && !w->win.closed)
        pump (w, true);
    return !w->win.closed;
}

// ---------------------------------------------------------------- requests from the UI

static void
wl_copy (Window * win, const char * text)
{
    Wl *                      w = (Wl *) win;
    const char * const *      t;
    Msg                       m;
    static const char * const mime[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT"};

    if (!w->data_dev || !w->serial)
        return;
    free (w->clip);
    w->clip   = strdup (text);
    w->source = new_id (w, OB_DATA_SOURCE);
    req1 (w, w->data_mgr, 0, w->source);
    for (t = mime; t < array_end (mime); t++) {
        m = msg (w->source, 0);
        send (w, str (m, *t));
    }
    req2 (w, w->data_dev, 1, w->source, w->serial);
}
static void
wl_move (Window * win)
{
    Wl * w = (Wl *) win;
    req2 (w, w->toplevel, 5, w->seat, w->serial);
}
static void
wl_resize (Window * win, int edges)
{
    Wl * w = (Wl *) win;
    req3 (w, w->toplevel, 6, w->seat, w->serial, (u32) edges);
}
static void
wl_minimize (Window * win)
{
    req (((Wl *) win), ((Wl *) win)->toplevel, 13);
}
static void
wl_maximize (Window * win)
{
    Wl * w = (Wl *) win;
    req (w, w->toplevel, w->maximized ? 10 : 9);
}

Window *
wayland_open (const char * title, int width, int height)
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
        die ("out of memory");
    w->sock = s;
    w->kinds.push (OB_NONE);
    w->kinds.push (OB_DISPLAY);
    w->scale120  = 120;
    w->int_scale = 1;
    w->lw        = width;
    w->lh        = height;
    w->rep_rate  = 25;
    w->rep_delay = 600;
    w->win       = {"wayland", s, 0, 0, 1, false, true, {}, wl_dispatch, wl_timeout, wl_ready, wl_present, wl_set_cursor, wl_copy, wl_move, wl_resize, wl_minimize, wl_maximize};

    w->registry = new_id (w, OB_REGISTRY);
    req1 (w, 1, 1, w->registry);
    if (!roundtrip (w) || !w->compositor || !w->shm || !w->wm) {
        close (s);
        free (w);
        return nullptr;
    }
    if (w->data_mgr && w->seat) {
        w->data_dev = new_id (w, OB_DATA_DEVICE);
        req2 (w, w->data_mgr, 1, w->data_dev, w->seat);
    }
    w->surface = new_id (w, OB_SURFACE);
    req1 (w, w->compositor, 0, w->surface);
    if (w->viewporter && w->fraction_mgr) {
        w->viewport = new_id (w, OB_SILENT);
        req2 (w, w->viewporter, 1, w->viewport, w->surface);
        req2 (w, w->fraction_mgr, 1, new_id (w, OB_FRACTION), w->surface);
    }
    w->xdg_surface = new_id (w, OB_XDG_SURFACE);
    req2 (w, w->wm, 2, w->xdg_surface, w->surface);
    w->toplevel = new_id (w, OB_TOPLEVEL);
    req1 (w, w->xdg_surface, 1, w->toplevel);
    t = msg (w->toplevel, 2);
    send (w, str (t, title));
    a = msg (w->toplevel, 3);
    send (w, str (a, "cleaner"));
    req2 (w, w->toplevel, 8, 720, 480);
    if (w->deco_mgr) {
        d = new_id (w, OB_DECORATION);
        req2 (w, w->deco_mgr, 1, d, w->toplevel);
        req1 (w, d, 1, 2);
    }
    req (w, w->surface, 6);
    while (!w->configured && !w->win.closed)
        pump (w, true);
    return &w->win;
}
