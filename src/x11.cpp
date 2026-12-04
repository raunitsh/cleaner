#include "window.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

enum : u32 { A_ATOM             = 4,
             A_STRING           = 31,
             A_RESOURCE_MANAGER = 23,
             A_WM_NAME          = 39,
             A_WM_CLASS         = 67,
             A_WM_NORMAL_HINTS  = 40,
             A_WM_SIZE_HINTS    = 41 };

struct X {
    Window win;        // must stay first
    int    sock;
    u8 *   in;
    size_t in_n, in_cap;
    u16    seq;
    u32    next_id;
    u32    root, window, gc;
    u32    max_req;        // bytes
    u32    wm_protocols, wm_delete, utf8, clipboard, targets, net_name;
    u32    cursors[CUR_COUNT];
    Cursor cursor;
    u8     min_code, max_code;
    u32 *  syms;
    u32    per_code;
    Canvas sent;        // last picture on the server
    bool   redraw_all;
    bool   in_flight;
    u16    frame_seq;
    char * clip;
    u32    last_time;
    bool   waiting;        // a reply is wanted
    u16    want_seq;
    u8 *   reply;
};

static void
XWrite (X * x, const void * p, size_t n)
{
    const u8 * b = (const u8 *) p;
    ssize_t    r;

    while (n && !x->win.closed) {
        r = send (x->sock, b, n, MSG_NOSIGNAL);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            x->win.closed = true;
            return;
        }
        b += r;
        n -= (size_t) r;
    }
}

// A request under construction; the length field is filled in when sent.
struct Req {
    u8     b[2048];
    size_t n;
};
static Req
NewRequest (u8 op, u8 data = 0)
{
    Req r;
    r.b[0] = op;
    r.b[1] = data;
    r.b[2] = r.b[3] = 0;
    r.n             = 4;
    return r;
}
static Req &
Put32 (Req & r, u32 v)
{
    return memcpy (r.b + r.n, &v, 4), r.n += 4, r;
}
static Req &
Put16 (Req & r, u32 v)
{
    u16 s = (u16) v;
    return memcpy (r.b + r.n, &s, 2), r.n += 2, r;
}
static Req &
PutBytes (Req & r, const void * p, size_t n)
{
    n = Min (n, (size_t) 1500);
    memcpy (r.b + r.n, p, n);
    r.n += n;
    while (r.n & 3)
        r.b[r.n++] = 0;
    return r;
}
static u16
XSend (X * x, Req & r)
{
    u16 len = (u16) (r.n / 4);
    memcpy (r.b + 2, &len, 2);
    XWrite (x, r.b, r.n);
    return ++x->seq;
}

static u16
Get16 (const u8 * p)
{
    u16 v;
    memcpy (&v, p, 2);
    return v;
}
static u32
Get32 (const u8 * p)
{
    u32 v;
    memcpy (&v, p, 4);
    return v;
}

// Long properties (a deep path on the clipboard) go out in one sized request.
static void
SetProperty (X * x, u32 win, u32 prop, u32 type, u32 format, const void * d, size_t count)
{
    size_t          bytes = count * format / 8;
    u16             len;
    u32             c;
    u8              h[24]   = {18, 0};
    static const u8 zero[4] = {};

    bytes = Min (bytes, (size_t) x->max_req - 64);
    len   = (u16) (6 + (bytes + 3) / 4);
    c     = (u32) (bytes * 8 / format);
    memcpy (h + 2, &len, 2);
    memcpy (h + 4, &win, 4);
    memcpy (h + 8, &prop, 4);
    memcpy (h + 12, &type, 4);
    h[16] = (u8) format;
    memcpy (h + 20, &c, 4);
    XWrite (x, h, 24);
    XWrite (x, d, bytes);
    XWrite (x, zero, (4 - (bytes & 3)) & 3);
    x->seq++;
}

