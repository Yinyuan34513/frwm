/* rwm - a simple X11 window manager
 *
 * Features:
 *   - Reparents every top-level window into a bordered frame and manages it
 *   - Alt+LeftDrag moves a window, Alt+RightDrag resizes it
 *   - Input focus follows the pointer and the focused window gets a
 *     highlighted border; Alt+Tab cycles focus
 *   - Alt+F4 / Alt+Q closes a window (prefers the WM_DELETE_WINDOW protocol
 *     so applications can exit gracefully)
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/Xproto.h>
#include <X11/keysym.h>
#include <stdio.h>
#include <stdlib.h>

#define MAX(a, b) ((a) > (b) ? (a) : (b))

#define BG_COLOR   "gray30"  /* desktop background color (X11 color name or "#rrggbb") */

#define BORDER_W   3    /* frame border width in pixels */
#define MIN_W      50   /* minimum width/height while resizing */
#define MIN_H      50

#define DRAG_MOVE   0    /* drag mode: move */
#define DRAG_RESIZE 1    /* drag mode: resize */

/* ---- data structures ---- */

/* Every managed window: the client window lives inside a frame window */
typedef struct Client {
    Window window;          /* client window (child of the frame) */
    Window frame;           /* frame window (child of root) */
    struct Client *next;
} Client;

/* Interactive drag state (Alt+LeftButton = move, Alt+RightButton = resize) */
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

static Client *clients;      /* list of managed windows */
static Window focused;       /* client window that currently has input focus */
static Drag drag;            /* zero-initialized so drag.c == NULL */

static Atom wm_protocols;    /* WM_PROTOCOLS property */
static Atom wm_delete_window;/* WM_DELETE_WINDOW protocol */

static unsigned long normal_border;  /* border color of unfocused windows */
static unsigned long focus_border;   /* border color of the focused window */

static unsigned int altmask;      /* modifier bits actually used by Alt (usually Mod1Mask) */
static unsigned int lockmasks[3]; /* modifier bits of CapsLock / NumLock / ScrollLock */

/* ---- helper functions ---- */

/* X error handler: a failed SubstructureRedirect means another WM is running */
static int on_x_error(Display *d, XErrorEvent *e) {
    (void)d;
    if (e->error_code == BadAccess && e->request_code == X_ChangeWindowAttributes) {
        fprintf(stderr, "rwm: An existing window manager is running.\n");
        exit(1);
    }
    return 0;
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
        fprintf(stderr, "rwm: out of memory\n");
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
        drag.c = NULL;      /* the window being dragged was destroyed */
    free(c);
}

/* Starting from the subwindow reported in an event, walk up the parent chain
 * to find the managed Client. The subwindow may be a frame, a client window,
 * or some deeper window inside the client. */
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

/* Give input focus to c and update the border highlight (stacking order unchanged) */
static void set_focus(Client *c) {
    Client *old = find_client(focused);
    if (old && old != c)
        XSetWindowBorder(dpy, old->frame, normal_border);
    if (c)
        XSetWindowBorder(dpy, c->frame, focus_border);
    focused = c ? c->window : None;
    if (c)
        XSetInputFocus(dpy, c->window, RevertToPointerRoot, CurrentTime);
}

/* Alt+Tab: cycle focus through the managed windows */
static void focus_next(void) {
    Client *start = find_client(focused);
    Client *c = start ? start->next : clients;
    if (!c)
        c = clients;        /* wrap around to the head */
    if (!c)
        return;
    XRaiseWindow(dpy, c->frame);
    set_focus(c);
}

/* Check whether the window declares WM_DELETE_WINDOW in WM_PROTOCOLS */
static Bool supports_wm_delete(Window w) {
    Atom *protocols = NULL;
    Atom type;
    int format;
    unsigned long i, n, extra;
    Bool found = False;

    if (XGetWindowProperty(dpy, w, wm_protocols, 0, 64, False, XA_ATOM,
                           &type, &format, &n, &extra,
                           (unsigned char **)&protocols) == Success && protocols) {
        for (i = 0; i < n; i++)
            if (protocols[i] == wm_delete_window) {
                found = True;
                break;
            }
        XFree(protocols);
    }
    return found;
}

