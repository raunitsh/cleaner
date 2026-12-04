#include "scan.h"
#include "ui.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>

static int
Usage (FILE * f, int code)
{
    fputs ("usage: cleaner [PATH]                 open the window\n"
           "       cleaner --cli [options] PATH   print a report\n"
           "  -n N          rows per section (default 15)\n"
           "  --apparent    use file lengths instead of space on disk\n"
           "  --totals      print only: disk-bytes length-bytes files directories unreadable\n",
           f);
    return code;
}

static int
RunReport (int argc, char ** argv)
{
    const char * path   = nullptr;
    u32          rows   = 15;
    bool         totals = false;
    static Scan  s;
    int          i;
    char         err[512], b1[32], b2[32];
    bool         tty;
    Tree *       t;
    const Node * r;
    u32          row, c;

    for (i = 0; i < argc; i++) {
        if (!strcmp (argv[i], "-n") && i + 1 < argc)
            rows = (u32) strtoul (argv[++i], nullptr, 10);
        else if (!strcmp (argv[i], "--apparent"))
            s.tree.by_length = true;
        else if (!strcmp (argv[i], "--totals"))
            totals = true;
        else if (argv[i][0] == '-' && argv[i][1])
            return Usage (stderr, 2);
        else
            path = argv[i];
    }
    if (!path)
        return Usage (stderr, 2);
    if (!ScanStart (&s, path, -1, err, sizeof err)) {
        fprintf (stderr, "cleaner: %s\n", err);
        return 1;
    }
    tty = isatty (2) && !totals;
    while (tty && GetScanState (&s) != SCAN_DONE) {
        usleep (100000);
        fprintf (stderr, "\r%s files, %s\033[K", FmtCount (__atomic_load_n (&s.files, __ATOMIC_RELAXED), b1),
                 FmtSize (__atomic_load_n (&s.disk, __ATOMIC_RELAXED), b2));
    }
    ScanWait (&s);
    if (tty)
        fputs ("\r\033[K", stderr);
    t = &s.tree;
    r = &t->nodes[0];
    if (totals) {
        printf ("%llu %llu %u %u %u\n", (unsigned long long) r->disk, (unsigned long long) r->bytes, r->files, s.sum.dirs, r->errs);
        return 0;
    }
    printf ("%s\n%s in %s files and ", t->names, FmtSize (t->Size (0), b1), FmtCount (r->files, b2));
    printf ("%s folders, scanned in %.2f s\n", FmtCount (s.sum.dirs, b1), (double) (s.ended_ns - s.started_ns) / 1e9);
    if (r->errs)
        printf ("%s folders could not be read and are missing from these numbers\n", FmtCount (r->errs, b1));
    puts ("\nLargest here");
    for (row = 0; row < Min (r->count, rows); row++)
        printf ("%12s  %s%s\n", FmtSize (t->Size (r->first + row), b1), t->Name (r->first + row), t->nodes[r->first + row].kind == K_DIR ? "/" : "");
    puts ("\nBy type");
    for (c = 0; c < CAT_COUNT; c++)
        printf ("%12s  %-10s %s files\n", FmtSize (t->by_length ? s.sum.cat_bytes[c] : s.sum.cat_disk[c], b1), cat_names[c],
                FmtCount (s.sum.cat_files[c], b2));
    ScanReset (&s);
    return 0;
}

static void
SavePpm (const char * path, const Canvas * c)
{
    FILE * f = fopen (path, "wb");
    int    i;
    u8     rgb[3];

    if (!f)
        return perror (path);
    fprintf (f, "P6 %d %d 255\n", c->w, c->h);
    for (i = 0; i < c->w * c->h; i++) {
        rgb[0] = (u8) (c->px[i] >> 16);
        rgb[1] = (u8) (c->px[i] >> 8);
        rgb[2] = (u8) c->px[i];
        fwrite (rgb, 3, 1, f);
    }
    fclose (f);
}

static void
Settle (Ui * ui)
{
    do {
        UiTick (ui);
        if (UiBusy (ui))
            usleep (1000);
    } while (UiBusy (ui));
    UiDraw (ui);
    if (UiDirty (ui))
        UiDraw (ui);
}

// Moves to where e is, then presses and releases a button there.
static void
Press (Ui * ui, Event e, u8 button)
{
    e.button = button;
    e.type   = EV_MOVE;
    UiEvent (ui, e);
    e.type = EV_DOWN;
    UiEvent (ui, e);
    e.type = EV_UP;
    UiEvent (ui, e);
}

struct NamedKey {
    const char * name;
    u32          key;
};