static void
SelectionRequest (X * x, const u8 * e)
{
    u32  time = Get32 (e + 4), who = Get32 (e + 12), sel = Get32 (e + 16), target = Get32 (e + 20), prop = Get32 (e + 24);
    bool ok;
    u32  list[3], v[5];
    Req  r;
    u8   n[32] = {31};

    if (!prop)
        prop = target;
    ok = x->clip != nullptr;
    if (ok && target == x->targets) {
        list[0] = x->targets;
        list[1] = x->utf8;
        list[2] = A_STRING;
        SetProperty (x, who, prop, A_ATOM, 32, list, 3);
    } else if (ok && (target == x->utf8 || target == A_STRING)) {
        SetProperty (x, who, prop, target, 8, x->clip, strlen (x->clip));
    } else {
        ok = false;
    }
    r = NewRequest (25);
    Put32 (Put32 (r, who), 0);
    v[0] = time;
    v[1] = who;
    v[2] = sel;
    v[3] = target;
    v[4] = ok ? prop : 0;
    memcpy (n + 4, v, 20);
    PutBytes (r, n, 32);
    XSend (x, r);
}

static void
LoadKeys (X * x)
{
    Req r       = NewRequest (101);
    r.b[r.n++]  = x->min_code;
    r.b[r.n++]  = (u8) (x->max_code - x->min_code + 1);
    r.b[r.n++]  = 0;
    r.b[r.n++]  = 0;
    x->want_seq = XSend (x, r);
    x->waiting  = true;
}

static u32
SymAt (const X * x, const u32 * s, u32 i)
{
    return i < x->per_code ? s[i] : 0;
}

static void
OnKey (X * x, const u8 * e)
{
    u32         code = e[1], st = Get16 (e + 28);
    const u32 * s;
    u32         g, base, up, sym;
    bool        shift, caps, altgr, letter;
    Event       ev = {};

    if (!x->syms || code < x->min_code || code > x->max_code)
        return;
    s     = x->syms + (code - x->min_code) * x->per_code;
    g     = (st >> 13 & 3) == 1 && SymAt (x, s, 2) ? 2 : 0;
    shift = st & 1;
    caps  = st & 2;
    altgr = st & 0x80;
    base  = SymAt (x, s, g);
    up    = SymAt (x, s, g + 1);
    if (!up && base >= 'a' && base <= 'z')
        up = base - 32;
    letter = base != up && KeysymChar (base) && ((base >= 'a' && base <= 'z') || (base >= 0xe0 && base <= 0xfe));
    sym    = (shift != (caps && letter)) && up ? up : base;
    // Servers with XKB put levels three and four of group one after group two.
    if (altgr && SymAt (x, s, 4))
        sym = shift && SymAt (x, s, 5) ? SymAt (x, s, 5) : SymAt (x, s, 4);
    if (!base)
        return;
    base    = Keypad (base);
    ev.type = EV_KEY;
    ev.key  = base;
    ev.mods = ModsFrom (st);
    if ((st & 0x10) && up >= 0xffaa && up <= 0xffb9)
        ev.key = sym = up;        // Num Lock
    if ((ev.mods & MOD_CTRL) && base > 127 && base < 0xff00 && SymAt (x, s, 0) < 128)
        ev.key = SymAt (x, s, 0);
    ev.text = ev.mods & (MOD_CTRL | MOD_ALT) ? 0 : KeysymChar (sym);
    x->win.events.Push (ev);
}

