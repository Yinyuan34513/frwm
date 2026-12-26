/* frwm - a minimal, humane X11 window manager
 *
 * Fork of rwm (https://github.com/Rainy101112/rwm), BSD-3-Clause.
 * Note: rwm is the X11 window manager. Rainy101112/rvm, one letter away, is a
 * cross-platform virtual machine (MIT) and has nothing to do with this.
 * Same shape as upstream on purpose: one C file, Xlib only, no decorations,
 * no taskbar, no configuration language. What changed is that the ICCCM
 * contract is now honoured and every window operation is reachable from the
 * keyboard as well as the mouse.
 *
 * Features:
 *   - Reparents every top-level window into a bordered frame (focused = red)
 *   - Alt+LeftDrag moves, Alt+RightDrag resizes, Alt+arrows move, Alt+Shift+
 *     arrows resize; nothing can be dragged fully off-screen
 *   - Click-to-focus and focus-follows-pointer, but a keyboard focus change
 *     survives until the pointer actually moves
 *   - Alt+Tab / Alt+Shift+Tab cycle focus, Alt+F4 / Alt+Q close politely
 *     (WM_DELETE_WINDOW, falling back to the window under the pointer)
 *   - ICCCM: synthetic ConfigureNotify after WM-initiated moves, WM_STATE,
 *     WM_TAKE_FOCUS, size hints (PMinSize/PMaxSize) honoured while resizing
 *   - EWMH minimum: _NET_SUPPORTED, _NET_CLIENT_LIST, _NET_ACTIVE_WINDOW
 *     (set and honoured), so taskbars, switchers and screen recorders see it
 */
#define _POSIX_C_SOURCE 200809L   /* kill, setenv, nanosleep */

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdarg.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

#define MIN_W      50   /* fallback minimum width/height while resizing */
#define MIN_H      50

#define DRAG_MOVE   0
#define DRAG_RESIZE 1

/* ---- data structures ---- */

typedef struct Client {
    Window window;          /* client window (child of the frame) */
    Window frame;           /* frame window (child of root) */
    struct Client *next;
} Client;

typedef struct {
    Client *c;              /* NULL while no drag is in progress */
    int mode;               /* DRAG_MOVE / DRAG_RESIZE */
    int start_x, start_y;   /* pointer root coordinates at press */
    int orig_x, orig_y;     /* frame position at press */
    int orig_w, orig_h;     /* frame size at press */
} Drag;

/* ---- global state ---- */

static Display *dpy;
static Window root;
static int screen;

static Client *clients;
static Window focused;
static Drag drag;

static Atom wm_protocols, wm_delete_window, wm_take_focus, wm_state;
static Atom net_supported, net_client_list, net_active_window;

static unsigned long normal_border;
static unsigned long focus_border;

/* The pointer must be visible everywhere, including over the desktop. A bare X
 * server (Xvfb, or Xorg with no root cursor set) reports a None cursor on the
 * root window, which means "draw nothing" - the pointer disappears. Frames
 * created without an explicit cursor inherit that, so it has to be defined on
 * the root before any frame exists, and on every frame as well. */
static Cursor ptr_cursor;

/* root menu */
#define MENU_MAX         12
#define MENU_MAX_WINDOWS 8
#define MENU_PAD_X       10
#define MENU_PAD_Y       6
#define MENU_MIN_W       150
#define MENU_MAX_W       320
#define MENU_SEP_H       8

#define MI_WINDOW    0
#define MI_SEPARATOR 1
#define MI_CLOSE     2
#define MI_EXIT      3

typedef struct {
    char label[72];
    int kind;               /* MI_* */
    Window win;             /* client window, for MI_WINDOW */
} MenuItem;

static XFontStruct *menu_font;
static GC menu_gc;
static unsigned long menu_bg, menu_fg, menu_hl, menu_sep, menu_edge;

/* Everything below can be overridden from frwm.cfg; these are the defaults. */
static int border_w = 3;                  /* frame border width in pixels */
static int key_step = 16;                 /* pixels per arrow key press */
static int edge_keep = 40;                /* always leave this much on screen */
static const char *bg_color = "gray30";   /* desktop colour, name or #rrggbb */
static const char *normal_border_name = "black";
static const char *focus_border_name = "red";
static const char *cursor_name = "left_ptr";
static const char *menu_font_name = "fixed";

static unsigned int altmask;
static unsigned int lockmasks[3];

/* Set by --nested: the server we started, so it can be torn down on exit. */
static pid_t nested_pid;

/* Set after a keyboard focus change: pointer enters are ignored until the
 * pointer really moves, otherwise the very next EnterNotify undoes Alt+Tab. */
static int hold_focus_until_motion;

/* -d / --debug (or FRWM_DEBUG=1): say what the WM does with every window.
 * "Nothing is managed" is otherwise indistinguishable from "nothing was ever
 * mapped here", so the WM explains itself instead of leaving the user to
 * guess which display it is on. */
static int debug_on;

/* ---- forward declarations ---- */

static void dbg(const char *fmt, ...);
static void audit_root(const char *why);
static void kill_started(void);
static void set_focus(Client *c);
static void send_synthetic_configure(Client *c);
static void net_client_list_update(void);

/* ---- helpers ---- */

