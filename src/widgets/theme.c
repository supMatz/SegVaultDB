/*
SCOPO: primitive grafiche condivise: testo troncato, box arrotondati,
       poligoni antialiasing e icone vettoriali disegnate a mano.
*/

#include "theme.h"
#include "../platform/app_icon.h"   // tools/app_icon.sh
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// altezza di un "disco" nelle icone a pila (database, logo)
#define SV_ICON_DISC_H(s) (((int)((s) * 0.26f)) < 3 ? 3 : (int)((s) * 0.26f))

Color ui_alpha(Color c, uint8_t a) { c.a = a; return c; }

Color ui_mix(Color a, Color b, float t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    Color r;
    r.r = (uint8_t)(a.r + (b.r - a.r) * t);
    r.g = (uint8_t)(a.g + (b.g - a.g) * t);
    r.b = (uint8_t)(a.b + (b.b - a.b) * t);
    r.a = (uint8_t)(a.a + (b.a - a.a) * t);
    return r;
}

int ui_text_y(PlatformWindow* win, Rect r, int size, FontStyle style) {
    int th = platform_text_height(win, size, style);
    return r.y + (r.h - th) / 2;
}

int ui_text_clipped(PlatformWindow* win, const char* text, int x, int y, int max_w,
                    Color c, int size, FontStyle style) {
    if (!text || !text[0] || max_w <= 0) return 0;
    int len  = (int)strlen(text);
    int full = platform_measure_text_ex(win, text, len, size, style);
    if (full <= max_w)
        return platform_draw_text_ex(win, text, len, (Point){x, y}, c, size, style);

    static const char* ELL = "\xe2\x80\xa6"; // "…"
    int ell_w = platform_measure_text_ex(win, ELL, 3, size, style);
    int avail = max_w - ell_w;
    if (avail <= 0) return 0;

    // ricerca binaria del prefisso più lungo che entra (allineato ai caratteri UTF-8)
    int lo = 0, hi = len;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        while (mid > 0 && mid < len && ((unsigned char)text[mid] & 0xC0) == 0x80) mid--;
        if (mid <= lo) { hi = lo; break; }
        if (platform_measure_text_ex(win, text, mid, size, style) <= avail) lo = mid;
        else hi = mid - 1;
    }
    while (lo > 0 && lo < len && ((unsigned char)text[lo] & 0xC0) == 0x80) lo--;
    // niente spazi prima dei puntini
    while (lo > 0 && text[lo - 1] == ' ') lo--;

    int w = platform_draw_text_ex(win, text, lo, (Point){x, y}, c, size, style);
    w += platform_draw_text_ex(win, ELL, 3, (Point){x + w, y}, c, size, style);
    return w;
}

// testo su più righe nella larghezza w (a capo sulle parole); ritorna l'altezza usata
int ui_text_wrap(PlatformWindow* win, const char* t, int x, int y, int w, Color c, int size) {
    int lh = platform_text_height(win, size, FONT_UI) + 3, used = 0;
    while (*t) {
        int n = 0, last_space = -1;
        while (t[n] && t[n] != '\n') {
            if (t[n] == ' ') last_space = n;
            if (platform_measure_text_ex(win, t, n + 1, size, FONT_UI) > w && n > 0) {
                if (last_space > 0) n = last_space;
                else while (n > 1 && (t[n] & 0xc0) == 0x80) n--;   // parola più larga della riga: si spezza, senza tagliare un carattere UTF-8
                break;
            }
            n++;
        }
        if (c.a) platform_draw_text_ex(win, t, n, (Point){x, y + used}, c, size, FONT_UI);   // a 0: solo misura
        used += lh;
        t += n;
        while (*t == ' ' || *t == '\n') t++;
    }
    return used;
}

void ui_round_box(PlatformWindow* win, Rect r, Color fill, Color border, int radius) {
    platform_fill_rect_rounded(win, r, border, radius);
    platform_fill_rect_rounded(win, (Rect){r.x + 1, r.y + 1, r.w - 2, r.h - 2}, fill,
                               radius > 1 ? radius - 1 : 0);
}

// -- poligoni antialiasing (4x4 sotto-campioni per pixel) --
// Scanline: per ogni sotto-riga si calcolano le intersezioni con i lati (regola pari/dispari, stessi
// punti di campionamento di un test punto-nel-poligono su ogni sotto-campione) e la copertura dei
// pixel si accumula come eventi (colonna, delta). Il costo dipende dal numero di lati e di righe,
// non dall'area del rettangolo che contiene il poligono: una linea diagonale lunga 1000 px costava
// ~13M test punto-nel-poligono, ora poche migliaia di operazioni.

typedef struct { int x, d; } PolyEv;

static int poly_ev_cmp(const void* a, const void* b) {
    const PolyEv *p = a, *q = b;
    return (p->x > q->x) - (p->x < q->x);
}

static int float_cmp(const void* a, const void* b) {
    float p = *(const float*)a, q = *(const float*)b;
    return (p > q) - (p < q);
}

void ui_fill_polygon(PlatformWindow* win, const float* xy, int n, Color c) {
    enum { MAXN = 64 };
    if (n < 3 || n > MAXN) return;
    float minx = xy[0], maxx = xy[0], miny = xy[1], maxy = xy[1];
    for (int i = 1; i < n; i++) {
        if (xy[i * 2]     < minx) minx = xy[i * 2];
        if (xy[i * 2]     > maxx) maxx = xy[i * 2];
        if (xy[i * 2 + 1] < miny) miny = xy[i * 2 + 1];
        if (xy[i * 2 + 1] > maxy) maxy = xy[i * 2 + 1];
    }
    if (!(minx == minx) || !(maxx == maxx) || !(miny == miny) || !(maxy == maxy)) return;   // NaN
    // coordinate assurde (zoom estremo): niente da disegnare in modo sensato
    if (minx < -1e6f || maxx > 1e6f || miny < -1e6f || maxy > 1e6f) return;
    // se il backend sa disegnarlo da sé è una sola operazione (XRender usa coordinate a 16 bit)
    if (minx > -15000 && maxx < 15000 && miny > -15000 && maxy < 15000 && platform_fill_polygon(win, xy, n, c)) return;
    int x0 = (int)floorf(minx), x1 = (int)ceilf(maxx);
    int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy);

    float xs[MAXN];
    PolyEv ev[4 * MAXN * 2];
    for (int py = y0; py < y1; py++) {
        int ne = 0;
        for (int sy = 0; sy < 4; sy++) {
            float y = py + (sy + 0.5f) / 4.0f;
            int m = 0;
            for (int i = 0, j = n - 1; i < n; j = i++) {
                float xi = xy[i * 2], yi = xy[i * 2 + 1];
                float xj = xy[j * 2], yj = xy[j * 2 + 1];
                if ((yi > y) != (yj > y)) xs[m++] = (xj - xi) * (y - yi) / (yj - yi) + xi;
            }
            if (m < 2) continue;
            qsort(xs, (size_t)m, sizeof(float), float_cmp);
            // sotto-campione g (centro in (g + 0.5) / 4) dentro se xs[k] <= centro < xs[k+1], k pari
            for (int k = 0; k + 1 < m; k += 2) {
                int glo = (int)ceilf(xs[k] * 4.0f - 0.5f);
                int ghi = (int)ceilf(xs[k + 1] * 4.0f - 0.5f) - 1;
                if (glo < x0 * 4) glo = x0 * 4;
                if (ghi > x1 * 4 - 1) ghi = x1 * 4 - 1;
                if (ghi < glo) continue;
                int plo = glo >> 2, phi = ghi >> 2;    // >> su negativi: floor (complemento a due)
                if (plo == phi) {
                    ev[ne++] = (PolyEv){plo, ghi - glo + 1};
                    ev[ne++] = (PolyEv){plo + 1, -(ghi - glo + 1)};
                } else {
                    int a = 4 - (glo & 3), b = (ghi & 3) + 1;
                    ev[ne++] = (PolyEv){plo, a};
                    ev[ne++] = (PolyEv){plo + 1, 4 - a};   // da plo+1 a phi-1 pieni (4)
                    ev[ne++] = (PolyEv){phi, b - 4};
                    ev[ne++] = (PolyEv){phi + 1, -b};
                }
            }
        }
        if (!ne) continue;
        qsort(ev, (size_t)ne, sizeof(PolyEv), poly_ev_cmp);
        int cov = 0, run_x = 0, run_cov = 0;
        for (int e = 0; e < ne;) {
            int x = ev[e].x;
            while (e < ne && ev[e].x == x) cov += ev[e++].d;
            // da x in poi copertura cov; i tratti pieni consecutivi diventano un solo rettangolo
            if (cov != run_cov) {
                if (run_cov > 0 && x > run_x) {
                    Color pc = c;
                    if (run_cov < 16) pc.a = (uint8_t)(c.a * run_cov / 16);
                    if (run_cov >= 16 || pc.a) platform_fill_rect(win, (Rect){run_x, py, x - run_x, 1}, pc);
                }
                run_x = x;
                run_cov = cov;
            }
        }
    }
}

