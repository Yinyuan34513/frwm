/* frwm - a minimal, humane X11 window manager
 *
 * Fork of rwm (https://github.com/Rainy101112/rwm), BSD-3-Clause.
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
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/keysym.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))

#define BG_COLOR   "gray30"  /* desktop background color (name or "#rrggbb") */

#define BORDER_W   3    /* frame border width in pixels */
#define MIN_W      50   /* fallback minimum width/height while resizing */
#define MIN_H      50
#define KEY_STEP   16   /* pixels moved/resized per arrow key press */
#define EDGE_KEEP  40   /* always leave this much of a window on screen */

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

static unsigned int altmask;
static unsigned int lockmasks[3];

/* Set after a keyboard focus change: pointer enters are ignored until the
 * pointer really moves, otherwise the very next EnterNotify undoes Alt+Tab. */
static int hold_focus_until_motion;

/* ---- forward declarations ---- */

static void set_focus(Client *c);
static void send_synthetic_configure(Client *c);
static void net_client_list_update(void);

/* ---- helpers ---- */

/* X error handler. BadAccess on SubstructureRedirect means another WM owns the
 * screen. Everything else is a race we expect (a window may vanish between a
 * request and its answer) and must not kill the WM, but it is reported so a
 * real bug is not swallowed in silence. */
static int on_x_error(Display *d, XErrorEvent *e) {
    (void)d;
    if (e->error_code == BadAccess && e->request_code == X_ChangeWindowAttributes) {
        fprintf(stderr, "frwm: an existing window manager is running.\n");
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
    _exit(0);           /* the server reparents saved-set clients back to root */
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

/* Keep at least EDGE_KEEP pixels of the frame reachable. A window can still be
 * pushed mostly off-screen, but never into a state where it cannot be grabbed
 * back with the mouse. */
static int clamp_x(int x, int w) {
    int sw = screen_w();
    if (x < EDGE_KEEP - w) x = EDGE_KEEP - w;
    if (x > sw - EDGE_KEEP) x = sw - EDGE_KEEP;
    return x;
}

static int clamp_y(int y, int h) {
    int sh = screen_h();
    if (y < EDGE_KEEP - h) y = EDGE_KEEP - h;
    if (y > sh - EDGE_KEEP) y = sh - EDGE_KEEP;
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
    ev.xconfigure.x = fa.x + BORDER_W;
    ev.xconfigure.y = fa.y + BORDER_W;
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
    cw = frame_w - 2 * BORDER_W;
    ch = frame_h - 2 * BORDER_W;
    cw = MAX(cw, minw);
    ch = MAX(ch, minh);
    if (maxw)
        cw = MIN(cw, maxw);
    if (maxh)
        ch = MIN(ch, maxh);
    XResizeWindow(dpy, c->window, (unsigned int)cw, (unsigned int)ch);
    XResizeWindow(dpy, c->frame, (unsigned int)(cw + 2 * BORDER_W),
                  (unsigned int)(ch + 2 * BORDER_W));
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
                    GrabModeAsync, GrabModeAsync, None, None);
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

    if (!XGetWindowAttributes(dpy, w, &wa))
        return;
    if (wa.override_redirect) {
        XMapWindow(dpy, w);
        return;
    }

    frame = XCreateSimpleWindow(dpy, root, wa.x, wa.y,
                                (unsigned int)(wa.width + 2 * BORDER_W),
                                (unsigned int)(wa.height + 2 * BORDER_W),
                                BORDER_W, normal_border, WhitePixel(dpy, screen));
    XSelectInput(dpy, frame, SubstructureRedirectMask | SubstructureNotifyMask
                            | EnterWindowMask);
    XSelectInput(dpy, w, EnterWindowMask);

    XAddToSaveSet(dpy, w);
    XReparentWindow(dpy, w, frame, 0, 0);
    add_client(w, frame);

    XMapWindow(dpy, frame);
    XMapWindow(dpy, w);
    wm_state_set(w, NormalState);
    net_client_list_update();
    set_focus(find_client(w));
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

/* ---- main ---- */

int main(void) {
    XEvent ev;
    XColor color, exact;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    XSetErrorHandler(on_x_error);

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

    normal_border = BlackPixel(dpy, screen);
    focus_border = XAllocNamedColor(dpy, DefaultColormap(dpy, screen),
                                    "red", &color, &exact)
                       ? color.pixel : WhitePixel(dpy, screen);

    if (XAllocNamedColor(dpy, DefaultColormap(dpy, screen), BG_COLOR,
                         &color, &exact))
        XSetWindowBackground(dpy, root, color.pixel);
    else
        XSetWindowBackground(dpy, root, BlackPixel(dpy, screen));
    XClearWindow(dpy, root);

    altmask = mask_of_keysym(XK_Alt_L) | mask_of_keysym(XK_Alt_R);
    if (!altmask)
        altmask = Mod1Mask;
    lockmasks[0] = mask_of_keysym(XK_Caps_Lock);
    lockmasks[1] = mask_of_keysym(XK_Num_Lock);
    lockmasks[2] = mask_of_keysym(XK_Scroll_Lock);

    XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask
                            | PointerMotionMask);

    grab_bindings();
    net_supported_publish();
    net_client_list_update();
    net_active_update();
    scan_existing();

    printf("frwm: altmask=0x%x lockmasks={0x%x, 0x%x, 0x%x}\n",
           altmask, lockmasks[0], lockmasks[1], lockmasks[2]);
    printf("frwm started. Alt+LeftDrag/arrows: move, Alt+RightDrag/"
           "Alt+Shift+arrows: resize,\n"
           "              Alt+Tab / Alt+Shift+Tab: focus, Alt+F4/Q: close\n");
    fflush(stdout);

    for (;;) {
        XNextEvent(dpy, &ev);

        switch (ev.type) {
            case MapRequest: {
                Client *c = find_client(ev.xmaprequest.window);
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
                        int nx = (r->value_mask & CWX) ? r->x - BORDER_W : fa.x;
                        int ny = (r->value_mask & CWY) ? r->y - BORDER_W : fa.y;
                        move_frame(c, nx, ny);
                    }
                }
                if (r->value_mask & (CWWidth | CWHeight)) {
                    XWindowAttributes fa, ca;
                    if (XGetWindowAttributes(dpy, c->frame, &fa)
                        && XGetWindowAttributes(dpy, c->window, &ca))
                        resize_client(c,
                                      (r->value_mask & CWWidth) ? r->width + 2 * BORDER_W
                                                                : fa.width,
                                      (r->value_mask & CWHeight) ? r->height + 2 * BORDER_W
                                                                 : fa.height);
                }
                break;
            }

            case ButtonPress: {
                Client *c = client_from_window(ev.xbutton.subwindow);
                XWindowAttributes wa;

                if (!c)
                    break;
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
                    int dx = sym == XK_Left ? -KEY_STEP
                             : sym == XK_Right ? KEY_STEP : 0;
                    int dy = sym == XK_Up ? -KEY_STEP
                             : sym == XK_Down ? KEY_STEP : 0;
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
