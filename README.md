# Cleaner

Shows what is using the space on a drive: a folder tree, a treemap coloured by
file type, the largest files, and search with size, age and type filters.
Unwanted items can be moved to the trash or deleted.

It uses the C library and nothing else: no C++ standard library, no GUI toolkit,
no Wayland or X11 client libraries. Window protocols, text rendering, widgets and
the treemap are all in `src/`.

## Build and run

    ./build.sh                  # makes build/release/cleaner
    build/release/cleaner       # choose a drive, or pass a folder
    build/release/cleaner --cli ~/Downloads

Needs g++ 13 or later on Linux. `./build.sh asan test && build/asan/test` runs the
tests under AddressSanitizer; `tsan` and `debug` work too.

Wayland is used when available, X11 otherwise. `CLEANER_BACKEND=x11` or `wayland`
forces one, and `CLEANER_FONT=/path/font.ttf` picks a font.

## Keys

| Key | Action |
|---|---|
| Arrows, Home, End, Page Up/Down | Move in the folder tree |
| Enter, Backspace | Zoom the treemap in, out |
| Ctrl+F or / | Search (`.iso` finds that ending) |
| Ctrl+L | Type a folder to scan |
| F5 | Rescan |
| Ctrl+C | Copy the selected path |
| Delete | Move to trash (asks first) |

The bottom panel folds away with the arrow at its right end, or by dragging its top
edge down. A click on any of its tabs brings it back.

## How it counts

- "On disk" is allocated space, as `du` reports it. "File size" is file length.
- A hard-linked file counts once, at its first path in name order.
- Symlinks are not followed and other mounted drives are not entered.
- Folders that could not be read are listed under "Left out".

## Removing things

"Move to trash" uses the desktop's normal trash, so space is freed only when that
is emptied. "Delete permanently", in the right-click menu, frees it at once and
cannot be undone. Items already in the trash can be deleted that way too.

Both read the item again before asking, so the question shows what is there now,
including how much space it really frees when files have hard links elsewhere.
Both refuse system folders, your home folder itself, the scanned folder, and
folders with something mounted inside. They are off when running as root.
Deleting never follows symlinks and leaves alone anything replaced since you were
asked. Files that cannot be deleted are skipped and reported.

The folder tree, totals and free space are updated in place afterwards. If other
programs changed something, use "Rescan this folder" or F5.

## Files

| File | Contents |
|---|---|
| `base.h` | Array, sort, small helpers |
| `scan` | Threaded scanner, file tree, totals by type |
| `edit` | Updates the tree after a change, without a new scan |
| `treemap` | Layout |
| `draw`, `font` | Software canvas, TrueType reader and rasteriser |
| `window.h`, `wayland`, `x11`, `keys` | Desktop backends |
| `trash` | Rules for removing things, trash, permanent deletion |
| `ui` | Every screen |
| `main` | Window loop, report mode, `--script` for tests |

## Limits

- If a file gains a second hard link after a scan, it may count twice until the
  folders of both names are rescanned.
- Closing the window during a deletion stops it; what is gone stays gone.
- Fonts must have TrueType outlines, so Chinese, Japanese, Korean and emoji names
  usually show as boxes.
- No input methods, and no right-to-left text layout.

## Licence

MIT, see [LICENSE](LICENSE).
