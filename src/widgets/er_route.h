// Instradamento ortogonale delle relazioni ER su una griglia irregolare (A* a costo di curve e incroci).
// Modulo puro: niente finestre né modello, solo geometria, per poterlo provare da solo.
#ifndef ER_ROUTE_H
#define ER_ROUTE_H

typedef struct { float x0, y0, x1, y1; } ErBox;   // ostacolo già allargato: l'interno aperto è vietato
typedef struct { float x0, y0, x1, y1; } ErSeg;   // tratto ortogonale di un altro percorso (orizzontale o verticale)
typedef struct { float x, y; int dir; } ErPort;   // porta sul lato di un blocco: dir -1 esce a sinistra, +1 a destra

#define ER_ROUTE_MAX 16

// Cerca il percorso meno caro da una delle porte src a una delle porte dst. Ogni porta esce per
// `stub` in orizzontale prima di poter girare. Scrive in pts al più max punti (porta, uscita, …,
// entrata, porta) senza punti allineati inutili; il primo e l'ultimo tratto sono orizzontali.
// Restituisce il numero di punti, 0 se non c'è percorso (o se la griglia sarebbe troppo grande).
int er_route(const ErBox* obs, int nobs, const ErSeg* segs, int nsegs,
             const ErPort* src, int nsrc, const ErPort* dst, int ndst,
             float stub, float (*pts)[2], int max);

// Costo con cui il router valuta un percorso già fatto: lunghezza più 40 per ogni curva.
float er_route_cost(const float (*pts)[2], int n);

#endif
