#pragma once
#include "window.h"

struct Ui;

// notify_fd becomes readable when background work finishes.
Ui *           UiNew (int notify_fd);
void           UiAttach (Ui * ui, Window * win);        // without a window (tests), actions that need one do nothing
void           UiSize (Ui * ui, int w, int h, float scale);
void           UiScan (Ui * ui, const char * path);
void           UiEvent (Ui * ui, const Event & e);
void           UiTick (Ui * ui);                 // advances background work
int            UiTimeout (const Ui * ui);        // ms until UiTick is wanted, -1 for never
bool           UiDirty (const Ui * ui);
bool           UiBusy (const Ui * ui);        // scan, search or tree work still running
const Canvas * UiDraw (Ui * ui);
void           UiFree (Ui * ui);
