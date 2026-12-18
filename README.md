<p align="center">
  <img src="data/icons/feather-fm.svg" alt="feather-fm logo: a feather shaped like an antenna, broadcasting" width="128">
</p>

<h1 align="center">feather-fm</h1>

<p align="center">
  <b>A dense, low-memory file manager for Linux.</b><br>
  Five windows in about 37 MB. Tight rows, no icons, 19 themes.
</p>

<p align="center">
  <a href="https://github.com/MasonEG/feather-fm/actions/workflows/build.yml"><img src="https://github.com/MasonEG/feather-fm/actions/workflows/build.yml/badge.svg" alt="build"></a>
  <img src="https://img.shields.io/badge/platform-Linux-2b2b2b?logo=linux&logoColor=white" alt="Linux">
  <img src="https://img.shields.io/badge/Wayland%20%2B%20X11-native-2b2b2b" alt="Wayland and X11">
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white" alt="C++20">
  <img src="https://img.shields.io/badge/license-GPL--3.0-blue" alt="GPL-3.0">
</p>

<p align="center">
  <a href="#download"><b>Download</b></a> ·
  <a href="#highlights"><b>Highlights</b></a> ·
  <a href="#shortcuts"><b>Shortcuts</b></a> ·
  <a href="docs/theming.md"><b>Theming</b></a> ·
  <a href="#build"><b>Build</b></a>
</p>

A dense, low-memory file manager for Linux. I made this because I was tired of memory consumption from Cosmic Files and Nautilus, and didn't find a low memory alternative that met my aesthetic opinions. Meant to be highly customizable and has more features than most stock file managers. I made this entirely with Claude code. For theming see docs/theming.md.
All windows share one process, so another window costs little. C++20, FLTK 1.4, GIO.

| Blender Dark | Blender Light |
| --- | --- |
| ![feather-fm in the Blender Dark theme](docs/images/theme-blender-dark.png) | ![feather-fm in the Blender Light theme](docs/images/theme-blender-light.png) |
| **Bloomberg** | **Phosphor** |
| ![feather-fm in the Bloomberg theme](docs/images/theme-bloomberg.png) | ![feather-fm in the Phosphor theme](docs/images/theme-phosphor.png) |

These show test files in split view; Menu > View > Theme (Ctrl+Shift+Y) has the other themes.

## Highlights

<table>
  <tr><td>🪶 <b>Light</b></td><td>One shared process for every window: five windows use about 37 MB on Wayland.</td></tr>
  <tr><td>🗂️ <b>Tabs and split view</b></td><td>Two panes, tabs in each, and you can drag a tab out to make a new window.</td></tr>
  <tr><td>⌨️ <b>Keyboard first</b></td><td>A command palette, a breadcrumb path bar you can type into, and shortcuts for everything.</td></tr>
  <tr><td>🎨 <b>19 themes</b></td><td>Blender, Bloomberg terminal, phosphor CRT, Mac OS 9, Aqua, Windows 95, BeOS, Amiga, Swing, Synthwave… or <a href="docs/theming.md">write your own</a>.</td></tr>
  <tr><td>📌 <b>Dividers</b></td><td>Group sidebar places into Places, Bookmarks and folders of your own, in any order.</td></tr>
  <tr><td>🌿 <b>Git built in</b></td><td>Status, diff, commit, pull and push from the menu, for the folder you're in.</td></tr>
  <tr><td>🔍 <b>Search and previews</b></td><td>Filter as you type, search names or contents below a folder, and preview files beside the list.</td></tr>
  <tr><td>↩️ <b>Undo</b></td><td>Copy, move, rename and trash run in the background and can be undone.</td></tr>
  <tr><td>📦 <b>Archives and remote places</b></td><td>Make and extract .zip, .tar.* and .7z, and open network shares and devices through GVfs.</td></tr>
</table>

## Download

