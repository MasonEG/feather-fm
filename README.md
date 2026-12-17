# feather-fm

A dense, low-memory file manager for Linux: tight rows, no icons, and switchable themes (Blender-style by default). See docs/theming.md.
All windows share one process, so another window costs little. C++20, FLTK 1.4, GIO.

## Build

Needs CMake, Ninja, git, a C++20 compiler, and these packages (Debian, Ubuntu and Pop!_OS names):

    sudo apt install libglib2.0-dev libarchive-dev libwayland-dev wayland-protocols libxkbcommon-dev libdbus-1-dev \
        libcairo2-dev libpango1.0-dev libfontconfig-dev libxft-dev libxinerama-dev libxcursor-dev libxfixes-dev libxrender-dev

    tools/setup.sh                 # downloads FLTK 1.4.5 into third_party/ and applies patches/
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
    ninja -C build
    ./build/feather-fm ~/Documents

The app runs natively on Wayland and falls back to X11. Without the cairo, pango and xft packages the build is X11 only.
`-DFEATHER_WAYLAND=ON|OFF` chooses explicitly and `-DFEATHER_ASAN=ON` adds sanitizers.

Five open windows use about 37 MB on Wayland. Much of that is the window pixels themselves.

    feather-fm [folder, file or URI]...   folders open; a file opens its folder with the file selected
    feather-fm --select PATH              select PATH in its parent folder, even when it is a folder
    feather-fm --new-process              do not use or become the shared instance

## Install and package

`tools/package.sh` writes packages to `dist/`:

| File | For | Install |
| --- | --- | --- |
| `.deb` | Debian, Ubuntu, Pop!_OS, Mint | `sudo apt install ./dist/feather-fm_*.deb` |
| `.rpm` (needs `rpmbuild`) | Fedora, openSUSE | `sudo dnf install ./dist/feather-fm-*.rpm` |
| `.tar.gz` | anything else, or no root | unpack, then `./install.sh` (`--uninstall` removes it) |

The program in the tarball also runs in place from `bin/`. It uses the system's GLib, cairo, Pango, libarchive,
Wayland and X11 libraries, which desktop systems normally have. Packages need the glibc of the machine that built them or newer,
so GitHub Actions builds them on Ubuntu 22.04 and tries them on Debian 12, Ubuntu 24.04, Fedora, openSUSE and Arch.
Pushing a tag such as `v0.1.0` makes a GitHub release with them.

Nothing here changes your default file manager. To do that: `xdg-mime default feather-fm.desktop inode/directory`

## Command bar

| Type | To |
| --- | --- |
| a path | go there; Tab completes. `sftp://`, `smb://`, `ftp://` and `dav://` connect to a server |
| `>` | find and run any action |
| `/` | filter the current list (Ctrl+L then `/usr` is still a path) |
| `?` | search by name below this folder; `??` searches file contents |

## Shortcuts

F1 lists every shortcut. The main ones:

| Keys | Action |
| --- | --- |
| Ctrl+N, Ctrl+T, Ctrl+W, Ctrl+Shift+T | new window, new tab, close tab, reopen tab |
| Ctrl+L, Ctrl+F, Ctrl+Shift+P | location, search, command palette |
| Alt+Left / Right / Up | back, forward, parent |
| F2, Ctrl+F2 | rename, batch rename |
| Delete, Shift+Delete | trash, delete permanently (asks first) |
| Ctrl+Z, Ctrl+Shift+Z | undo, redo |
| F3, F6, F7, F8 | split view, other pane, copy to it, move to it |
| F9, Ctrl+P | sidebar, preview |
| Ctrl+1 / 2 / 3, Ctrl + / - / 0 | list, compact, thumbnails; zoom |
| F4, Ctrl+Shift+O | terminal here, file operations |

## Settings

Settings are kept in `~/.config/feather-fm/config` (or under `$XDG_CONFIG_HOME`), one `key=value` per line, and your own themes
in `~/.config/feather-fm/themes/`. Close every window before editing `config`: it is read at start and rewritten while running.

Fonts and their size are easiest to choose in Menu > View > Font... (Ctrl+Shift+G), which previews them as you move through the list.

| Key | Meaning |
| --- | --- |
| `font_size` | 9 to 24, default 12; also Ctrl + / - / 0 |
| `ui_font` | font of lists, menus and dialogs, such as `ui_font=Inter` |
| `font` | monospace font, for file previews and all text in monospace themes such as Bloomberg |

## Copying and dragging files between apps

Copy, cut, paste and drag work with other file managers and apps on Wayland. Stock FLTK offers only plain text there, so
`patches/fltk-wayland-file-lists.patch` adds file lists. Dropping files from another app copies them; hold Shift to move.
On X11 other apps receive copied or dragged files as text only.

## Architecture

- `src/core`: no FLTK. Listing, search, places, openers, file operations, undo, trash and archives.
  `core.h` is the whole interface. Work runs on threads and results return through `tk::post`.
- `src/ui`: one UI thread. `ui.h` is the interface between its parts.
  - `main.cpp` queues posted callbacks and parses arguments; `ipc.cpp` hands arguments to a running instance.
  - `mainwindow.cpp` owns tabs, panes and layout. The sidebar, preview and second pane exist only while visible.
  - `actions.cpp` is one table that drives menus, keys and the command bar.
  - `fileview.cpp` draws a location. Only visible rows cost anything to draw.
  - `dialogs.cpp` holds every dialog and the operation hooks.

Callbacks that outlive a widget go through `weak_ref` or an alive token, and widgets are freed with
`Fl::delete_widget`, so closing a window from its own handlers is safe.

## Licence

GNU General Public License, version 3 only: see `LICENSE`. Built-in libraries are listed in `data/THIRD-PARTY.md`.