/* Close a window: politely ask the client to exit first, otherwise destroy it */
static void close_window(Window w) {
    Client *c = find_client(w);
    if (!c)
        return;
    if (supports_wm_delete(w)) {
        XEvent ce;
        ce.xclient.type = ClientMessage;
        ce.xclient.display = dpy;
        ce.xclient.window = w;
        ce.xclient.message_type = wm_protocols;
        ce.xclient.format = 32;
        ce.xclient.data.l[0] = wm_delete_window;
        ce.xclient.data.l[1] = CurrentTime;
        XSendEvent(dpy, w, False, NoEventMask, &ce);
    } else {
        /* Destroying the frame destroys the client too; the list is
         * cleaned up on DestroyNotify */
        XDestroyWindow(dpy, c->frame);
    }
}

/* Return the modifier bits occupied by the key bound to the given keysym
 * (union of all modifier rows it appears in) */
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

/* Grab all mouse and keyboard bindings.
 * X grabs match the modifier state *exactly*: with NumLock or CapsLock on,
 * the extra lock bits would keep a plain altmask grab from ever firing, so
 * every combination of altmask and the lock modifiers is grabbed (2^3 = 8).
 * owner_events=False: during a drag all events (MotionNotify included) are
 * reported to root with root coordinates, which keeps handling simple */
static void grab_combos(void) {
    unsigned int combos[8];
    int i, j, n = 1;

    combos[0] = altmask;
    for (i = 0; i < 3; i++)
        if (lockmasks[i]) {
            for (j = 0; j < n; j++)
                combos[n + j] = combos[j] | lockmasks[i];
            n *= 2;
        }

    for (i = 0; i < n; i++) {
        unsigned int mod = combos[i];
        /* mouse: Alt+LeftButton moves, Alt+RightButton resizes */
        XGrabButton(dpy, Button1, mod, root, False,
                    ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                    GrabModeAsync, GrabModeAsync, None, None);
        XGrabButton(dpy, Button3, mod, root, False,
                    ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                    GrabModeAsync, GrabModeAsync, None, None);
        /* keyboard: Alt+F4 / Alt+Q closes the focused window, Alt+Tab cycles focus */
        XGrabKey(dpy, XKeysymToKeycode(dpy, XK_F4), mod, root, True,
                 GrabModeAsync, GrabModeAsync);
        XGrabKey(dpy, XKeysymToKeycode(dpy, XK_q), mod, root, True,
                 GrabModeAsync, GrabModeAsync);
        XGrabKey(dpy, XKeysymToKeycode(dpy, XK_Tab), mod, root, True,
                 GrabModeAsync, GrabModeAsync);
    }
}

/* ---- core logic ---- */

/* Manage a newly appeared top-level window: put it in a frame, remap it,
 * give it focus */
static void manage(Window w) {
    XWindowAttributes wa;
    Window frame;

    if (!XGetWindowAttributes(dpy, w, &wa))
        return;
    /* override-redirect windows (menus, tooltips, ...) map themselves; we
     * should never receive their MapRequest, but pass them through just in
     * case */
    if (wa.override_redirect) {
        XMapWindow(dpy, w);
        return;
    }

    /* create the frame window with the client tucked inside the border */
    frame = XCreateSimpleWindow(dpy, root, wa.x, wa.y,
                                wa.width + 2 * BORDER_W,
                                wa.height + 2 * BORDER_W,
                                BORDER_W, normal_border,
                                WhitePixel(dpy, screen));
    /* the frame must intercept the client's Map/Configure/Unmap requests
     * too; EnterWindowMask is for focus-follows-pointer */
    XSelectInput(dpy, frame, SubstructureRedirectMask | SubstructureNotifyMask
                            | EnterWindowMask);
    /* select EnterWindowMask on the client window to get an EnterNotify
     * when the pointer enters it */
    XSelectInput(dpy, w, EnterWindowMask);

    /* add to the save set so clients return to root if rwm crashes */
    XAddToSaveSet(dpy, w);

    XReparentWindow(dpy, w, frame, 0, 0);
    add_client(w, frame);

    XMapWindow(dpy, frame);
    XMapWindow(dpy, w);     /* the client's map request was intercepted; map it for real now */
    set_focus(find_client(w));
}

