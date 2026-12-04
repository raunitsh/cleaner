// Threaded directory scanner and the file tree it produces.
#pragma once
#include "base.h"
#include <pthread.h>

enum Cat : u8 { CAT_VIDEO,
                CAT_ARCHIVE,
                CAT_IMAGE,
                CAT_DOC,
                CAT_AUDIO,
                CAT_PROGRAM,
                CAT_CODE,
                CAT_OTHER,
                CAT_COUNT };
extern const char * const cat_names[CAT_COUNT];

enum Kind : u8 { K_FILE,
                 K_DIR,
                 K_LINK,
                 K_SPECIAL };
enum : u8 {
    F_DENIED = 1,         // directory could not be (fully) read
    F_MOUNT  = 2,         // another filesystem is mounted here; not entered
    F_DUP    = 4,         // further name of a hard-linked file counted elsewhere (size 0)
    F_HARD   = 8,         // file has several hard links
    F_OPEN   = 16,        // expanded in the folder view
    F_STALE  = 64,        // directory whose children need sorting again
    F_GONE   = 32,        // removed from the tree; walks over the whole array skip these
};

static const u32 NONE = 0xffffffffu;

// Children of a directory are contiguous. Straight after a scan they also have
// larger indices than their parent, which makes the totals pass one backwards
// sweep; edits (edit.h) do not keep that order.
struct Node {
    u64 disk;         // allocated space; directories include everything below
    u64 bytes;        // file length; directories include everything below
    u32 parent, first, count;
    u32 name;         // offset into Tree::names; unique, so it doubles as a stable id
    u32 files;        // entries below that are not directories
    u32 errs;         // unreadable directories here and below
    u32 mtime;
    u8  kind, flags, len, cat;
};

// One name of a file that has several. Keeps the real size, because only one of
// the names carries it in the tree.
struct Link {
    u64 ino, disk, bytes;
    u32 name;         // Node::name
    u32 nlink;        // how many names the file has on disk, inside the scan or not
    u32 stamp;        // edit in which nlink was read
    u32 node;         // only valid right after links_settle or inside edit.cpp
};

struct Tree {
    Node *    nodes;        // nodes[0] is the root; its name is the full path
    u32       n;
    char *    names;
    u64       names_n;
    u32       root_len;         // the root's name may exceed Node::len
    bool      by_length;        // order and report by file length instead of disk space
    bool      partial;          // scan was stopped, or ran out of index space
    bool      is_mount;         // root is the top of a filesystem, so totals compare to statfs
    u64       fs_total, fs_free, fs_avail;
    u64       dev, ino;        // of the root
    Vec<Link> links;
    u32       stamp;

    u64
    size (u32 i) const
    {
        return by_length ? nodes[i].bytes : nodes[i].disk;
    }
    const char *
    name (u32 i) const
    {
        return names + nodes[i].name;
    }
};

struct ExtStat {
    char ext[16];
    u64  disk, bytes;
    u32  files;
    u8   cat;
};

struct Summary {
    u64          cat_disk[CAT_COUNT], cat_bytes[CAT_COUNT];
    u32          cat_files[CAT_COUNT];
    u32          dirs;
    Vec<ExtStat> exts;
    Vec<u32>     skipped;        // unreadable directories and mount points, capped
};

enum ScanState : int { SCAN_IDLE,
                       SCAN_RUNNING,
                       SCAN_FINISHING,
                       SCAN_DONE };

struct Scan {
    Tree            tree;
    Summary         sum;
    int             state;        // atomic
    int             cancel;
    int             notify_fd;                        // eventfd poked when done, or -1
    u64             files, dirs, disk, errors;        // live counters, atomic
    u64             started_ns, ended_ns;
    char            current[256];
    pthread_mutex_t current_lock;
    pthread_t       thread;
    bool            joinable;
};

u64 now_ns ();

// Starts scanning in the background. False, with err filled, if path is unusable.
bool scan_start (Scan * s, const char * path, int notify_fd, char * err, size_t errn);
int  scan_state (Scan * s);
void scan_stop (Scan * s);        // asks; the state still reaches SCAN_DONE
void scan_wait (Scan * s);
void scan_reset (Scan * s);        // stops, waits and frees everything

// Full path of a node, NUL-terminated, into out (replacing its contents).
void tree_path (const Tree * t, u32 i, Vec<char> * out);
// open() that also copes with paths beyond PATH_MAX.
int open_long (const char * path, int flags);
// Directory holding a node opened O_PATH, for *at() calls. -1 on error.
int tree_open_parent (const Tree * t, u32 i);

// Reorders children by size. Indices listed in track are updated to follow
// their nodes. At most 8 may be tracked.
void tree_sort_all (Tree * t, u32 ** track, int ntrack);
void tree_sort_block (Tree * t, u32 dir, u32 ** track, int ntrack);
void tree_summary (const Tree * t, Summary * out);
bool tree_is_inside (const Tree * t, u32 i, u32 dir);        // i == dir counts

// Room for this many more nodes and name bytes?
bool tree_has_room (const Tree * t, u64 nodes, u64 names);
struct stat;
// Everything except parent and name. dev is the filesystem being scanned.
Node node_from_stat (const char * name, const struct stat * st, u64 dev);

void ext_of (const char * name, u32 len, char out[16]);
Cat  cat_of_ext (const char * ext);
