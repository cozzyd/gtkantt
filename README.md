# gtkantt

A small vibecoded GTK4 desktop application for creating and viewing Gantt charts.

![screenshot](docs/screenshot.png)

## Features

- **Timeline view** with a sticky date ruler (months + day numbers), weekend
  shading, and a red "today" marker.
- **Sticky task sidebar** showing each task's colour, start date, duration and
  assignee.
- **Task bars** with a progress fill and percentage label.
- **Multiple dependencies** per task, drawn as elbow arrows from every
  predecessor.
- **Editing**
  - Add / Edit / Delete tasks from the toolbar (name, assignee, start date via a
    calendar, duration, % progress, dependencies, colour, multi-line
    description).
  - Double-click a bar to edit it; hover a bar for a details tooltip.
  - Drag a bar to reschedule it; drag either edge to resize (snaps to days).
- **Zoom** in/out and a "scroll to today" button.
- **Save / Open** charts as plain-text `.gantt` files (GLib key-file format).
- **Export** to PDF, SVG or PNG — both from the **Export…** button and headless
  from the command line.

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

## Keyboard shortcuts

| Key        | Action            |
|------------|-------------------|
| `Insert`   | Add task          |
| `Delete`   | Delete selected   |
| `Ctrl+N`   | New chart         |
| `Ctrl+O`   | Open              |
| `Ctrl+S`   | Save              |
| `Ctrl+E`   | Export…           |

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
