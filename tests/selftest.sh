#!/bin/bash
# frwm self-test: asserts the behaviour the fork claims, in a throwaway Xvfb.
# Every check prints PASS/FAIL; the script exits non-zero if anything failed.
set -u
D=":9"
DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$DIR" || exit 1

PASS=0
FAIL=0
pass() { PASS=$((PASS + 1)); printf 'PASS  %s\n' "$1"; }
fail() { FAIL=$((FAIL + 1)); printf 'FAIL  %s  (got %s, want %s)\n' "$1" "$2" "$3"; }
eq()   { if [ "$2" = "$3" ]; then pass "$1 ($2)"; else fail "$1" "$2" "$3"; fi; }

cleanup() {
    pkill -x fclient 2>/dev/null
    pkill -x frwm 2>/dev/null
    pkill -x Xvfb 2>/dev/null
    rm -f a.log b.log h.log
}
trap cleanup EXIT

# leftovers from an interrupted run would hold the display
pkill -x fclient 2>/dev/null
pkill -x frwm 2>/dev/null
pkill -x Xvfb 2>/dev/null
sleep 0.4

command -v Xvfb >/dev/null || { echo "SKIP: Xvfb not installed"; exit 0; }
command -v xdotool >/dev/null || { echo "SKIP: xdotool not installed"; exit 0; }
command -v xprop >/dev/null || { echo "SKIP: xprop not installed"; exit 0; }

gcc -O1 -o tests/fclient tests/fclient.c -lX11 || exit 1
make -s || exit 1

abs_x() { DISPLAY=$D xwininfo -id "$1" | awk '/Absolute upper-left X/{print $4}'; }
abs_y() { DISPLAY=$D xwininfo -id "$1" | awk '/Absolute upper-left Y/{print $4}'; }
geo_w() { DISPLAY=$D xwininfo -id "$1" | awk '/^  Width:/{print $2}'; }
geo_h() { DISPLAY=$D xwininfo -id "$1" | awk '/^  Height:/{print $2}'; }
focus() { DISPLAY=$D xdotool getwindowfocus; }
# pointer to the centre of a window, so focus-follows-pointer is unambiguous
point_at() {
    local x y w h
    x=$(abs_x "$1"); y=$(abs_y "$1"); w=$(geo_w "$1"); h=$(geo_h "$1")
    DISPLAY=$D xdotool mousemove $((x + w / 2)) $((y + h / 2))
}

Xvfb $D -screen 0 800x600x24 >/dev/null 2>&1 &
sleep 1.5
DISPLAY=$D $DIR/frwm > frwm.log 2>&1 &
sleep 1.0
grep -q "frwm started" frwm.log || { echo "FAIL  frwm did not start"; cat frwm.log; exit 1; }

DISPLAY=$D tests/fclient A plain > a.log 2>&1 &
DISPLAY=$D tests/fclient B nocm   > b.log 2>&1 &
sleep 1.2

A=$(DISPLAY=$D xdotool search --name '^A$' | head -1)
B=$(DISPLAY=$D xdotool search --name '^B$' | head -1)
if [ -z "$A" ] || [ -z "$B" ]; then
    echo "FAIL  clients were not mapped (A='$A' B='$B')"
    cat frwm.log a.log b.log
    exit 1
fi
FRAME=$(DISPLAY=$D xwininfo -id "$A" -tree | awk '/Parent window id/{print $4}')
if [ -z "$FRAME" ]; then
    echo "FAIL  client has no frame (not reparented)"
    DISPLAY=$D xwininfo -id "$A" -tree
    exit 1
fi

# keep the two clients apart so "what is under the pointer" is never ambiguous
DISPLAY=$D xdotool windowmove "$B" 460 60
sleep 0.5

# ---- 1. reparenting -------------------------------------------------------eq "reparent: frame width = client + 6" "$(geo_w "$FRAME")" "$(( $(geo_w "$A") + 6 ))"
eq "reparent: frame x = client abs x - 3" "$(abs_x "$FRAME")" "$(( $(abs_x "$A") - 3 ))"

# ---- 2. Alt+LeftDrag moves by exactly the pointer delta -------------------
point_at "$A"; sleep 0.3
x0=$(abs_x "$A"); y0=$(abs_y "$A")
DISPLAY=$D xdotool keydown alt mousedown 1; sleep 0.2
DISPLAY=$D xdotool mousemove_relative -- 120 80; sleep 0.3
DISPLAY=$D xdotool mouseup 1 keyup alt; sleep 0.4
eq "drag move: dx" "$(( $(abs_x "$A") - x0 ))" 120
eq "drag move: dy" "$(( $(abs_y "$A") - y0 ))" 80