static void
OnPacket (X * x, const u8 * e, size_t n)
{
    u8    type = e[0] & 0x7f;
    u16   seq;
    u32   st;
    int   w, h;
    Event ev = {};

    if (type == 0) {        // error; none of ours are fatal
        if (x->waiting && Get16 (e + 2) == x->want_seq)
            x->waiting = false;
        return;
    }
    if (type == 1) {
        seq = Get16 (e + 2);
        if (x->in_flight && seq == x->frame_seq)
            x->in_flight = false;
        if (x->waiting && seq == x->want_seq) {
            free (x->reply);
            x->reply = (u8 *) malloc (n + 1);
            if (!x->reply)
                Die ("out of memory");
            memcpy (x->reply, e, n);
            x->reply[n] = 0;
            x->waiting  = false;
        }
        return;
    }
    ev.x    = (i16) Get16 (e + 24);
    ev.y    = (i16) Get16 (e + 26);
    st      = Get16 (e + 28);
    ev.mods = ModsFrom (st);
    if (type == 2) {
        x->last_time = Get32 (e + 4);
        OnKey (x, e);
    } else if (type == 4 || type == 5) {
        x->last_time = Get32 (e + 4);
        if (e[1] == 4 || e[1] == 5) {
            if (type == 5)
                return;
            ev.type  = EV_WHEEL;
            ev.wheel = e[1] == 4 ? -60 : 60;
        } else if (e[1] >= 1 && e[1] <= 3) {
            ev.type   = type == 4 ? EV_DOWN : EV_UP;
            ev.button = e[1];
        } else {
            return;
        }
        x->win.events.Push (ev);
    } else if (type == 6 || type == 7) {
        ev.type = EV_MOVE;
        x->win.events.Push (ev);
    } else if (type == 8) {
        ev.type = EV_LEAVE;
        x->win.events.Push (ev);
    } else if (type == 12) {
        x->redraw_all = true;
        ev.type       = EV_RESIZE;
        x->win.events.Push (ev);
    } else if (type == 22 && Get32 (e + 8) == x->window) {
        w = Get16 (e + 20);
        h = Get16 (e + 22);
        if (w != x->win.w || h != x->win.h) {
            x->win.w = Max (w, 1);
            x->win.h = Max (h, 1);
            ev.type  = EV_RESIZE;
            x->win.events.Push (ev);
        }
    } else if (type == 29) {
        free (x->clip);
        x->clip = nullptr;
    } else if (type == 30) {
        SelectionRequest (x, e);
    } else if (type == 33) {
        if (Get32 (e + 8) == x->wm_protocols && Get32 (e + 12) == x->wm_delete)
            x->win.closed = true;
    }
}

// Reads what is there; with block, at least one read.
static void
XPump (X * x, bool block)
{
    ssize_t    r;
    size_t     at, len;
    const u8 * e;

    while (!x->win.closed) {
        if (x->in_cap - x->in_n < 65536) {
            x->in_cap = Max (x->in_cap * 2, (size_t) 1 << 18);
            x->in     = (u8 *) realloc (x->in, x->in_cap);
            if (!x->in)
                Die ("out of memory");
        }
        r = recv (x->sock, x->in + x->in_n, x->in_cap - x->in_n, block ? 0 : MSG_DONTWAIT);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && errno == EAGAIN)
            return;
        if (r <= 0) {
            x->win.closed = true;
            return;
        }
        x->in_n += (size_t) r;
        at = 0;
        while (x->in_n - at >= 32) {
            e   = x->in + at;
            len = 32;
            if (e[0] == 1 || (e[0] & 0x7f) == 35)
                len += (size_t) Get32 (e + 4) * 4;
            if (x->in_n - at < len)
                break;
            OnPacket (x, e, len);
            at += len;
        }
        memmove (x->in, x->in + at, x->in_n - at);
        x->in_n -= at;
        if (block)
            return;
    }
}

static const u8 *
XReply (X * x, Req & r)
{
    x->want_seq = XSend (x, r);
    x->waiting  = true;
    free (x->reply);
    x->reply = nullptr;
    while (x->waiting && !x->win.closed)
        XPump (x, true);
    return x->reply;
}

static u32
Intern (X * x, const char * name)
{
    Req        r = NewRequest (16);
    const u8 * b;

    Put16 (Put16 (r, (u32) strlen (name)), 0);
    b = XReply (x, PutBytes (r, name, strlen (name)));
    return b ? Get32 (b + 8) : 0;
}

static void
TakeKeys (X * x)
{
    const u8 * b = x->reply;
    size_t     bytes, need;

    if (!b || !b[1])
        return;
    free (x->syms);
    x->per_code = b[1];
    bytes       = (size_t) Get32 (b + 4) * 4;
    need        = (size_t) (x->max_code - x->min_code + 1) * x->per_code * 4;
    x->syms     = (u32 *) calloc (1, need);
    if (!x->syms)
        Die ("out of memory");
    memcpy (x->syms, b + 32, Min (bytes, need));
}

