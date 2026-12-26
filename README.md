# frwm — Fix RWM

A fork of [`rwm`](https://github.com/Rainy101112/rwm) that keeps the original idea
(**one C file, Xlib only, no decorations, no taskbar, no config file**) and fixes
what made it hostile to use and wrong on the wire.

> **Naming warning.** `Rainy101112/rwm` is *this* upstream: "A simple Window
> Manager based on X11", C, ~540 lines, BSD-3-Clause.
> `Rainy101112/rvm` — one letter away — is a different project entirely:
> "A simple cross-platform virtual machine", C, MIT, ~120 KB. Forking the
> wrong one is an easy mistake; nothing here comes from the VM.

Upstream `rwm` is 543 lines. It reparents windows into frames and does almost
nothing else: three keyboard grabs (`Alt+F4`, `Alt+q`, `Alt+Tab`), no ICCCM
`ConfigureNotify` after a WM-initiated move, no `WM_STATE`, no EWMH at all. You
can only close a window if you remember the key, you cannot move or resize
without a mouse, and a client that moves itself ends up at double the offset it
asked for.

frwm is the same program with those defects repaired and the missing keyboard
paths added. It is still ~850 lines in one file with one dependency; it is not a
desktop environment and is not trying to become one.

---

## Quick start

```sh
make                          # build ./frwm
./frwm                        # manage the current $DISPLAY
./frwm --nested 1280x800      # or run nested, inside Xephyr, without touching your session
./frwm --help                 # options and key bindings
make test                     # headless self-test, 46 assertions
./frwm -d                     # say what happens to every window
```

Exit with `Ctrl+C` in the terminal you started it from, or `Alt+F4` on an empty
desktop area (there is no other way out — see *Deliberately missing*).

## Configuration: `frwm.cfg` (optional)

frwm runs on its defaults with no file at all. If one is present it is read
before the display is opened:

```
./frwm.cfg
$XDG_CONFIG_HOME/frwm/frwm.cfg
~/.config/frwm/frwm.cfg
~/.frwm.cfg
```

or pass `frwm --config PATH`. One `setting value` per line, `#`/`;` starts a
comment line, unknown settings are reported on stderr and ignored — a typo
never costs you the session. `frwm.cfg.example` is the annotated version:

```
desktop        gray30        # root background: X colour name or #rrggbb
border         3              # frame border in pixels, 0..32
normal_border  black          # unfocused frame colour
focus_border   red            # focused frame colour
key_step       16             # pixels per Alt+arrow press, 1..400
edge_keep      40             # px of the frame that always stay on screen
cursor         left_ptr       # left_ptr, xterm, hand1, fleur, watch, ...
menu_font      fixed          # core font used by the root menu

start xterm -e top            # run once the screen is managed (up to 8)
start xclock -geometry 120x120+20+20
```

`start` lines go through `/bin/sh -c`, are launched only after the existing
windows have been mapped (so they are managed like any other client), and are
sent SIGTERM when frwm exits. The startup banner says what was read:

```
frwm: config /home/you/.config/frwm/frwm.cfg (border=3, key_step=16, edge_keep=40, desktop=gray30, cursor=left_ptr, start=2)
```

This is the one place where the fork grew beyond "no configuration": it is a
flat key/value file with no parser, no includes, no scripting — the mismatch
with the paragraph below is intentional and documented.

## Command line

```
frwm [-h|--help] [-v|--version] [-n|--nested [GEOM]] [-H|--headless [GEOM]]
     [-c|--config PATH] [-d|--debug]
```

`--nested` starts `Xephyr` on the first free display number (`Xvfb` if Xephyr
is not installed), waits until that display answers, rewrites `$DISPLAY` and
manages it. It prints which display it took:

```
frwm: nested display :1 (1280x800x24)
```

so the clients you want to test go in with `DISPLAY=:1 foo`. The server is
killed when frwm exits (SIGINT/SIGTERM or `Exit frwm` in the menu). `GEOM` is
`WIDTHxHEIGHT[xDEPTH]` and defaults to `1024x768x24`.

### Diagnosing "nothing is managed"

If windows come up without a frame, run frwm with `-d` (or `FRWM_DEBUG=1`). It
answers the four questions a screenshot cannot:

```
frwm[debug]: display=:0 screen=0 root=0x50d screen=1920x1080
frwm[debug]: startup: 0 framed window(s), 0 other child(ren) of root 0x50d
frwm[debug]: MapRequest 0x400001 (new client)
frwm[debug]: managed 0x400001 -> frame 0x200005 (300x200+60+60, client border 0 -> 0)
frwm[debug]: startup: child 0x600002 is NOT framed (override_redirect=1 map_state=2 200x40+10+10)
```

- **nothing after `display=`** — frwm died before the loop; look above it.
- **`already has a window manager (SubstructureRedirect is taken)`** — the
  display you pointed at already has a WM (your desktop), so this WM cannot own
  any window there. That is not a bug in frwm: quit that WM, use `--nested`,
  or use `--headless` on a throwaway server.
- **`MapRequest` appears but no `managed`** — read the `skip` line: an
  `override_redirect` window is a menu/tooltip and is *supposed* to stay
  unframed.
- **neither appears** — the client never mapped on this display; check that the
  app got the same `$DISPLAY` frwm printed.
- **`border 0 from the config`** — your `frwm.cfg` asked for frames of zero
  width, so there is nothing visible to see around windows.

## Keys and mouse

| Binding | Action |
|---|---|
| `Alt+LeftDrag` | move window |
| `Alt+RightDrag` | resize window (bottom-right anchored) |
| `Alt+←/→/↑/↓` | move window by 16 px |
| `Alt+Shift+←/→/↑/↓` | resize window by 16 px |
| `Alt+Tab` / `Alt+Shift+Tab` | cycle focus forward / backward |
| `Alt+F4`, `Alt+Q` | close focused window (falls back to the window under the pointer) |
| right click on the desktop | menu: managed windows, `Close window`, `Exit frwm` |
| click | focus |

The menu is drawn with Xlib primitives and the core `fixed` font, grabs the
pointer and keyboard while it is open, and works without a mouse: `↑`/`↓` move,
`Return` activates, `Esc` cancels. Right clicks inside a client window are left
to the client — only bare desktop right clicks open it (that is why the frame
border, all 3 px of it, still belongs to the WM).

![the root menu](docs/menu.png)

Focus follows the pointer, with one deliberate exception: after a keyboard focus
change (`Alt+Tab`) the new focus is kept **until the pointer actually moves**, so
`Alt+Tab` does not instantly undo itself the way it does in upstream.

## What was broken upstream, and what the fix was

**1. `ConfigureRequest` applied the frame offset twice.** Upstream did
`XConfigureWindow(client, r->x, r->y)` and then moved the frame to
`wa.x - BORDER_W`; since the client is already a child of the frame, its
coordinates are frame-relative and the offset got applied twice. Measured on
upstream: `xdotool windowmove <client> 300 200` → client absolute position
**600,400**, frame at 297,197. The real root cause is a missing piece of ICCCM
4.1.5 — after the WM moves a reparented client it must send a synthetic
`ConfigureNotify` carrying the **root-relative** geometry — so upstream bolted
on "move the frame to wherever the client says" and paid for it with the double
offset.

frwm keeps managed clients pinned at `(0,0)` inside their frame, moves only the
frame, and sends the synthetic `ConfigureNotify` with root coordinates. Measured
after the fix: `windowmove 300 200` → client at **300,200**, and the client
receives `ConfigureNotify x=300 y=200`, matching what `xwininfo` reports.

**2. The error handler swallowed everything.** Upstream's handler returned 0 for
every error, including ones that mean "this WM is not going to work". frwm stays
quiet only for the expected `BadWindow`/`BadMatch`/`BadDrawable`/`BadValue`
during map/unmap races and keeps `BadAccess` on `ChangeWindowAttributes` fatal
(that is the "another WM is already running" case), printing anything else.

**3. Nothing was reachable without a mouse.** Added the arrow-key move/resize
bindings above, `Alt+Shift+Tab`, and a close that falls back to the pointer when
focus is nowhere (focus can legitimately be `None`).

**4. A window could be dragged completely off-screen.** `EDGE_KEEP` (40 px) is
now left reachable on every side.

**5. Missing ICCCM/EWMH contract.** Now published/honoured: `WM_STATE`
(`NormalState`/`WithdrawnState`), `WM_TAKE_FOCUS` (message *and* `XSetInputFocus`,
because clients disagree about which one they obey), `PMinSize`/`PMaxSize` while
resizing, and the EWMH minimum `_NET_SUPPORTED`, `_NET_CLIENT_LIST`,
`_NET_ACTIVE_WINDOW` (including honouring `_NET_ACTIVE_WINDOW` client messages),
so panel/taskbar/switcher/screen-recorder code can see what is going on.

**6. The pointer could disappear.** Neither upstream nor the first cut of this
fork ever defined a cursor. A window with a `None` cursor inherits its parent's,
and a root window with a `None` cursor means *draw no pointer at all* — which is
exactly what a bare server (Xvfb, or Xorg started without a session) reports.
Frames were created without an explicit cursor and inherited that, so the whole
desktop could come up with an invisible pointer. `frwm` now creates
`XC_left_ptr` once, defines it on the root *before* any frame exists, defines it
on every frame, and passes it to the button grabs so a drag never swaps in a
blank cursor over a client that sets one.

If `XCreateFontCursor` itself fails — a server with no font path at all —
frwm falls back to a hand-drawn 8×12 arrow built from a bitmap, which needs
nothing from the font system, and the startup line reports what happened:

```
frwm: altmask=0x8 lockmasks={0x2, 0x10, 0x0} cursor=0x200001
```

A non-zero `cursor=` means a cursor really was created and installed on the
root. If it prints zero, the server refused both paths and frwm says so on
stderr. Note this only fixes what the *window manager* controls: if the X
driver never allocates a cursor (hardware cursor unavailable and `SWCursor`
off, or the server was started with `-nocursor`), the pointer is invisible on
every window and no WM can change that.

**7. A client that had its own border width was framed off-centre.** Upstream
reparented the client without touching its border, so a client created with
`XCreateSimpleWindow(..., 2, ...)` kept a 2 px border *inside* a 3 px frame:
the border painted over the frame and the client sat 2 px off the frame's inner
edge. frwm zeroes the client border after reparenting. Measured with a client
built with border 2: before, client border stayed **2** and its inner origin sat
at 83 with the frame at 80; after, client border is **0**, client origin 83,
frame 206 = 200 + 2×3, i.e. exactly centred.

**8. "No window is managed" was unanswerable.** frwm now has `-d/--debug`
(`FRWM_DEBUG=1`): it prints the display and root it took over, every
`MapRequest`, every window it framed (with the frame id), every child of root it
deliberately left alone and why, and the startup audit count. If the display
already has a WM, the error message says so explicitly and offers `--nested` /
`--headless` instead of a bare sentence. A `border 0` config entry now warns
that frames become invisible.

Everything upstream got right is kept: reparenting into frames,
`XAddToSaveSet`, the `BadAccess` probe for an existing WM, the Alt/Lock modifier
combination set (CapsLock/NumLock/ScrollLock × Alt, eight grabs per key), and
`WM_DELETE_WINDOW` before `XKillClient`.

## Deliberately missing (this is the point of the fork)

No title bar, no window buttons, no taskbar, no workspaces, no config
*language* (a flat key/value file only, see above), no `PResizeInc` (terminals
resize in pixel steps, not character cells), single screen only
(`DefaultScreen`), no `_NET_WM_STATE` / `_NET_CLIENT_LIST_STACKING`.
If you want those, use a WM that has them; frwm stays a single file of a
little over 1,800 lines.

## Self-test

`make test` starts `Xvfb :9`, runs `./frwm`, drives it with `xdotool`, and
asserts on `xwininfo`/`xprop`/the test client's own event log. Last run:

```
46 passed, 0 failed
```

covering: frame geometry, drag move/resize deltas, the `ConfigureRequest`
regression, synthetic `ConfigureNotify`, `Alt+Tab` focus and its
pointer-at-rest behaviour, focus returning on pointer motion, every arrow
binding, `WM_DELETE_WINDOW` delivery, `_NET_CLIENT_LIST`,
`_NET_ACTIVE_WINDOW`, `WM_STATE`, `PMinSize` clamping, the off-screen clamp,
the root menu opening on a bare-desktop right click, its first entry focusing
the newest window, and `Esc` dismissing it.

The last five are the CLI and nesting: `--help` exits 0 with a usage line,
`--version`, `--nested` bringing up a server and reporting its display, that
display being managed (`_NET_SUPPORTED` present on it), and the server being
torn down when frwm exits.

The last seven cover `frwm.cfg`: `--config` being read and reported, a `start`
program being launched and managed, `border 6` giving a frame of client+12,
`key_step 32` moving exactly 32 px, `desktop navy` showing up as (0,0,128) in a
real screenshot, an unknown setting warning instead of dying, and a missing
`--config` path being fatal.

One thing the headless test cannot assert: the cursor. `GetWindowAttributes` has
no cursor field at all (the protocol reply does not carry it) and Xvfb does not
composite the pointer into its framebuffer, so there is nothing to read back.
That fix is verified by inspection plus a real server.

`tests/fclient.c` is the test client (`plain` / `nocm` / `keys` / `hints`) — it
prints every event it receives, so the tests assert on what the WM actually did
rather than on what it was supposed to do.

## License

BSD-3-Clause, same as upstream. `LICENSE` keeps
`Copyright (c) 2026, Rainy101112` and adds the fork's copyright line.

---

## 中文摘要

`frwm` 是 `Rainy101112/rwm` 的分叉（Fix RWM）。定位不变：单文件、只用 Xlib、无边框装饰、无任务栏、无配置文件；改的是"能不能用"和"合不合协议"。

- **真 bug**：上游 `ConfigureRequest` 把 frame 偏移算了两遍（客户端在 frame 里坐标本就是相对的），`windowmove 300 200` 实际落在 **600,400**；根因是漏了 ICCCM 4.1.5 要求的 synthetic `ConfigureNotify`。现已改为客户端钉在 frame 的 (0,0)、只移动 frame、补发根坐标通知，实测落在 **300,200**。
- **人机工程**：新增 `Alt+方向键` 移动、`Alt+Shift+方向键` 缩放、`Alt+Shift+Tab` 反向切换、焦点为空时 `Alt+F4` 关指针下的窗口，以及"键盘换焦后指针不动就不抢回焦点"（否则 `Alt+Tab` 立刻被 EnterNotify 撤销）。
- **协议**：补 `WM_STATE`、`WM_TAKE_FOCUS`、`PMinSize/PMaxSize` 钳制、离屏钳制，以及 EWMH 三件套 `_NET_SUPPORTED/_NET_CLIENT_LIST/_NET_ACTIVE_WINDOW`。
- **光标**：以前从头到尾没定义过光标。cursor 为 `None` 的窗口继承父窗口，而根窗口的 `None` 意思是"完全不画指针"——裸服务器（Xvfb、没带会话的 Xorg）正是这样。frame 创建时没给 cursor，于是整块桌面可能一根指针都看不见。现在启动时 `XC_left_ptr` 只创建一次，根窗口先定义、每个 frame 再定义，并把它传给按钮 grab，拖动时也不会被客户端的空白 cursor 顶掉。
- **右键菜单**：桌面空白处右键弹出菜单，列出当前窗口（`*` 为焦点窗口）、`Close window`、`Exit frwm`；纯 Xlib 图元 + 核心 `fixed` 字体绘制，打开时抓指针和键盘，`↑/↓` 选择、`Return` 执行、`Esc` 取消。客户端窗口内的右键仍然交给客户端，只有桌面空白处才弹菜单。
- **命令行**：`--help` / `--version` / `--nested [WxH[xD]]`。`--nested` 自己挑一个空闲 display 号起 Xephyr（没装就退到 Xvfb），等到能连上再改写 `$DISPLAY` 并接管它，退出时把那个服务器一起带走——想试又不想动自己的 startx 会话就用这个。启动行会打印 `cursor=0x...`，非零就说明光标真的装上去了；`XCreateFontCursor` 在完全没有字体路径的服务器上会失败，此时退回到手画的 8×12 位图箭头，连字体都不依赖。
- **配置文件 `frwm.cfg`**（可选，没有就用默认值）：`desktop` / `border` / `normal_border` / `focus_border` / `key_step` / `edge_keep` / `cursor` / `menu_font`，以及可重复的 `start <命令>`——一行一条、`#` 注释、未知键只警告不致命，`start` 走 `/bin/sh -c`，在已有窗口都接管完之后才启动，退出时一起 SIGTERM。查找顺序 `./frwm.cfg` → `$XDG_CONFIG_HOME/frwm/frwm.cfg` → `~/.config/frwm/frwm.cfg` → `~/.frwm.cfg`，也可 `--config PATH`。这是唯一超出"无配置"定位的地方，故意做成扁平 key/value，没有解析器、没有 include、没有脚本。
- **一个容易踩的坑**：上游是 `Rainy101112/rwm`（X11 窗口管理器，BSD-3-Clause，~540 行）；`Rainy101112/rvm` 只差一个字母，是"跨平台虚拟机"（MIT，~120 KB），两者毫无关系。
- **不做**：标题栏、任务栏、工作区、`PResizeInc`、多屏——保持原来的极简定位。
