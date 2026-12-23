#include "dock.h"

static int shrink(int* v, int floor, int over) {
    int take = *v - floor;
    if (take <= 0 || over <= 0) return over;
    if (take > over) take = over;
    *v -= take;
    return over - take;
}

/* Fit sides a and b (0 when unused) plus their handles into avail, keeping
   cmin for the center while possible. b gives way first, then a; below the
   minimums the center goes first, then the sides down to zero. */
static void fit(int avail, int cmin, bool ua, bool ub, int* a, int* b, int mina, int minb) {
    int h = (ua ? DOCK_HANDLE : 0) + (ub ? DOCK_HANDLE : 0);
    if (!ua) *a = 0, mina = 0;
    else if (*a < mina) *a = mina;
    if (!ub) *b = 0, minb = 0;
    else if (*b < minb) *b = minb;
    int over = *a + *b + h + cmin - avail;
    over = shrink(b, minb, over);
    shrink(a, mina, over);
    over = *a + *b + h - avail;
    over = shrink(b, 0, over);
    shrink(a, 0, over);
}

void dock_compute(const DockIn* in, DockOut* out) {
    Rect A = in->area;
    int l = in->size[DOCK_LEFT], r = in->size[DOCK_RIGHT];
    int t = in->size[DOCK_TOP], b = in->size[DOCK_BOTTOM];
    bool ul = in->used[DOCK_LEFT], ur = in->used[DOCK_RIGHT];
    bool ut = in->used[DOCK_TOP], ub = in->used[DOCK_BOTTOM];
    fit(A.w, DOCK_CENTER_MIN_W, ul, ur, &l, &r, in->min[DOCK_LEFT], in->min[DOCK_RIGHT]);
    fit(A.h, DOCK_CENTER_MIN_H, ut, ub, &t, &b, in->min[DOCK_TOP], in->min[DOCK_BOTTOM]);
    int cx = A.x + l + (ul ? DOCK_HANDLE : 0);
    int cr = A.x + A.w - r - (ur ? DOCK_HANDLE : 0);
    int cy = A.y + t + (ut ? DOCK_HANDLE : 0);
    int cb = A.y + A.h - b - (ub ? DOCK_HANDLE : 0);
    int cw = cr > cx ? cr - cx : 0, ch = cb > cy ? cb - cy : 0;
    out->side[DOCK_LEFT] = (Rect){A.x, A.y, l, A.h};
    out->side[DOCK_RIGHT] = (Rect){A.x + A.w - r, A.y, r, A.h};
    out->side[DOCK_TOP] = (Rect){cx, A.y, cw, t};
    out->side[DOCK_BOTTOM] = (Rect){cx, A.y + A.h - b, cw, b};
    out->center = (Rect){cx, cy, cw, ch};
}

int dock_tabs(const bool open[DOCK_PANELS], const int side_of[DOCK_PANELS], int side, int out[DOCK_PANELS])
{
    int n = 0;
    for (int p = 0; p < DOCK_PANELS; p++)
        if (open[p] && side_of[p] == side) out[n++] = p;
    return n;
}

int dock_zone_at(Rect a, int x, int y, Rect z[DOCK_SIDES])
{
    z[DOCK_LEFT]   = (Rect){a.x, a.y, DOCK_ZONE, a.h};
    z[DOCK_RIGHT]  = (Rect){a.x + a.w - DOCK_ZONE, a.y, DOCK_ZONE, a.h};
    z[DOCK_TOP]    = (Rect){a.x + DOCK_ZONE, a.y, a.w - 2 * DOCK_ZONE, DOCK_ZONE};
    z[DOCK_BOTTOM] = (Rect){a.x + DOCK_ZONE, a.y + a.h - DOCK_ZONE, a.w - 2 * DOCK_ZONE, DOCK_ZONE};
    for (int s = 0; s < DOCK_SIDES; s++)
        if (x >= z[s].x && x < z[s].x + z[s].w && y >= z[s].y && y < z[s].y + z[s].h) return s;
    return -1;
}