static void dbg(const char *fmt, ...) {
    va_list ap;

    if (!debug_on)
        return;
    fprintf(stderr, "frwm[debug]: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* X error handler. BadAccess on SubstructureRedirect means another WM owns the
 * screen. Everything else is a race we expect (a window may vanish between a
 * request and its answer) and must not kill the WM, but it is reported so a
 * real bug is not swallowed in silence. */
static int on_x_error(Display *d, XErrorEvent *e) {
    (void)d;
    if (e->error_code == BadAccess && e->request_code == X_ChangeWindowAttributes) {
        fprintf(stderr, "frwm: this display already has a window manager "
                        "(SubstructureRedirect is taken), so no window here can "
                        "be managed by frwm.\n"
                        "      quit that WM first, or run frwm on a bare server:\n"
                        "        frwm --nested 1024x768     # in a window\n"
                        "        Xvfb :9 & DISPLAY=:9 frwm   # or frwm --headless\n");
        exit(1);
    }
    if (e->error_code == BadWindow || e->error_code == BadMatch ||
        e->error_code == BadDrawable || e->error_code == BadValue)
        return 0;   /* expected while windows come and go */
    fprintf(stderr, "frwm: X error %d (request %d.%d resource 0x%lx)\n",
            e->error_code, e->request_code, e->minor_code, e->resourceid);
    return 0;
}

static void on_signal(int sig) {
    (void)sig;
    kill_started();
    if (nested_pid > 0)
        kill(nested_pid, SIGTERM);
    _exit(0);           /* the server reparents saved-set clients back to root */
}

static void sleep_ms(long ms) {
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void kill_nested(void) {
    if (nested_pid > 0) {
        kill(nested_pid, SIGTERM);
        nested_pid = 0;
    }
}

static unsigned long lookup_color(const char *name, unsigned long fallback) {
    XColor color, exact;

    if (XAllocNamedColor(dpy, DefaultColormap(dpy, screen), name, &color,
                         &exact))
        return color.pixel;
    return fallback;
}

/* Build the pointer cursor without assuming anything about the server.
 *
 * XCreateFontCursor needs the "cursor" font; a minimal Xorg (no font path at
 * all, or a server built without the embedded cursor font) returns 0, and a
 * cursor of 0 is exactly the value that means "draw no pointer", so the failure
 * is silent and looks like a broken window manager. Fall back to a hand-drawn
 * 8x12 arrow, which needs nothing but a bitmap. */
static int cursor_shape(const char *name) {
    static const struct {
        const char *name;
        int shape;
    } table[] = {
        {"left_ptr", XC_left_ptr},
        {"top_left_arrow", XC_top_left_arrow},
        {"xterm", XC_xterm},
        {"crosshair", XC_crosshair},
        {"hand1", XC_hand1},
        {"hand2", XC_hand2},
        {"fleur", XC_fleur},
        {"watch", XC_watch},
        {"dotbox", XC_dotbox},
        {"sb_h_double_arrow", XC_sb_h_double_arrow},
        {"sb_v_double_arrow", XC_sb_v_double_arrow},
    };
    size_t i;

    for (i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (!strcmp(name, table[i].name))
            return table[i].shape;
    fprintf(stderr, "frwm: unknown cursor '%s', using left_ptr\n", name);
    return XC_left_ptr;
}

static Cursor make_pointer_cursor(void) {
    static const unsigned char arrow[] = {
        0x80, 0xC0, 0xE0, 0xF0, 0xF8, 0xFC, 0xFE, 0xFF,
        0xF8, 0xD8, 0x88, 0x00,
    };
    Cursor c = XCreateFontCursor(dpy, cursor_shape(cursor_name));
    Pixmap src, mask;
    XColor black, white;
    Colormap cmap = DefaultColormap(dpy, screen);

    if (c)
        return c;

    src = XCreateBitmapFromData(dpy, root, (const char *)arrow, 8, 12);
    mask = XCreateBitmapFromData(dpy, root, (const char *)arrow, 8, 12);
    if (!src || !mask) {
        if (src)
            XFreePixmap(dpy, src);
        if (mask)
            XFreePixmap(dpy, mask);
        return None;
    }
    memset(&black, 0, sizeof(black));
    memset(&white, 0, sizeof(white));
    black.red = black.green = black.blue = 0;
    white.red = white.green = white.blue = 0xFFFF;
    c = XCreatePixmapCursor(dpy, src, mask, &black, &white, 0, 0);
    XFreePixmap(dpy, src);
    XFreePixmap(dpy, mask);
    (void)cmap;
    return c;
}

static Client *find_client(Window w) {
    Client *c;
    for (c = clients; c; c = c->next)
        if (c->window == w)
            return c;
    return NULL;
}

static Client *find_frame(Window w) {
    Client *c;
    for (c = clients; c; c = c->next)
        if (c->frame == w)
            return c;
    return NULL;
}

static void add_client(Window w, Window frame) {
    Client *c = malloc(sizeof(Client));
    if (!c) {
        fprintf(stderr, "frwm: out of memory\n");
        exit(1);
    }
    c->window = w;
    c->frame = frame;
    c->next = clients;
    clients = c;
}

static void remove_client(Client *c) {
    Client **p;
    for (p = &clients; *p && *p != c; p = &(*p)->next)
        ;
    if (*p)
        *p = c->next;
    if (drag.c == c)
        drag.c = NULL;
    if (focused == c->window)
        focused = None;
    free(c);
}

/* Walk up from an event subwindow to the managed Client. */
static Client *client_from_window(Window w) {
    while (w != None && w != root) {
        Client *c = find_client(w);
        if (!c)
            c = find_frame(w);
        if (c)
            return c;
        Window r, parent, *children;
        unsigned int n;
        if (!XQueryTree(dpy, w, &r, &parent, &children, &n))
            return NULL;
        if (children)
            XFree(children);
        w = parent;
    }
    return NULL;
}

/* Screen geometry, cached once: the root window never changes size on a
 * single-screen server without RandR events being selected. */
static int screen_w(void) { return DisplayWidth(dpy, screen); }
static int screen_h(void) { return DisplayHeight(dpy, screen); }

/* Keep at least edge_keep pixels of the frame reachable. A window can still be
 * pushed mostly off-screen, but never into a state where it cannot be grabbed
 * back with the mouse. */
static int clamp_x(int x, int w) {
    int sw = screen_w();
    if (x < edge_keep - w) x = edge_keep - w;
    if (x > sw - edge_keep) x = sw - edge_keep;
    return x;
}

static int clamp_y(int y, int h) {
    int sh = screen_h();
    if (y < edge_keep - h) y = edge_keep - h;
    if (y > sh - edge_keep) y = sh - edge_keep;
    return y;
}

/* ICCCM 4.1.5: after the WM moves or resizes a reparented client, the client
 * has not moved in the server's eyes, so the WM must synthesize the
 * ConfigureNotify carrying root coordinates. Without it applications keep
 * believing they are where they were -- and "move the frame to where the
 * client thinks it is" (upstream's workaround) applies every offset twice. */
static void send_synthetic_configure(Client *c) {
    XWindowAttributes fa, ca;
    XEvent ev;

    if (!c || !XGetWindowAttributes(dpy, c->frame, &fa))
        return;
    if (!XGetWindowAttributes(dpy, c->window, &ca))
        return;
    memset(&ev, 0, sizeof(ev));
    ev.xconfigure.type = ConfigureNotify;
    ev.xconfigure.display = dpy;
    ev.xconfigure.event = c->window;
    ev.xconfigure.window = c->window;
    ev.xconfigure.x = fa.x + border_w;
    ev.xconfigure.y = fa.y + border_w;
    ev.xconfigure.width = ca.width;
    ev.xconfigure.height = ca.height;
    ev.xconfigure.border_width = 0;
    ev.xconfigure.above = None;
    ev.xconfigure.override_redirect = False;
    XSendEvent(dpy, c->window, False, StructureNotifyMask, &ev);
}

/* ---- ICCCM / EWMH properties ---- */

static void wm_state_set(Window w, long state) {
    long data[2];
    data[0] = state;
    data[1] = None;
    XChangeProperty(dpy, w, wm_state, wm_state, 32, PropModeReplace,
                    (unsigned char *)data, 2);
}

static void net_active_update(void) {
    Window w = focused ? focused : None;
    XChangeProperty(dpy, root, net_active_window, XA_WINDOW, 32, PropModeReplace,
                    (unsigned char *)&w, 1);
}

static void net_client_list_update(void) {
    Window list[256];
    unsigned int n = 0, i;
    Client *c;

    for (c = clients; c && n < sizeof(list) / sizeof(list[0]); c = c->next)
        list[n++] = c->window;
    /* clients is head-inserted; publish in mapping order instead */
    for (i = 0; i < n / 2; ++i) {
        Window t = list[i];
        list[i] = list[n - 1 - i];
        list[n - 1 - i] = t;
    }
    XChangeProperty(dpy, root, net_client_list, XA_WINDOW, 32, PropModeReplace,
                    (unsigned char *)list, (int)n);
}

static void net_supported_publish(void) {
    Atom supported[3];
    supported[0] = net_active_window;
    supported[1] = net_client_list;
    supported[2] = net_supported;
    XChangeProperty(dpy, root, net_supported, XA_ATOM, 32, PropModeReplace,
                    (unsigned char *)supported, 3);
}

/* Does the window list this protocol atom in WM_PROTOCOLS? */
static Bool supports_protocol(Window w, Atom proto) {
    Atom *protocols = NULL;
    Atom type;
    int format;
    unsigned long i, n, extra;
    Bool found = False;

    if (XGetWindowProperty(dpy, w, wm_protocols, 0, 64, False, XA_ATOM,
                           &type, &format, &n, &extra,
                           (unsigned char **)&protocols) == Success && protocols) {
        for (i = 0; i < n; i++)
            if (protocols[i] == proto) {
                found = True;
                break;
            }
        XFree(protocols);
    }
    return found;
}

/* ICCCM 4.1.7: a client that asks for WM_TAKE_FOCUS decides when to take it
 * (input methods and some toolkits depend on it). frwm sends the message and
 * also sets input focus, because simple clients advertise the protocol but
 * never call XSetInputFocus themselves. */
static void send_take_focus(Client *c) {
    XEvent ce;

    if (!c || !supports_protocol(c->window, wm_take_focus))
        return;
    memset(&ce, 0, sizeof(ce));
    ce.xclient.type = ClientMessage;
    ce.xclient.display = dpy;
    ce.xclient.window = c->window;
    ce.xclient.message_type = wm_protocols;
    ce.xclient.format = 32;
    ce.xclient.data.l[0] = wm_take_focus;
    ce.xclient.data.l[1] = CurrentTime;
    XSendEvent(dpy, c->window, False, NoEventMask, &ce);
}

/* ---- geometry ---- */

static void size_hints(Window w, int *minw, int *minh, int *maxw, int *maxh) {
    XSizeHints h;
    long supplied = 0;

    *minw = MIN_W;
    *minh = MIN_H;
    *maxw = 0;      /* 0 = unbounded */
    *maxh = 0;
    if (!XGetWMNormalHints(dpy, w, &h, &supplied))
        return;
    if ((supplied & PMinSize) && h.min_width > 0 && h.min_height > 0) {
        *minw = h.min_width;
        *minh = h.min_height;
    }
    if ((supplied & PMaxSize) && h.max_width > 0 && h.max_height > 0) {
        *maxw = h.max_width;
        *maxh = h.max_height;
    }
}

static void move_frame(Client *c, int x, int y) {
    XWindowAttributes fa;

    if (!XGetWindowAttributes(dpy, c->frame, &fa))
        return;
    x = clamp_x(x, fa.width);
    y = clamp_y(y, fa.height);
    if (x == fa.x && y == fa.y)
        return;
    XMoveWindow(dpy, c->frame, x, y);
    send_synthetic_configure(c);
}

/* Resize so that frame == client + borders, clamped to the client's hints. */
static void resize_client(Client *c, int frame_w, int frame_h) {
    int minw, minh, maxw, maxh;
    int cw, ch;

    size_hints(c->window, &minw, &minh, &maxw, &maxh);
    cw = frame_w - 2 * border_w;
    ch = frame_h - 2 * border_w;
    cw = MAX(cw, minw);
    ch = MAX(ch, minh);
    if (maxw)
        cw = MIN(cw, maxw);
    if (maxh)
        ch = MIN(ch, maxh);
    XResizeWindow(dpy, c->window, (unsigned int)cw, (unsigned int)ch);
    XResizeWindow(dpy, c->frame, (unsigned int)(cw + 2 * border_w),
                  (unsigned int)(ch + 2 * border_w));
    send_synthetic_configure(c);
}

/* ---- focus ---- */

static void set_focus(Client *c) {
    Client *old = find_client(focused);

    if (old && old != c)
        XSetWindowBorder(dpy, old->frame, normal_border);
    if (c)
        XSetWindowBorder(dpy, c->frame, focus_border);
    focused = c ? c->window : None;
    if (c) {
        XSetInputFocus(dpy, c->window, RevertToPointerRoot, CurrentTime);
        send_take_focus(c);
    } else {
        XSetInputFocus(dpy, root, RevertToPointerRoot, CurrentTime);
    }
    net_active_update();
}

static void focus_step(int direction) {
    Client *start = find_client(focused);
    Client *c;

    if (!clients)
        return;
    if (!start)
        c = clients;
    else if (direction > 0)
        c = start->next ? start->next : clients;
    else
        c = clients;
    if (direction < 0 && start) {
        /* previous: find the client whose next is start, else the tail */
        Client *p;
        c = NULL;
        for (p = clients; p; p = p->next)
            if (p->next == start)
                c = p;
        if (!c) {
            for (p = clients; p->next; p = p->next)
                ;
            c = p;
        }
    }
    if (!c)
        return;
    XRaiseWindow(dpy, c->frame);
    set_focus(c);
    /* Alt+Tab must not be undone by the pointer resting over another window */
    hold_focus_until_motion = 1;
}

/* ---- closing ---- */

static void close_window(Window w) {
    Client *c = find_client(w);

    if (!c)
        return;
    if (supports_protocol(w, wm_delete_window)) {
        XEvent ce;
        memset(&ce, 0, sizeof(ce));
        ce.xclient.type = ClientMessage;
        ce.xclient.display = dpy;
        ce.xclient.window = w;
        ce.xclient.message_type = wm_protocols;
        ce.xclient.format = 32;
        ce.xclient.data.l[0] = wm_delete_window;
        ce.xclient.data.l[1] = CurrentTime;
        XSendEvent(dpy, w, False, NoEventMask, &ce);
    } else {
        XDestroyWindow(dpy, c->frame);
    }
}

/* Alt+F4 with no focused window still closes whatever is under the pointer,
 * so a lost focus never traps the user. */
static void close_focused(void) {
    if (focused && find_client(focused)) {
        close_window(focused);
        return;
    }
    Window r, child;
    int rx, ry, wx, wy;
    unsigned int mask;
    if (XQueryPointer(dpy, root, &r, &child, &rx, &ry, &wx, &wy, &mask)
        && child != None) {
        Client *c = client_from_window(child);
        if (c)
            close_window(c->window);
    }
}

/* ---- input grabs ---- */

static unsigned int mask_of_keysym(KeySym ks) {
    XModifierKeymap *map = XGetModifierMapping(dpy);
    KeyCode kc = XKeysymToKeycode(dpy, ks);
    unsigned int mask = 0;
    int i, k;

    if (!map)
        return 0;
    for (i = 0; i < 8; i++)
        for (k = 0; k < map->max_keypermod; k++)
            if (map->modifiermap[i * map->max_keypermod + k] == kc)
                mask |= 1u << i;
    XFreeModifiermap(map);
    return mask;
}

/* Grabs match the modifier state exactly, so the lock modifiers have to be
 * enumerated: with NumLock on, a plain altmask grab would never fire. */
static void grab_key(KeySym ks, unsigned int base) {
    unsigned int combos[8];
    int i, j, n = 1;
    KeyCode kc = XKeysymToKeycode(dpy, ks);

    if (kc == 0)
        return;
    combos[0] = base;
    for (i = 0; i < 3; i++)
        if (lockmasks[i]) {
            for (j = 0; j < n; j++)
                combos[n + j] = combos[j] | lockmasks[i];
            n *= 2;
        }
    for (i = 0; i < n; i++)
        XGrabKey(dpy, kc, combos[i], root, False,
                 GrabModeAsync, GrabModeAsync);
}

static void grab_button(unsigned int button, unsigned int base) {
    unsigned int combos[8];
    int i, j, n = 1;

    combos[0] = base;
    for (i = 0; i < 3; i++)
        if (lockmasks[i]) {
            for (j = 0; j < n; j++)
                combos[n + j] = combos[j] | lockmasks[i];
            n *= 2;
        }
    for (i = 0; i < n; i++)
        XGrabButton(dpy, button, combos[i], root, False,
                    ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                    GrabModeAsync, GrabModeAsync, None, ptr_cursor);
}

static void grab_bindings(void) {
    static const KeySym keys[] = {
        XK_F4, XK_q, XK_Tab, XK_Left, XK_Right, XK_Up, XK_Down,
    };
    unsigned int i;

    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        grab_key(keys[i], altmask);
        grab_key(keys[i], altmask | ShiftMask);
    }
    grab_button(Button1, altmask);
    grab_button(Button3, altmask);
}

/* ---- managing windows ---- */

static void manage(Window w) {
    XWindowAttributes wa;
    Window frame;

    if (!XGetWindowAttributes(dpy, w, &wa)) {
        dbg("skip 0x%lx: XGetWindowAttributes failed (window vanished?)", w);
        return;
    }
    if (wa.override_redirect) {
        dbg("skip 0x%lx: override_redirect, mapping unmapped", w);
        XMapWindow(dpy, w);
        return;
    }

    frame = XCreateSimpleWindow(dpy, root, wa.x, wa.y,
                                (unsigned int)(wa.width + 2 * border_w),
                                (unsigned int)(wa.height + 2 * border_w),
                                border_w, normal_border, WhitePixel(dpy, screen));
    XSelectInput(dpy, frame, SubstructureRedirectMask | SubstructureNotifyMask
                            | EnterWindowMask);
    XSelectInput(dpy, w, EnterWindowMask);
    if (ptr_cursor)
        XDefineCursor(dpy, frame, ptr_cursor);

    XAddToSaveSet(dpy, w);
    XReparentWindow(dpy, w, frame, 0, 0);
    if (wa.border_width)
        XSetWindowBorderWidth(dpy, w, 0);   /* else the client sits off-centre */
    add_client(w, frame);

    XMapWindow(dpy, frame);
    XMapWindow(dpy, w);
    wm_state_set(w, NormalState);
    net_client_list_update();
    set_focus(find_client(w));
    dbg("managed 0x%lx -> frame 0x%lx (%dx%d%+d%+d, client border %d -> 0)",
        w, frame, wa.width, wa.height, wa.x, wa.y, wa.border_width);
}

/* Report what is on screen, so "no window is managed" can be diagnosed from
 * the log: every child of root that is not one of our frames is named, with
 * the reason it was left alone. Called at startup and on every new client. */
static void audit_root(const char *why) {
    Window r, parent, *children;
    unsigned int n, i, framed = 0, other = 0;

    if (!XQueryTree(dpy, root, &r, &parent, &children, &n))
        return;
    for (i = 0; i < n; i++) {
        XWindowAttributes wa;

        if (find_frame(children[i])) {
            framed++;
            continue;
        }
        other++;
        if (XGetWindowAttributes(dpy, children[i], &wa))
            dbg("%s: child 0x%lx is NOT framed (override_redirect=%d "
                "map_state=%d %dx%d%+d%+d)", why, children[i],
                wa.override_redirect, wa.map_state, wa.width, wa.height,
                wa.x, wa.y);
    }
    if (children)
        XFree(children);
    dbg("%s: %u framed window(s), %u other child(ren) of root 0x%lx",
        why, framed, other, root);
}

static void scan_existing(void) {
    Window r, parent, *children;
    unsigned int n, i;

    if (!XQueryTree(dpy, root, &r, &parent, &children, &n))
        return;
    for (i = 0; i < n; i++) {
        XWindowAttributes wa;
        if (!XGetWindowAttributes(dpy, children[i], &wa))
            continue;
        if (!wa.override_redirect && wa.map_state == IsViewable)
            manage(children[i]);
    }
    if (children)
        XFree(children);
}

/* ---- root menu ---- */

/* A right click on bare desktop opens a small menu: the managed windows, then
 * "close" and "exit". It is drawn with Xlib primitives and the core "fixed"
 * font so the fork keeps its single dependency; if the font is missing the
 * items still work, they just have no text. Keyboard works too: arrows move,
 * Return activates, Esc cancels. */

static int menu_text_w(const char *s) {
    if (menu_font)
        return XTextWidth(menu_font, s, (int)strlen(s));
    return (int)strlen(s) * 6;
}

static int menu_item_h(void) {
    if (menu_font)
        return menu_font->ascent + menu_font->descent + 2 * MENU_PAD_Y;
    return 20;
}

static int menu_height_at(MenuItem *items, int i) {
    return items[i].kind == MI_SEPARATOR ? MENU_SEP_H : menu_item_h();
}

static int menu_build(MenuItem *items) {
    Client *c;
    int n = 0;
    char title[64];

    for (c = clients; c && n < MENU_MAX_WINDOWS; c = c->next) {
        char *name = NULL;
        if (XFetchName(dpy, c->window, &name) && name) {
            snprintf(title, sizeof(title), "%s", name);
            XFree(name);
        } else {
            snprintf(title, sizeof(title), "0x%lx", (unsigned long)c->window);
        }
        snprintf(items[n].label, sizeof(items[n].label), "%s%s",
                 c->window == focused ? "* " : "  ", title);
        items[n].kind = MI_WINDOW;
        items[n].win = c->window;
        n++;
    }
    items[n].kind = MI_SEPARATOR;
    items[n].label[0] = '\0';
    items[n].win = None;
    n++;
    strcpy(items[n].label, "Close window");
    items[n].kind = MI_CLOSE;
    items[n].win = None;
    n++;
    strcpy(items[n].label, "Exit frwm");
    items[n].kind = MI_EXIT;
    items[n].win = None;
    n++;
    return n;
}

static void menu_layout(MenuItem *items, int n, int *tops, int *mw, int *mh) {
    int i, y = 1, w = MENU_MIN_W;

    for (i = 0; i < n; i++) {
        tops[i] = y;
        y += menu_height_at(items, i);
        if (items[i].kind != MI_SEPARATOR) {
            int tw = menu_text_w(items[i].label) + 2 * MENU_PAD_X + 8;
            if (tw > w)
                w = tw;
        }
    }
    *mw = w > MENU_MAX_W ? MENU_MAX_W : w;
    *mh = y + 1;
}

static void menu_paint(Window w, MenuItem *items, int n, int mw, int mh,
                       int *tops, int sel) {
    int i;

    XSetForeground(dpy, menu_gc, menu_bg);
    XFillRectangle(dpy, w, menu_gc, 0, 0, (unsigned int)mw, (unsigned int)mh);

    for (i = 0; i < n; i++) {
        if (items[i].kind == MI_SEPARATOR) {
            int y = tops[i] + MENU_SEP_H / 2;
            XSetForeground(dpy, menu_gc, menu_sep);
            XDrawLine(dpy, w, menu_gc, 4, y, mw - 5, y);
            continue;
        }
        if (i == sel) {
            XSetForeground(dpy, menu_gc, menu_hl);
            XFillRectangle(dpy, w, menu_gc, 1, (unsigned int)tops[i],
                           (unsigned int)(mw - 2), (unsigned int)menu_item_h());
        }
        if (menu_font) {
            int baseline = tops[i] + MENU_PAD_Y + menu_font->ascent;
            XSetForeground(dpy, menu_gc, menu_fg);
            XDrawString(dpy, w, menu_gc, MENU_PAD_X, baseline, items[i].label,
                        (int)strlen(items[i].label));
        }
    }

    XSetForeground(dpy, menu_gc, menu_edge);
    XDrawRectangle(dpy, w, menu_gc, 0, 0, (unsigned int)(mw - 1),
                   (unsigned int)(mh - 1));
    XFlush(dpy);
}

static int menu_hit(MenuItem *items, int n, int *tops, int y, int mh) {
    int i;

    if (y < 0 || y >= mh)
        return -1;
    for (i = 0; i < n; i++) {
        int top = tops[i];
        int h = menu_height_at(items, i);
        if (y >= top && y < top + h)
            return items[i].kind == MI_SEPARATOR ? -1 : i;
    }
    return -1;
}

/* Next selectable entry in direction dir (+1/-1), wrapping around. */
static int menu_step(MenuItem *items, int n, int from, int dir) {
    int i = from;

    for (;;) {
        if (i < 0)
            i = dir > 0 ? 0 : n - 1;
        else
            i = (i + dir + n) % n;
        if (i == from && from >= 0)
            return from;
        if (items[i].kind != MI_SEPARATOR)
            return i;
    }
}

static void menu_open(int mx, int my) {
    MenuItem items[MENU_MAX];
    int tops[MENU_MAX];
    int n = menu_build(items);
    int mw, mh, sel = -1, done = 0, result = -1;
    XSetWindowAttributes sa;
    Window w;
    XEvent e;

    menu_layout(items, n, tops, &mw, &mh);
    if (mx + mw > screen_w())
        mx = screen_w() - mw;
    if (my + mh > screen_h())
        my = screen_h() - mh;
    if (mx < 0)
        mx = 0;
    if (my < 0)
        my = 0;

    memset(&sa, 0, sizeof(sa));
    sa.override_redirect = True;
    sa.background_pixel = menu_bg;
    sa.border_pixel = menu_edge;
    sa.save_under = True;
    sa.cursor = ptr_cursor;
    sa.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask |
                    PointerMotionMask | KeyPressMask;
    w = XCreateWindow(dpy, root, mx, my, (unsigned int)mw, (unsigned int)mh, 1,
                      CopyFromParent, InputOutput, CopyFromParent,
                      CWOverrideRedirect | CWBackPixel | CWBorderPixel |
                          CWSaveUnder | CWCursor | CWEventMask,
                      &sa);
    XStoreName(dpy, w, "frwm-menu");
    XMapRaised(dpy, w);
    menu_paint(w, items, n, mw, mh, tops, sel);

    if (XGrabPointer(dpy, w, False,
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                     GrabModeAsync, GrabModeAsync, None, ptr_cursor,
                     CurrentTime) != GrabSuccess) {
        XDestroyWindow(dpy, w);
        XFlush(dpy);
        return;
    }
    XGrabKeyboard(dpy, w, False, GrabModeAsync, GrabModeAsync, CurrentTime);

    while (!done) {
        XNextEvent(dpy, &e);
        switch (e.type) {
            case Expose:
                if (e.xexpose.count == 0)
                    menu_paint(w, items, n, mw, mh, tops, sel);
                break;
            case MotionNotify: {
                int hit = menu_hit(items, n, tops, e.xmotion.y, mh);
                if (hit != sel) {
                    sel = hit;
                    menu_paint(w, items, n, mw, mh, tops, sel);
                }
                break;
            }
            case ButtonPress: {
                /* Activate on press: the release belongs to the click that
                 * opened the menu and must not re-trigger anything. */
                result = menu_hit(items, n, tops, e.xbutton.y, mh);
                done = 1;
                break;
            }
            case ButtonRelease:
                break;
            case KeyPress: {
                KeySym k = XLookupKeysym(&e.xkey, 0);
                if (k == XK_Escape) {
                    done = 1;
                } else if (k == XK_Up || k == XK_Down) {
                    sel = menu_step(items, n, sel, k == XK_Up ? -1 : 1);
                    menu_paint(w, items, n, mw, mh, tops, sel);
                } else if (k == XK_Return || k == XK_KP_Enter ||
                           k == XK_space) {
                    if (sel >= 0)
                        result = sel;
                    done = 1;
                }
                break;
            }
            default:
                break;
        }
    }

    XUngrabKeyboard(dpy, CurrentTime);
    XUngrabPointer(dpy, CurrentTime);
    XDestroyWindow(dpy, w);
    XFlush(dpy);

    if (result < 0)
        return;
    switch (items[result].kind) {
        case MI_WINDOW: {
            Client *c = find_client(items[result].win);
            if (c) {
                XRaiseWindow(dpy, c->frame);
                set_focus(c);
                hold_focus_until_motion = 1;
            }
            break;
        }
        case MI_CLOSE:
            close_focused();
            break;
        case MI_EXIT:
            XCloseDisplay(dpy);
            exit(0);
    }
}

/* ---- main ---- */

/* ---- configuration file (frwm.cfg) ---- */

/* Deliberately not a language: one "setting value" per line, '#' or ';' starts
 * a comment line, unknown settings are reported and ignored. A missing file is
 * not an error - frwm runs on its defaults. */

#define MAX_START 8

static char *start_cmds[MAX_START];
static pid_t start_pids[MAX_START];
static int n_start;
static const char *config_path_used;

static void rstrip(char *s) {
    size_t n = strlen(s);

    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' ||
                 s[n - 1] == '\t'))
        s[--n] = '\0';
}

static char *ltrim(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static int set_int(const char *val, int lo, int hi, int *out) {
    long v = strtol(val, NULL, 10);

    if (v < lo || v > hi)
        return 0;
    *out = (int)v;
    return 1;
}

static void apply_setting(const char *file, int line, char *key, char *val) {
    if (!*val) {
        fprintf(stderr, "frwm: %s:%d: '%s' needs a value\n", file, line, key);
        return;
    }
    if (!strcmp(key, "desktop"))
        bg_color = strdup(val);
    else if (!strcmp(key, "normal_border"))
        normal_border_name = strdup(val);
    else if (!strcmp(key, "focus_border"))
        focus_border_name = strdup(val);
    else if (!strcmp(key, "cursor"))
        cursor_name = strdup(val);
    else if (!strcmp(key, "menu_font"))
        menu_font_name = strdup(val);
    else if (!strcmp(key, "border")) {
        if (!set_int(val, 0, 32, &border_w))
            fprintf(stderr, "frwm: %s:%d: border must be 0..32\n", file, line);
    } else if (!strcmp(key, "key_step")) {
        if (!set_int(val, 1, 400, &key_step))
            fprintf(stderr, "frwm: %s:%d: key_step must be 1..400\n", file,
                    line);
    } else if (!strcmp(key, "edge_keep")) {
        if (!set_int(val, 0, 500, &edge_keep))
            fprintf(stderr, "frwm: %s:%d: edge_keep must be 0..500\n", file,
                    line);
    } else if (!strcmp(key, "start")) {
        if (n_start < MAX_START)
            start_cmds[n_start++] = strdup(val);
        else
            fprintf(stderr, "frwm: %s:%d: at most %d start commands\n", file,
                    line, MAX_START);
    } else {
        fprintf(stderr, "frwm: %s:%d: unknown setting '%s' (ignored)\n", file,
                line, key);
    }
}

static int load_config(const char *path, int required) {
    FILE *f = fopen(path, "r");
    char buf[512];
    int line = 0;

    if (!f) {
        if (required)
            fprintf(stderr, "frwm: cannot read %s\n", path);
        return 0;
    }
    while (fgets(buf, sizeof(buf), f)) {
        char *key, *val, *sp;

        line++;
        rstrip(buf);
        key = ltrim(buf);
        if (!*key || *key == '#' || *key == ';')
            continue;
        for (sp = key; *sp && *sp != ' ' && *sp != '\t'; sp++)
            ;
        if (*sp) {
            *sp = '\0';
            val = ltrim(sp + 1);
        } else {
            val = sp;
        }
        apply_setting(path, line, key, val);
    }
    fclose(f);
    config_path_used = path;
    return 1;
}

/* ./frwm.cfg, then $XDG_CONFIG_HOME/frwm/frwm.cfg, then
 * ~/.config/frwm/frwm.cfg, then ~/.frwm.cfg. First one that exists wins. */
static const char *find_config(void) {
    static char buf[512];
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    FILE *f;

    if ((f = fopen("frwm.cfg", "r"))) {
        fclose(f);
        return "frwm.cfg";
    }
    if (xdg && *xdg) {
        snprintf(buf, sizeof(buf), "%s/frwm/frwm.cfg", xdg);
        if ((f = fopen(buf, "r"))) {
            fclose(f);
            return buf;
        }
    }
    if (home && *home) {
        snprintf(buf, sizeof(buf), "%s/.config/frwm/frwm.cfg", home);
        if ((f = fopen(buf, "r"))) {
            fclose(f);
            return buf;
        }
        snprintf(buf, sizeof(buf), "%s/.frwm.cfg", home);
        if ((f = fopen(buf, "r"))) {
            fclose(f);
            return buf;
        }
    }
    return NULL;
}

/* Launch the configured programs once the screen is already managed. */
static void launch_start_commands(void) {
    int i;

    if (!n_start)
        return;
    signal(SIGCHLD, SIG_IGN);   /* fire and forget; nothing here waits */
    for (i = 0; i < n_start; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/sh", "sh", "-c", start_cmds[i], (char *)NULL);
            _exit(127);
        }
        if (pid < 0)
            fprintf(stderr, "frwm: cannot start '%s'\n", start_cmds[i]);
        else
            start_pids[i] = pid;
    }
}

static void kill_started(void) {
    int i;

    for (i = 0; i < n_start; i++)
        if (start_pids[i] > 0) {
            kill(start_pids[i], SIGTERM);
            start_pids[i] = 0;
        }
}

/* ---- command line ---- */

#define FRWM_VERSION "0.2"

static void usage(FILE *out) {
    fprintf(out,
"frwm " FRWM_VERSION " - a minimal, humane X11 window manager (fork of rwm)\n"
"\n"
"usage: frwm [options]\n"
"\n"
"options:\n"
"  -h, --help             show this help and exit\n"
"  -v, --version          print the version and exit\n"
"  -n, --nested [GEOM]    run nested in a normal window: start Xephyr (or\n"
"                         Xnest) on the first free display and manage that\n"
"                         one instead of $DISPLAY. GEOM is WIDTHxHEIGHT\n"
"                         [xDEPTH]; default 1024x768x24. Fails if neither\n"
"                         server is installed - it never silently falls back\n"
"                         to an invisible screen.\n"
"  -H, --headless [GEOM]  same, but on Xvfb: no window at all. For CI and\n"
"                         screenshots; you cannot see or click it.\n"
"  -c, --config PATH      read settings from PATH instead of the default\n"
"                         search (./frwm.cfg, $XDG_CONFIG_HOME/frwm/frwm.cfg,\n"
"                         ~/.config/frwm/frwm.cfg, ~/.frwm.cfg).\n"
"  -d, --debug            log what happens to every window to stderr: which\n"
"                         display and root were taken over, each MapRequest,\n"
"                         each window managed or skipped and why, and a list\n"
"                         of root children that are not framed. Also enabled\n"
"                         by FRWM_DEBUG=1. Use this first if windows seem\n"
"                         not to be managed at all.\n"
"\n"
"config (frwm.cfg):\n"
"  desktop COLOR          background            border N      frame width 0..32\n"
"  normal_border COLOR    unfocused frame       focus_border COLOR  focused\n"
"  key_step N             arrow key distance    edge_keep N   keep on screen\n"
"  cursor NAME            left_ptr, xterm, hand1, fleur, watch, ...\n"
"  menu_font FONT         core font for the menu\n"
"  start COMMAND          run at startup, e.g. start xterm -e top (up to 8)\n"
"\n"
"keys:\n"
"  Alt+LeftDrag            move window        Alt+arrow         move 16 px\n"
"  Alt+RightDrag           resize window      Alt+Shift+arrow   resize 16 px\n"
"  Alt+Tab / Alt+Shift+Tab cycle focus        Alt+F4 / Alt+Q    close window\n"
"  right click on bare desktop -> menu (up/down + Return, Esc cancels)\n"
"\n"
"exit: Ctrl+C / SIGTERM, or \"Exit frwm\" in the menu.\n"
"\n"
"Running nested is the easy way to try it without touching your session:\n"
"  frwm --nested 1280x800 &      # opens a window in your current session\n"
"  DISPLAY=:1 xterm &            # whatever display frwm printed\n");
}

static int display_is_free(const char *name) {
    Display *d = XOpenDisplay(name);

    if (!d)
        return 1;
    XCloseDisplay(d);
    return 0;
}

/* status of the nested server, if it died before answering */
static int nested_status;

/* 1 = the display answers, 0 = it never came up */
static int wait_for_display(const char *name, pid_t pid) {
    int i, st;

    for (i = 0; i < 100; i++) {          /* up to 10 s */
        Display *d = XOpenDisplay(name);
        if (d) {
            XCloseDisplay(d);
            return 1;
        }
        if (waitpid(pid, &st, WNOHANG) == pid) {
            nested_status = st;
            return 0;
        }
        sleep_ms(100);
    }
    return 0;
}

/* Which server --nested / --headless should try. */
#define SRV_WINDOW 0   /* must be visible in the current session: Xephyr/Xnest */
#define SRV_HEADLESS 1 /* Xvfb: no window, only useful for tests and CI */

/* Name of the server we actually exec'd, for the log line. Linux-only best
 * effort; anything else falls back to "nested server". */
static const char *server_name(pid_t pid, char *buf, size_t n) {
#ifdef __linux__
    char path[64];
    FILE *f;
    size_t len;

    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    f = fopen(path, "r");
    if (f) {
        if (fgets(buf, (int)n, f)) {
            len = strlen(buf);
            while (len && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
                buf[--len] = '\0';
            if (len)
                return buf;
        }
        fclose(f);
    }
#else
    (void)pid;
    (void)buf;
    (void)n;
#endif
    snprintf(buf, n, "server");
    return buf;
}

static int start_nested(const char *geom, int kind) {
    char g[64], name[32], srv[32];
    int n, depth = 0;
    const char *p;

    if (kind == SRV_WINDOW && !XOpenDisplay(NULL)) {
        fprintf(stderr, "frwm: --nested needs a running X session ($DISPLAY) "
                        "to host the window\n");
        return 0;
    }

    snprintf(g, sizeof(g), "%s", geom);
    for (p = g; *p; p++)
        if (*p == 'x' || *p == 'X')
            depth++;
    if (depth == 1 && strlen(g) < sizeof(g) - 4)
        strcat(g, "x24");

    for (n = 1; n < 32; n++) {
        pid_t pid;
        snprintf(name, sizeof(name), ":%d", n);
        if (!display_is_free(name))
            continue;

        pid = fork();
        if (pid < 0) {
            perror("frwm: fork");
            return 0;
        }
        if (pid == 0) {
            /* $DISPLAY (the parent) is inherited, which is what Xephyr and
             * Xnest need: they are ordinary clients of the session that host
             * their window. */
            if (kind == SRV_WINDOW) {
                execlp("Xephyr", "Xephyr", name, "-screen", g, "-ac",
                       "-title", "frwm-nested", (char *)NULL);
                execlp("Xnest", "Xnest", name, "-geometry", g, "-ac",
                       (char *)NULL);
            } else {
                execlp("Xvfb", "Xvfb", name, "-screen", "0", g,
                       "-nolisten", "tcp", (char *)NULL);
            }
            _exit(127);
        }

        if (wait_for_display(name, pid)) {
            nested_pid = pid;
            setenv("DISPLAY", name, 1);
            printf("frwm: %s display %s (%s) via %s\n",
                   kind == SRV_WINDOW ? "nested" : "headless", name, g,
                   server_name(pid, srv, sizeof(srv)));
            fflush(stdout);
            return 1;
        }
        if (WIFEXITED(nested_status) && WEXITSTATUS(nested_status) == 127) {
            if (kind == SRV_WINDOW)
                fprintf(stderr,
                        "frwm: --nested runs in a window, so it needs Xephyr\n"
                        "       (package xorg-server-xephyr, or xnest). Neither "
                        "is in PATH.\n"
                        "       Use --headless to run on Xvfb, with no window.\n");
            else
                fprintf(stderr, "frwm: --headless needs Xvfb in PATH\n");
            return 0;
        }
        kill(pid, SIGTERM);
    }
    fprintf(stderr, "frwm: found no free display to start a server on\n");
    return 0;
}

int main(int argc, char **argv) {
    XEvent ev;
    XColor color, exact;
    int i;
    const char *nested_geom = NULL;
    const char *config_arg = NULL;
    int nested_kind = SRV_WINDOW;

    {
        const char *d = getenv("FRWM_DEBUG");
        if (d && *d && strcmp(d, "0"))
            debug_on = 1;
    }

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(stdout);
            return 0;
        } else if (!strcmp(a, "-v") || !strcmp(a, "--version")) {
            printf("frwm " FRWM_VERSION "\n");
            return 0;
        } else if (!strcmp(a, "-c") || !strcmp(a, "--config")) {
            if (i + 1 >= argc) {
                fprintf(stderr, "frwm: %s needs a path\n", a);
                return 2;
            }
            config_arg = argv[++i];
        } else if (!strcmp(a, "-d") || !strcmp(a, "--debug")) {
            debug_on = 1;
        } else if (!strcmp(a, "-n") || !strcmp(a, "--nested") ||
                   !strcmp(a, "-H") || !strcmp(a, "--headless")) {
            nested_kind = (a[1] == 'H' || a[2] == 'h') ? SRV_HEADLESS
                                                       : SRV_WINDOW;
            nested_geom = (i + 1 < argc && argv[i + 1][0] != '-')
                              ? argv[++i] : "1024x768x24";
        } else {
            fprintf(stderr, "frwm: unknown option '%s'\n\n", a);
            usage(stderr);
            return 2;
        }
    }

    if (config_arg) {
        if (!load_config(config_arg, 1))
            return 1;
    } else {
        const char *found = find_config();
        if (found)
            load_config(found, 0);
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    atexit(kill_started);
    atexit(kill_nested);
    XSetErrorHandler(on_x_error);

    /* --nested has to come before XOpenDisplay: it rewrites $DISPLAY. */
    if (nested_geom && !start_nested(nested_geom, nested_kind))
        return 1;

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "frwm: cannot open display\n");
        return 1;
    }
    screen = DefaultScreen(dpy);
    root = RootWindow(dpy, screen);

    wm_protocols = XInternAtom(dpy, "WM_PROTOCOLS", False);
    wm_delete_window = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    wm_take_focus = XInternAtom(dpy, "WM_TAKE_FOCUS", False);
    wm_state = XInternAtom(dpy, "WM_STATE", False);
    net_supported = XInternAtom(dpy, "_NET_SUPPORTED", False);
    net_client_list = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
    net_active_window = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);

    normal_border = lookup_color(normal_border_name, BlackPixel(dpy, screen));
    focus_border = lookup_color(focus_border_name, WhitePixel(dpy, screen));

    if (XAllocNamedColor(dpy, DefaultColormap(dpy, screen), bg_color,
                         &color, &exact))
        XSetWindowBackground(dpy, root, color.pixel);
    else
        XSetWindowBackground(dpy, root, BlackPixel(dpy, screen));
    XClearWindow(dpy, root);

    /* Always hand the server a real cursor: a None cursor on the root window
     * means the pointer is not drawn at all (visible on Xvfb / bare X). */
    ptr_cursor = make_pointer_cursor();
    if (ptr_cursor)
        XDefineCursor(dpy, root, ptr_cursor);

    menu_bg = lookup_color("#101014", BlackPixel(dpy, screen));
    menu_fg = lookup_color("gray90", WhitePixel(dpy, screen));
    menu_hl = lookup_color("#2d5b8e", WhitePixel(dpy, screen));
    menu_sep = lookup_color("gray45", WhitePixel(dpy, screen));
    menu_edge = lookup_color("gray65", WhitePixel(dpy, screen));
    menu_gc = XCreateGC(dpy, root, 0, NULL);
    menu_font = XLoadQueryFont(dpy, menu_font_name);
    if (!menu_font)
        menu_font = XLoadQueryFont(dpy, "fixed");
    if (!menu_font)
        menu_font = XLoadQueryFont(dpy, "6x13");
    if (menu_font && menu_gc)
        XSetFont(dpy, menu_gc, menu_font->fid);

    altmask = mask_of_keysym(XK_Alt_L) | mask_of_keysym(XK_Alt_R);
    if (!altmask)
        altmask = Mod1Mask;
    lockmasks[0] = mask_of_keysym(XK_Caps_Lock);
    lockmasks[1] = mask_of_keysym(XK_Num_Lock);
    lockmasks[2] = mask_of_keysym(XK_Scroll_Lock);

    XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask
                            | PointerMotionMask | ButtonPressMask);

    grab_bindings();
    net_supported_publish();
    net_client_list_update();
    net_active_update();
    scan_existing();
    launch_start_commands();

    dbg("display=%s screen=%d root=0x%lx screen=%dx%d",
        DisplayString(dpy), screen, root, DisplayWidth(dpy, screen),
        DisplayHeight(dpy, screen));
    audit_root("startup");

    if (config_path_used)
        printf("frwm: config %s (border=%d, key_step=%d, edge_keep=%d, "
               "desktop=%s, cursor=%s, start=%d)\n",
               config_path_used, border_w, key_step, edge_keep, bg_color,
               cursor_name, n_start);
    if (border_w == 0)
        fprintf(stderr, "frwm: warning: border 0 from the config: windows get "
                        "no visible frame, which looks exactly like \"nothing "
                        "is managed\". Use at least 1 (default 3).\n");
    printf("frwm: altmask=0x%x lockmasks={0x%x, 0x%x, 0x%x} cursor=0x%lx\n",
           altmask, lockmasks[0], lockmasks[1], lockmasks[2],
           (unsigned long)ptr_cursor);
    if (!ptr_cursor)
        fprintf(stderr, "frwm: warning: no cursor could be created; the "
                        "pointer will not be drawn over the desktop\n");
    printf("frwm started. Alt+LeftDrag/arrows: move, Alt+RightDrag/"
           "Alt+Shift+arrows: resize,\n"
           "              Alt+Tab / Alt+Shift+Tab: focus, Alt+F4/Q: close,\n"
           "              right click on the desktop: menu\n");
    fflush(stdout);

    for (;;) {
        XNextEvent(dpy, &ev);

        switch (ev.type) {
            case MapRequest: {
                Client *c = find_client(ev.xmaprequest.window);
                dbg("MapRequest 0x%lx (%s)", ev.xmaprequest.window,
                    c ? "known client, re-mapping" : "new client");
                if (c) {
                    XMapWindow(dpy, c->frame);
                    XMapWindow(dpy, c->window);
                    XRaiseWindow(dpy, c->frame);
                    wm_state_set(c->window, NormalState);
                    set_focus(c);
                } else {
                    manage(ev.xmaprequest.window);
                }
                break;
            }

            case ConfigureRequest: {
                /* A managed client is a child of its frame, so its requested
                 * x/y are relative to the frame. Passing them to the client
                 * and then moving the frame to the client's resulting
                 * position applies the offset twice (300,200 landed at
                 * 600,400 upstream). Keep the client pinned at (0,0) and move
                 * the frame instead. */
                XConfigureRequestEvent *r = &ev.xconfigurerequest;
                Client *c = find_client(r->window);
                XWindowChanges wc;

                memset(&wc, 0, sizeof(wc));
                wc.x = r->x;
                wc.y = r->y;
                wc.width = r->width;
                wc.height = r->height;
                wc.border_width = r->border_width;
                wc.sibling = r->above;
                wc.stack_mode = r->detail;

                if (!c) {
                    XConfigureWindow(dpy, r->window, r->value_mask, &wc);
                    break;
                }
                {
                    XWindowAttributes fa;
                    if (XGetWindowAttributes(dpy, c->frame, &fa)) {
                        int nx = (r->value_mask & CWX) ? r->x - border_w : fa.x;
                        int ny = (r->value_mask & CWY) ? r->y - border_w : fa.y;
                        move_frame(c, nx, ny);
                    }
                }
                if (r->value_mask & (CWWidth | CWHeight)) {
                    XWindowAttributes fa, ca;
                    if (XGetWindowAttributes(dpy, c->frame, &fa)
                        && XGetWindowAttributes(dpy, c->window, &ca))
                        resize_client(c,
                                      (r->value_mask & CWWidth) ? r->width + 2 * border_w
                                                                : fa.width,
                                      (r->value_mask & CWHeight) ? r->height + 2 * border_w
                                                                 : fa.height);
                }
                break;
            }

            case ButtonPress: {
                Client *c;

                /* Right click on bare desktop, with no modifier: menu. Plain
                 * clicks inside a client still belong to the client. */
                if (ev.xbutton.window == root && ev.xbutton.subwindow == None &&
                    ev.xbutton.button == Button3 &&
                    (ev.xbutton.state & altmask) == 0) {
                    menu_open(ev.xbutton.x_root, ev.xbutton.y_root);
                    break;
                }
                if (ev.xbutton.window == root && ev.xbutton.subwindow == None)
                    break;

                c = client_from_window(ev.xbutton.subwindow);
                if (!c)
                    break;
                {
                    XWindowAttributes wa;
                    XRaiseWindow(dpy, c->frame);
                    set_focus(c);
                    drag.c = c;
                    drag.mode = (ev.xbutton.button == Button1) ? DRAG_MOVE
                                                               : DRAG_RESIZE;
                    drag.start_x = ev.xbutton.x_root;
                    drag.start_y = ev.xbutton.y_root;
                    if (XGetWindowAttributes(dpy, c->frame, &wa)) {
                        drag.orig_x = wa.x;
                        drag.orig_y = wa.y;
                        drag.orig_w = wa.width;
                        drag.orig_h = wa.height;
                    } else {
                        drag.c = NULL;
                    }
                }
                break;
            }

            case MotionNotify: {
                if (drag.c) {
                    int dx = ev.xmotion.x_root - drag.start_x;
                    int dy = ev.xmotion.y_root - drag.start_y;
                    if (drag.mode == DRAG_MOVE) {
                        move_frame(drag.c, drag.orig_x + dx, drag.orig_y + dy);
                    } else {
                        resize_client(drag.c, drag.orig_w + dx, drag.orig_h + dy);
                    }
                    break;
                }
                /* focus-follows-pointer, but only once the pointer really
                 * moves: this is what keeps Alt+Tab from being undone */
                hold_focus_until_motion = 0;
                if (ev.xmotion.subwindow != None) {
                    Client *under = client_from_window(ev.xmotion.subwindow);
                    if (under && under->window != focused)
                        set_focus(under);
                }
                break;
            }

            case ButtonRelease:
                drag.c = NULL;
                break;

            case EnterNotify: {
                Client *c;
                if (hold_focus_until_motion)
                    break;
                c = find_client(ev.xcrossing.window);
                if (!c)
                    c = find_frame(ev.xcrossing.window);
                if (c && c->window != focused)
                    set_focus(c);
                break;
            }

            case UnmapNotify: {
                /* Reparenting a mapped window also produces an UnmapNotify
                 * whose event window is still root; the frame owns it now. */
                Client *c = find_client(ev.xunmap.window);
                if (c && ev.xunmap.event == c->frame) {
                    XUnmapWindow(dpy, c->frame);
                    wm_state_set(c->window, WithdrawnState);
                    net_client_list_update();
                }
                break;
            }

            case DestroyNotify: {
                Client *c = find_client(ev.xdestroywindow.window);
                if (!c)
                    c = find_frame(ev.xdestroywindow.window);
                if (!c)
                    break;
                if (ev.xdestroywindow.window == c->window)
                    XDestroyWindow(dpy, c->frame);
                remove_client(c);
                net_client_list_update();
                if (!focused) {
                    Window r, child;
                    int rx, ry, wx, wy;
                    unsigned int mask;
                    if (XQueryPointer(dpy, root, &r, &child, &rx, &ry,
                                      &wx, &wy, &mask) && child != None) {
                        Client *under = client_from_window(child);
                        if (under)
                            set_focus(under);
                    }
                    if (!focused)
                        net_active_update();
                }
                break;
            }

            case ClientMessage: {
                /* A taskbar or launcher asking to activate a window. */
                if (ev.xclient.message_type == net_active_window &&
                    ev.xclient.format == 32) {
                    Window req = (Window)ev.xclient.data.l[0];
                    Client *c = find_client(req);
                    if (c) {
                        XRaiseWindow(dpy, c->frame);
                        set_focus(c);
                        hold_focus_until_motion = 1;
                    }
                }
                break;
            }

            case KeyPress: {
                KeySym sym = XLookupKeysym(&ev.xkey, 0);
                Client *c = find_client(focused);
                int shift = (ev.xkey.state & ShiftMask) != 0;

                if (sym == XK_F4 || sym == XK_q) {
                    close_focused();
                } else if (sym == XK_Tab) {
                    focus_step(shift ? -1 : 1);
                } else if (c && (sym == XK_Left || sym == XK_Right ||
                                 sym == XK_Up || sym == XK_Down)) {
                    XWindowAttributes fa;
                    int dx = sym == XK_Left ? -key_step
                             : sym == XK_Right ? key_step : 0;
                    int dy = sym == XK_Up ? -key_step
                             : sym == XK_Down ? key_step : 0;
                    if (!XGetWindowAttributes(dpy, c->frame, &fa))
                        break;
                    if (shift)
                        resize_client(c, fa.width + dx, fa.height + dy);
                    else
                        move_frame(c, fa.x + dx, fa.y + dy);
                }
                break;
            }

            default:
                break;
        }
    }

    XCloseDisplay(dpy);
    return 0;
}