// lungo un asse: al più tre tratti (bordo parziale, interno pieno, bordo parziale) con la loro copertura
static int aa_span(float a, float b, int* pos, int* len, float* cov) {
    int n = 0;
    int fa = (int)floorf(a), fb = (int)floorf(b);
    if (fa == fb) {                                  // tutto dentro un pixel
        pos[0] = fa; len[0] = 1; cov[0] = b - a;
        return 1;
    }
    int ia = (int)ceilf(a), ib = fb;                 // [ia, ib) pixel pieni
    if ((float)ia > a) { pos[n] = fa; len[n] = 1; cov[n] = (float)ia - a; n++; }
    if (ib > ia)       { pos[n] = ia; len[n] = ib - ia; cov[n] = 1.0f; n++; }
    if (b > (float)ib) { pos[n] = ib; len[n] = 1; cov[n] = b - (float)ib; n++; }
    return n;
}

// rettangolo con bordi sfumati: al più 9 riempimenti, qualunque sia la sua grandezza
static void aa_rect(PlatformWindow* win, float x0, float y0, float x1, float y1, Color c) {
    if (!(x0 == x0) || !(y0 == y0) || !(x1 == x1) || !(y1 == y1)) return;   // NaN
    if (x0 < -1e6f || x1 > 1e6f || y0 < -1e6f || y1 > 1e6f) return;
    if (x1 - x0 <= 0.0f || y1 - y0 <= 0.0f) return;
    int xp[3], xl[3], yp[3], yl[3];
    float xc[3], yc[3];
    int nx = aa_span(x0, x1, xp, xl, xc), ny = aa_span(y0, y1, yp, yl, yc);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++) {
            float k = xc[i] * yc[j];
            Color pc = c;
            if (k < 0.999f) {
                pc.a = (uint8_t)(c.a * k + 0.5f);
                if (!pc.a) continue;
            }
            platform_fill_rect(win, (Rect){xp[i], yp[j], xl[i], yl[j]}, pc);
        }
}

void ui_line(PlatformWindow* win, float x0, float y0, float x1, float y1, float thickness, Color c) {
    float dx = x1 - x0, dy = y1 - y0;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.001f) return;
    float h  = thickness / 2.0f;
    // orizzontale o verticale: un rettangolo, non la rasterizzazione riga per riga
    if (fabsf(dy) < 1e-3f) {
        aa_rect(win, fminf(x0, x1) - h * 0.5f, y0 - h, fmaxf(x0, x1) + h * 0.5f, y0 + h, c);
        return;
    }
    if (fabsf(dx) < 1e-3f) {
        aa_rect(win, x0 - h, fminf(y0, y1) - h * 0.5f, x0 + h, fmaxf(y0, y1) + h * 0.5f, c);
        return;
    }
    float nx = -dy / len * h, ny = dx / len * h;
    // estende leggermente gli estremi per giunzioni pulite
    float ex = dx / len * h * 0.5f, ey = dy / len * h * 0.5f;
    float q[8] = {
        x0 + nx - ex, y0 + ny - ey,
        x1 + nx + ex, y1 + ny + ey,
        x1 - nx + ex, y1 - ny + ey,
        x0 - nx - ex, y0 - ny - ey,
    };
    ui_fill_polygon(win, q, 4, c);
}

void ui_circle(PlatformWindow* win, int cx, int cy, int radius, Color c) {
    platform_fill_rect_rounded(win, (Rect){cx - radius, cy - radius, radius * 2, radius * 2}, c, radius);
}

static void polyline(PlatformWindow* win, const float* pts, int n, float t, Color c) {
    for (int i = 0; i + 1 < n; i++)
        ui_line(win, pts[i * 2], pts[i * 2 + 1], pts[i * 2 + 2], pts[i * 2 + 3], t, c);
}

static void arc(PlatformWindow* win, float cx, float cy, float r, float a0, float a1, float t, Color c) {
    enum { SEG = 14 };
    float pts[(SEG + 1) * 2];
    for (int i = 0; i <= SEG; i++) {
        float a = a0 + (a1 - a0) * i / SEG;
        pts[i * 2]     = cx + r * cosf(a);
        pts[i * 2 + 1] = cy + r * sinf(a);
    }
    polyline(win, pts, SEG + 1, t, c);
}

// -- icone --

void ui_icon_chevron(PlatformWindow* win, int cx, int cy, int s, ChevronDir dir, Color c) {
    float a = s * 0.22f, b = s * 0.40f;
    float p[6];
    switch (dir) {
        case CHEVRON_RIGHT: { float q[6] = {cx - a, cy - b, cx + a, cy, cx - a, cy + b}; memcpy(p, q, sizeof p); break; }
        case CHEVRON_LEFT:  { float q[6] = {cx + a, cy - b, cx - a, cy, cx + a, cy + b}; memcpy(p, q, sizeof p); break; }
        case CHEVRON_DOWN:  { float q[6] = {cx - b, cy - a, cx, cy + a, cx + b, cy - a}; memcpy(p, q, sizeof p); break; }
        default:            { float q[6] = {cx - b, cy + a, cx, cy - a, cx + b, cy + a}; memcpy(p, q, sizeof p); break; }
    }
    polyline(win, p, 3, 1.6f, c);
}

void ui_icon_play(PlatformWindow* win, int cx, int cy, int s, Color c) {
    float tri[6] = {
        cx - s * 0.30f, cy - s * 0.40f,
        cx + s * 0.40f, cy,
        cx - s * 0.30f, cy + s * 0.40f,
    };
    ui_fill_polygon(win, tri, 3, c);
}

// Fumetto pieno con la coda in basso a sinistra: niente glifi, il font potrebbe non averli.
void ui_icon_chat(PlatformWindow* win, int cx, int cy, int s, Color c) {
    int h = s * 3 / 4;
    Rect b = {cx - s / 2, cy - h / 2 - s / 10, s, h};
    ui_round_box(win, b, c, c, h / 3);
    float y0 = (float)(b.y + b.h - 1);
    float tail[6] = {cx - s * 0.30f, y0, cx - s * 0.02f, y0, cx - s * 0.34f, y0 + s * 0.26f};
    ui_fill_polygon(win, tail, 3, c);
}

void ui_icon_check(PlatformWindow* win, int cx, int cy, int s, Color c) {
    float p[6] = {
        cx - s * 0.36f, cy + s * 0.02f,
        cx - s * 0.10f, cy + s * 0.28f,
        cx + s * 0.38f, cy - s * 0.28f,
    };
    polyline(win, p, 3, 2.0f, c);
}

void ui_icon_cross(PlatformWindow* win, int cx, int cy, int s, Color c) {
    float d = s * 0.30f;
    ui_line(win, cx - d, cy - d, cx + d, cy + d, 1.8f, c);
    ui_line(win, cx + d, cy - d, cx - d, cy + d, 1.8f, c);
}

void ui_icon_undo(PlatformWindow* win, int cx, int cy, int s, Color c) {
    float r = s * 0.32f;
    float ox = cx + s * 0.04f, oy = cy + s * 0.04f;
    arc(win, ox, oy, r, (float)M_PI, (float)(2.5 * M_PI), 1.8f, c);
    // punta di freccia sull'estremo sinistro, verso il basso
    float hx = ox - r, hy = oy;
    float tri[6] = {
        hx - s * 0.20f, hy - s * 0.04f,
        hx + s * 0.20f, hy - s * 0.04f,
        hx,             hy + s * 0.22f,
    };
    ui_fill_polygon(win, tri, 3, c);
}

void ui_icon_refresh(PlatformWindow* win, int cx, int cy, int s, Color c) {
    float r = s * 0.33f;
    arc(win, cx, cy, r, (float)(-0.35 * M_PI), (float)(1.35 * M_PI), 1.7f, c);
    float a  = (float)(-0.35 * M_PI);
    float hx = cx + r * cosf(a), hy = cy + r * sinf(a);
    float tri[6] = {
        hx - s * 0.04f, hy - s * 0.24f,
        hx + s * 0.22f, hy + s * 0.04f,
        hx - s * 0.16f, hy + s * 0.12f,
    };
    ui_fill_polygon(win, tri, 3, c);
}

void ui_icon_trash(PlatformWindow* win, int cx, int cy, int s, Color c) {
    float w = s * 0.30f, top = cy - s * 0.22f, bot = cy + s * 0.38f;
    ui_line(win, cx - s * 0.40f, top, cx + s * 0.40f, top, 1.6f, c);
    ui_line(win, cx - s * 0.12f, top - s * 0.12f, cx + s * 0.12f, top - s * 0.12f, 1.6f, c);
    float body[8] = { cx - w, top + 1, cx + w, top + 1, cx + w * 0.8f, bot, cx - w * 0.8f, bot };
    polyline(win, body, 4, 1.5f, c);
    ui_line(win, cx - w * 0.8f, bot, cx + w * 0.8f, bot, 1.5f, c);
}

