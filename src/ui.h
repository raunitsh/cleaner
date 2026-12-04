#pragma once
#include "window.h"

struct Ui;

// notify_fd becomes readable when background work finishes.
Ui *           ui_new (int notify_fd);
void           ui_attach (Ui * ui, Window * win);        // without a window (tests), actions that need one do nothing
void           ui_size (Ui * ui, int w, int h, float scale);
void           ui_scan (Ui * ui, const char * path);
void           ui_event (Ui * ui, const Event & e);
void           ui_tick (Ui * ui);                 // advances background work
int            ui_timeout (const Ui * ui);        // ms until ui_tick is wanted, -1 for never
bool           ui_dirty (const Ui * ui);
bool           ui_busy (const Ui * ui);        // scan, search or tree work still running
const Canvas * ui_draw (Ui * ui);
void           ui_free (Ui * ui);