# ---- 3. Alt+RightDrag resizes by exactly the pointer delta ----------------
w0=$(geo_w "$A"); h0=$(geo_h "$A")
DISPLAY=$D xdotool keydown alt mousedown 3; sleep 0.2
DISPLAY=$D xdotool mousemove_relative -- 64 48; sleep 0.3
DISPLAY=$D xdotool mouseup 3 keyup alt; sleep 0.4
eq "drag resize: dw" "$(( $(geo_w "$A") - w0 ))" 64
eq "drag resize: dh" "$(( $(geo_h "$A") - h0 ))" 48

# ---- 4. a client's own move request lands where it asked (regression) -----
DISPLAY=$D xdotool windowmove "$A" 300 200; sleep 0.5
eq "ConfigureRequest: no double offset (x)" "$(abs_x "$A")" 300
eq "ConfigureRequest: no double offset (y)" "$(abs_y "$A")" 200
if grep -q "CONFIGURE x=300 y=200" a.log; then
    pass "ICCCM: client got synthetic ConfigureNotify"
else
    fail "ICCCM: client got synthetic ConfigureNotify" \
         "$(grep CONFIGURE a.log | tail -1)" "x=300 y=200"
fi

# ---- 5. Alt+Tab switches focus and survives a resting pointer -------------
point_at "$A"; sleep 0.3
f1=$(focus)
DISPLAY=$D xdotool keydown alt key Tab keyup alt; sleep 0.5
f2=$(focus)
sleep 0.6
f3=$(focus)
[ "$f1" != "$f2" ] && pass "Alt+Tab: focus moved" \
                   || fail "Alt+Tab: focus moved" "$f2" "!= $f1"
eq "Alt+Tab: focus survives pointer at rest" "$f3" "$f2"

# ---- 6. ...but a real pointer move hands focus back -----------------------
point_at "$A"; sleep 0.6
eq "pointer move re-enables focus-follows-pointer" "$(focus)" "$A"

# ---- 7. keyboard geometry -------------------------------------------------
point_at "$A"; sleep 0.4
eq "pointer moved focus to A" "$(focus)" "$A"
kx0=$(abs_x "$A")
DISPLAY=$D xdotool keydown alt key Right keyup alt; sleep 0.3
eq "Alt+Right: move +16" "$(( $(abs_x "$A") - kx0 ))" 16
kw0=$(geo_w "$A")
DISPLAY=$D xdotool keydown alt keydown shift key Right keyup shift keyup alt; sleep 0.3
eq "Alt+Shift+Right: grow +16" "$(( $(geo_w "$A") - kw0 ))" 16
ky0=$(abs_y "$A")
DISPLAY=$D xdotool keydown alt key Up keyup alt; sleep 0.3
eq "Alt+Up: move -16" "$(( $(abs_y "$A") - ky0 ))" -16

# ---- 8. Alt+F4 closes politely (WM_DELETE_WINDOW) -------------------------
point_at "$A"; sleep 0.3
DISPLAY=$D xdotool keydown alt key F4 keyup alt; sleep 0.8
if grep -q GOT_WM_DELETE a.log; then
    pass "Alt+F4: WM_DELETE_WINDOW delivered"
else
    fail "Alt+F4: WM_DELETE_WINDOW delivered" "$(tail -1 a.log)" "GOT_WM_DELETE"
fi

# ---- 9. EWMH / ICCCM properties ------------------------------------------
if DISPLAY=$D xprop -root _NET_CLIENT_LIST | grep -q '0x'; then
    pass "EWMH: _NET_CLIENT_LIST published"
else
    fail "EWMH: _NET_CLIENT_LIST published" \
         "$(DISPLAY=$D xprop -root _NET_CLIENT_LIST)" "window list"
fi
if DISPLAY=$D xprop -root _NET_ACTIVE_WINDOW | grep -q '0x'; then
    pass "EWMH: _NET_ACTIVE_WINDOW published"
else
    fail "EWMH: _NET_ACTIVE_WINDOW published" \
         "$(DISPLAY=$D xprop -root _NET_ACTIVE_WINDOW)" "window id"
fi
if DISPLAY=$D xprop -id "$B" WM_STATE 2>/dev/null | grep -q Normal; then
    pass "ICCCM: WM_STATE=NormalState on managed client"
else
    fail "ICCCM: WM_STATE=NormalState on managed client" \
         "$(DISPLAY=$D xprop -id "$B" WM_STATE 2>/dev/null)" "Normal"
fi

# ---- 10. size hints are honoured while resizing --------------------------
DISPLAY=$D tests/fclient H hints > h.log 2>&1 &
sleep 1.0
H=$(DISPLAY=$D xdotool search --name '^H$' | head -1)
DISPLAY=$D xdotool windowmove "$H" 420 340; sleep 0.5
point_at "$H"; sleep 0.4
eq "size hints: client placed at 420,340" "$(abs_x "$H")" 420
for _ in $(seq 12); do
    DISPLAY=$D xdotool keydown alt keydown shift key Left keyup shift keyup alt