void ui_icon_database(PlatformWindow* win, int cx, int cy, int s, Color c) {
    int w  = (int)(s * 0.80f);
    int dh = SV_ICON_DISC_H(s);
    int x  = cx - w / 2;
    int y  = cy - (dh * 3 + 2) / 2;
    for (int i = 0; i < 3; i++) {
        Color dc = (i == 0) ? c : ui_alpha(c, (uint8_t)(c.a * (i == 1 ? 0.75f : 0.55f)));
        platform_fill_rect_rounded(win, (Rect){x, y + i * (dh + 1), w, dh}, dc, dh / 2);
    }
}

void ui_icon_table(PlatformWindow* win, int cx, int cy, int s, Color c) {
    int w = (int)(s * 0.86f), h = (int)(s * 0.72f);
    int x = cx - w / 2, y = cy - h / 2;
    platform_fill_rect_rounded(win, (Rect){x, y, w, 4}, c, 1);          // header
    platform_fill_rect(win, (Rect){x, y + 2, 1, h - 2}, c);             // bordo sx
    platform_fill_rect(win, (Rect){x + w - 1, y + 2, 1, h - 2}, c);     // bordo dx
    platform_fill_rect(win, (Rect){x, y + h - 1, w, 1}, c);             // bordo basso
    platform_fill_rect(win, (Rect){x, y + 4 + (h - 5) / 2, w, 1}, ui_alpha(c, 160));
    platform_fill_rect(win, (Rect){x + w / 2, y + 4, 1, h - 5}, ui_alpha(c, 160));
}

void ui_icon_column(PlatformWindow* win, int cx, int cy, int s, Color c) {
    int w = (int)(s * 0.36f), h = (int)(s * 0.70f);
    platform_fill_rect_rounded(win, (Rect){cx - w / 2, cy - h / 2, w, h}, ui_alpha(c, 70), 2);
    platform_fill_rect_rounded(win, (Rect){cx - w / 2, cy - h / 2, w, 3}, c, 1);
}

void ui_icon_key(PlatformWindow* win, int cx, int cy, int s, Color c) {
    float r = s * 0.22f;
    float kx = cx - s * 0.18f;
    arc(win, kx, (float)cy, r, 0, (float)(2 * M_PI), 1.6f, c);
    ui_line(win, kx + r, (float)cy, cx + s * 0.42f, (float)cy, 1.6f, c);
    ui_line(win, cx + s * 0.30f, (float)cy, cx + s * 0.30f, cy + s * 0.20f, 1.6f, c);
}

static float hue_of(float r, float g, float b, float* sat, float* val) {
    float mx = fmaxf(r, fmaxf(g, b)), mn = fminf(r, fminf(g, b)), d = mx - mn, h = 0;
    *val = mx;
    *sat = mx > 0 ? d / mx : 0;
    if (d > 0) {
        if (mx == r)      h = fmodf((g - b) / d, 6.0f);
        else if (mx == g) h = (b - r) / d + 2;
        else              h = (r - g) / d + 4;
        h *= 60;
        if (h < 0) h += 360;
    }
    return h;
}

#define LOGO_HUE 199.0f   // tonalità del cilindro di segvaultDB-icon.png (il blu del tema Sky)

// il logo nel colore dell'accento: ruota la tonalità dei pixel colorati, lascia com'è l'argento
void theme_tint_logo(const uint32_t* src, uint32_t* dst, int n, Color accent) {
    float s0, v0, shift = hue_of(accent.r, accent.g, accent.b, &s0, &v0) - LOGO_HUE;
    for (int i = 0; i < n; i++) {
        uint32_t p = src[i];
        float r = (p >> 16 & 255) / 255.0f, g = (p >> 8 & 255) / 255.0f, b = (p & 255) / 255.0f, sat, val;
        float h = hue_of(r, g, b, &sat, &val);
        if (sat < 0.15f || s0 < 0.15f || fabsf(shift) < 3) { dst[i] = p; continue; }   // 3°: il blu di Sky resta quello del PNG
        h = fmodf(h + shift + 720, 360) / 60;
        float c = val * sat, x = c * (1 - fabsf(fmodf(h, 2) - 1)), m = val - c, rr, gg, bb;
        switch ((int)h % 6) {
            case 0:  rr = c; gg = x; bb = 0; break;
            case 1:  rr = x; gg = c; bb = 0; break;
            case 2:  rr = 0; gg = c; bb = x; break;
            case 3:  rr = 0; gg = x; bb = c; break;
            case 4:  rr = x; gg = 0; bb = c; break;
            default: rr = c; gg = 0; bb = x; break;
        }
        dst[i] = (p & 0xff000000u) | (uint32_t)lroundf((rr + m) * 255) << 16 |
                 (uint32_t)lroundf((gg + m) * 255) << 8 | (uint32_t)lroundf((bb + m) * 255);
    }
}

// il logo di SegVault (assets/images/segvaultDB-icon.png): la misura di APP_ICON più piccola
// che copre i pixel fisici, scalata in un quadrato s x s e tinta con l'accento del tema
void ui_icon_logo(PlatformWindow* win, int cx, int cy, int s) {
    int need = (int)(s * platform_ui_scale(win) + 0.5f);
    const unsigned int* best = APP_ICON;
    for (const unsigned int* p = APP_ICON; p < APP_ICON + APP_ICON_N; p += 2 + p[0] * p[1]) {
        best = p;
        if ((int)p[0] >= need) break;
    }
    static const unsigned int* c_src;          // una sola copia tinta, rifatta se cambiano misura o accento
    static Color c_acc;
    static uint32_t* c_px;
    Color a = TH_ACCENT;
    int n = (int)(best[0] * best[1]);
    if (c_src != best || memcmp(&c_acc, &a, sizeof a) != 0) {
        uint32_t* px = realloc(c_px, (size_t)n * sizeof *px);
        if (px) { c_px = px; theme_tint_logo(best + 2, px, n, a); c_src = best; c_acc = a; }
    }
    const uint32_t* pix = c_src == best && c_px ? c_px : best + 2;
    platform_draw_bitmap(win, (Rect){cx - s / 2, cy - s / 2, s, s}, pix, (int)best[0], (int)best[1]);
}

// ═════════════════════════════════════════════════════════════════
//  Temi
// ═════════════════════════════════════════════════════════════════

#define RGB(r, g, b) {r, g, b, 255}

