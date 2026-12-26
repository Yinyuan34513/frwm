# frwm — Fix RWM

A fork of [`rwm`](https://github.com/Rainy101112/rwm) that keeps the original idea
(**one C file, Xlib only, no decorations, no taskbar, no config file**) and fixes
what made it hostile to use and wrong on the wire.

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
make            # build ./frwm
./frwm          # run it (needs an X server; inside Xephyr/Xvfb works fine)
make test       # headless self-test in a throwaway Xvfb (24 assertions)
```

Exit with `Ctrl+C` in the terminal you started it from, or `Alt+F4` on an empty
desktop area (there is no other way out — see *Deliberately missing*).

## Keys and mouse

| Binding | Action |
|---|---|
| `Alt+LeftDrag` | move window |
| `Alt+RightDrag` | resize window (bottom-right anchored) |
| `Alt+←/→/↑/↓` | move window by 16 px |
| `Alt+Shift+←/→/↑/↓` | resize window by 16 px |
| `Alt+Tab` / `Alt+Shift+Tab` | cycle focus forward / backward |
| `Alt+F4`, `Alt+Q` | close focused window (falls back to the window under the pointer) |
| click | focus |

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

Everything upstream got right is kept: reparenting into frames,
`XAddToSaveSet`, the `BadAccess` probe for an existing WM, the Alt/Lock modifier
combination set (CapsLock/NumLock/ScrollLock × Alt, eight grabs per key), and
`WM_DELETE_WINDOW` before `XKillClient`.

## Deliberately missing (this is the point of the fork)

No title bar, no window buttons, no taskbar, no workspaces, no config file, no
`PResizeInc` (terminals resize in pixel steps, not character cells), single
screen only (`DefaultScreen`), no `_NET_WM_STATE` / `_NET_CLIENT_LIST_STACKING`.
If you want those, use a WM that has them; frwm stays a 850-line single file.

## Self-test

`make test` starts `Xvfb :9`, runs `./frwm`, drives it with `xdotool`, and
asserts on `xwininfo`/`xprop`/the test client's own event log. Last run:

```
24 passed, 0 failed
```

covering: frame geometry, drag move/resize deltas, the `ConfigureRequest`
regression, synthetic `ConfigureNotify`, `Alt+Tab` focus and its
pointer-at-rest behaviour, focus returning on pointer motion, every arrow
binding, `WM_DELETE_WINDOW` delivery, `_NET_CLIENT_LIST`,
`_NET_ACTIVE_WINDOW`, `WM_STATE`, `PMinSize` clamping, and the off-screen clamp.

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
- **不做**：标题栏、任务栏、工作区、配置文件、`PResizeInc`、多屏——保持原来的极简定位。