done
sleep 0.5
eq "size hints: width clamped to PMinSize 200" "$(geo_w "$H")" 200
for _ in $(seq 12); do
    DISPLAY=$D xdotool keydown alt keydown shift key Up keyup shift keyup alt
done
sleep 0.5
eq "size hints: height clamped to PMinSize 120" "$(geo_h "$H")" 120

# ---- 11. a window can never be dragged fully off-screen ------------------
point_at "$H"; sleep 0.3
DISPLAY=$D xdotool keydown alt mousedown 1; sleep 0.2
DISPLAY=$D xdotool mousemove 799 599; sleep 0.3
DISPLAY=$D xdotool mouseup 1 keyup alt; sleep 0.4
rx=$(abs_x "$H")
if [ "$rx" -le 760 ] && [ "$rx" -ge -200 ]; then
    pass "off-screen clamp: x=$rx stays reachable"
else
    fail "off-screen clamp: x stays reachable" "$rx" "<=760"
fi

# ---- 12. right click on the desktop opens the menu -----------------------
DISPLAY=$D xdotool mousemove 700 520 click 3; sleep 0.6
M=$(DISPLAY=$D xdotool search --name '^frwm-menu$' | head -1)
if [ -n "$M" ]; then
    pass "menu: right click on bare desktop opens it"
else
    fail "menu: right click on bare desktop opens it" "no frwm-menu window" "a menu"
fi

if [ -n "$M" ]; then
    mx=$(abs_x "$M"); my=$(abs_y "$M")
    # the list is newest-first, so entry 0 is the most recently mapped client
    DISPLAY=$D xdotool mousemove $((mx + 20)) $((my + 16)) click 1; sleep 0.7
    eq "menu: first entry focuses that window" "$(focus)" "$H"
fi

DISPLAY=$D xdotool mousemove 700 520 click 3; sleep 0.6
DISPLAY=$D xdotool key Escape; sleep 0.6
if [ -z "$(DISPLAY=$D xdotool search --name '^frwm-menu$' | head -1)" ]; then
    pass "menu: Esc dismisses it"
else
    fail "menu: Esc dismisses it" "menu still mapped" "gone"
fi

# ---- 13. CLI: --help / --version / --nested -------------------------------
if "$DIR/frwm" --help | grep -q '^usage: frwm'; then
    pass "cli: --help prints usage and exits 0"
else
    fail "cli: --help prints usage and exits 0" "$("$DIR/frwm" --help | head -1)" "usage: frwm"
fi
eq "cli: --version" "$("$DIR/frwm" --version)" "frwm 0.2"

# --nested must open a real window, so with no Xephyr/Xnest in PATH it has to
# refuse instead of quietly starting an invisible Xvfb.
out=$(PATH=/nonexistent DISPLAY=$D "$DIR/frwm" --nested 320x240 2>&1)
rc=$?
if [ "$rc" -ne 0 ] && echo "$out" | grep -q 'needs Xephyr'; then
    pass "cli: --nested refuses to fall back to an invisible screen"
else
    fail "cli: --nested refuses to fall back to an invisible screen" \
         "rc=$rc $out" "non-zero + hint"
fi

DISPLAY=$D "$DIR/frwm" --headless 320x240 > nested.log 2>&1 &
NPID=$!
sleep 3
ND=$(sed -n 's/.*display \(:[0-9]*\) .*/\1/p' nested.log | head -1)
if [ -n "$ND" ]; then
    pass "headless: started a server ($ND)"
else
    fail "headless: started a server" "$(cat nested.log)" "a display"
fi
if [ -n "$ND" ] && DISPLAY=$ND xprop -root _NET_SUPPORTED 2>/dev/null | grep -q _NET_SUPPORTED; then
    pass "headless: frwm manages that display"
else
    fail "headless: frwm manages that display" "no _NET_SUPPORTED on $ND" "EWMH atoms"
fi
kill $NPID 2>/dev/null
sleep 1.5
if [ -n "$ND" ] && ! DISPLAY=$ND xwininfo -root >/dev/null 2>&1; then
    pass "headless: server is torn down when frwm exits"
else
    fail "headless: server is torn down when frwm exits" "$ND still answers" "gone"
fi
rm -f nested.log

# ---- 14. frwm.cfg ---------------------------------------------------------
pkill -x fclient 2>/dev/null
pkill -x frwm 2>/dev/null
sleep 0.8
cat > cfg-test.cfg <<'CFG'
desktop navy
border 6
key_step 32
start tests/fclient S plain
CFG
DISPLAY=$D "$DIR/frwm" --config cfg-test.cfg > cfg.log 2>&1 &
sleep 2.5
if grep -q "config cfg-test.cfg" cfg.log; then
    pass "cfg: --config is read and the values are reported"
