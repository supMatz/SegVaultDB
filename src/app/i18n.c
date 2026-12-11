/*
SCOPO: lingua dell'interfaccia (vedi i18n.h). Il catalogo italiano è in i18n_it.inc: coppie { inglese, italiano }.
       Ricerca con una tabella hash costruita al primo uso; le stringhe tradotte di un formato printf devono
       avere gli stessi % nello stesso ordine (lo controlla tests/test_i18n.c).
*/
#include "i18n.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

static const char* const CATALOG[][2] = {
#include "i18n_it.inc"
};
#define NCAT ((int)(sizeof(CATALOG) / sizeof(CATALOG[0])))

#define HBITS 12
#define HSIZE (1 << HBITS)
static short g_hash[HSIZE];          // indice + 1 nel catalogo, 0 = vuoto
static int   g_built;
static int   g_lang = -1;            // LANG_EN / LANG_IT; -1 = non ancora deciso
static int   g_pseudo = -1;

static unsigned hash_str(const char* s) {
    unsigned h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static void build(void) {
    g_built = 1;
    for (int i = 0; i < NCAT; i++) {
        unsigned h = hash_str(CATALOG[i][0]) & (HSIZE - 1);
        while (g_hash[h]) h = (h + 1) & (HSIZE - 1);
        g_hash[h] = (short)(i + 1);
    }
}

int i18n_system_lang(void) {
#ifdef _WIN32
    if ((GetUserDefaultUILanguage() & 0x3ff) == 0x10) return LANG_IT;   // LANG_ITALIAN
    return LANG_EN;
#else
    const char* vars[] = { "LC_ALL", "LC_MESSAGES", "LANG" };
    for (int i = 0; i < 3; i++) {
        const char* v = getenv(vars[i]);
        if (v && v[0]) return (v[0] == 'i' && v[1] == 't') ? LANG_IT : LANG_EN;
    }
    return LANG_EN;
#endif
}

void i18n_set(int choice) {
    g_lang = (choice == LANG_EN || choice == LANG_IT) ? choice : i18n_system_lang();
}

int i18n_lang(void) {
    if (g_lang < 0) i18n_set(LANG_AUTO);
    return g_lang;
}

// SEGVAULT_PSEUDO_L10N: "[testo~~~~]" lungo il 40 % in più; ogni stringa una volta sola (lista semplice)
typedef struct Pseudo { const char* key; struct Pseudo* next; char text[]; } Pseudo;
static Pseudo* g_pseudo_list[256];

static const char* pseudo(const char* s) {
    unsigned h = hash_str(s) & 255;
    for (Pseudo* p = g_pseudo_list[h]; p; p = p->next) if (p->key == s || strcmp(p->key, s) == 0) return p->text;
    size_t n = strlen(s), extra = n * 4 / 10 + 1;
    Pseudo* p = malloc(sizeof(Pseudo) + n + extra + 3);
    if (!p) return s;
    p->text[0] = '[';
    memcpy(p->text + 1, s, n);
    memset(p->text + 1 + n, '~', extra);
    p->text[1 + n + extra] = ']';
    p->text[2 + n + extra] = 0;
    p->key = p->text + 1;                    // confronto sul testo originale: copia a parte
    char* k = malloc(n + 1);
    if (k) { memcpy(k, s, n + 1); p->key = k; }
    p->next = g_pseudo_list[h];
    g_pseudo_list[h] = p;
    return p->text;
}

const char* tr(const char* en) {
    if (!en || !en[0]) return en;
    const char* out = en;
    if (i18n_lang() == LANG_IT) {
        if (!g_built) build();
        unsigned h = hash_str(en) & (HSIZE - 1);
        while (g_hash[h]) {
            int i = g_hash[h] - 1;
            if (strcmp(CATALOG[i][0], en) == 0) { out = CATALOG[i][1]; break; }
            h = (h + 1) & (HSIZE - 1);
        }
    }
    if (g_pseudo < 0) { const char* v = getenv("SEGVAULT_PSEUDO_L10N"); g_pseudo = v && v[0] == '1'; }
    return g_pseudo ? pseudo(out) : out;
}

int i18n_count(void) { return NCAT; }
const char* i18n_key(int i) { return (i >= 0 && i < NCAT) ? CATALOG[i][0] : NULL; }
const char* i18n_it(int i) { return (i >= 0 && i < NCAT) ? CATALOG[i][1] : NULL; }
