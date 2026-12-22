#ifndef SEGVAULT_DOCK_H
#define SEGVAULT_DOCK_H

#include <stdbool.h>

#include "../platform/platform.h"

/* Pure layout of the panel sides around the central area. */
typedef enum { DOCK_LEFT, DOCK_RIGHT, DOCK_TOP, DOCK_BOTTOM, DOCK_SIDES } DockSide;

#define DOCK_CENTER_MIN_W 420
#define DOCK_CENTER_MIN_H 160
#define DOCK_HANDLE 4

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

#endif