// Drives the interface without a window, for tests and screenshots:
//   cleaner --script WxH[@scale] "click 10 20; type abc; key Return; shot out.ppm" [PATH]
static int
RunScript (int argc, char ** argv)
{
    Ui *                  ui;
    char *                save, *cmd, *rest;
    char                  word[32];
    Event                 e, k;
    float                 wheel;
    size_t                i, len;
    const NamedKey *      n;
    int                   w = 1280, h = 800;
    float                 scale  = 1;
    static const NamedKey keys[] = {{"Return", KEY_ENTER}, {"Escape", KEY_ESC}, {"BackSpace", KEY_BACKSPACE}, {"Delete", KEY_DELETE}, {"Left", KEY_LEFT}, {"Right", KEY_RIGHT}, {"Up", KEY_UP}, {"Down", KEY_DOWN}, {"Home", KEY_HOME}, {"End", KEY_END}, {"F5", KEY_F5}, {"Next", KEY_PGDN}, {"Prior", KEY_PGUP}};

    if (argc < 2)
        return Usage (stderr, 2);
    sscanf (argv[0], "%dx%d@%f", &w, &h, &scale);
    FontInit ();
    ui = UiNew (-1);
    UiSize (ui, Clamp (w, 64, 8192), Clamp (h, 64, 8192), Clamp (scale, 0.5f, 4.f));
    if (argc > 2)
        UiScan (ui, argv[2]);
    Settle (ui);
    cmd = strtok_r (argv[1], ";", &save);
    for (; cmd; cmd = strtok_r (nullptr, ";", &save)) {
        while (*cmd == ' ')
            cmd++;
        memset (word, 0, sizeof word);
        rest = cmd;
        sscanf (cmd, "%31s", word);
        rest += strlen (word);
        if (*rest == ' ')
            rest++;
        e     = {};
        wheel = 0;
        sscanf (rest, "%d %d %f", &e.x, &e.y, &wheel);
        if (!strcmp (word, "click"))
            Press (ui, e, 1);
        else if (!strcmp (word, "double"))
            Press (ui, e, 1), Press (ui, e, 1);
        else if (!strcmp (word, "right"))
            Press (ui, e, 3);
        else if (!strcmp (word, "move"))
            e.type = EV_MOVE, UiEvent (ui, e);
        else if (!strcmp (word, "down"))
            e.type = EV_DOWN, e.button = 1, UiEvent (ui, e);
        else if (!strcmp (word, "up"))
            e.type = EV_UP, e.button = 1, UiEvent (ui, e);
        else if (!strcmp (word, "wheel"))
            e.type = EV_WHEEL, e.wheel = wheel, UiEvent (ui, e);
        else if (!strcmp (word, "type")) {
            for (i = 0, len = strlen (rest); i < len;) {
                k      = {};
                k.type = EV_KEY;
                k.key = k.text = Utf8Next (rest, len, &i);
                UiEvent (ui, k);
            }
        } else if (!strcmp (word, "key")) {
            k      = {};
            k.type = EV_KEY;
            if (!strncmp (rest, "ctrl+", 5))
                k.mods = MOD_CTRL, k.key = (u8) rest[5];
            for (n = keys; n < ArrayEnd (keys); n++)
                if (!strncmp (rest, n->name, strlen (n->name)))
                    k.key = n->key;
            UiEvent (ui, k);
        } else if (!strcmp (word, "shot")) {
            Settle (ui);
            SavePpm (rest, UiDraw (ui));
        } else {
            fprintf (stderr, "cleaner: unknown script command: %s\n", word);
            return 2;
        }
        Settle (ui);
    }
    UiFree (ui);
    return 0;
}

static int
RunWindow (const char * path)
{
    const char *  want;
    int           efd, a, b;
    Ui *          ui;
    struct pollfd p[2];
    u64           drop;
    size_t        i;
    Event         e;
    Window *      win = nullptr;

    signal (SIGPIPE, SIG_IGN);
    signal (SIGCHLD, SIG_IGN);        // programs we open need no reaping
    want = getenv ("CLEANER_BACKEND");
    if (!want || strcmp (want, "x11") != 0)
        win = WaylandOpen ("Cleaner", 1280, 800);
    if (!win && (!want || strcmp (want, "wayland") != 0))
        win = X11Open ("Cleaner", 1280, 800);
    if (!win) {
        fputs ("cleaner: cannot reach a Wayland or X11 desktop. For a text report use: cleaner --cli PATH\n", stderr);
        return 1;
    }
    FontInit ();
    efd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
    ui  = UiNew (efd);
    UiAttach (ui, win);
    UiSize (ui, win->w, win->h, win->scale);
    if (path)
        UiScan (ui, path);
    while (!win->closed) {
        if (UiDirty (ui) && win->Ready (win)) {
            win->Present (win, UiDraw (ui));
            if (win->closed)
                break;
        }
        a    = win->Timeout (win);
        b    = UiTimeout (ui);
        p[0] = {win->fd, POLLIN, 0};
        p[1] = {efd, POLLIN, 0};
        if (poll (p, 2, a < 0 ? b : b < 0 ? a :
                                            Min (a, b)) < 0 &&
            errno != EINTR)
            break;
        if ((p[1].revents & POLLIN) && read (efd, &drop, 8) < 0) {
        }
        win->Dispatch (win);
        for (i = 0; i < win->events.n; i++) {
            e = win->events[i];
            if (e.type == EV_RESIZE)
                UiSize (ui, win->w, win->h, win->scale);
            UiEvent (ui, e);
        }
        win->events.Clear ();
        UiTick (ui);
    }
    UiFree (ui);
    return 0;
}

int
main (int argc, char ** argv)
{
    if (argc > 1 && !strcmp (argv[1], "--cli"))
        return RunReport (argc - 2, argv + 2);
    if (argc > 1 && !strcmp (argv[1], "--script"))
        return RunScript (argc - 2, argv + 2);
    if (argc > 1 && (!strcmp (argv[1], "--help") || !strcmp (argv[1], "-h")))
        return Usage (stdout, 0);
    if (argc > 2 || (argc > 1 && argv[1][0] == '-'))
        return Usage (stderr, 2);
    return RunWindow (argc > 1 ? argv[1] : nullptr);
}