static void
XDispatch (Window * win)
{
    XPump ((X *) win, false);
}
static int
XTimeout (Window *)
{
    return -1;
}
static bool
XReady (Window * win)
{
    return !((X *) win)->in_flight;
}

static void
XPresent (Window * win, const Canvas * c)
{
    X *    x = (X *) win;
    size_t row, bytes;
    int    most, y, end;
    Req    r, sync;
    u16    len;

    if (x->sent.w != c->w || x->sent.h != c->h) {
        CanvasResize (&x->sent, c->w, c->h);
        x->redraw_all = true;
    }
    row  = (size_t) c->w * 4;
    most = Max (1, (int) ((x->max_req - 24) / row));
    for (y = 0; y < c->h;) {
        // Only rows that changed travel over the socket.
        if (!x->redraw_all && !memcmp (c->px + (size_t) y * (size_t) c->w, x->sent.px + (size_t) y * (size_t) c->w, row)) {
            y++;
            continue;
        }
        end = y + 1;
        while (end < c->h && end - y < most &&
               (x->redraw_all || memcmp (c->px + (size_t) end * (size_t) c->w, x->sent.px + (size_t) end * (size_t) c->w, row)))
            end++;
        r = NewRequest (72, 2);
        Put32 (Put32 (r, x->window), x->gc);
        Put16 (Put16 (r, (u32) c->w), (u32) (end - y));
        Put16 (Put16 (r, 0), (u32) y);
        r.b[r.n++] = 0;
        r.b[r.n++] = 24;
        Put16 (r, 0);
        bytes = row * (size_t) (end - y);
        len   = (u16) ((r.n + bytes) / 4);
        memcpy (r.b + 2, &len, 2);
        XWrite (x, r.b, r.n);
        XWrite (x, c->px + (size_t) y * (size_t) c->w, bytes);
        x->seq++;
        y = end;
    }
    memcpy (x->sent.px, c->px, row * (size_t) c->h);
    x->redraw_all = false;
    sync          = NewRequest (43);        // the reply says the server has caught up
    x->frame_seq  = XSend (x, sync);
    x->in_flight  = true;
}

static void
XSetCursor (Window * win, Cursor c)
{
    X * x = (X *) win;
    Req r;

    if (x->cursor == c)
        return;
    x->cursor = c;
    r         = NewRequest (2);
    XSend (x, Put32 (Put32 (Put32 (r, x->window), 0x4000), x->cursors[c]));
}

static void
XCopy (Window * win, const char * text)
{
    X * x = (X *) win;
    Req r;

    free (x->clip);
    x->clip = strdup (text);
    r       = NewRequest (22);
    XSend (x, Put32 (Put32 (Put32 (r, x->window), x->clipboard), x->last_time));
}
static void
XNothing (Window *)
{
}
static void
XNothing2 (Window *, int)
{
}

static size_t
FindCookie (const char * display_no, u8 * out, size_t cap)
{
    char         path[4096];
    const char * p = getenv ("XAUTHORITY");
    FILE *       f;
    u8           h[2], field[4][1024];
    u32          family;
    size_t       len[4];
    bool         ok;
    int          i, score;
    char         host[256]  = {};
    size_t       best       = 0;
    int          best_score = -1;

    if (p && *p)
        snprintf (path, sizeof path, "%s", p);
    else
        snprintf (path, sizeof path, "%s/.Xauthority", getenv ("HOME") ? getenv ("HOME") : "");
    f = fopen (path, "rbe");
    if (!f)
        return 0;
    gethostname (host, sizeof host - 1);
    for (;;) {
        if (fread (h, 1, 2, f) != 2)
            break;
        family = (u32) h[0] << 8 | h[1];
        ok     = true;
        for (i = 0; i < 4 && ok; i++) {
            ok     = fread (h, 1, 2, f) == 2;
            len[i] = (size_t) h[0] << 8 | h[1];
            ok     = ok && len[i] < sizeof field[i] && fread (field[i], 1, len[i], f) == len[i];
            if (ok)
                field[i][len[i]] = 0;
        }
        if (!ok)
            break;
        if (len[1] && strcmp ((char *) field[1], display_no) != 0)
            continue;
        if (strcmp ((char *) field[2], "MIT-MAGIC-COOKIE-1") != 0 || len[3] > cap)
            continue;
        score = family == 256 && !strcmp ((char *) field[0], host) ? 2 : family == 65535 ? 1 :
                                                                                           0;
        if (score > best_score) {
            best_score = score;
            best       = len[3];
            memcpy (out, field[3], best);
        }
    }
    fclose (f);
    return best;
}

