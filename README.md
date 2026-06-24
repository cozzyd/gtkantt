<img src="docs/logo.png" width="104" alt="gtkantt logo">

# gtkantt

A small vibecoded (Claude) GTK4 desktop application for creating and viewing Gantt charts.

![screenshot](docs/screenshot.png)

## Features

- **Timeline view** with a sticky date ruler (months + day numbers), weekend
  shading, and a red "today" marker.
- **Sticky task sidebar** showing each task's colour, start date, duration and
  assignee.
- **Task bars** with a progress fill and percentage label.
- **Multiple dependencies** per task, drawn as elbow arrows from every
  predecessor. Links that break causality — a task starting before a
  predecessor finishes — are drawn in red.
- **Selected-task details** in a panel along the bottom (assignee, start/end,
  duration, progress, predecessors, the tasks it blocks, and notes), including a
  warning when the task starts before a predecessor finishes.
- **Editing**
  - Add / Edit / Delete tasks from the toolbar (name, assignee, start date via a
    calendar, duration, % progress, dependencies, colour, multi-line
    description).
  - Double-click a bar to edit it; hover a bar for a details tooltip.
  - Drag a bar to reschedule it; drag either edge to resize (snaps to days).
  - Navigate tasks with the **↑/↓** keys; reorder them with the toolbar
    move buttons or **Ctrl+↑ / Ctrl+↓**.
  - With a task selected, edit it from the keyboard: **←/→** move it in time,
    **Shift+←/→** resize it, **PgUp/PgDn** adjust progress.
  - **Link on the chart:** select a bar, then **Ctrl+click** another to make it
    depend on the selected one (chains with successive Ctrl+clicks);
    **Ctrl+Shift+click** removes a link. Cycles are prevented automatically.
- **Zoom** in/out and a "scroll to today" button.
- **Save / Open** charts as plain-text `.gantt` files (GLib key-file format).
- **Export** to PDF, SVG or PNG — both from the **Export…** button and headless
  from the command line.
- **Undo / redo** for every edit (`Ctrl+Z` / `Ctrl+Y`), and a prompt before
  discarding unsaved changes on New, Open or Quit.
- Built-in **keyboard-shortcut help** (`F1`).

## Dependencies

gtkantt is written in C and depends only on **GTK 4** (which transitively pulls
in GLib, GObject, Cairo, Pango and GDK). PDF/SVG export uses Cairo's PDF and SVG
surface backends, which are enabled in the Cairo shipped by both Fedora and
Debian — no extra package is needed.

> **GTK version:** GTK **4.14 or newer** is required. The app uses
> `GtkFileDialog`, `GtkColorDialogButton` and `gtk_calendar_set_date`, which were
> introduced in GTK 4.10–4.14. Distributions that ship older GTK (e.g. Debian 12
> "bookworm" with GTK 4.8, or Ubuntu 22.04 with GTK 4.6) are too old; use a newer
> release or build GTK from source.

### Fedora

```sh
sudo dnf install gcc make pkgconf-pkg-config gtk4-devel
```

- `gtk4-devel` — GTK 4 headers and pkg-config files (pulls in
  `glib2-devel`, `cairo-devel`, `pango-devel`, etc.).
- `gcc`, `make` — C toolchain and build driver.
- `pkgconf-pkg-config` — provides `pkg-config`, used by the Makefile to locate
  GTK. (Fedora 39+; on older releases the package is `pkgconfig`.)

Fedora 40+ ships GTK ≥ 4.14, so the build dependencies above are sufficient.

### Debian / Ubuntu

```sh
sudo apt install build-essential pkg-config libgtk-4-dev
```

- `libgtk-4-dev` — GTK 4 headers and pkg-config files (pulls in
  `libglib2.0-dev`, `libcairo2-dev`, `libpango1.0-dev`, etc.).
- `build-essential` — `gcc`, `make` and friends.
- `pkg-config` — used by the Makefile to locate GTK (not included in
  `build-essential`).

Suitable on releases with GTK ≥ 4.14: **Debian 13 "trixie"** (GTK 4.18) and
**Ubuntu 24.04 LTS** (GTK 4.14) or newer.

### Runtime note: file dialogs

The Open / Save / Export dialogs use `GtkFileDialog`, which prefers the XDG
**desktop portal** when one is available. Desktop installs (GNOME, KDE, …)
already provide it. On a minimal/headless system without a portal, GTK falls
back to its built-in file chooser. If you want the portal anyway, install:

- Fedora: `xdg-desktop-portal` plus a backend such as `xdg-desktop-portal-gtk`.
- Debian/Ubuntu: `xdg-desktop-portal` plus `xdg-desktop-portal-gtk`.

You can force the built-in chooser at any time with `GTK_USE_PORTAL=0`.

## Building

```sh
make            # builds ./gtkantt
make run        # build and launch
make clean
```

The Makefile simply compiles `src/main.c` with
`pkg-config --cflags --libs gtk4`.

### Installing

```sh
sudo make install            # /usr/local by default
make install PREFIX=~/.local # or a user-local prefix
```