static const Theme THEMES[] = {
    {
        .name = "Sky", .light = false,
        .bg = RGB(11, 15, 22),
        .surface = RGB(15, 20, 29),
        .surface_2 = RGB(19, 25, 36),
        .editor_bg = RGB(13, 18, 26),
        .elevated = RGB(28, 36, 50),
        .elevated_hover = RGB(37, 47, 65),
        .elevated_press = RGB(23, 30, 42),
        .border = RGB(30, 39, 54),
        .border_strong = RGB(43, 55, 76),
        .hover = RGB(24, 31, 44),
        .row_odd = RGB(14, 19, 27),
        .text = RGB(226, 234, 244),
        .text_muted = RGB(148, 163, 184),
        .text_dim = RGB(94, 108, 132),
        .text_faint = RGB(58, 70, 90),
        .cell_text = RGB(212, 222, 236),
        .cell_number = RGB(251, 191, 120),
        .accent = RGB(56, 189, 248),
        .accent_hover = RGB(125, 211, 252),
        .accent_press = RGB(14, 165, 233),
        .accent_soft = RGB(15, 52, 78),
        .accent_text = RGB(147, 219, 255),
        .on_accent = RGB(4, 24, 40),
        .success = RGB(52, 211, 153),
        .success_soft = RGB(14, 46, 38),
        .error = RGB(248, 113, 133),
        .error_soft = RGB(60, 22, 32),
        .error_text = RGB(255, 175, 188),
        .warning = RGB(251, 191, 36),
        .warning_soft = RGB(54, 40, 12),
        .info = RGB(96, 165, 250),
        .syn_keyword = RGB(103, 200, 255),
        .syn_type = RGB(94, 234, 212),
        .syn_func = RGB(165, 180, 252),
        .syn_string = RGB(163, 230, 123),
        .syn_number = RGB(251, 191, 120),
        .syn_comment = RGB(84, 98, 122),
        .syn_operator = RGB(125, 211, 252),
        .syn_punct = RGB(148, 163, 184),
        .syn_ident = RGB(222, 230, 240),
        .editor_line = RGB(18, 25, 37),
        .editor_select = RGB(22, 64, 96),
        .editor_match = RGB(40, 56, 78),
        .editor_occur = RGB(30, 44, 62),
        .editor_find = RGB(78, 62, 22),
        .editor_find_cur = RGB(150, 108, 30),
        .caret = RGB(125, 211, 252),
        .gutter_text = RGB(56, 68, 88),
        .gutter_active = RGB(170, 184, 205),
        .scroll_thumb = RGB(48, 60, 80),
        .scroll_thumb_hover = RGB(84, 100, 128),
        .icon_table = RGB(52, 211, 153),
        .icon_view = RGB(251, 191, 36),
        .icon_proc = RGB(165, 180, 252),
        .icon_column = RGB(110, 124, 150),
    },
    {
        .name = "Violet", .light = false,
        .bg = RGB(13, 15, 20),
        .surface = RGB(17, 20, 27),
        .surface_2 = RGB(21, 25, 34),
        .editor_bg = RGB(15, 17, 24),
        .elevated = RGB(30, 35, 48),
        .elevated_hover = RGB(39, 45, 61),
        .elevated_press = RGB(25, 29, 40),
        .border = RGB(33, 38, 52),
        .border_strong = RGB(46, 52, 72),
        .hover = RGB(26, 30, 42),
        .row_odd = RGB(16, 18, 25),
        .text = RGB(226, 230, 242),
        .text_muted = RGB(150, 159, 186),
        .text_dim = RGB(92, 100, 128),
        .text_faint = RGB(60, 67, 89),
        .cell_text = RGB(214, 219, 234),
        .cell_number = RGB(245, 200, 150),
        .accent = RGB(124, 106, 255),
        .accent_hover = RGB(143, 128, 255),
        .accent_press = RGB(99, 82, 224),
        .accent_soft = RGB(38, 33, 74),
        .accent_text = RGB(185, 175, 255),
        .on_accent = RGB(255, 255, 255),
        .success = RGB(61, 214, 140),
        .success_soft = RGB(18, 48, 38),
        .error = RGB(255, 92, 122),
        .error_soft = RGB(58, 22, 34),
        .error_text = RGB(255, 170, 185),
        .warning = RGB(255, 181, 71),
        .warning_soft = RGB(56, 40, 18),
        .info = RGB(76, 194, 255),
        .syn_keyword = RGB(199, 146, 255),
        .syn_type = RGB(92, 207, 230),
        .syn_func = RGB(130, 170, 255),
        .syn_string = RGB(171, 224, 125),
        .syn_number = RGB(255, 184, 108),
        .syn_comment = RGB(88, 98, 128),
        .syn_operator = RGB(137, 221, 255),
        .syn_punct = RGB(150, 159, 186),
        .syn_ident = RGB(222, 226, 240),
        .editor_line = RGB(21, 24, 35),
        .editor_select = RGB(48, 43, 98),
        .editor_match = RGB(52, 60, 84),
        .editor_occur = RGB(40, 46, 66),
        .editor_find = RGB(78, 62, 22),
        .editor_find_cur = RGB(150, 108, 30),
        .caret = RGB(176, 164, 255),
        .gutter_text = RGB(58, 65, 88),
        .gutter_active = RGB(170, 178, 205),
        .scroll_thumb = RGB(58, 64, 86),
        .scroll_thumb_hover = RGB(96, 104, 136),
        .icon_table = RGB(61, 214, 140),
        .icon_view = RGB(255, 181, 71),
        .icon_proc = RGB(199, 146, 255),
        .icon_column = RGB(110, 119, 150),
    },
    {
        .name = "Graphite", .light = false,
        .bg = RGB(18, 18, 19),
        .surface = RGB(22, 22, 24),
        .surface_2 = RGB(27, 27, 30),
        .editor_bg = RGB(20, 20, 22),
        .elevated = RGB(38, 38, 42),
        .elevated_hover = RGB(48, 48, 53),
        .elevated_press = RGB(31, 31, 35),
        .border = RGB(40, 40, 44),
        .border_strong = RGB(56, 56, 62),
        .hover = RGB(33, 33, 37),
        .row_odd = RGB(21, 21, 23),
        .text = RGB(232, 232, 235),
        .text_muted = RGB(165, 165, 172),
        .text_dim = RGB(110, 110, 118),
        .text_faint = RGB(70, 70, 76),
        .cell_text = RGB(220, 220, 225),
        .cell_number = RGB(250, 204, 140),
        .accent = RGB(245, 166, 35),
        .accent_hover = RGB(250, 190, 90),
        .accent_press = RGB(220, 140, 20),
        .accent_soft = RGB(60, 44, 16),
        .accent_text = RGB(252, 205, 130),
        .on_accent = RGB(30, 20, 4),
        .success = RGB(74, 222, 128),
        .success_soft = RGB(20, 46, 30),
        .error = RGB(248, 113, 113),
        .error_soft = RGB(60, 24, 24),
        .error_text = RGB(255, 180, 180),
        .warning = RGB(250, 204, 21),
        .warning_soft = RGB(56, 46, 10),
        .info = RGB(96, 165, 250),
        .syn_keyword = RGB(245, 166, 35),
        .syn_type = RGB(103, 232, 249),
        .syn_func = RGB(147, 197, 253),
        .syn_string = RGB(190, 227, 128),
        .syn_number = RGB(216, 180, 254),
        .syn_comment = RGB(100, 100, 108),
        .syn_operator = RGB(230, 230, 235),
        .syn_punct = RGB(160, 160, 168),
        .syn_ident = RGB(228, 228, 232),
        .editor_line = RGB(26, 26, 29),
        .editor_select = RGB(70, 55, 30),
        .editor_match = RGB(60, 60, 66),
        .editor_occur = RGB(46, 46, 52),
        .editor_find = RGB(30, 70, 90),
        .editor_find_cur = RGB(40, 110, 150),
        .caret = RGB(250, 190, 90),
        .gutter_text = RGB(72, 72, 78),
        .gutter_active = RGB(190, 190, 196),
        .scroll_thumb = RGB(60, 60, 66),
        .scroll_thumb_hover = RGB(100, 100, 108),
        .icon_table = RGB(74, 222, 128),
        .icon_view = RGB(245, 166, 35),
        .icon_proc = RGB(216, 180, 254),
        .icon_column = RGB(130, 130, 138),
    },
    {
        .name = "Forest", .light = false,
        .bg = RGB(12, 18, 16),
        .surface = RGB(16, 23, 20),
        .surface_2 = RGB(20, 29, 25),
        .editor_bg = RGB(14, 20, 18),
        .elevated = RGB(29, 40, 35),
        .elevated_hover = RGB(38, 52, 45),
        .elevated_press = RGB(24, 33, 29),
        .border = RGB(30, 42, 37),
        .border_strong = RGB(44, 60, 52),
        .hover = RGB(24, 34, 30),
        .row_odd = RGB(15, 21, 19),
        .text = RGB(225, 238, 230),
        .text_muted = RGB(152, 176, 163),
        .text_dim = RGB(96, 118, 106),
        .text_faint = RGB(58, 76, 66),
        .cell_text = RGB(212, 228, 219),
        .cell_number = RGB(250, 204, 140),
        .accent = RGB(52, 211, 153),
        .accent_hover = RGB(110, 231, 183),
        .accent_press = RGB(16, 185, 129),
        .accent_soft = RGB(16, 56, 42),
        .accent_text = RGB(134, 239, 190),
        .on_accent = RGB(3, 30, 20),
        .success = RGB(74, 222, 128),
        .success_soft = RGB(18, 50, 32),
        .error = RGB(248, 113, 113),
        .error_soft = RGB(60, 24, 26),
        .error_text = RGB(255, 180, 180),
        .warning = RGB(251, 191, 36),
        .warning_soft = RGB(54, 42, 12),
        .info = RGB(103, 232, 249),
        .syn_keyword = RGB(52, 211, 153),
        .syn_type = RGB(103, 232, 249),
        .syn_func = RGB(190, 242, 100),
        .syn_string = RGB(253, 224, 71),
        .syn_number = RGB(251, 146, 60),
        .syn_comment = RGB(90, 112, 100),
        .syn_operator = RGB(167, 243, 208),
        .syn_punct = RGB(152, 176, 163),
        .syn_ident = RGB(226, 236, 230),
        .editor_line = RGB(20, 29, 25),
        .editor_select = RGB(24, 72, 54),
        .editor_match = RGB(40, 58, 50),
        .editor_occur = RGB(30, 46, 40),
        .editor_find = RGB(78, 62, 22),
        .editor_find_cur = RGB(150, 108, 30),
        .caret = RGB(110, 231, 183),
        .gutter_text = RGB(58, 78, 68),
        .gutter_active = RGB(176, 200, 186),
        .scroll_thumb = RGB(48, 66, 58),
        .scroll_thumb_hover = RGB(86, 110, 98),
        .icon_table = RGB(52, 211, 153),
        .icon_view = RGB(251, 191, 36),
        .icon_proc = RGB(190, 242, 100),
        .icon_column = RGB(120, 142, 130),
    },
    {
        .name = "Daylight", .light = true,
        .bg = RGB(255, 255, 255),
        .surface = RGB(246, 248, 251),
        .surface_2 = RGB(240, 243, 247),
        .editor_bg = RGB(255, 255, 255),
        .elevated = RGB(255, 255, 255),
        .elevated_hover = RGB(236, 241, 247),
        .elevated_press = RGB(226, 232, 240),
        .border = RGB(222, 227, 234),
        .border_strong = RGB(203, 211, 222),
        .hover = RGB(238, 243, 249),
        .row_odd = RGB(248, 250, 252),
        .text = RGB(23, 32, 46),
        .text_muted = RGB(71, 85, 105),
        .text_dim = RGB(110, 123, 143),
        .text_faint = RGB(160, 171, 186),
        .cell_text = RGB(30, 41, 59),
        .cell_number = RGB(180, 83, 9),
        .accent = RGB(2, 132, 199),
        .accent_hover = RGB(14, 165, 233),
        .accent_press = RGB(3, 105, 161),
        .accent_soft = RGB(219, 238, 252),
        .accent_text = RGB(3, 105, 161),
        .on_accent = RGB(255, 255, 255),
        .success = RGB(22, 163, 74),
        .success_soft = RGB(220, 246, 229),
        .error = RGB(220, 38, 38),
        .error_soft = RGB(254, 226, 226),
        .error_text = RGB(185, 28, 28),
        .warning = RGB(202, 138, 4),
        .warning_soft = RGB(254, 243, 199),
        .info = RGB(37, 99, 235),
        .syn_keyword = RGB(2, 110, 180),
        .syn_type = RGB(13, 148, 136),
        .syn_func = RGB(124, 58, 237),
        .syn_string = RGB(22, 128, 61),
        .syn_number = RGB(194, 65, 12),
        .syn_comment = RGB(140, 150, 165),
        .syn_operator = RGB(71, 85, 105),
        .syn_punct = RGB(100, 116, 139),
        .syn_ident = RGB(30, 41, 59),
        .editor_line = RGB(241, 246, 252),
        .editor_select = RGB(191, 224, 250),
        .editor_match = RGB(219, 227, 236),
        .editor_occur = RGB(226, 234, 243),
        .editor_find = RGB(254, 240, 170),
        .editor_find_cur = RGB(252, 211, 77),
        .caret = RGB(2, 132, 199),
        .gutter_text = RGB(170, 180, 194),
        .gutter_active = RGB(51, 65, 85),
        .scroll_thumb = RGB(203, 211, 222),
        .scroll_thumb_hover = RGB(148, 163, 184),
        .icon_table = RGB(22, 163, 74),
        .icon_view = RGB(202, 138, 4),
        .icon_proc = RGB(124, 58, 237),
        .icon_column = RGB(120, 134, 155),
    },
    // sotto: ricavati da pochi colori di base (sfondo, testo, accento, stati, sintassi); dopo i primi 5,
    // così l'indice salvato nelle impostazioni resta quello di prima
    {
        .name = "Midnight", .light = false,
        .bg = RGB(0, 0, 0),
        .surface = RGB(5, 5, 5),
        .surface_2 = RGB(9, 9, 9),
        .editor_bg = RGB(2, 2, 2),
        .elevated = RGB(18, 18, 18),
        .elevated_hover = RGB(28, 28, 28),
        .elevated_press = RGB(14, 14, 14),
        .border = RGB(21, 21, 21),
        .border_strong = RGB(34, 34, 34),
        .hover = RGB(14, 14, 14),
        .row_odd = RGB(3, 3, 3),
        .text = RGB(230, 230, 230),
        .text_muted = RGB(152, 152, 152),
        .text_dim = RGB(92, 92, 92),
        .text_faint = RGB(51, 51, 51),
        .cell_text = RGB(218, 218, 218),
        .cell_number = RGB(255, 184, 107),
        .accent = RGB(139, 156, 255),
        .accent_hover = RGB(174, 186, 255),
        .accent_press = RGB(111, 125, 204),
        .accent_soft = RGB(33, 37, 61),
        .accent_text = RGB(191, 201, 255),
        .on_accent = RGB(21, 23, 38),
        .success = RGB(61, 220, 151),
        .success_soft = RGB(12, 44, 30),
        .error = RGB(255, 107, 129),
        .error_soft = RGB(51, 21, 26),
        .error_text = RGB(255, 174, 186),
        .warning = RGB(255, 193, 69),
        .warning_soft = RGB(51, 39, 14),
        .info = RGB(108, 182, 255),
        .syn_keyword = RGB(139, 156, 255),
        .syn_type = RGB(94, 224, 210),
        .syn_func = RGB(199, 166, 255),
        .syn_string = RGB(165, 224, 123),
        .syn_number = RGB(255, 184, 107),
        .syn_comment = RGB(92, 92, 102),
        .syn_operator = RGB(174, 186, 255),
        .syn_punct = RGB(152, 152, 152),
        .syn_ident = RGB(221, 221, 221),
        .editor_line = RGB(12, 12, 12),
        .editor_select = RGB(44, 50, 82),
        .editor_match = RGB(37, 37, 37),
        .editor_occur = RGB(23, 23, 23),
        .editor_find = RGB(76, 58, 21),
        .editor_find_cur = RGB(153, 116, 41),
        .caret = RGB(174, 186, 255),
        .gutter_text = RGB(51, 51, 51),
        .gutter_active = RGB(172, 172, 172),
        .scroll_thumb = RGB(39, 39, 39),
        .scroll_thumb_hover = RGB(69, 69, 69),
        .icon_table = RGB(61, 220, 151),
        .icon_view = RGB(255, 193, 69),
        .icon_proc = RGB(199, 166, 255),
        .icon_column = RGB(115, 115, 115),
    },
    {
        .name = "Ocean", .light = false,
        .bg = RGB(11, 26, 32),
        .surface = RGB(15, 30, 36),
        .surface_2 = RGB(19, 34, 40),
        .editor_bg = RGB(13, 28, 34),
        .elevated = RGB(27, 43, 49),
        .elevated_hover = RGB(36, 51, 57),
        .elevated_press = RGB(23, 39, 44),
        .border = RGB(29, 45, 51),
        .border_strong = RGB(42, 58, 63),
        .hover = RGB(23, 39, 44),
        .row_odd = RGB(14, 29, 35),
        .text = RGB(216, 236, 239),
        .text_muted = RGB(146, 165, 169),
        .text_dim = RGB(93, 110, 115),
        .text_faint = RGB(56, 72, 78),
        .cell_text = RGB(206, 226, 229),
        .cell_number = RGB(253, 186, 116),
        .accent = RGB(45, 212, 191),
        .accent_hover = RGB(108, 225, 210),
        .accent_press = RGB(36, 170, 153),
        .accent_soft = RGB(19, 71, 70),
        .accent_text = RGB(140, 231, 220),
        .on_accent = RGB(7, 32, 29),
        .success = RGB(74, 222, 128),
        .success_soft = RGB(24, 65, 51),
        .error = RGB(251, 113, 133),
        .error_soft = RGB(59, 43, 52),
        .error_text = RGB(253, 177, 188),
        .warning = RGB(251, 191, 36),
        .warning_soft = RGB(59, 59, 33),
        .info = RGB(56, 189, 248),
        .syn_keyword = RGB(45, 212, 191),
        .syn_type = RGB(125, 211, 252),
        .syn_func = RGB(165, 180, 252),
        .syn_string = RGB(190, 242, 100),
        .syn_number = RGB(253, 186, 116),
        .syn_comment = RGB(77, 107, 115),
        .syn_operator = RGB(108, 225, 210),
        .syn_punct = RGB(146, 165, 169),
        .syn_ident = RGB(208, 228, 231),
        .editor_line = RGB(21, 36, 42),
        .editor_select = RGB(22, 86, 83),
        .editor_match = RGB(44, 60, 65),
        .editor_occur = RGB(32, 47, 53),
        .editor_find = RGB(83, 76, 33),
        .editor_find_cur = RGB(155, 125, 34),
        .caret = RGB(108, 225, 210),
        .gutter_text = RGB(56, 72, 78),
        .gutter_active = RGB(165, 184, 187),
        .scroll_thumb = RGB(46, 62, 67),
        .scroll_thumb_hover = RGB(72, 89, 94),
        .icon_table = RGB(74, 222, 128),
        .icon_view = RGB(251, 191, 36),
        .icon_proc = RGB(165, 180, 252),
        .icon_column = RGB(114, 131, 136),
    },
    {
        .name = "Peony", .light = false,
        .bg = RGB(26, 16, 22),
        .surface = RGB(30, 20, 26),
        .surface_2 = RGB(35, 24, 30),
        .editor_bg = RGB(28, 18, 24),
        .elevated = RGB(43, 33, 39),
        .elevated_hover = RGB(52, 41, 47),
        .elevated_press = RGB(39, 29, 35),
        .border = RGB(46, 35, 41),
        .border_strong = RGB(59, 48, 54),
        .hover = RGB(39, 29, 35),
        .row_odd = RGB(29, 19, 25),
        .text = RGB(243, 228, 234),
        .text_muted = RGB(169, 156, 162),
        .text_dim = RGB(113, 101, 107),
        .text_faint = RGB(74, 63, 69),
        .cell_text = RGB(232, 217, 223),
        .cell_number = RGB(253, 186, 116),
        .accent = RGB(244, 114, 182),
        .accent_hover = RGB(247, 156, 204),
        .accent_press = RGB(195, 91, 146),
        .accent_soft = RGB(78, 40, 60),
        .accent_text = RGB(249, 177, 215),
        .on_accent = RGB(37, 17, 27),
        .success = RGB(52, 211, 153),
        .success_soft = RGB(31, 55, 48),
        .error = RGB(251, 113, 133),
        .error_soft = RGB(71, 35, 44),
        .error_text = RGB(253, 177, 188),
        .warning = RGB(251, 191, 36),
        .warning_soft = RGB(71, 51, 25),
        .info = RGB(147, 197, 253),
        .syn_keyword = RGB(244, 114, 182),
        .syn_type = RGB(249, 168, 212),
        .syn_func = RGB(196, 181, 253),
        .syn_string = RGB(167, 243, 208),
        .syn_number = RGB(253, 186, 116),
        .syn_comment = RGB(110, 85, 98),
        .syn_operator = RGB(247, 156, 204),
        .syn_punct = RGB(169, 156, 162),
        .syn_ident = RGB(234, 220, 226),
        .editor_line = RGB(37, 27, 33),
        .editor_select = RGB(96, 47, 73),
        .editor_match = RGB(61, 50, 56),
        .editor_occur = RGB(48, 37, 43),
        .editor_find = RGB(94, 68, 26),
        .editor_find_cur = RGB(161, 121, 30),
        .caret = RGB(247, 156, 204),
        .gutter_text = RGB(74, 63, 69),
        .gutter_active = RGB(189, 175, 181),
        .scroll_thumb = RGB(63, 52, 58),
        .scroll_thumb_hover = RGB(91, 80, 86),
        .icon_table = RGB(52, 211, 153),
        .icon_view = RGB(251, 191, 36),
        .icon_proc = RGB(196, 181, 253),
        .icon_column = RGB(134, 122, 128),
    },
    {
        .name = "Ember", .light = false,
        .bg = RGB(23, 17, 12),
        .surface = RGB(27, 21, 16),
        .surface_2 = RGB(32, 26, 20),
        .editor_bg = RGB(25, 19, 14),
        .elevated = RGB(41, 34, 28),
        .elevated_hover = RGB(49, 43, 37),
        .elevated_press = RGB(36, 30, 24),
        .border = RGB(43, 36, 31),
        .border_strong = RGB(56, 49, 43),
        .hover = RGB(36, 30, 24),
        .row_odd = RGB(26, 20, 15),
        .text = RGB(242, 230, 218),
        .text_muted = RGB(168, 158, 148),
        .text_dim = RGB(111, 102, 94),
        .text_faint = RGB(71, 64, 57),
        .cell_text = RGB(231, 219, 208),
        .cell_number = RGB(253, 186, 116),
        .accent = RGB(245, 158, 11),
        .accent_hover = RGB(248, 187, 84),
        .accent_press = RGB(196, 126, 9),
        .accent_soft = RGB(76, 51, 12),
        .accent_text = RGB(250, 202, 121),
        .on_accent = RGB(37, 24, 2),
        .success = RGB(132, 204, 22),
        .success_soft = RGB(45, 54, 14),
        .error = RGB(248, 113, 113),
        .error_soft = RGB(68, 36, 32),
        .error_text = RGB(251, 177, 177),
        .warning = RGB(252, 211, 77),
        .warning_soft = RGB(69, 56, 25),
        .info = RGB(96, 165, 250),
        .syn_keyword = RGB(251, 146, 60),
        .syn_type = RGB(252, 211, 77),
        .syn_func = RGB(253, 164, 175),
        .syn_string = RGB(190, 242, 100),
        .syn_number = RGB(253, 186, 116),
        .syn_comment = RGB(107, 90, 74),
        .syn_operator = RGB(248, 187, 84),
        .syn_punct = RGB(168, 158, 148),
        .syn_ident = RGB(233, 221, 210),
        .editor_line = RGB(34, 28, 22),
        .editor_select = RGB(94, 62, 12),
        .editor_match = RGB(58, 51, 45),
        .editor_occur = RGB(45, 38, 33),
        .editor_find = RGB(92, 75, 32),
        .editor_find_cur = RGB(160, 133, 51),
        .caret = RGB(248, 187, 84),
        .gutter_text = RGB(71, 64, 57),
        .gutter_active = RGB(187, 177, 166),
        .scroll_thumb = RGB(60, 53, 47),
        .scroll_thumb_hover = RGB(89, 81, 74),
        .icon_table = RGB(132, 204, 22),
        .icon_view = RGB(252, 211, 77),
        .icon_proc = RGB(253, 164, 175),
        .icon_column = RGB(132, 124, 115),
    },
    {
        .name = "Mocha", .light = false,
        .bg = RGB(30, 27, 24),
        .surface = RGB(34, 31, 28),
        .surface_2 = RGB(38, 35, 31),
        .editor_bg = RGB(32, 29, 26),
        .elevated = RGB(46, 43, 39),
        .elevated_hover = RGB(54, 50, 46),
        .elevated_press = RGB(42, 39, 35),
        .border = RGB(48, 44, 41),
        .border_strong = RGB(60, 56, 52),
        .hover = RGB(42, 39, 35),
        .row_odd = RGB(33, 30, 27),
        .text = RGB(231, 221, 210),
        .text_muted = RGB(163, 155, 147),
        .text_dim = RGB(110, 105, 98),
        .text_faint = RGB(74, 70, 65),
        .cell_text = RGB(221, 211, 201),
        .cell_number = RGB(229, 192, 123),
        .accent = RGB(212, 163, 115),
        .accent_hover = RGB(225, 191, 157),
        .accent_press = RGB(170, 130, 92),
        .accent_soft = RGB(74, 60, 46),
        .accent_text = RGB(231, 204, 178),
        .on_accent = RGB(32, 24, 17),
        .success = RGB(163, 190, 140),
        .success_soft = RGB(57, 60, 47),
        .error = RGB(224, 122, 122),
        .error_soft = RGB(69, 46, 44),
        .error_text = RGB(238, 182, 182),
        .warning = RGB(229, 192, 123),
        .warning_soft = RGB(70, 60, 44),
        .info = RGB(136, 170, 204),
        .syn_keyword = RGB(212, 163, 115),
        .syn_type = RGB(163, 190, 140),
        .syn_func = RGB(195, 166, 214),
        .syn_string = RGB(181, 206, 168),
        .syn_number = RGB(229, 192, 123),
        .syn_comment = RGB(111, 101, 91),
        .syn_operator = RGB(225, 191, 157),
        .syn_punct = RGB(163, 155, 147),
        .syn_ident = RGB(223, 213, 203),
        .editor_line = RGB(40, 37, 33),
        .editor_select = RGB(88, 71, 53),
        .editor_match = RGB(62, 58, 54),
        .editor_occur = RGB(50, 46, 43),
        .editor_find = RGB(90, 76, 54),
        .editor_find_cur = RGB(149, 126, 83),
        .caret = RGB(225, 191, 157),
        .gutter_text = RGB(74, 70, 65),
        .gutter_active = RGB(181, 172, 164),
        .scroll_thumb = RGB(64, 60, 56),
        .scroll_thumb_hover = RGB(90, 85, 80),
        .icon_table = RGB(163, 190, 140),
        .icon_view = RGB(229, 192, 123),
        .icon_proc = RGB(195, 166, 214),
        .icon_column = RGB(130, 124, 117),
    },
    {
        .name = "Nightfall", .light = false,
        .bg = RGB(22, 24, 38),
        .surface = RGB(26, 28, 42),
        .surface_2 = RGB(29, 31, 46),
        .editor_bg = RGB(24, 26, 40),
        .elevated = RGB(36, 39, 54),
        .elevated_hover = RGB(43, 46, 62),
        .elevated_press = RGB(33, 35, 50),
        .border = RGB(38, 40, 56),
        .border_strong = RGB(49, 51, 67),
        .hover = RGB(33, 35, 50),
        .row_odd = RGB(25, 27, 41),
        .text = RGB(201, 207, 234),
        .text_muted = RGB(140, 145, 167),
        .text_dim = RGB(94, 97, 116),
        .text_faint = RGB(61, 64, 81),
        .cell_text = RGB(192, 198, 224),
        .cell_number = RGB(245, 160, 103),
        .accent = RGB(134, 168, 255),
        .accent_hover = RGB(170, 194, 255),
        .accent_press = RGB(107, 134, 204),
        .accent_soft = RGB(49, 59, 90),
        .accent_text = RGB(188, 207, 255),
        .on_accent = RGB(20, 25, 38),
        .success = RGB(150, 209, 111),
        .success_soft = RGB(48, 61, 53),
        .error = RGB(242, 120, 143),
        .error_soft = RGB(66, 43, 59),
        .error_text = RGB(248, 181, 193),
        .warning = RGB(227, 177, 112),
        .warning_soft = RGB(63, 55, 53),
        .info = RGB(120, 200, 245),
        .syn_keyword = RGB(183, 156, 245),
        .syn_type = RGB(76, 196, 220),
        .syn_func = RGB(134, 168, 255),
        .syn_string = RGB(150, 209, 111),
        .syn_number = RGB(245, 160, 103),
        .syn_comment = RGB(93, 102, 144),
        .syn_operator = RGB(170, 194, 255),
        .syn_punct = RGB(140, 145, 167),
        .syn_ident = RGB(194, 200, 226),
        .editor_line = RGB(31, 33, 48),
        .editor_select = RGB(58, 70, 107),
        .editor_match = RGB(51, 53, 69),
        .editor_occur = RGB(40, 42, 58),
        .editor_find = RGB(84, 70, 60),
        .editor_find_cur = RGB(145, 116, 82),
        .caret = RGB(170, 194, 255),
        .gutter_text = RGB(61, 64, 81),
        .gutter_active = RGB(156, 161, 185),
        .scroll_thumb = RGB(52, 55, 71),
        .scroll_thumb_hover = RGB(76, 79, 97),
        .icon_table = RGB(150, 209, 111),
        .icon_view = RGB(227, 177, 112),
        .icon_proc = RGB(183, 156, 245),
        .icon_column = RGB(112, 116, 136),
    },
    {
        .name = "High contrast", .light = false,
        .bg = RGB(0, 0, 0),
        .surface = RGB(5, 5, 5),
        .surface_2 = RGB(10, 10, 10),
        .editor_bg = RGB(3, 3, 3),
        .elevated = RGB(20, 20, 20),
        .elevated_hover = RGB(31, 31, 31),
        .elevated_press = RGB(15, 15, 15),
        .border = RGB(115, 115, 115),
        .border_strong = RGB(166, 166, 166),
        .hover = RGB(15, 15, 15),
        .row_odd = RGB(4, 4, 4),
        .text = RGB(255, 255, 255),
        .text_muted = RGB(230, 230, 230),
        .text_dim = RGB(191, 191, 191),
        .text_faint = RGB(140, 140, 140),
        .cell_text = RGB(242, 242, 242),
        .cell_number = RGB(255, 184, 77),
        .accent = RGB(255, 212, 0),
        .accent_hover = RGB(255, 225, 76),
        .accent_press = RGB(204, 170, 0),
        .accent_soft = RGB(61, 51, 0),
        .accent_text = RGB(255, 231, 115),
        .on_accent = RGB(38, 32, 0),
        .success = RGB(0, 255, 127),
        .success_soft = RGB(0, 51, 25),
        .error = RGB(255, 77, 77),
        .error_soft = RGB(51, 15, 15),
        .error_text = RGB(255, 157, 157),
        .warning = RGB(255, 212, 0),
        .warning_soft = RGB(51, 42, 0),
        .info = RGB(77, 195, 255),
        .syn_keyword = RGB(77, 195, 255),
        .syn_type = RGB(0, 255, 208),
        .syn_func = RGB(255, 212, 0),
        .syn_string = RGB(125, 255, 125),
        .syn_number = RGB(255, 184, 77),
        .syn_comment = RGB(176, 176, 176),
        .syn_operator = RGB(255, 225, 76),
        .syn_punct = RGB(168, 168, 168),
        .syn_ident = RGB(245, 245, 245),
        .editor_line = RGB(13, 13, 13),
        .editor_select = RGB(82, 68, 0),
        .editor_match = RGB(41, 41, 41),
        .editor_occur = RGB(26, 26, 26),
        .editor_find = RGB(76, 64, 0),
        .editor_find_cur = RGB(153, 127, 0),
        .caret = RGB(255, 225, 76),
        .gutter_text = RGB(140, 140, 140),
        .gutter_active = RGB(191, 191, 191),
        .scroll_thumb = RGB(102, 102, 102),
        .scroll_thumb_hover = RGB(153, 153, 153),
        .icon_table = RGB(0, 255, 127),
        .icon_view = RGB(255, 212, 0),
        .icon_proc = RGB(255, 157, 255),
        .icon_column = RGB(128, 128, 128),
    },
    {
        .name = "Paper", .light = true,
        .bg = RGB(246, 240, 228),
        .surface = RGB(250, 248, 242),
        .surface_2 = RGB(240, 234, 222),
        .editor_bg = RGB(252, 250, 247),
        .elevated = RGB(254, 253, 251),
        .elevated_hover = RGB(237, 231, 218),
        .elevated_press = RGB(229, 223, 211),
        .border = RGB(224, 217, 205),
        .border_strong = RGB(209, 202, 190),
        .hover = RGB(237, 231, 218),
        .row_odd = RGB(241, 235, 223),
        .text = RGB(59, 51, 38),
        .text_muted = RGB(108, 100, 87),
        .text_dim = RGB(152, 146, 133),
        .text_faint = RGB(190, 183, 171),
        .cell_text = RGB(68, 60, 48),
        .cell_number = RGB(180, 83, 9),
        .accent = RGB(163, 86, 26),
        .accent_hover = RGB(143, 76, 23),
        .accent_press = RGB(130, 69, 21),
        .accent_soft = RGB(234, 218, 200),
        .accent_text = RGB(106, 56, 17),
        .on_accent = RGB(255, 255, 255),
        .success = RGB(77, 124, 15),
        .success_soft = RGB(226, 226, 202),
        .error = RGB(180, 35, 24),
        .error_soft = RGB(238, 215, 204),
        .error_text = RGB(135, 26, 18),
        .warning = RGB(161, 98, 7),
        .warning_soft = RGB(234, 220, 197),
        .info = RGB(29, 111, 181),
        .syn_keyword = RGB(154, 52, 18),
        .syn_type = RGB(15, 118, 110),
        .syn_func = RGB(109, 40, 217),
        .syn_string = RGB(77, 124, 15),
        .syn_number = RGB(180, 83, 9),
        .syn_comment = RGB(156, 143, 120),
        .syn_operator = RGB(139, 73, 22),
        .syn_punct = RGB(124, 117, 104),
        .syn_ident = RGB(66, 59, 46),
        .editor_line = RGB(239, 232, 220),
        .editor_select = RGB(228, 206, 184),
        .editor_match = RGB(224, 217, 205),
        .editor_occur = RGB(231, 225, 213),
        .editor_find = RGB(254, 240, 170),
        .editor_find_cur = RGB(252, 211, 77),
        .caret = RGB(130, 69, 21),
        .gutter_text = RGB(190, 183, 171),
        .gutter_active = RGB(96, 89, 76),
        .scroll_thumb = RGB(218, 212, 200),
        .scroll_thumb_hover = RGB(190, 183, 171),
        .icon_table = RGB(77, 124, 15),
        .icon_view = RGB(161, 98, 7),
        .icon_proc = RGB(109, 40, 217),
        .icon_column = RGB(152, 146, 133),
    },
    {
        .name = "Mint", .light = true,
        .bg = RGB(240, 247, 243),
        .surface = RGB(248, 251, 249),
        .surface_2 = RGB(234, 241, 237),
        .editor_bg = RGB(250, 253, 251),
        .elevated = RGB(253, 254, 253),
        .elevated_hover = RGB(230, 237, 233),
        .elevated_press = RGB(221, 229, 225),
        .border = RGB(215, 223, 219),
        .border_strong = RGB(198, 207, 202),
        .hover = RGB(230, 237, 233),
        .row_odd = RGB(235, 242, 238),
        .text = RGB(31, 45, 39),
        .text_muted = RGB(85, 98, 92),
        .text_dim = RGB(136, 146, 141),
        .text_faint = RGB(177, 186, 182),
        .cell_text = RGB(41, 55, 49),
        .cell_number = RGB(194, 65, 12),
        .accent = RGB(4, 120, 87),
        .accent_hover = RGB(4, 106, 77),
        .accent_press = RGB(3, 96, 70),
        .accent_soft = RGB(207, 229, 221),
        .accent_text = RGB(3, 78, 57),
        .on_accent = RGB(255, 255, 255),
        .success = RGB(21, 128, 61),
        .success_soft = RGB(214, 233, 221),
        .error = RGB(190, 18, 60),
        .error_soft = RGB(234, 220, 221),
        .error_text = RGB(142, 14, 45),
        .warning = RGB(161, 98, 7),
        .warning_soft = RGB(229, 226, 210),
        .info = RGB(3, 105, 161),
        .syn_keyword = RGB(4, 120, 87),
        .syn_type = RGB(14, 116, 144),
        .syn_func = RGB(124, 58, 237),
        .syn_string = RGB(21, 128, 61),
        .syn_number = RGB(194, 65, 12),
        .syn_comment = RGB(138, 163, 151),
        .syn_operator = RGB(3, 102, 74),
        .syn_punct = RGB(104, 116, 110),
        .syn_ident = RGB(39, 53, 47),
        .editor_line = RGB(232, 239, 235),
        .editor_select = RGB(188, 219, 209),
        .editor_match = RGB(215, 223, 219),
        .editor_occur = RGB(223, 231, 227),
        .editor_find = RGB(254, 240, 170),
        .editor_find_cur = RGB(252, 211, 77),
        .caret = RGB(3, 96, 70),
        .gutter_text = RGB(177, 186, 182),
        .gutter_active = RGB(73, 85, 80),
        .scroll_thumb = RGB(209, 217, 212),
        .scroll_thumb_hover = RGB(177, 186, 182),
        .icon_table = RGB(21, 128, 61),
        .icon_view = RGB(161, 98, 7),
        .icon_proc = RGB(124, 58, 237),
        .icon_column = RGB(136, 146, 141),
    },
    {
        .name = "Lavender", .light = true,
        .bg = RGB(245, 243, 251),
        .surface = RGB(250, 249, 253),
        .surface_2 = RGB(239, 237, 245),
        .editor_bg = RGB(252, 251, 254),
        .elevated = RGB(254, 253, 254),
        .elevated_hover = RGB(235, 233, 242),
        .elevated_press = RGB(227, 224, 234),
        .border = RGB(221, 218, 229),
        .border_strong = RGB(204, 202, 214),
        .hover = RGB(235, 233, 242),
        .row_odd = RGB(240, 238, 246),
        .text = RGB(42, 37, 64),
        .text_muted = RGB(95, 91, 113),
        .text_dim = RGB(144, 140, 158),
        .text_faint = RGB(184, 181, 195),
        .cell_text = RGB(52, 47, 73),
        .cell_number = RGB(194, 65, 12),
        .accent = RGB(124, 58, 237),
        .accent_hover = RGB(109, 51, 209),
        .accent_press = RGB(99, 46, 190),
        .accent_soft = RGB(228, 217, 249),
        .accent_text = RGB(81, 38, 154),
        .on_accent = RGB(255, 255, 255),
        .success = RGB(21, 128, 61),
        .success_soft = RGB(218, 229, 228),
        .error = RGB(190, 18, 60),
        .error_soft = RGB(238, 216, 228),
        .error_text = RGB(142, 14, 45),
        .warning = RGB(161, 98, 7),
        .warning_soft = RGB(233, 223, 217),
        .info = RGB(37, 99, 235),
        .syn_keyword = RGB(109, 40, 217),
        .syn_type = RGB(14, 116, 144),
        .syn_func = RGB(192, 38, 211),
        .syn_string = RGB(21, 128, 61),
        .syn_number = RGB(194, 65, 12),
        .syn_comment = RGB(154, 147, 181),
        .syn_operator = RGB(105, 49, 201),
        .syn_punct = RGB(113, 109, 129),
        .syn_ident = RGB(50, 45, 71),
        .editor_line = RGB(237, 235, 244),
        .editor_select = RGB(218, 202, 248),
        .editor_match = RGB(221, 218, 229),
        .editor_occur = RGB(229, 227, 236),
        .editor_find = RGB(254, 240, 170),
        .editor_find_cur = RGB(252, 211, 77),
        .caret = RGB(99, 46, 190),
        .gutter_text = RGB(184, 181, 195),
        .gutter_active = RGB(83, 78, 101),
        .scroll_thumb = RGB(215, 212, 223),
        .scroll_thumb_hover = RGB(184, 181, 195),
        .icon_table = RGB(21, 128, 61),
        .icon_view = RGB(161, 98, 7),
        .icon_proc = RGB(192, 38, 211),
        .icon_column = RGB(144, 140, 158),
    },
    {
        .name = "High contrast light", .light = true,
        .bg = RGB(255, 255, 255),
        .surface = RGB(255, 255, 255),
        .surface_2 = RGB(247, 247, 247),
        .editor_bg = RGB(255, 255, 255),
        .elevated = RGB(255, 255, 255),
        .elevated_hover = RGB(242, 242, 242),
        .elevated_press = RGB(232, 232, 232),
        .border = RGB(102, 102, 102),
        .border_strong = RGB(51, 51, 51),
        .hover = RGB(242, 242, 242),
        .row_odd = RGB(249, 249, 249),
        .text = RGB(0, 0, 0),
        .text_muted = RGB(26, 26, 26),
        .text_dim = RGB(51, 51, 51),
        .text_faint = RGB(102, 102, 102),
        .cell_text = RGB(13, 13, 13),
        .cell_number = RGB(160, 64, 0),
        .accent = RGB(0, 64, 192),
        .accent_hover = RGB(0, 56, 169),
        .accent_press = RGB(0, 51, 154),
        .accent_soft = RGB(219, 228, 246),
        .accent_text = RGB(0, 42, 125),
        .on_accent = RGB(255, 255, 255),
        .success = RGB(0, 107, 46),
        .success_soft = RGB(224, 237, 230),
        .error = RGB(176, 0, 32),
        .error_soft = RGB(246, 224, 228),
        .error_text = RGB(132, 0, 24),
        .warning = RGB(138, 90, 0),
        .warning_soft = RGB(239, 232, 219),
        .info = RGB(0, 64, 192),
        .syn_keyword = RGB(0, 48, 160),
        .syn_type = RGB(0, 95, 95),
        .syn_func = RGB(106, 0, 176),
        .syn_string = RGB(0, 107, 46),
        .syn_number = RGB(160, 64, 0),
        .syn_comment = RGB(80, 80, 80),
        .syn_operator = RGB(0, 54, 163),
        .syn_punct = RGB(89, 89, 89),
        .syn_ident = RGB(10, 10, 10),
        .editor_line = RGB(245, 245, 245),
        .editor_select = RGB(199, 213, 241),
        .editor_match = RGB(224, 224, 224),
        .editor_occur = RGB(235, 235, 235),
        .editor_find = RGB(254, 240, 170),
        .editor_find_cur = RGB(252, 211, 77),
        .caret = RGB(0, 51, 154),
        .gutter_text = RGB(102, 102, 102),
        .gutter_active = RGB(51, 51, 51),
        .scroll_thumb = RGB(153, 153, 153),
        .scroll_thumb_hover = RGB(102, 102, 102),
        .icon_table = RGB(0, 107, 46),
        .icon_view = RGB(138, 90, 0),
        .icon_proc = RGB(106, 0, 176),
        .icon_column = RGB(128, 128, 128),
    },

};