Get the [latest release](https://github.com/MasonEG/feather-fm/releases/latest) in the format your system uses:

| You use | Download | Install |
| --- | --- | --- |
| Debian, Ubuntu, Pop!_OS, Mint | `.deb` | `sudo apt install ./feather-fm_*.deb` |
| Fedora, openSUSE, RHEL | `.rpm` | `sudo dnf install ./feather-fm-*.rpm` |
| Arch, Manjaro, EndeavourOS | `.pkg.tar.zst` | `sudo pacman -U feather-fm-*.pkg.tar.zst` |
| Any distribution, nothing to install | `.AppImage` | `chmod +x feather-fm-*.AppImage`, then run it |
| Any distribution, without root | `.tar.gz` | unpack, then `./install.sh` (`--uninstall` removes it) |

All of them are for 64-bit x86 and need glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36 and later).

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

`tools/package.sh` writes packages to `dist/`, and `tools/appimage.sh` then adds an AppImage (it downloads linuxdeploy):

| File | For | Install |
| --- | --- | --- |
| `.deb` | Debian, Ubuntu, Pop!_OS, Mint | `sudo apt install ./dist/feather-fm_*.deb` |
| `.rpm` (needs `rpmbuild`) | Fedora, openSUSE | `sudo dnf install ./dist/feather-fm-*.rpm` |
| `.tar.gz` | anything else, or no root | unpack, then `./install.sh` (`--uninstall` removes it) |

The program in the tarball also runs in place from `bin/`. It uses the system's GLib, cairo, Pango, libarchive,
Wayland and X11 libraries, which desktop systems normally have. Packages need the glibc of the machine that built them or newer,
so GitHub Actions builds them on Ubuntu 22.04 and tries them on Debian 12, Ubuntu 24.04, Fedora, openSUSE and Arch.
It also builds the Arch package from the tarball with `packaging/arch/PKGBUILD`.

To release: set the version in `CMakeLists.txt`, then push a tag such as `v0.2.0`. GitHub Actions builds and tests every
package and publishes them as a release, with download notes from `packaging/release-notes.md`.

Nothing here changes your default file manager. To do that: `xdg-mime default feather-fm.desktop inode/directory`

## Sidebar

The sidebar is split into dividers. Places, Devices and Network are always there. Bookmarks starts empty, and you can make
more dividers of your own. Right-click a folder and pick Add to to put it in Places, Bookmarks or one of yours. Ctrl+D adds
the folder you are in to Bookmarks. Right-click the sidebar, or use Menu > View > Edit dividers, to rename, reorder or delete
dividers and the folders in them. Devices and Network fill themselves in, but you can move them. Your desktop's GTK bookmarks,
which other file managers share, are no longer shown.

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
| Ctrl+G, Ctrl+B | Git status and commit, Git checkout |
| Ctrl+Shift+E, Ctrl+Shift+R | execute, execute with |
| Ctrl+D | add this folder to Bookmarks; right-click a folder for Add to > any divider |

Drag a tab well away from the tab row to open it in a window of its own.

## Git

The Git commands are under Menu > Git, and under Git when you right-click.

- **Status and commit**: changed files with their differences. Tick files to stage them, write a message, commit, pull and push.
- **Checkout**: type to find a branch, name a new one, or enter a tag or commit. Remote branches are tracked automatically.
- **Clone**: takes any address Git does, a pasted `git clone ...` line, or `owner/name` for GitHub.
- Also history (of a file too), changes, fetch, pull, push, stage, unstage, stash and creating a repository.

Nothing is forced or discarded: a checkout that would overwrite your changes is refused, and pull only fast-forwards. Your own Git
settings, credential helpers and SSH agent are used. When Git has to ask for a password, a button runs the same command in a terminal.
Looking at a folder only reads its `.git` files; the `git` program starts when you choose a command.

## Running files

Opening a file never runs it. Right-click for:

