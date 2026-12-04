// Getting rid of things: moving them to the desktop's trash (freedesktop.org
// Trash specification) or deleting them for good. Both go through the same
// rules, and neither changes the tree; edit.h does that afterwards.
#pragma once
#include "edit.h"

// Why an item must be left alone, or nullptr if it may go. Items already in the
// trash may be deleted but not trashed again.
const char * removal_refusal (const Tree * t, u32 node, bool permanent);

struct TrashedTo {
    Vec<char> file, info;        // absolute paths
};
// seen: the item as it was when the user agreed. It is left alone if it differs.
bool trash_move (const Tree * t, u32 node, const Ident & seen, TrashedTo * to, char * err, size_t errn);

struct Deletion {
    int       cancel;         // atomic, set from outside
    u64       removed;        // atomic, entries deleted so far
    u64       failed;
    char      err[256];        // first problem
    Vec<char> info;            // trash record that was removed along with the item, or empty
};
// Deletes an item and everything in it. Never follows symlinks and never leaves
// the filesystem or enters another mount. Carries on past entries that cannot be
// deleted. True if nothing is left.
bool delete_forever (const Tree * t, u32 node, const Ident & seen, Deletion * d);

// Decodes \040 and friends in /proc/self/mounts, in place.
void mount_unescape (char * s);
