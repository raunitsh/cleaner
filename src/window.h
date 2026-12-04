// The only thing the UI knows about the desktop. Implemented by wayland.cpp
// and x11.cpp, both speaking their protocol directly over a socket.
#pragma once
#include "draw.h"

enum EventType : u8 { EV_MOVE,
                      EV_DOWN,
                      EV_UP,
                      EV_WHEEL,
                      EV_LEAVE,
                      EV_KEY,
                      EV_RESIZE };
enum : u32 { MOD_SHIFT = 1,
             MOD_CTRL  = 2,
             MOD_ALT   = 4 };
enum : u32 {        // X keysyms, which Wayland keymaps use as well
    KEY_BACKSPACE = 0xff08,
    KEY_TAB       = 0xff09,
    KEY_ENTER     = 0xff0d,
    KEY_ESC       = 0xff1b,
    KEY_HOME      = 0xff50,
    KEY_LEFT      = 0xff51,
    KEY_UP        = 0xff52,
    KEY_RIGHT     = 0xff53,
    KEY_DOWN      = 0xff54,
    KEY_PGUP      = 0xff55,
    KEY_PGDN      = 0xff56,
    KEY_END       = 0xff57,
    KEY_MENU      = 0xff67,
    KEY_F5        = 0xffc2,
    KEY_DELETE    = 0xffff,
};

struct Event {
    EventType type;
    u8        button;        // 1 left, 2 middle, 3 right
    u32       mods;
    int       x, y;         // canvas pixels
    float     wheel;        // EV_WHEEL: logical pixels, positive scrolls down
    u32       key;          // EV_KEY: keysym without modifiers applied
    u32       text;         // EV_KEY: the character typed, or 0
};

enum Cursor : u8 { CUR_ARROW,
                   CUR_HAND,
                   CUR_TEXT,
                   CUR_EW,
                   CUR_NS,
                   CUR_COUNT };
enum : int { EDGE_TOP    = 1,
             EDGE_BOTTOM = 2,
             EDGE_LEFT   = 4,
             EDGE_RIGHT  = 8 };

struct Window {
    const char * backend;
    int          fd;          // wait for this to be readable, then call dispatch
    int          w, h;        // canvas pixels
    float        scale;
    bool         closed;           // the user asked to close, or the connection was lost
    bool         needs_bar;        // nobody draws a title bar for us
    Vec<Event>   events;
    void (*dispatch) (Window *);        // also call when timeout() expires
    int (*timeout) (Window *);          // milliseconds, -1 for none
    bool (*ready) (Window *);           // may present now
    void (*present) (Window *, const Canvas *);
    void (*set_cursor) (Window *, Cursor);
    void (*copy) (Window *, const char * text);
    void (*start_move) (Window *);        // these four only matter with needs_bar
    void (*start_resize) (Window *, int edges);
    void (*minimize) (Window *);
    void (*maximize) (Window *);
};

// nullptr when unavailable.
Window * wayland_open (const char * title, int w, int h);
Window * x11_open (const char * title, int w, int h);

u32  keysym_char (u32 keysym);                                  // 0 if it types nothing
u32  keypad (u32 keysym);                                       // keypad arrows and friends as the ordinary keys
void xkb_parse (const char * text, u32 syms[256][4][4]);        // [key code][group][level]
// Both protocols report modifiers with the same bits.
static inline u32
mods_from (u32 st)
{
    return (st & 1) | (st & 4) >> 1 | (st & 8) >> 1;
}
