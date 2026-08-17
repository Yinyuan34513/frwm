# rwm

A minimal X11 window manager written in C and Xlib, designed as a learning
project. It implements the classic essentials of a window manager in a single
file: frame-based reparenting, moving and resizing windows, focus management,
and graceful window closing.

## Features

- Reparents every top-level window into a bordered frame; the focused window
  gets a red border, unfocused ones get a black border
- Move and resize windows interactively:
  - `Alt+LeftDrag` — move
  - `Alt+RightDrag` — resize (anchored at the top-left corner)
- Input focus follows the pointer; `Alt+Tab` cycles focus through all windows
- `Alt+F4` / `Alt+Q` closes the focused window (prefers the
  `WM_DELETE_WINDOW` protocol so applications can exit gracefully)
- Sets the desktop background color on startup (default `gray30`, see
  `BG_COLOR` in `main.c`)
- Detects and handles clients that exit or hide themselves, and manages
  windows that already exist at startup
- Refuses to start (with a clear error) if another window manager is running
- Key grabs include all lock-modifier combinations, so NumLock/CapsLock do
  not break the shortcuts

## Requirements

- A C compiler, `make`, and X11 development files
- For `make test`: Xephyr and xterm

Debian/Ubuntu:

```sh
sudo apt install gcc make libx11-dev xserver-xephyr xterm
```

## Build

```sh
make          # builds ./rwm
make static   # builds ./rwm-static, fully statically linked
make clean    # removes build artifacts
```

The static target uses `pkg-config --static` to resolve the full X11
dependency chain. It also requires the static archives (`libx11-dev`,
`libxcb1-dev`, `libxau-dev`, `libxdmcp-dev`); a friendly error is printed if
they are missing.

## Test

```sh
make test
```

This starts Xephyr on `DISPLAY=:1`, launches rwm inside it together with two
xterms (one shows a cheat sheet), and cleans everything up when you press
`Ctrl+C` in the terminal where you ran it.

Shortcuts inside the test session:

| Shortcut            | Action                          |
| ------------------- | ------------------------------- |
| `Alt+LeftDrag`      | Move window                     |
| `Alt+RightDrag`     | Resize window                   |
| `Alt+Tab`           | Cycle focus                     |
| `Alt+F4` / `Alt+Q`  | Close focused window            |

> Run on a real display only if no other window manager is active (e.g. from
> a bare `startx`); rwm will detect and refuse to run alongside another WM.

## How it works

`main.c` follows the structure every small WM shares:

1. **Connect & take over** — open the display, select
   `SubstructureRedirectMask` on the root window so map/configure requests of
   top-level windows are redirected to rwm instead of being executed by the
   server.
2. **Grab bindings** — `Alt` + mouse buttons and keys are grabbed on the root
   window. Grabs match the modifier state *exactly*, so rwm detects the real
   modifier bits of `Alt`, `CapsLock`, `NumLock` and `ScrollLock` from the
   keymap and grabs every `Alt+lock` combination. `owner_events=False` makes
   all drag events report to root with root coordinates.
3. **Manage windows** — on `MapRequest`, each new client window is reparented
   into a frame window (the client sits inside the frame's border) and added
   to a small linked list. The frame intercepts the client's future requests,
   and the client is put into the X save set so it survives an rwm crash.
4. **Event loop** — move/resize are computed from the pointer deltas recorded
   at `ButtonPress`; `ConfigureRequest` is forwarded to the client with the
   frame following along; `UnmapNotify`/`DestroyNotify` keep the frame and the
   window list in sync; `EnterNotify` provides focus-follows-pointer.

The design follows the spirit of [tinywm](http://incise.org/tinywm.html).

## Limitations

- No decorations, titlebars, taskbar, workspaces or EWMH support — stacking
  is manual (`Alt+Tab` raises)
- Resize is bottom-right-only and ignores per-window size hints
- No restart/reload support; rwm is killed to exit
- The desktop background is set as a plain color; wallpaper tools (`feh`,
  `xsetroot`) expect a Pixmap in the `_XROOTPMAP_ID` property instead

## License

Written as a learning exercise; use it however you like.