This installs the `gtkantt` binary, the application icon
(`net.cozzyd.Gtkantt`, shipped as a scalable SVG plus a 48px PNG) into the hicolor
icon theme, and an `net.cozzyd.Gtkantt.desktop` launcher, then refreshes the icon
cache. Uninstall with `make uninstall`.

**Window icon.** On **Wayland** the compositor resolves a window's icon from the
installed `.desktop` file (matched by the application ID, `net.cozzyd.Gtkantt`),
so the icon only appears once the app is installed somewhere the session can see
it — a user-local `make install PREFIX=~/.local` is enough, no root required. On
**X11** the app also picks up its icon from the bundled `assets/icons` directory
when run straight from the build tree.

### Packaging

A source tarball, an RPM spec (`gtkantt.spec`) and Debian packaging
(`debian/`) are included.

```sh
make dist                       # -> gtkantt-0.1.0.tar.gz
```

**RPM (Fedora/RHEL/openSUSE):**

```sh
# build deps: gcc make pkgconf-pkg-config gtk4-devel desktop-file-utils rpm-build
make rpm        # builds into ./build/rpm/RPMS/ (and SRPMS/)
```

`make rpm` is self-contained — it uses a local `build/rpm` tree and does not
touch `~/rpmbuild`.

**Debian/Ubuntu:**

```sh
# build deps: build-essential debhelper pkg-config libgtk-4-dev desktop-file-utils
make deb         # wraps dpkg-buildpackage, collects artifacts in ./build/deb/
```

Both honour the standard `PREFIX`/`DESTDIR` of the Makefile and point the
runtime icon search path at `/usr/share/icons`.

**Flatpak:**

```sh
# needs flatpak-builder and the GNOME 49 runtime + SDK
flatpak remote-add --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install flathub org.gnome.Platform//49 org.gnome.Sdk//49
make flatpak                 # builds + installs net.cozzyd.Gtkantt (user scope)
flatpak run net.cozzyd.Gtkantt
```

`make flatpak` builds against the installed GNOME runtime/SDK (a **system-scope**
SDK is fine) and installs the app to your **user** scope from a local repo, so
the SDK does not need to be duplicated into user scope and no remote signatures
are involved. The manifest is `net.cozzyd.Gtkantt.yaml` and the AppStream
metainfo is `assets/net.cozzyd.Gtkantt.metainfo.xml`. File access goes through
the desktop portal, so the sandbox needs no filesystem permissions — and a
Flatpak install also gives you the window icon on Wayland for free.

## Running

```sh
./gtkantt                       # opens the GUI with a sample chart
```

### Headless / batch export

Render a chart to a file without opening a window — handy for scripts and CI.
The output format is chosen from the extension (`.pdf`, `.svg`, `.png`):

```sh
./gtkantt --export chart.pdf                  # export the built-in sample
./gtkantt --open plan.gantt --export plan.pdf # open a saved chart and export it
./gtkantt --open plan.gantt --export plan.svg
./gtkantt --open plan.gantt --export plan.png
```

The export geometry can be tuned with `--row-height N` (22–64) and
`--day-width N`, handy for nicer screenshots:

```sh
./gtkantt --open plan.gantt --row-height 48 --day-width 28 --export plan.png
```

## Keyboard shortcuts

| Key                  | Action                                  |
|----------------------|-----------------------------------------|
| `↑` / `↓`            | Select previous / next task             |
| `Enter` / `Space`    | Edit selected task                      |
| double-click         | Edit task (bar or sidebar)              |
| `Ctrl+↑` / `Ctrl+↓`  | Move selected task up / down (reorder)  |
| `←` / `→`            | Move selected task earlier / later (1 day) |
| `Shift+←` / `Shift+→`| Shorten / lengthen selected task (1 day) |
| `PgUp` / `PgDn`      | Increase / decrease progress (5%)       |
| `+` / `-` or `Ctrl+scroll` | Zoom in / out                     |
| `Ctrl+Shift+scroll`  | Adjust task row height                  |
| `Insert`             | Add task                                |
| `Delete`             | Delete selected                         |
| `Ctrl+click`         | Link clicked task to the selected one   |
| `Ctrl+Shift+click`   | Unlink clicked task from the selected   |
| `Ctrl+N`             | New chart                               |
| `Ctrl+O`             | Open                                    |
| `Ctrl+S`             | Save                                    |
| `Ctrl+E`             | Export…                                 |
| `Ctrl+Z`             | Undo                                    |
| `Ctrl+Y` / `Ctrl+Shift+Z` | Redo                               |
| `F1`                 | Show keyboard shortcuts                 |

## File format

`.gantt` files are human-readable GLib key files. Dependencies are a
semicolon-separated list of task ids (the older single-`dep` key is still read
for backward compatibility):

```ini
[meta]
app=gtkantt
version=1

[task 3]
order=2
name=Implementation
assignee=Carol
description=Build the core features against the approved design.
start=2026-07-08
duration=18
progress=25
deps=1;2;
color=rgb(89,161,79)
```
