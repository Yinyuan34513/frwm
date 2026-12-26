/* Test client for the frwm self-test.
 *
 *   fclient <name> [plain|nocm|keys|hints]
 *
 *   plain  declares WM_DELETE_WINDOW (default)
 *   nocm   declares no WM_PROTOCOLS at all
 *   keys   also selects KeyPressMask, like a real terminal
 *   hints  sets PMinSize 200x120 so the WM has to clamp resizes
 *
 * Every geometry change, focus change, key press and WM_DELETE_WINDOW request
 * is printed on stdout, one line per event, flushed immediately, so the test
 * script can assert on what the window manager actually did.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *tag = argc > 1 ? argv[1] : "c";
    const char *mode = argc > 2 ? argv[2] : "plain";
    int nocm = strcmp(mode, "nocm") == 0;
    int keys = strcmp(mode, "keys") == 0;
    int hints = strcmp(mode, "hints") == 0;
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "fclient: no display\n"); return 1; }

    int scr = DefaultScreen(dpy);
    Window w = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 60, 60, 300, 200, 0,
                                   BlackPixel(dpy, scr), WhitePixel(dpy, scr));
    XStoreName(dpy, w, tag);
    XSelectInput(dpy, w, StructureNotifyMask | FocusChangeMask |
                 (keys ? KeyPressMask : 0));

    Atom wm_protocols = XInternAtom(dpy, "WM_PROTOCOLS", False);
    Atom wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    Atom wm_take_focus = XInternAtom(dpy, "WM_TAKE_FOCUS", False);
    if (!nocm) {
        Atom protocols[2] = { wm_delete, wm_take_focus };
        XSetWMProtocols(dpy, w, protocols, 2);
    }
    if (hints) {
        XSizeHints h;
        memset(&h, 0, sizeof(h));
        h.flags = PMinSize;
        h.min_width = 200;
        h.min_height = 120;
        XSetWMNormalHints(dpy, w, &h);
    }

    XMapWindow(dpy, w);
    printf("%s MAP\n", tag);
    fflush(stdout);

    for (;;) {
        XEvent ev;
        XNextEvent(dpy, &ev);
        switch (ev.type) {
        case ConfigureNotify:
            printf("%s CONFIGURE x=%d y=%d w=%d h=%d\n", tag,
                   ev.xconfigure.x, ev.xconfigure.y,
                   ev.xconfigure.width, ev.xconfigure.height);
            break;
        case FocusIn:
            printf("%s FOCUSIN\n", tag);
            break;
        case KeyPress:
            printf("%s KEYPRESS keysym=0x%lx\n", tag,
                   (unsigned long)XLookupKeysym(&ev.xkey, 0));
            break;
        case ClientMessage:
            if ((Atom)ev.xclient.data.l[0] == wm_delete) {
                printf("%s GOT_WM_DELETE\n", tag);
                fflush(stdout);
                return 0;
            }
            printf("%s CLIENT_MESSAGE atom=%lu\n", tag,
                   (unsigned long)ev.xclient.message_type);
            break;
        }
        fflush(stdout);
    }
}