/* Windows may already exist when rwm starts; manage them too */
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

int main(void) {
    XEvent ev;
    XColor color, exact;

    /* install the error handler before XSelectInput to detect a running WM */
    XSetErrorHandler(on_x_error);

    /* 1. open the connection to the X server */
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "rwm: cannot open display\n");
        return 1;
    }
    screen = DefaultScreen(dpy);
    root = RootWindow(dpy, screen);

    wm_protocols = XInternAtom(dpy, "WM_PROTOCOLS", False);
    wm_delete_window = XInternAtom(dpy, "WM_DELETE_WINDOW", False);

    normal_border = BlackPixel(dpy, screen);
    focus_border = XAllocNamedColor(dpy, DefaultColormap(dpy, screen),
                                    "red", &color, &exact)
                       ? color.pixel : WhitePixel(dpy, screen);

    /* Set the desktop background: change the root window's background pixel
     * and repaint. (A more elaborate approach would put a Pixmap into the
     * _XROOTPMAP_ID property so that wallpaper tools like feh could read and
     * replace it; this is the simplest way.) */
    if (XAllocNamedColor(dpy, DefaultColormap(dpy, screen), BG_COLOR,
                         &color, &exact))
        XSetWindowBackground(dpy, root, color.pixel);
    else
        XSetWindowBackground(dpy, root, BlackPixel(dpy, screen));
    XClearWindow(dpy, root);

    /* Find the modifier bits actually used by Alt and the lock keys. On a
     * standard keymap: altmask=0x8 (Mod1Mask), lockmasks={0x2, 0x10, 0x20}
     * (CapsLock, NumLock, ScrollLock). */
    altmask = mask_of_keysym(XK_Alt_L) | mask_of_keysym(XK_Alt_R);
    if (!altmask)
        altmask = Mod1Mask;   /* fallback if the keymap is broken */
    lockmasks[0] = mask_of_keysym(XK_Caps_Lock);
    lockmasks[1] = mask_of_keysym(XK_Num_Lock);
    lockmasks[2] = mask_of_keysym(XK_Scroll_Lock);

    /* 2. select the events to listen for:
     *    SubstructureRedirectMask intercepts the Map/Configure requests of children
     *    SubstructureNotifyMask   reports Unmap/Destroy of children */
    XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask);

    /* 3. grab mouse buttons and keyboard shortcuts (all Alt+lock combos) */
    grab_combos();

    /* manage windows that already exist */
    scan_existing();

    printf("rwm: altmask=0x%x lockmasks={0x%x, 0x%x, 0x%x}\n",
           altmask, lockmasks[0], lockmasks[1], lockmasks[2]);
    printf("rwm started. Alt+LeftDrag: move, Alt+RightDrag: resize, "
           "Alt+F4/Q: close, Alt+Tab: focus next\n");
    fflush(stdout);

    /* 4. main event loop */
    for (;;) {
        XNextEvent(dpy, &ev);

        switch (ev.type) {
            case MapRequest: {
                /* A known client re-mapping (e.g. after being hidden) just
                 * needs to be mapped again; a new top-level window gets a
                 * frame and is managed. */
                Client *c = find_client(ev.xmaprequest.window);
                if (c) {
                    XMapWindow(dpy, c->frame);
                    XMapWindow(dpy, c->window);
                    XRaiseWindow(dpy, c->frame);
                    set_focus(c);
                } else {
                    manage(ev.xmaprequest.window);
                }
                break;
            }

            case ConfigureRequest: {
                /* The client asked to change its geometry: honor the request
                 * and move the frame along. */
                XConfigureRequestEvent *r = &ev.xconfigurerequest;
                Client *c = find_client(r->window);
                XWindowChanges wc = {
                    .x = r->x, .y = r->y,
                    .width = r->width, .height = r->height,
                    .border_width = r->border_width,
                    .sibling = r->above, .stack_mode = r->detail,
                };
                XConfigureWindow(dpy, r->window, r->value_mask, &wc);
                if (c) {
                    XWindowAttributes wa;
                    if (XGetWindowAttributes(dpy, c->window, &wa))
                        XMoveResizeWindow(dpy, c->frame,
                                          wa.x - BORDER_W, wa.y - BORDER_W,
                                          wa.width + 2 * BORDER_W,
                                          wa.height + 2 * BORDER_W);
                }
                break;
            }

            case ButtonPress: {
                /* Alt+LeftButton starts a move, Alt+RightButton starts a
                 * resize. Record the initial pointer position and window
                 * geometry so MotionNotify can compute the deltas. */
                Client *c = client_from_window(ev.xbutton.subwindow);
                if (!c)
                    break;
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
                }
                break;
            }

            case MotionNotify: {
                /* Handle pointer motion: compute the new position/size from
                 * the values recorded at ButtonPress time. */
                if (!drag.c)
                    break;
                int dx = ev.xmotion.x_root - drag.start_x;
                int dy = ev.xmotion.y_root - drag.start_y;
                if (drag.mode == DRAG_MOVE) {
                    /* moving the frame carries the client along; keep the
                     * window from leaving the screen's top-left corner */
                    XMoveWindow(dpy, drag.c->frame,
                                MAX(0, drag.orig_x + dx),
                                MAX(0, drag.orig_y + dy));
                } else {
                    /* simple version: anchored at the top-left corner, the
                     * drag acts as a bottom-right resize handle */
                    int w = MAX(MIN_W, drag.orig_w + dx);
                    int h = MAX(MIN_H, drag.orig_h + dy);
                    XResizeWindow(dpy, drag.c->frame, w, h);
                    XResizeWindow(dpy, drag.c->window,
                                  w - 2 * BORDER_W, h - 2 * BORDER_W);
                }
                break;
            }

            case ButtonRelease:
                drag.c = NULL;
                break;

            case EnterNotify: {
                /* focus follows the pointer */
                Client *c = find_client(ev.xcrossing.window);
                if (!c)
                    c = find_frame(ev.xcrossing.window);
                if (c && c->window != focused)
                    set_focus(c);
                break;
            }

            case UnmapNotify: {
                /* Unmap the frame when the client unmaps. Note: reparenting
                 * a mapped window (see scan_existing) also generates an
                 * UnmapNotify whose event member is still root - the frame
                 * hasn't taken over yet, so ignore those. */
                Client *c = find_client(ev.xunmap.window);
                if (c && ev.xunmap.event == c->frame)
                    XUnmapWindow(dpy, c->frame);
                break;
            }

            case DestroyNotify: {
                /* The client is gone but its frame remains; destroy it and
                 * clean up the list. */
                Client *c = find_client(ev.xdestroywindow.window);
                if (!c)
                    c = find_frame(ev.xdestroywindow.window);
                if (!c)
                    break;
                if (ev.xdestroywindow.window == c->window)
                    XDestroyWindow(dpy, c->frame);
                if (focused == c->window) {
                    /* the focused window is gone: give focus to the window
                     * under the pointer */
                    focused = None;
                    Window r, child;
                    int rx, ry, wx, wy;
                    unsigned int mask;
                    if (XQueryPointer(dpy, root, &r, &child, &rx, &ry,
                                      &wx, &wy, &mask)) {
                        Client *under = client_from_window(child);
                        if (under)
                            set_focus(under);
                    }
                }
                remove_client(c);   /* also clears drag if this window was being dragged */
                break;
            }

            case KeyPress: {
                KeySym sym = XLookupKeysym(&ev.xkey, 0);
                if (sym == XK_F4 || sym == XK_q)
                    close_window(focused);
                else if (sym == XK_Tab)
                    focus_next();
                break;
            }
        }
    }

    XCloseDisplay(dpy);
    return 0;
}
