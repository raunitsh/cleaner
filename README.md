# Cleaner
<img width="1920" height="1080" alt="729272112-771d653d-66e1-4808-83d0-dd0ed8fb3625" src="https://github.com/user-attachments/assets/c24395cd-de4f-467e-9e6c-b95c57246277" />

Shows what is taking up space on your drive, and lets you trash or delete it.

- Folder tree, and a treemap coloured by file type
- Largest files, with search and filters for size, age and type
- Written from scratch in C++ with only the C library
- The whole program is about 200 KB

## Dependencies / Requirements

- To run: glibc, and a Wayland or X11 desktop
- To build: g++ 13 or later, or clang++, and the Linux kernel headers
- Optional: `xdg-open`, to open files from the app
- Optional: a TrueType font such as Noto Sans; a basic one is built in

## Supported platforms

- Linux on x86-64, tested on KDE Plasma (Wayland) and X11
- Untested: other processors
- Not supported: Windows, macOS, BSD

## Limits

- Btrfs subvolumes and ZFS datasets are skipped
- Changes made by other programs show up only after a rescan
- Items are removed one at a time, and deleting cannot be undone
- The file list shows the 2,000 largest matches
- Chinese, Japanese, Korean and emoji file names usually show as boxes
- Text cannot be pasted into the search and folder fields
- Dark theme only

## Build and run

    ./build.sh
    build/release/cleaner                     # choose a drive
    build/release/cleaner ~/Downloads         # or scan a folder
    build/release/cleaner --cli ~/Downloads   # text report, no window

To run the tests:

    ./build.sh asan test && build/asan/test

## Keys

| Key | Action |
|---|---|
| Arrows | Move in the folder tree |
| Enter, Backspace | Zoom the treemap in, out |
| Ctrl+F | Search (`.iso` finds that ending) |
| Ctrl+L | Type a folder to scan |
| Ctrl+C | Copy the selected path |
| F5 | Rescan |
| Delete | Move to trash |

Right-click an item for more, including "Delete permanently".

## Good to know

- "On disk" is the space used on the drive; "File size" is the length of the files
- A file with several hard links is counted once
- Other mounted drives are not included
- Folders that could not be read are listed under "Left out"
- Trashed items free space only when you empty the trash
- Cleaner always asks before removing anything, and refuses system folders

## Licence

[MIT](LICENSE)
