#ifndef SEGVAULT_DOCK_H
#define SEGVAULT_DOCK_H

#include <stdbool.h>

#include "../platform/platform.h"

/* Pure layout of the panel sides around the central area. */
typedef enum { DOCK_LEFT, DOCK_RIGHT, DOCK_TOP, DOCK_BOTTOM, DOCK_SIDES } DockSide;

#define DOCK_CENTER_MIN_W 420
#define DOCK_CENTER_MIN_H 160
#define DOCK_HANDLE 4
#define DOCK_TAB_H 28
#define DOCK_DRAG_THRESHOLD 6
#define DOCK_ZONE 64

enum { DOCK_PANEL_EXPLORER, DOCK_PANEL_CHAT, DOCK_PANELS };

typedef struct {
    Rect area;
    int size[DOCK_SIDES];
    int min[DOCK_SIDES];
    bool used[DOCK_SIDES];
} DockIn;

typedef struct {
    Rect side[DOCK_SIDES];
    Rect center;
} DockOut;

/* Unused sides get a zero-size rect at their edge. A used side is followed
   by a DOCK_HANDLE-wide resize handle toward the center. */
void dock_compute(const DockIn* in, DockOut* out);

/* Open panels on that side, in the fixed order Explorer, Assistant; returns how many. */
int dock_tabs(const bool open[DOCK_PANELS], const int side_of[DOCK_PANELS], int side, int out[DOCK_PANELS]);

/* Drop zones along the edges of area (corners belong to left/right); returns
   the side under the point, or -1. */
int dock_zone_at(Rect area, int x, int y, Rect zone_out[DOCK_SIDES]);

#endif