else
    fail "cfg: --config is read and the values are reported" \
         "$(head -2 cfg.log)" "config cfg-test.cfg ..."
fi
S=$(DISPLAY=$D xdotool search --name '^S$' | head -1)
if [ -n "$S" ]; then
    pass "cfg: 'start' program is launched and managed"
else
    fail "cfg: 'start' program is launched and managed" "no window S" "a client"
fi
if [ -n "$S" ]; then
    SFRAME=$(DISPLAY=$D xwininfo -id "$S" -tree | awk '/Parent window id/{print $4}')
    eq "cfg: border 6 -> frame = client + 12" "$(geo_w "$SFRAME")" \
       "$(( $(geo_w "$S") + 12 ))"
    point_at "$S"; sleep 0.4
    kx=$(abs_x "$S")
    DISPLAY=$D xdotool keydown alt key Right keyup alt; sleep 0.4
    eq "cfg: key_step 32 moves 32 px" "$(( $(abs_x "$S") - kx ))" 32
fi

DISPLAY=$D import -window root cfg.png 2>/dev/null
if [ -f cfg.png ] && python3 -c "
import sys
from PIL import Image
im = Image.open('cfg.png').convert('RGB')
sys.exit(0 if im.getpixel((8, 590)) == (0, 0, 128) else 1)
" 2>/dev/null; then
    pass "cfg: desktop colour applied (navy)"
else
    fail "cfg: desktop colour applied (navy)" "wrong pixel" "0,0,128"
fi

printf 'nosuchsetting 1\n' > cfg-bad.cfg
if DISPLAY=$D "$DIR/frwm" --config cfg-bad.cfg 2>&1 | grep -q "unknown setting"; then
    pass "cfg: unknown setting is reported and ignored"
else
    fail "cfg: unknown setting is reported and ignored" "no warning" "warning"
fi
if ! DISPLAY=$D "$DIR/frwm" --config /nonexistent/frwm.cfg >/dev/null 2>&1; then
    pass "cfg: a missing --config path is fatal"
else
    fail "cfg: a missing --config path is fatal" "exit 0" "non-zero"
fi
rm -f cfg-test.cfg cfg-bad.cfg cfg.png cfg.log

# ---- 12. diagnostics: "windows are not managed" must be answerable ---------
DISPLAY=$D "$DIR/frwm" --help | grep -q -- "--debug" \
    && pass "cli: --debug is documented" \
    || fail "cli: --debug is documented" "missing" "in --help"

if DISPLAY=$D "$DIR/frwm" 2>&1 | grep -q "already has a window manager"; then
    pass "diag: an occupied display is named instead of ignored"
else
    fail "diag: an occupied display is named" "no message" "already has a window manager"
fi

Xvfb :8 -screen 0 640x480x24 >/dev/null 2>&1 &
sleep 1.2
DISPLAY=:8 "$DIR/frwm" -d > diag.log 2>&1 &
sleep 1.0
DISPLAY=:8 tests/fclient D plain >/dev/null 2>&1 &
sleep 1.2
grep -q "root=0x" diag.log \
    && pass "diag: -d names the display and root it took over" \
    || fail "diag: -d names display and root" "$(head -1 diag.log)" "root=0x..."
grep -q "startup: .* framed window" diag.log \
    && pass "diag: -d runs the startup audit" \
    || fail "diag: -d runs the startup audit" "none" "startup: N framed"
grep -q "MapRequest 0x" diag.log \
    && pass "diag: -d logs the MapRequest" \
    || fail "diag: -d logs the MapRequest" "none" "MapRequest 0x..."
grep -q "managed 0x.*-> frame 0x" diag.log \
    && pass "diag: -d logs the frame the client went into" \
    || fail "diag: -d logs the frame" "none" "managed 0x... -> frame 0x..."
pkill -x frwm 2>/dev/null; sleep 0.5

printf 'border 0\n' > cfg-b0.cfg
if timeout 3 env DISPLAY=:8 "$DIR/frwm" -c cfg-b0.cfg 2>&1 | grep -q "border 0 from the config"; then
    pass "diag: border 0 warns that frames become invisible"
else
    fail "diag: border 0 warns" "no warning" "border 0 from the config"
fi
pkill -x frwm 2>/dev/null; pkill -x Xvfb 2>/dev/null
rm -f diag.log cfg-b0.cfg

echo
if [ "$FAIL" -ne 0 ]; then
    echo "---- frwm log ----"
    cat frwm.log
    echo "---- A log ----"
    tail -5 a.log
    echo "---- B log ----"
    tail -5 b.log
fi
echo "---- $PASS passed, $FAIL failed ----"
[ "$FAIL" -eq 0 ]