#define THEME_COUNT ((int)(sizeof(THEMES) / sizeof(THEMES[0])))

int   g_ui_font = 13;
Theme g_theme = THEMES[0];       // Sky: tema predefinito
static int g_theme_index = 0;

int theme_count(void) { return THEME_COUNT; }

const Theme* theme_get(int index) {
    return (index >= 0 && index < THEME_COUNT) ? &THEMES[index] : NULL;
}

int theme_current(void) { return g_theme_index; }

static bool  g_accent_custom;
static Color g_accent_base;

static Color mixc(Color a, Color b, float t) {
    return (Color){ (uint8_t)(a.r + (b.r - a.r) * t), (uint8_t)(a.g + (b.g - a.g) * t),
                    (uint8_t)(a.b + (b.b - a.b) * t), 255 };
}

// ricava dall'accento scelto tutte le sue varianti, adattate a tema chiaro o scuro
static void apply_accent(Theme* t, Color base) {
    Color white = {255, 255, 255, 255}, black = {0, 0, 0, 255};
    t->accent       = base;
    t->accent_hover = t->light ? mixc(base, black, 0.12f) : mixc(base, white, 0.30f);
    t->accent_press = mixc(base, black, 0.20f);
    t->accent_soft  = mixc(t->bg, base, t->light ? 0.14f : 0.24f);
    t->accent_text  = t->light ? mixc(base, black, 0.35f) : mixc(base, white, 0.45f);
    int lum = (base.r * 299 + base.g * 587 + base.b * 114) / 1000;
    t->on_accent    = lum > 150 ? mixc(base, black, 0.85f) : white;
    t->caret        = t->light ? t->accent_press : t->accent_hover;
    t->editor_select = mixc(t->editor_bg, base, t->light ? 0.22f : 0.32f);
    t->gutter_active = t->accent_text;
}

