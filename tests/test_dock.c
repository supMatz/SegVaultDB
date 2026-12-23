#include "harness.h"
#include "src/widgets/dock.h"

static DockIn base(void)
{
    DockIn in = {0};
    in.area = (Rect){0, 37, 1200, 723};
    in.size[DOCK_LEFT] = 264;
    in.size[DOCK_RIGHT] = 400;
    in.size[DOCK_TOP] = 200;
    in.size[DOCK_BOTTOM] = 200;
    in.min[DOCK_LEFT] = in.min[DOCK_RIGHT] = 170;
    in.min[DOCK_TOP] = in.min[DOCK_BOTTOM] = 120;
    in.used[DOCK_LEFT] = in.used[DOCK_RIGHT] = true;
    return in;
}

static bool eq(Rect a, int x, int y, int w, int h)
{
    return a.x == x && a.y == y && a.w == w && a.h == h;
}

static bool overlap(Rect a, Rect b)
{
    if (a.w <= 0 || a.h <= 0 || b.w <= 0 || b.h <= 0) return false;
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

static bool inside(Rect r, Rect area)
{
    return r.x >= area.x && r.y >= area.y && r.x + r.w <= area.x + area.w &&
           r.y + r.h <= area.y + area.h;
}

static void test_defaults(void)
{
    DockIn in = base();
    DockOut o;
    dock_compute(&in, &o);
    CHECK(eq(o.side[DOCK_LEFT], 0, 37, 264, 723), "left");
    CHECK(eq(o.side[DOCK_RIGHT], 800, 37, 400, 723), "right");
    CHECK(eq(o.center, 268, 37, 528, 723), "center %d %d %d %d", o.center.x, o.center.y,
          o.center.w, o.center.h);
    CHECK(o.side[DOCK_TOP].w == 0 || o.side[DOCK_TOP].h == 0, "top unused");
}

static void test_closed_panel_frees_side(void)
{
    DockIn in = base();
    in.used[DOCK_RIGHT] = false;
    DockOut o;
    dock_compute(&in, &o);
    CHECK(o.center.x + o.center.w == 1200, "center reaches right edge");
    CHECK(o.side[DOCK_RIGHT].w == 0, "right empty");
}

static void test_top_bottom_span_center(void)
{
    DockIn in = base();
    in.used[DOCK_RIGHT] = false;
    in.used[DOCK_BOTTOM] = true;
    DockOut o;
    dock_compute(&in, &o);
    Rect b = o.side[DOCK_BOTTOM];
    CHECK(b.x == o.center.x && b.w == o.center.w, "bottom spans center");
    CHECK(b.y + b.h == 37 + 723, "bottom at area bottom");
    CHECK(b.h == 200, "bottom height %d", b.h);
    CHECK(o.side[DOCK_LEFT].h == 723, "left full height");
    CHECK(!overlap(b, o.center), "bottom/center apart");
}

static void test_narrow_window(void)
{
    DockIn in = base();
    in.area.w = 820;
    in.size[DOCK_LEFT] = 600;
    in.size[DOCK_RIGHT] = 600;
    in.min[DOCK_RIGHT] = 280;
    DockOut o;
    dock_compute(&in, &o);
    Rect l = o.side[DOCK_LEFT], r = o.side[DOCK_RIGHT];
    CHECK(!overlap(l, r) && !overlap(l, o.center) && !overlap(r, o.center), "no overlap");
    CHECK(inside(l, in.area) && inside(r, in.area) && inside(o.center, in.area), "inside");
    CHECK(o.center.w >= 0, "center w");
    CHECK(l.w >= 170 && r.w >= 280, "mins %d %d", l.w, r.w);
}

static void test_huge_sizes_clamped(void)
{
    DockIn in = base();
    in.size[DOCK_LEFT] = 100000;
    DockOut o;
    dock_compute(&in, &o);
    CHECK(o.center.w >= DOCK_CENTER_MIN_W, "center %d", o.center.w);
    CHECK(inside(o.side[DOCK_LEFT], in.area), "left inside");
    in.used[DOCK_BOTTOM] = true;
    in.size[DOCK_BOTTOM] = 100000;
    dock_compute(&in, &o);
    CHECK(o.center.h >= DOCK_CENTER_MIN_H, "center h %d", o.center.h);
}

static void test_tabs_order(void)
{
    bool open[DOCK_PANELS] = { true, true };
    int side_of[DOCK_PANELS] = { DOCK_LEFT, DOCK_LEFT };
    int out[DOCK_PANELS];
    CHECK(dock_tabs(open, side_of, DOCK_LEFT, out) == 2, "both left");
    CHECK(out[0] == DOCK_PANEL_EXPLORER && out[1] == DOCK_PANEL_CHAT, "order");
    open[DOCK_PANEL_CHAT] = false;
    CHECK(dock_tabs(open, side_of, DOCK_LEFT, out) == 1, "chat closed");
    CHECK(out[0] == DOCK_PANEL_EXPLORER, "explorer stays");
    open[DOCK_PANEL_CHAT] = true;
    side_of[DOCK_PANEL_CHAT] = DOCK_RIGHT;
    CHECK(dock_tabs(open, side_of, DOCK_LEFT, out) == 1, "left 1");
    CHECK(dock_tabs(open, side_of, DOCK_RIGHT, out) == 1 && out[0] == DOCK_PANEL_CHAT, "right 1");
    CHECK(dock_tabs(open, side_of, DOCK_TOP, out) == 0, "top 0");
}

static void test_zones(void)
{
    Rect a = {0, 37, 1200, 723}, z[DOCK_SIDES];
    CHECK(dock_zone_at(a, 10, 400, z) == DOCK_LEFT, "left");
    CHECK(dock_zone_at(a, 1190, 400, z) == DOCK_RIGHT, "right");
    CHECK(dock_zone_at(a, 600, 45, z) == DOCK_TOP, "top");
    CHECK(dock_zone_at(a, 600, 755, z) == DOCK_BOTTOM, "bottom");
    CHECK(dock_zone_at(a, 600, 400, z) == -1, "center");
    CHECK(dock_zone_at(a, 600, 10, z) == -1, "above the area");
    CHECK(dock_zone_at(a, 5, 40, z) == DOCK_LEFT && dock_zone_at(a, 1195, 757, z) == DOCK_RIGHT, "corners");
    for (int i = 0; i < DOCK_SIDES; i++) {
        CHECK(inside(z[i], a), "zone %d inside", i);
        for (int j = i + 1; j < DOCK_SIDES; j++) CHECK(!overlap(z[i], z[j]), "zones %d %d apart", i, j);
    }
}

int main(void)
{
    test_defaults();
    test_closed_panel_frees_side();
    test_top_bottom_span_center();
    test_narrow_window();
    test_huge_sizes_clamped();
    test_tabs_order();
    test_zones();
    return test_summary("dock");
}
