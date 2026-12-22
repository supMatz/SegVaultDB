// Prove del router ER (src/widgets/er_route.c), incluse da test_schema_view.c.
#include "../src/widgets/er_route.h"

static int path_ok(float (*p)[2], int n) {   // ortogonale, primo e ultimo tratto orizzontali
    if (n < 2) return 0;
    for (int s = 0; s + 1 < n; s++)
        if (fabsf(p[s][0] - p[s + 1][0]) > 0.01f && fabsf(p[s][1] - p[s + 1][1]) > 0.01f) return 0;
    return fabsf(p[0][1] - p[1][1]) < 0.01f && fabsf(p[n - 1][1] - p[n - 2][1]) < 0.01f;
}

static int path_hits(float (*p)[2], int n, const ErBox* b) {   // un tratto entra nell'interno del riquadro?
    for (int s = 0; s + 1 < n; s++) {
        float x0 = fminf(p[s][0], p[s + 1][0]), x1 = fmaxf(p[s][0], p[s + 1][0]);
        float y0 = fminf(p[s][1], p[s + 1][1]), y1 = fmaxf(p[s][1], p[s + 1][1]);
        if (x1 > b->x0 + 0.1f && x0 < b->x1 - 0.1f && y1 > b->y0 + 0.1f && y0 < b->y1 - 0.1f) return 1;
    }
    return 0;
}

static void check_er_route(void) {
    float p[ER_ROUTE_MAX][2];
    ErPort a = { 100, 100, 1 }, b = { 400, 100, -1 };
    int n = er_route(NULL, 0, NULL, 0, &a, 1, &b, 1, 20, p, ER_ROUTE_MAX);
    CHECK(n == 2 && path_ok(p, n), "router: two facing ports on one line give a straight line (n=%d)", n);
    ErBox wall = { 200, 40, 300, 160 };
    n = er_route(&wall, 1, NULL, 0, &a, 1, &b, 1, 20, p, ER_ROUTE_MAX);
    CHECK(n >= 4 && path_ok(p, n) && !path_hits(p, n, &wall), "router: goes around a block in the way (n=%d)", n);
    ErSeg busy = { 120, 100, 380, 100 };     // un'altra linea sulla stessa retta: va presa una corsia accanto
    n = er_route(NULL, 0, &busy, 1, &a, 1, &b, 1, 20, p, ER_ROUTE_MAX);
    int along = 0;
    for (int s = 0; s + 1 < n; s++)
        if (fabsf(p[s][1] - 100) < 1 && fabsf(p[s + 1][1] - 100) < 1 && fabsf(p[s][0] - p[s + 1][0]) > 40) along = 1;
    CHECK(n >= 4 && path_ok(p, n) && !along, "router: does not run on top of another line (n=%d)", n);
    ErSeg vert = { 250, 0, 250, 300 };       // una verticale da tagliare per forza: un solo incrocio, niente giri
    n = er_route(NULL, 0, &vert, 1, &a, 1, &b, 1, 20, p, ER_ROUTE_MAX);
    CHECK(n == 2, "router: crossing a line that cannot be avoided keeps the straight path (n=%d)", n);
    ErBox lid = { 370, 60, 460, 140 };       // la fine del tratto d'uscita è dentro un altro blocco
    n = er_route(&lid, 1, NULL, 0, &a, 1, &b, 1, 20, p, ER_ROUTE_MAX);
    CHECK(n == 0, "router: no route when the target exit is covered (n=%d)", n);
    ErPort two[2] = { { 400, 100, -1 }, { 500, 100, 1 } };   // due porte d'arrivo: si prende quella libera
    n = er_route(&lid, 1, NULL, 0, &a, 1, two, 2, 20, p, ER_ROUTE_MAX);
    CHECK(n >= 4 && path_ok(p, n) && fabsf(p[n - 1][0] - 500) < 0.01f && !path_hits(p, n, &lid),
          "router: picks the free target port (n=%d)", n);
    ErPort back = { 50, 300, -1 };           // la porta esce a sinistra ma il bersaglio è a destra: giro a U
    n = er_route(&wall, 1, NULL, 0, &back, 1, &b, 1, 20, p, ER_ROUTE_MAX);
    CHECK(n >= 4 && path_ok(p, n) && p[1][0] < 50 && !path_hits(p, n, &wall), "router: leaves a port the way it faces (n=%d)", n);
}