void theme_apply(int index) {
    if (index < 0 || index >= THEME_COUNT) return;
    g_theme_index = index;
    g_theme = THEMES[index];
    if (g_accent_custom) apply_accent(&g_theme, g_accent_base);
    g_theme.icon_db = g_theme.accent;     // l'icona dei database segue il colore del tema
}

void theme_set_accent(bool custom, Color base) {
    g_accent_custom = custom;
    g_accent_base   = base;
    theme_apply(g_theme_index);
}

int theme_find(const char* name) {
    if (!name) return -1;
    for (int i = 0; i < THEME_COUNT; i++)
        if (strcasecmp(THEMES[i].name, name) == 0) return i;
    return -1;
}

// menu dei temi: colonna 0 i temi scuri, colonna 1 i chiari, nell'ordine di THEMES
int theme_menu_slot(int index, int* col) {
    int pos = 0;
    *col = THEMES[index].light;
    for (int i = 0; i < index; i++) pos += THEMES[i].light == THEMES[index].light;
    return pos;
}

int theme_menu_at(int col, int pos) {
    for (int i = 0; i < THEME_COUNT; i++)
        if (THEMES[i].light == (col == 1) && pos-- == 0) return i;
    return -1;
}

int theme_menu_rows(void) {
    int light = 0;
    for (int i = 0; i < THEME_COUNT; i++) light += THEMES[i].light;
    return light > THEME_COUNT - light ? light : THEME_COUNT - light;
}