static bool
ReadAll (int fd, u8 * b, size_t n)
{
    ssize_t r;

    while (n) {
        r = recv (fd, b, n, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        b += r;
        n -= (size_t) r;
    }
    return true;
}

Window *
X11Open (const char * title, int width, int height)
{
    const char *       d = getenv ("DISPLAY");
    const char *       colon, *dpi;
    int                s, sw, sh, i;
    u8                 cookie[64], head[8];
    size_t             clen, sn, fo, so, fmt_at;
    u16                a, b;
    u8 *               su;
    X *                x;
    u32                vendor, formats, font;
    Req                gp, cw, gc, of, cg, mp;
    const u8 *         rm;
    char               no[16]              = {};
    struct sockaddr_un sa                  = {};
    static const char  auth[]              = "MIT-MAGIC-COOKIE-1";
    u8                 hello[12 + 20 + 64] = {'l', 0, 11, 0, 0, 0};
    size_t             hn                  = 12;
    bool               fmt_ok              = false;
    u32                hints[18]           = {0x10};        // a minimum size is given
    static const u16   glyph[CUR_COUNT]    = {68, 60, 152, 108, 116};
    Event              e                   = {};

    if (!d)
        return nullptr;
    colon = strrchr (d, ':');
    if (!colon || (colon != d && strncmp (d, "unix:", 5) != 0))
        return nullptr;        // local displays only
    memcpy (no, colon + 1, Min (strcspn (colon + 1, "."), sizeof no - 1));
    s = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return nullptr;
    sa.sun_family = AF_UNIX;
    snprintf (sa.sun_path, sizeof sa.sun_path, "/tmp/.X11-unix/X%s", no);
    if (connect (s, (struct sockaddr *) &sa, sizeof sa) < 0) {
        close (s);
        return nullptr;
    }
    clen = FindCookie (no, cookie, sizeof cookie);
    if (clen) {
        a = 18;
        b = (u16) clen;
        memcpy (hello + 6, &a, 2);
        memcpy (hello + 8, &b, 2);
        memcpy (hello + 12, auth, 18);
        memcpy (hello + 32, cookie, clen);
        hn = 32 + ((clen + 3) & ~3ull);
    }
    if (send (s, hello, hn, MSG_NOSIGNAL) != (ssize_t) hn || !ReadAll (s, head, 8) || head[0] != 1) {
        close (s);
        return nullptr;
    }
    sn = (size_t) Get16 (head + 6) * 4;
    su = (u8 *) calloc (1, sn + 8);
    if (!su)
        Die ("out of memory");
    if (!ReadAll (s, su, sn) || sn < 32) {
        close (s);
        free (su);
        return nullptr;
    }
    x = (X *) calloc (1, sizeof (X));
    if (!x)
        Die ("out of memory");
    x->sock     = s;
    x->next_id  = Get32 (su + 4);
    x->max_req  = (u32) Get16 (su + 18) * 4;
    vendor      = Get16 (su + 16);
    formats     = su[21];
    x->min_code = su[26];
    x->max_code = su[27];
    fo          = 32 + ((vendor + 3) & ~3u);
    so          = fo + formats * 8;
    for (fmt_at = 0; fmt_at < formats && fo + fmt_at * 8 + 8 <= sn; fmt_at++)
        if (su[fo + fmt_at * 8] == 24 && su[fo + fmt_at * 8 + 1] == 32)
            fmt_ok = true;
    if (su[22] != 0 || so + 40 > sn || !fmt_ok || su[so + 38] != 24) {
        fprintf (stderr, "cleaner: this X server does not offer ordinary 24-bit colour\n");
        close (s);
        free (su);
        free (x);
        return nullptr;
    }
    x->root = Get32 (su + so);
    sw      = Get16 (su + so + 20);
    sh      = Get16 (su + so + 22);
    free (su);
    x->win = {"x11", s, width, height, 1, false, false, {}, XDispatch, XTimeout, XReady, XPresent, XSetCursor, XCopy, XNothing, XNothing2, XNothing, XNothing};

    // Desktop scaling is announced as a font resolution in the resource database.
    gp = NewRequest (20);
    Put32 (Put32 (Put32 (Put32 (Put32 (gp, x->root), A_RESOURCE_MANAGER), A_STRING), 0), 100000);
    rm = XReply (x, gp);
    if (rm && rm[1] == 8) {
        dpi = strstr ((const char *) rm + 32, "Xft.dpi:");
        if (dpi)
            x->win.scale = Clamp ((float) strtol (dpi + 8, nullptr, 10) / 96, 0.75f, 4.f);
    }
    x->win.w = Min ((int) ((float) width * x->win.scale), sw);
    x->win.h = Min ((int) ((float) height * x->win.scale), sh);

    x->wm_protocols = Intern (x, "WM_PROTOCOLS");
    x->wm_delete    = Intern (x, "WM_DELETE_WINDOW");
    x->utf8         = Intern (x, "UTF8_STRING");
    x->clipboard    = Intern (x, "CLIPBOARD");
    x->targets      = Intern (x, "TARGETS");
    x->net_name     = Intern (x, "_NET_WM_NAME");

    x->window = x->next_id++;
    cw        = NewRequest (1);
    Put32 (Put32 (cw, x->window), x->root);
    Put16 (Put16 (Put16 (Put16 (Put16 (Put16 (cw, 0), 0), (u32) x->win.w), (u32) x->win.h), 0), 1);
    Put32 (Put32 (cw, 0), 0x10 | 0x800);
    Put32 (cw, 1);        // keep old contents while resizing
    // key, button press/release, enter/leave, motion, exposure, structure
    Put32 (cw, 0x1 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x8000 | 0x20000);
    XSend (x, cw);
    x->gc = x->next_id++;
    gc    = NewRequest (55);
    XSend (x, Put32 (Put32 (Put32 (gc, x->gc), x->window), 0));
    SetProperty (x, x->window, A_WM_NAME, A_STRING, 8, title, strlen (title));
    SetProperty (x, x->window, x->net_name, x->utf8, 8, title, strlen (title));
    SetProperty (x, x->window, A_WM_CLASS, A_STRING, 8, "cleaner\0cleaner", 16);
    SetProperty (x, x->window, x->wm_protocols, A_ATOM, 32, &x->wm_delete, 1);
    hints[5] = (u32) (720 * x->win.scale);
    hints[6] = (u32) (480 * x->win.scale);
    SetProperty (x, x->window, A_WM_NORMAL_HINTS, A_WM_SIZE_HINTS, 32, hints, 18);

    font = x->next_id++;
    of   = NewRequest (45);
    Put16 (Put16 (Put32 (of, font), 6), 0);
    XSend (x, PutBytes (of, "cursor", 6));
    for (i = 0; i < CUR_COUNT; i++) {
        x->cursors[i] = x->next_id++;
        cg            = NewRequest (94);
        Put16 (Put16 (Put32 (Put32 (Put32 (cg, x->cursors[i]), font), font), glyph[i]), glyph[i] + 1u);
        Put16 (Put16 (Put16 (cg, 0), 0), 0);        // black, with a white edge
        Put16 (Put16 (Put16 (cg, 0xffff), 0xffff), 0xffff);
        XSend (x, cg);
    }
    x->cursor = CUR_COUNT;
    XSetCursor (&x->win, CUR_ARROW);
    LoadKeys (x);
    while (x->waiting && !x->win.closed)
        XPump (x, true);
    TakeKeys (x);
    mp = NewRequest (8);
    XSend (x, Put32 (mp, x->window));
    x->redraw_all = true;
    e.type        = EV_RESIZE;
    x->win.events.Push (e);
    return &x->win;
}