- **Execute**, for files marked executable: programs, scripts with a working `#!` line, and types that have a command under
  Menu > Tools > Run commands...
- **Execute with**, for those and for scripts that are not executable or whose interpreter is missing. It lists the programs that fit,
  including a Python `.venv` in the folder or above it, and Other... takes any command. Programs and scripts with a working `#!` line
  can also be made executable from here.

Files run in their own folder, in a terminal window that stays open until you press Enter. AppImages start without one.
Run commands... maps file types to commands, such as `py pyw` to `python3`; put `%f` where the file should go if it is not last.

## Settings

Settings are kept in `~/.config/feather-fm/config` (or under `$XDG_CONFIG_HOME`), one `key=value` per line, and your own themes
in `~/.config/feather-fm/themes/`. Close every window before editing `config`: it is read at start and rewritten while running.

Fonts and their size are easiest to choose in Menu > View > Font... (Ctrl+Shift+G), which previews them as you move through the list.

| Key | Meaning |
| --- | --- |
| `font_size` | 9 to 24, default 12; also Ctrl + / - / 0 |
| `ui_font` | font of lists, menus and dialogs, such as `ui_font=Inter` |
| `terminal` | terminal for Execute and F4, such as `foot`; give an unfamiliar one its option too: `myterm -e` |
| `run_commands` | set by Run commands... |
| `font` | monospace font, for file previews and all text in monospace themes such as Bloomberg |
| `scrollbars` | `thin`, `normal` or `wide`; they follow the font size. Also Menu > View |
| `own_titlebar` | `1` hides the desktop's title bar and puts minimize, maximize and close at the right end of the top bar (Wayland only). Also Menu > Window |
| `sidebar.collapsed` | dividers folded away; click a divider's heading to fold it |
| `dividers` | the sidebar's dividers in order: `places`, `bookmarks`, `devices`, `network` and your own (`d1`, `d2`...). Edit them with Menu > View > Edit dividers, or right-click the sidebar |
| `divider.ID.name`, `divider.ID.items` | a divider's name and its folders, separated by spaces with `%20` inside names |

With feather-fm's own title bar, drag the empty part of the top bar to move the window, double-click it to maximize, and
right-click it for the desktop's window menu. The window's edges resize it.

## Copying and dragging files between apps

Copy, cut, paste and drag work with other file managers and apps on Wayland. Stock FLTK offers only plain text there, so
`patches/fltk-wayland-file-lists.patch` adds file lists. `patches/fltk-wayland-redraw-and-menus.patch` stops FLTK writing into a
buffer the compositor still reads (which left stale pixels under COSMIC), keeps menus usable when the compositor moves them
away from the display edge, and lets the app move and resize its window for its own title bar. Dropping files from another app copies them; hold Shift to move.
On X11 other apps receive copied or dragged files as text only.

## Architecture

- `src/core`: no FLTK. Listing, search, places, openers, running files, Git, file operations, undo, trash and archives.
  `core.h` is the whole interface. Work runs on threads and results return through `tk::post`.
- `src/ui`: one UI thread. `ui.h` is the interface between its parts.
  - `main.cpp` queues posted callbacks and parses arguments; `ipc.cpp` hands arguments to a running instance.
  - `mainwindow.cpp` owns tabs, panes and layout. The sidebar, preview and second pane exist only while visible.
  - `actions.cpp` is one table that drives menus, keys and the command bar.
  - `fileview.cpp` draws a location. Only visible rows cost anything to draw.
  - `dialogs.cpp` holds most dialogs and the operation hooks; `git.cpp` and `run.cpp` hold those for Git and running files.

Callbacks that outlive a widget go through `weak_ref` or an alive token, and widgets are freed with
`Fl::delete_widget`, so closing a window from its own handlers is safe.

## Licence

GNU General Public License, version 3 only: see `LICENSE`. Built-in libraries are listed in `data/THIRD-PARTY.md`.
