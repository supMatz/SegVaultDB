// B3: aspetta fino a MS millisecondi che nessuna finestra di primo livello del processo PID (_NET_WM_PID) sia
// visibile. Esce 0 se sparisce in tempo, 1 se è ancora a schermo, 2 senza display.   xmapped PID MS
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int visible(Display* d, Atom a_pid, long pid) {
    Window root, parent, *kids = NULL;
    unsigned n = 0;
    int found = 0;
    if (!XQueryTree(d, DefaultRootWindow(d), &root, &parent, &kids, &n)) return 0;
    for (unsigned i = 0; i < n && !found; i++) {
        XWindowAttributes a;
        Atom type;
        int fmt;
        unsigned long cnt, after;
        unsigned char* v = NULL;
        if (!XGetWindowAttributes(d, kids[i], &a) || a.map_state != IsViewable) continue;
        if (XGetWindowProperty(d, kids[i], a_pid, 0, 1, False, XA_CARDINAL, &type, &fmt, &cnt, &after, &v) == Success
            && v) {
            found = cnt == 1 && *(long*)v == pid;
            XFree(v);
        }
    }
    if (kids) XFree(kids);
    return found;
}

int main(int argc, char** argv) {
    if (argc < 3) { fprintf(stderr, "usage: xmapped PID MS\n"); return 2; }
    Display* d = XOpenDisplay(NULL);
    if (!d) return 2;
    Atom a_pid = XInternAtom(d, "_NET_WM_PID", False);
    long pid = atol(argv[1]), ms = atol(argv[2]);
    struct timespec step = {0, 10 * 1000000L};
    for (long t = 0; t <= ms; t += 10) {
        if (!visible(d, a_pid, pid)) { XCloseDisplay(d); return 0; }
        nanosleep(&step, NULL);
    }
    XCloseDisplay(d);
    return 1;
}
