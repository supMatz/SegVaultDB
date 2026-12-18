#ifdef _WIN32
  #define _CRT_RAND_S                 // rand_s(): numeri casuali del sistema
#endif
#include "auth.h"
#include "db_api.h"
#include "../query/lexer.h"
#include "../query/parser.h"
#include "platform_compat.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <stdatomic.h>
#include "sv_alloc.h"
#ifndef _WIN32
  #include <fcntl.h>
  #include <unistd.h>
#endif

// ── SHA-256 ─────────────────────────────────────────────────────

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(uint32_t h[8], const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)b[i * 4] << 24 | (uint32_t)b[i * 4 + 1] << 16 | (uint32_t)b[i * 4 + 2] << 8 | b[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
    }
    h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void auth_sha256(const void* data, size_t n, uint8_t out[32]) {
    uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    const uint8_t* p = data;
    size_t left = n;
    while (left >= 64) { sha_block(h, p); p += 64; left -= 64; }
    uint8_t last[128] = {0};
    memcpy(last, p, left);
    last[left] = 0x80;
    size_t blocks = left + 9 > 64 ? 2 : 1;
    uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; i++) last[blocks * 64 - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (size_t i = 0; i < blocks; i++) sha_block(h, last + 64 * i);
    for (int i = 0; i < 8; i++) { out[i * 4] = (uint8_t)(h[i] >> 24); out[i * 4 + 1] = (uint8_t)(h[i] >> 16); out[i * 4 + 2] = (uint8_t)(h[i] >> 8); out[i * 4 + 3] = (uint8_t)h[i]; }
}

static void hex(const uint8_t* b, size_t n, char* out) {
    static const char* H = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[i * 2] = H[b[i] >> 4]; out[i * 2 + 1] = H[b[i] & 15]; }
    out[n * 2] = '\0';
}

// ── SHA-1 ────────────────────────────────────────────────────────

#define ROL(x, k) (((x) << (k)) | ((x) >> (32 - (k))))
static void sha1_block(uint32_t h[5], const uint8_t* b) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)b[i * 4] << 24 | (uint32_t)b[i * 4 + 1] << 16 | (uint32_t)b[i * 4 + 2] << 8 | b[i * 4 + 3];
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (bb & c) | (~bb & d);           k = 0x5A827999u; }
        else if (i < 40) { f = bb ^ c ^ d;                     k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (bb & c) | (bb & d) | (c & d);  k = 0x8F1BBCDCu; }
        else             { f = bb ^ c ^ d;                     k = 0xCA62C1D6u; }
        uint32_t t = ROL(a, 5) + f + e + k + w[i];
        e = d; d = c; c = ROL(bb, 30); bb = a; a = t;
    }
    h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e;
}

void auth_sha1(const void* data, size_t n, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    const uint8_t* p = (const uint8_t*)data;
    size_t left = n;
    while (left >= 64) { sha1_block(h, p); p += 64; left -= 64; }
    uint8_t last[128] = {0};
    memcpy(last, p, left);
    last[left] = 0x80;
    size_t blocks = left + 9 > 64 ? 2 : 1;
    uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; i++) last[blocks * 64 - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (size_t i = 0; i < blocks; i++) sha1_block(h, last + 64 * i);
    for (int i = 0; i < 5; i++) { out[i * 4] = (uint8_t)(h[i] >> 24); out[i * 4 + 1] = (uint8_t)(h[i] >> 16); out[i * 4 + 2] = (uint8_t)(h[i] >> 8); out[i * 4 + 3] = (uint8_t)h[i]; }
}

// risposta = SHA1(pw) XOR SHA1(scramble + SHA1(SHA1(pw))): se ne ricava SHA1(pw) e lo si confronta
static bool native_ok(const uint8_t stored[20], const uint8_t scramble[20], const uint8_t* resp, size_t rlen) {
    if (rlen != 20) return false;
    uint8_t buf[40], x[20], cand[20], chk[20];
    memcpy(buf, scramble, 20);
    memcpy(buf + 20, stored, 20);
    auth_sha1(buf, 40, x);
    for (int i = 0; i < 20; i++) cand[i] = resp[i] ^ x[i];
    auth_sha1(cand, 20, chk);
    unsigned diff = 0;
    for (int i = 0; i < 20; i++) diff |= (unsigned)(chk[i] ^ stored[i]);
    return diff == 0;
}


// ── hash delle password ─────────────────────────────────────────
// Formato attuale: "$p2$<giri>$<64 hex>" = PBKDF2-HMAC-SHA256(password, sale, giri), 32 byte. I giri sono
// scritti nell'hash: si possono alzare senza rendere illeggibili gli hash vecchi, che si rifanno al primo login
// riuscito (auth_hash_is_current). Formato precedente (fino alla 1.3): 64 hex senza prefisso = SHA-256 ripetuto
// 20 000 volte, ancora accettato.

#define LEGACY_ROUNDS 20000

static void legacy_hash(const char* salt_hex, const char* pw, char out[65]) {
    size_t sl = strlen(salt_hex), pl = strlen(pw);
    uint8_t* buf = sv_malloc(sl + pl + 32);
    uint8_t d[32];
    memcpy(buf, salt_hex, sl);
    memcpy(buf + sl, pw, pl);
    auth_sha256(buf, sl + pl, d);
    for (int i = 1; i < LEGACY_ROUNDS; i++) {
        memcpy(buf, d, 32);
        memcpy(buf + 32, salt_hex, sl);
        auth_sha256(buf, 32 + sl, d);
    }
    free(buf);
    hex(d, 32, out);
}

// SHA-256 incrementale (per HMAC: chiave e messaggio senza copie)
typedef struct { uint32_t h[8]; uint8_t buf[64]; size_t bl; uint64_t n; } Sha256;
static void s256_init(Sha256* c) {
    static const uint32_t H0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->h, H0, sizeof(H0));
    c->bl = 0;
    c->n = 0;
}
static void s256_update(Sha256* c, const void* data, size_t n) {
    const uint8_t* p = data;
    c->n += n;
    while (n) {
        size_t k = 64 - c->bl < n ? 64 - c->bl : n;
        memcpy(c->buf + c->bl, p, k);
        c->bl += k; p += k; n -= k;
        if (c->bl == 64) { sha_block(c->h, c->buf); c->bl = 0; }
    }
}
static void s256_final(Sha256* c, uint8_t out[32]) {
    uint64_t bits = c->n * 8;
    uint8_t pad = 0x80;
    s256_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->bl != 56) s256_update(c, &z, 1);
    uint8_t L[8];
    for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (56 - 8 * i));
    s256_update(c, L, 8);
    for (int i = 0; i < 8; i++) { out[i * 4] = (uint8_t)(c->h[i] >> 24); out[i * 4 + 1] = (uint8_t)(c->h[i] >> 16); out[i * 4 + 2] = (uint8_t)(c->h[i] >> 8); out[i * 4 + 3] = (uint8_t)c->h[i]; }
}

// PBKDF2-HMAC-SHA256 (RFC 8018) con un solo blocco d'uscita (32 byte). Gli stati interno ed esterno di HMAC
// (chiave XOR ipad / opad) si calcolano una volta: ogni giro costa due compressioni di SHA-256
void auth_pbkdf2_sha256(const void* pw, size_t pl, const void* salt, size_t sl, unsigned iter, uint8_t out[32]) {
    uint8_t key[64] = {0};
    if (pl > 64) auth_sha256(pw, pl, key);
    else memcpy(key, pw, pl);
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = key[i] ^ 0x36; opad[i] = key[i] ^ 0x5c; }
    Sha256 ci, co;
    s256_init(&ci); s256_update(&ci, ipad, 64);
    s256_init(&co); s256_update(&co, opad, 64);
    Sha256 c = ci;
    s256_update(&c, salt, sl);
    static const uint8_t one[4] = { 0, 0, 0, 1 };
    s256_update(&c, one, 4);
    uint8_t u[32], t[32];
    s256_final(&c, u);
    c = co; s256_update(&c, u, 32); s256_final(&c, u);
    memcpy(t, u, 32);
    for (unsigned k = 1; k < iter; k++) {
        c = ci; s256_update(&c, u, 32); s256_final(&c, u);
        c = co; s256_update(&c, u, 32); s256_final(&c, u);
        for (int i = 0; i < 32; i++) t[i] ^= u[i];
    }
    memcpy(out, t, 32);
    memset(key, 0, sizeof(key));
    memset(ipad, 0, sizeof(ipad));
    memset(opad, 0, sizeof(opad));
    memset(u, 0, sizeof(u));
}

static void password_hash(const char* salt_hex, const char* pw, char out[AUTH_HASH_MAX]) {
    uint8_t d[32];
    char h[65];
    auth_pbkdf2_sha256(pw, strlen(pw), salt_hex, strlen(salt_hex), AUTH_PBKDF2_ITER, d);
    hex(d, 32, h);
    snprintf(out, AUTH_HASH_MAX, "$p2$%u$%s", (unsigned)AUTH_PBKDF2_ITER, h);
    memset(d, 0, sizeof(d));
}

// giri di un hash "$p2$N$..." (0 = formato vecchio o non valido)
static unsigned hash_iter(const char* hash, const char** hexpart) {
    if (strncmp(hash, "$p2$", 4)) return 0;
    char* e;
    unsigned long it = strtoul(hash + 4, &e, 10);
    if (*e != '$' || strlen(e + 1) != 64 || it < 1000 || it > 50000000ul) return 0;
    if (hexpart) *hexpart = e + 1;
    return (unsigned)it;
}

bool auth_hash_is_current(const char* hash) { return hash_iter(hash, NULL) >= AUTH_PBKDF2_ITER; }

bool auth_random_bytes(uint8_t* out, size_t n) {
    bool ok = false;
#ifdef _WIN32
    ok = true;
    for (size_t i = 0; i < n && ok; i += 4) {
        unsigned int v;
        ok = rand_s(&v) == 0;
        memcpy(out + i, &v, n - i < 4 ? n - i : 4);
    }
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) { ok = read(fd, out, n) == (ssize_t)n; close(fd); }
#endif
    return ok;
}

static bool random_salt(char out[33]) {
    uint8_t r[16];
    // senza byte casuali veri niente sale (uno derivato dall'orologio sarebbe prevedibile): l'utente non si crea
    if (!auth_random_bytes(r, sizeof(r))) return false;
    hex(r, 16, out);
    return true;
}

// ── archivio degli utenti ───────────────────────────────────────

typedef struct { char db[SV_MAX_NAME_LEN], table[SV_MAX_NAME_LEN]; unsigned privs; } Grant;   // P3.12: nomi fino a 64 caratteri UTF-8
// P4.29: permessi su singole colonne (GRANT SELECT (a, b) ON db.t): lista a parte, le grant su tabella non cambiano
typedef struct { char db[SV_MAX_NAME_LEN], table[SV_MAX_NAME_LEN], col[SV_MAX_NAME_LEN]; unsigned privs; } ColGrant;
#define AUTH_COL_PRIVS (AUTH_SELECT | AUTH_INSERT | AUTH_UPDATE | AUTH_REFERENCES)
// native: SHA1(SHA1(password)) in esadecimale, per il login col protocollo MySQL (mysql_native_password)
// sha2: SHA256(SHA256(password)) per l'accesso veloce di caching_sha2_password, SOLO in memoria (come MySQL:
// si riempie a ogni verifica riuscita della password in chiaro e si svuota al riavvio)
typedef struct { char name[64], salt[33], hash[AUTH_HASH_MAX], native[41]; bool admin; Grant* g; int ng; ColGrant* cg; int ncg;
                 uint8_t sha2[32]; bool has_sha2; unsigned flags;
                 // P4.29: MAX_QUERIES_PER_HOUR, MAX_UPDATES_PER_HOUR, MAX_CONNECTIONS_PER_HOUR, MAX_USER_CONNECTIONS
                 // (0 = nessun limite). I contatori sono solo in memoria, come in MySQL, e atomici: le letture
                 // parallele contano senza il motore in esclusiva
                 unsigned lim[4]; atomic_uint used[3]; atomic_llong win; atomic_int conns;
                 char (*roles)[64]; int nroles; } User;   // P4.29: GRANT r TO u, i ruoli sono utenti con UF_ROLE
// P4.29: ACCOUNT LOCK, PASSWORD EXPIRE, REQUIRE SSL (sesto campo della riga "user"; le versioni vecchie lo ignorano).
// UF_ROLE: CREATE ROLE, sempre anche UF_LOCKED (un binario vecchio vede un utente bloccato, il lato sicuro)
enum { UF_LOCKED = 1u, UF_EXPIRED = 2u, UF_SSL = 4u, UF_ROLE = 8u, UF_ALL = 15u };
#define ROLE_DEPTH 4   // ruoli dentro ruoli: GRANT rifiuta catene più lunghe e i giri chiusi (a -> b -> a)
#define NO_LOGIN (UF_LOCKED | UF_ROLE)   // un ruolo non entra mai, anche se un file a mano togliesse UF_LOCKED
#define EXPIRED_MSG "You must reset your password using ALTER USER statement before executing this statement."


static User* g_users;
static int   g_nusers;
static char  g_path[600];

static User* find_user(const char* name) {
    for (int i = 0; name && i < g_nusers; i++) if (!strcasecmp(g_users[i].name, name)) return &g_users[i];
    return NULL;
}

// add/remove sui permessi di db.table.col; la voce senza permessi sparisce. false = memoria esaurita
static bool set_col_grant(User* u, const char* db, const char* table, const char* col, unsigned add, unsigned remove) {
    for (int k = 0; k < u->ncg; k++) {
        ColGrant* g = &u->cg[k];
        if (strcasecmp(g->db, db) || strcasecmp(g->table, table) || strcasecmp(g->col, col)) continue;
        g->privs = (g->privs | add) & ~remove;
        if (!g->privs) u->cg[k] = u->cg[--u->ncg];
        return true;
    }
    if (!add) return true;
    ColGrant* n = sv_realloc(u->cg, sizeof(ColGrant) * (size_t)(u->ncg + 1));
    if (!n) return false;
    u->cg = n;
    sv_strlcpy(n[u->ncg].db, SV_MAX_NAME_LEN, db);
    sv_strlcpy(n[u->ncg].table, SV_MAX_NAME_LEN, table);
    sv_strlcpy(n[u->ncg].col, SV_MAX_NAME_LEN, col);
    n[u->ncg++].privs = add;
    return true;
}

static unsigned long g_users_version;
// ── nomi nel file degli utenti ──────────────────────────────────
// I nomi di database e tabelle possono contenere spazi: nel file si scrivono con sv_name_encode (righe "grantx").
// Prima (righe "grant") erano scritti così com'erano e `t 255` tornava come tabella `t` con privilegi 255 (CR-C1)
#define name_encode sv_name_encode
#define name_decode sv_name_decode

static bool save_users(void) {
    g_users_version++;                    // anche se il salvataggio fallisce: gli utenti in memoria sono cambiati
    if (!g_path[0]) return false;
    char tmp[620];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_path);
    FILE* f = sv_fopen_private(tmp, "w");          // gli hash delle password: solo il proprietario
    if (!f) return false;
    fprintf(f, "# SegVault users: do not edit by hand while the database is running\n");
    for (int i = 0; i < g_nusers; i++) {
        User* u = &g_users[i];
        fprintf(f, "user %s %s %s %d %s %u %u %u %u %u\n", u->name, u->salt, u->hash, u->admin ? 1 : 0, u->native[0] ? u->native : "-",
                u->flags, u->lim[0], u->lim[1], u->lim[2], u->lim[3]);   // i binari vecchi leggono i primi sei campi
        for (int k = 0; k < u->ng; k++) {          // nomi codificati: uno spazio nel nome non sposta i campi (CR-C1)
            char db[3 * SV_MAX_NAME_LEN], tb[3 * SV_MAX_NAME_LEN];
            name_encode(u->g[k].db, db, sizeof(db));
            name_encode(u->g[k].table, tb, sizeof(tb));
            fprintf(f, "privs %s %s %s %u\n", u->name, db, tb, u->g[k].privs);   // non "grant…": vedi il caricamento
        }
        for (int k = 0; k < u->ncg; k++) {         // riga nuova: i binari vecchi la saltano (perdono solo quei permessi)
            char db[3 * SV_MAX_NAME_LEN], tb[3 * SV_MAX_NAME_LEN], cl[3 * SV_MAX_NAME_LEN];
            name_encode(u->cg[k].db, db, sizeof(db));
            name_encode(u->cg[k].table, tb, sizeof(tb));
            name_encode(u->cg[k].col, cl, sizeof(cl));
            fprintf(f, "colpriv %s %s %s %s %u\n", u->name, db, tb, cl, u->cg[k].privs);
        }
        for (int k = 0; k < u->nroles; k++) fprintf(f, "role %s %s\n", u->name, u->roles[k]);   // i binari vecchi la saltano
    }
    // ultima riga: il numero di utenti. Un file troncato si riconosce (senza utenti tutti sarebbero root)
    fprintf(f, "end %d\n", g_nusers);
    bool ok = fflush(f) == 0 && sv_fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    if (ok) ok = sv_replace_file(tmp, g_path) == 0;
    if (!ok) remove(tmp);
    return ok;
}

static User* add_user(const char* name) {
    User* nu = sv_realloc(g_users, sizeof(User) * (size_t)(g_nusers + 1));
    if (!nu) return NULL;
    g_users = nu;
    User* u = &g_users[g_nusers++];
    memset(u, 0, sizeof(*u));
    snprintf(u->name, sizeof(u->name), "%.63s", name);
    return u;
}

static bool has_role(const User* u, const char* r) {
    for (int k = 0; k < u->nroles; k++) if (!strcasecmp(u->roles[k], r)) return true;
    return false;
}
static bool add_role(User* u, const char* r) {
    if (has_role(u, r)) return true;
    char (*n)[64] = sv_realloc(u->roles, sizeof(*n) * (size_t)(u->nroles + 1));
    if (!n) return false;
    u->roles = n;
    snprintf(n[u->nroles++], 64, "%.63s", r);
    return true;
}
static void drop_role(User* u, const char* r) {
    for (int k = 0; k < u->nroles; k++)
        if (!strcasecmp(u->roles[k], r)) { memcpy(u->roles[k], u->roles[--u->nroles], 64); return; }
}
// DROP USER / DROP ROLE: chi aveva quel ruolo lo perde
static void remove_user(User* us) {
    char gone[64];
    memcpy(gone, us->name, sizeof(gone));
    free(us->g);
    free(us->cg);
    free(us->roles);
    *us = g_users[--g_nusers];
    for (int i = 0; i < g_nusers; i++) drop_role(&g_users[i], gone);
}

static char g_auth_err[300];
const char* auth_init_error(void) { return g_auth_err; }

bool auth_init(const char* data_dir) {
    auth_shutdown();
    g_auth_err[0] = '\0';
    snprintf(g_path, sizeof(g_path), "%.570s/users.dat", data_dir ? data_dir : ".");
    FILE* f = fopen(g_path, "r" SV_FE);
    if (!f) {
        // salvataggio interrotto fra il file temporaneo (completo, con fsync) e la sostituzione
        char tmp[620];
        snprintf(tmp, sizeof(tmp), "%s.tmp", g_path);
        FILE* t = fopen(tmp, "r" SV_FE);
        if (!t) return true;                     // nessun utente
        fclose(t);
        if (sv_replace_file(tmp, g_path) != 0) { snprintf(g_auth_err, sizeof(g_auth_err), "cannot rename %.200s", tmp); return false; }
        f = fopen(g_path, "r" SV_FE);
        if (!f) return true;
    }
    char line[2048];
    int end_count = -1;
    bool after_end = false;
    while (fgets(line, sizeof(line), f)) {
        if (end_count >= 0) { if (line[0] != '\n' && line[0] != '#') after_end = true; continue; }
        if (sscanf(line, "end %d", &end_count) == 1) continue;
        char a[64], b[SV_MAX_NAME_LEN], c[AUTH_HASH_MAX], d[80];
        int adm;
        unsigned pr, fl = 0, lm[4] = { 0, 0, 0, 0 };
        d[0] = '\0';
        int nf = sscanf(line, "user %63s %63s %95s %d %79s %u %u %u %u %u", a, b, c, &adm, d, &fl, &lm[0], &lm[1], &lm[2], &lm[3]);
        if (nf >= 4) {
            User* u = find_user(a) ? NULL : add_user(a);
            if (!u) continue;
            snprintf(u->salt, sizeof(u->salt), "%.32s", b);
            sv_strlcpy(u->hash, sizeof(u->hash), c);
            if (nf >= 5 && strlen(d) == 40) snprintf(u->native, sizeof(u->native), "%.40s", d);
            if (nf >= 6) u->flags = fl & UF_ALL;
            if (nf == 10) memcpy(u->lim, lm, sizeof(lm));
            u->admin = adm != 0;
        } else if (!strncmp(line, "grant", 5) || !strncmp(line, "privs ", 6)) {
            // "privs" (dalla 1.11): nomi codificati, tutti i 18 permessi. Non comincia per "grant": un binario vecchio
            // la salta invece di leggerla male, e perde quei permessi (il lato sicuro).
            // "grantx" (fino alla 1.10): nomi codificati, i 7 permessi storici; "grant" (fino alla 1.5): nomi così
            // come sono, accettati solo se la riga ha esattamente quattro campi (un nome con spazi la allungherebbe:
            // riga scartata, mai reinterpretata). Le due righe vecchie si espandono con auth_expand_legacy
            bool now = line[0] == 'p', enc = now || !strncmp(line, "grantx ", 7);
            char gb[3 * SV_MAX_NAME_LEN], gc[3 * SV_MAX_NAME_LEN];
            int used = 0;
            if (sscanf(line + (enc && !now ? 7 : 6), "%63s %578s %578s %u%n", a, gb, gc, &pr, &used) != 4) continue;
            const char* rest = line + (enc && !now ? 7 : 6) + used;
            while (*rest == ' ' || *rest == '\r' || *rest == '\n') rest++;
            bool ok = !*rest && (pr & ~(now ? AUTH_ALL : AUTH_LEGACY_ALL)) == 0;
            if (ok && enc) ok = name_decode(gb, SV_MAX_NAME_LEN) && name_decode(gc, SV_MAX_NAME_LEN);
            else if (ok) ok = strlen(gb) < SV_MAX_NAME_LEN && strlen(gc) < SV_MAX_NAME_LEN;
            if (!ok) {
                fprintf(stderr, "[SegVault] users file: ignoring an unreadable permission line for '%.63s'\n", a);
                continue;
            }
            sv_strlcpy(b, sizeof(b), gb);
            sv_strlcpy(c, sizeof(c), gc);
            User* u = find_user(a);
            Grant* ng = u ? sv_realloc(u->g, sizeof(Grant) * (size_t)(u->ng + 1)) : NULL;
            if (!ng) continue;
            u->g = ng;
            sv_strlcpy(ng[u->ng].db, SV_MAX_NAME_LEN, b);
            sv_strlcpy(ng[u->ng].table, SV_MAX_NAME_LEN, c);
            ng[u->ng].privs = now ? pr : auth_expand_legacy(pr);
            u->ng++;
        } else if (!strncmp(line, "colpriv ", 8)) {
            char gb[3 * SV_MAX_NAME_LEN], gc[3 * SV_MAX_NAME_LEN], gd[3 * SV_MAX_NAME_LEN];
            User* u = sscanf(line + 8, "%63s %578s %578s %578s %u", a, gb, gc, gd, &pr) == 5 ? find_user(a) : NULL;
            if (!u || !pr || (pr & ~AUTH_COL_PRIVS) || !name_decode(gb, SV_MAX_NAME_LEN) || !name_decode(gc, SV_MAX_NAME_LEN)
                || !name_decode(gd, SV_MAX_NAME_LEN) || !set_col_grant(u, gb, gc, gd, pr, 0))
                fprintf(stderr, "[SegVault] users file: ignoring an unreadable column permission line for '%.63s'\n", a);
        } else if (!strncmp(line, "role ", 5)) {
            User* u = sscanf(line + 5, "%63s %63s", a, b) == 2 ? find_user(a) : NULL;
            if (!u || !add_role(u, b)) fprintf(stderr, "[SegVault] users file: ignoring an unreadable role line for '%.63s'\n", a);
        }
        (void)d;
    }
    bool rd_err = ferror(f) != 0;
    fclose(f);
    // con la riga "end" (dalla 1.3) il file deve essere completo; senza, è di una versione precedente
    if (rd_err || after_end || (end_count >= 0 && end_count != g_nusers)) {
        snprintf(g_auth_err, sizeof(g_auth_err), "the users file %.200s is damaged or truncated: it was left unchanged", g_path);
        auth_shutdown();
        return false;
    }
    return true;
}

void auth_shutdown(void) {
    for (int i = 0; i < g_nusers; i++) { free(g_users[i].g); free(g_users[i].cg); free(g_users[i].roles); }
    free(g_users);
    g_users = NULL;
    g_nusers = 0;
}

bool auth_user_exists(const char* user) { return find_user(user) != NULL; }
bool auth_is_admin(const char* user) { User* u = find_user(user); return u && u->admin; }
bool auth_is_role(const char* user) { User* u = find_user(user); return u && (u->flags & UF_ROLE); }
int  auth_user_count(void) { return g_nusers; }
const char* auth_user_name(int i) { return i >= 0 && i < g_nusers ? g_users[i].name : NULL; }

int auth_login_native(const char* user, const uint8_t scramble[20], const uint8_t* resp, size_t rlen) {
    User* u = find_user(user);
    if (!u || (u->flags & NO_LOGIN)) return 0;   // bloccato: lo stesso "access denied" di una password sbagliata
    if (!u->native[0]) return -1;
    uint8_t stored[20];
    for (int i = 0; i < 20; i++) {
        unsigned v = 0;
        if (sscanf(u->native + i * 2, "%2x", &v) != 1) return 0;
        stored[i] = (uint8_t)v;
    }
    return native_ok(stored, scramble, resp, rlen) ? 1 : 0;
}

bool auth_login(const char* user, const char* password) {
    char salt[33], hash[AUTH_HASH_MAX];
    return auth_user_secret(user, salt, hash) && auth_password_matches(salt, hash, password);
}

bool auth_user_secret(const char* user, char salt[33], char hash[AUTH_HASH_MAX]) {
    User* u = find_user(user);
    if (!u || (u->flags & NO_LOGIN)) return false;
    memcpy(salt, u->salt, 33);
    memcpy(hash, u->hash, AUTH_HASH_MAX);
    return true;
}

bool auth_password_matches(const char* salt, const char* hash, const char* password) {
    if (!password || !salt || !hash) return false;
    const char* want;
    char h[65];
    unsigned it = hash_iter(hash, &want);
    if (it) {
        uint8_t d[32];
        auth_pbkdf2_sha256(password, strlen(password), salt, strlen(salt), it, d);
        hex(d, 32, h);
        memset(d, 0, sizeof(d));
    } else if (strlen(hash) == 64) {
        legacy_hash(salt, password, h);
        want = hash;
    } else return false;
    unsigned diff = 0;                            // confronto a tempo costante
    for (int i = 0; i < 64; i++) diff |= (unsigned)(h[i] ^ want[i]);
    memset(h, 0, sizeof(h));
    return diff == 0;
}

void auth_sha2_stage2(const char* password, uint8_t out[32]) {
    uint8_t s1[32];
    auth_sha256(password, strlen(password), s1);
    auth_sha256(s1, 32, out);
    memset(s1, 0, sizeof(s1));
}

// dopo una verifica riuscita della password in chiaro: si ricorda SHA256(SHA256(pw)) per caching_sha2 e, se
// l'hash è di un formato o di un numero di giri vecchio, lo si rifà (solo se nel frattempo non è cambiato)
bool auth_password_verified(const char* user, const char* salt, const char* hash, const char* password) {
    User* u = find_user(user);
    if (!u || strcmp(u->salt, salt) || strcmp(u->hash, hash)) return false;
    auth_sha2_stage2(password, u->sha2);
    u->has_sha2 = true;
    if (auth_hash_is_current(u->hash)) return false;
    password_hash(u->salt, password, u->hash);
    save_users();
    return true;
}

// caching_sha2_password, accesso veloce: risposta = SHA256(pw) XOR SHA256(SHA256(SHA256(pw)) + nonce).
// 1 = giusta, 0 = sbagliata, -2 = SHA256(SHA256(pw)) non in memoria: serve l'accesso completo
int auth_login_sha2(const char* user, const uint8_t nonce[20], const uint8_t* resp, size_t rlen) {
    User* u = find_user(user);
    if (!u || !u->has_sha2) return -2;            // utente sconosciuto: stesso percorso (nessun indizio dai tempi)
    if (u->flags & NO_LOGIN) return 0;
    return auth_sha2_check(u->sha2, nonce, resp, rlen) ? 1 : 0;
}

bool auth_sha2_check(const uint8_t stage2[32], const uint8_t nonce[20], const uint8_t* resp, size_t rlen) {
    if (rlen != 32) return false;
    uint8_t buf[52], x[32], cand[32], chk[32];
    memcpy(buf, stage2, 32);
    memcpy(buf + 32, nonce, 20);
    auth_sha256(buf, 52, x);
    for (int i = 0; i < 32; i++) cand[i] = resp[i] ^ x[i];
    auth_sha256(cand, 32, chk);
    unsigned diff = 0;
    for (int i = 0; i < 32; i++) diff |= (unsigned)(chk[i] ^ stage2[i]);
    return diff == 0;
}

bool auth_has_native(const char* user) { User* u = find_user(user); return u && u->native[0]; }
bool auth_requires_ssl(const char* user) { User* u = find_user(user); return u && (u->flags & UF_SSL); }
static bool expired_user(const char* user) { User* u = find_user(user); return u && (u->flags & UF_EXPIRED); }

// ── limiti di risorse (P4.29): una finestra di un'ora per utente, dal primo conteggio ──
static void limit_window(User* u) {
    long long now = (long long)time(NULL), w = atomic_load(&u->win);
    if (now - w >= 3600 && atomic_compare_exchange_strong(&u->win, &w, now))
        for (int k = 0; k < 3; k++) atomic_store(&u->used[k], 0u);
}
static bool limit_hit(User* u, int k, const char* what, char* err, size_t errn) {
    if (!u->lim[k] || atomic_fetch_add(&u->used[k], 1u) < u->lim[k]) return false;
    snprintf(err, errn, "User '%s' has exceeded the '%s' resource (current value: %u)", u->name, what, u->lim[k]);
    return true;
}
bool auth_stmt_limited(const char* user) { User* u = find_user(user); return u && (u->lim[0] | u->lim[1]); }
bool auth_count_stmt(const char* user, bool update, char* err, size_t errn) {
    User* u = find_user(user);
    if (!u || !(u->lim[0] | u->lim[1])) return true;
    limit_window(u);
    return !limit_hit(u, 0, "max_questions", err, errn) && !(update && limit_hit(u, 1, "max_updates", err, errn));
}
bool auth_conn_open(const char* user, char* err, size_t errn) {
    User* u = find_user(user);
    if (!u) return true;
    if (u->lim[2]) { limit_window(u); if (limit_hit(u, 2, "max_connections_per_hour", err, errn)) return false; }
    int was = atomic_fetch_add(&u->conns, 1);
    if (u->lim[3] && was >= (int)u->lim[3]) {
        atomic_fetch_sub(&u->conns, 1);
        snprintf(err, errn, "User %s already has more than 'max_user_connections' active connections", u->name);
        return false;
    }
    return true;
}
void auth_conn_close(const char* user) {
    User* u = find_user(user);
    if (u && atomic_load(&u->conns) > 0) atomic_fetch_sub(&u->conns, 1);   // (utente ricreato nel frattempo: mai sotto zero)
}

unsigned long auth_users_version(void) { return g_users_version; }   // cambia a ogni modifica degli utenti

// i permessi effettivi sono quelli dell'utente più quelli dei suoi ruoli (tutti attivi: niente SET ROLE)
#define EACH_ROLE(u, depth, r) \
    for (int ri_ = 0; (depth) < ROLE_DEPTH && ri_ < (u)->nroles; ri_++) \
        for (const User* r = find_user((u)->roles[ri_]); r && (r->flags & UF_ROLE); r = NULL)

static unsigned privs_of(const User* u, const char* db, const char* table, int depth) {
    if (u->admin) return AUTH_ALL;
    unsigned p = 0;
    for (int k = 0; k < u->ng; k++) {
        const Grant* g = &u->g[k];
        bool dbok = !strcmp(g->db, "*") || (db && !strcasecmp(g->db, db));
        bool tok = !strcmp(g->table, "*") || (table && strcmp(table, "*") && !strcasecmp(g->table, table));
        if (dbok && tok) p |= g->privs;
    }
    EACH_ROLE(u, depth, r) p |= privs_of(r, db, table, depth + 1);
    return p;
}
unsigned auth_privs(const char* user, const char* db, const char* table) {
    if (!user || !user[0]) return AUTH_ALL;
    User* u = find_user(user);
    return u ? privs_of(u, db, table, 0) : 0;
}

// permessi sulle colonne (solo quelli dati per colonna: chi chiama guarda prima la tabella)
static unsigned col_privs_of(const User* u, const char* db, const char* table, const char* col, int depth) {
    unsigned p = 0;
    for (int k = 0; k < u->ncg; k++) {
        const ColGrant* g = &u->cg[k];
        if (!strcasecmp(g->db, db) && !strcasecmp(g->table, table) && (!col || !strcasecmp(g->col, col))) p |= g->privs;
    }
    EACH_ROLE(u, depth, r) p |= col_privs_of(r, db, table, col, depth + 1);
    return p;
}
unsigned auth_col_privs(const char* user, const char* db, const char* table, const char* col) {
    User* u = user && user[0] ? find_user(user) : NULL;
    return u ? col_privs_of(u, db, table, col, 0) : 0;
}
unsigned auth_col_any(const char* user, const char* db, const char* table) { return auth_col_privs(user, db, table, NULL); }

unsigned auth_grant_on(const char* user, const char* db, const char* table) {
    User* u = find_user(user);
    for (int k = 0; u && k < u->ng; k++)
        if (!strcasecmp(u->g[k].db, db) && !strcasecmp(u->g[k].table, table)) return u->g[k].privs;
    return 0;
}

int auth_grant_count(const char* user) { User* u = find_user(user); return u ? u->ng : 0; }

static bool is_routine_grant(const char* t) { return t[0] == AUTH_PROC_TAG || t[0] == AUTH_FUNC_TAG; }

bool auth_grant_at(const char* user, int i, char* db, char* table, unsigned* privs) {
    User* u = find_user(user);
    if (!u || i < 0 || i >= u->ng || is_routine_grant(u->g[i].table)) return false;
    sv_strlcpy(db, SV_MAX_NAME_LEN, u->g[i].db);
    sv_strlcpy(table, SV_MAX_NAME_LEN, u->g[i].table);
    *privs = u->g[i].privs;
    return true;
}

// qualche permesso nel database (anche solo su una tabella)?
static bool any_of(const User* u, const char* db, int depth) {
    if (u->admin) return true;
    for (int k = 0; k < u->ng; k++)
        if (u->g[k].privs && (!strcmp(u->g[k].db, "*") || !strcasecmp(u->g[k].db, db))) return true;
    for (int k = 0; k < u->ncg; k++) if (!strcasecmp(u->cg[k].db, db)) return true;
    EACH_ROLE(u, depth, r) if (any_of(r, db, depth + 1)) return true;
    return false;
}
static bool any_in_db(const char* user, const char* db) {
    if (!user || !user[0]) return true;
    User* u = find_user(user);
    return u && any_of(u, db, 0);
}

bool auth_can_see_db(const char* user, const char* db) { return any_in_db(user, db); }

// il permesso bit su qualcosa del database db, anche su una sola tabella (EXECUTE, LOCK TABLES: non riguardano una
// tabella); le grant su una routine valgono solo per quella
static bool bit_of(const User* u, const char* db, unsigned bit, int depth) {
    if (u->admin) return true;
    for (int k = 0; k < u->ng; k++)
        if ((u->g[k].privs & bit) && !is_routine_grant(u->g[k].table) && (!strcmp(u->g[k].db, "*") || !strcasecmp(u->g[k].db, db)))
            return true;
    EACH_ROLE(u, depth, r) if (bit_of(r, db, bit, depth + 1)) return true;
    return false;
}
static bool bit_in_db(const char* user, const char* db, unsigned bit) {
    if (!user || !user[0]) return true;
    User* u = find_user(user);
    return u && bit_of(u, db, bit, 0);
}

bool auth_routine_ok(const char* user, const char* db, const char* name, bool is_function, unsigned priv) {
    char key[SV_MAX_NAME_LEN];
    snprintf(key, sizeof(key), "%c%s", is_function ? AUTH_FUNC_TAG : AUTH_PROC_TAG, name ? name : "");
    if (auth_privs(user, db, key) & priv) return true;
    return priv == AUTH_EXECUTE && db && db[0] && bit_in_db(user, db, priv);   // EXECUTE su una tabella: righe vecchie
}

static const char* const PRIV_NAMES[AUTH_NPRIVS] = {
    "SELECT", "INSERT", "UPDATE", "DELETE", "CREATE", "DROP", "ALTER", "EXECUTE", "ALTER ROUTINE", "CREATE ROUTINE",
    "CREATE VIEW", "SHOW VIEW", "TRIGGER", "INDEX", "REFERENCES", "EVENT", "LOCK TABLES", "CREATE TEMPORARY TABLES"
};

unsigned auth_legacy_groups(unsigned old) {
    unsigned p = old & AUTH_LEGACY_ALL;
    if (p & AUTH_CREATE) p |= AUTH_CREATE_ROUTINE | AUTH_CREATE_VIEW | AUTH_EVENT | AUTH_CREATE_TMP;
    if (p & AUTH_DROP) p |= AUTH_ALTER_ROUTINE;
    if (p & AUTH_ALTER) p |= AUTH_INDEX | AUTH_TRIGGER;
    return p;
}

unsigned auth_legacy_view(unsigned p) {
    unsigned v = 0;
    for (int i = 0; i < 7; i++) if ((p & auth_legacy_groups(1u << i)) == auth_legacy_groups(1u << i)) v |= 1u << i;
    return v;
}

unsigned auth_expand_legacy(unsigned old) {
    unsigned p = auth_legacy_groups(old);
    if ((old & AUTH_LEGACY_ALL) == AUTH_LEGACY_ALL) return AUTH_ALL;
    if (p) p |= AUTH_EXECUTE | AUTH_SHOW_VIEW | AUTH_LOCK_TABLES | AUTH_REFERENCES;   // prima bastava un permesso qualsiasi
    if (old & AUTH_DROP) p |= AUTH_EVENT;                                            // e DROP EVENT voleva DROP
    return p;
}

const char* auth_priv_name(unsigned bit) {
    for (int i = 0; i < AUTH_NPRIVS; i++) if (bit == (1u << i)) return PRIV_NAMES[i];
    return "?";
}

static void privs_text(unsigned p, char* out, size_t n) {
    if ((p & AUTH_ALL) == AUTH_ALL) { snprintf(out, n, "ALL PRIVILEGES"); return; }
    size_t l = 0;
    out[0] = '\0';
    for (int i = 0; i < AUTH_NPRIVS; i++)
        if (p & (1u << i)) l += (size_t)snprintf(out + l, l < n ? n - l : 0, "%s%s", l ? ", " : "", PRIV_NAMES[i]);
    if (!l) snprintf(out, n, "USAGE");
}

// ── risultati ───────────────────────────────────────────────────

static QueryResult* res_new(int ncols, const char* const* names) {
    QueryResult* r = sv_calloc(1, sizeof(QueryResult));
    if (!r) return NULL;
    r->success = true;
    if (ncols) {
        r->col_names = sv_calloc((size_t)ncols, sizeof(char*));
        r->col_types = sv_calloc((size_t)ncols, sizeof(char*));
        r->num_cols = ncols;
        for (int i = 0; i < ncols && r->col_names && r->col_types; i++) { r->col_names[i] = sv_strdup(names[i]); r->col_types[i] = sv_strdup("TEXT"); }
    }
    return r;
}

static void res_row(QueryResult* r, const char* const* v) {
    Row* rows = sv_realloc(r->rows, sizeof(Row) * (size_t)(r->num_rows + 1));
    if (!rows) return;
    r->rows = rows;
    if (db_row_set(&r->rows[r->num_rows], r->num_cols, v, NULL)) r->num_rows++;
}

static QueryResult* res_err(const char* fmt, const char* a) {
    QueryResult* r = res_new(0, NULL);
    if (!r) return NULL;
    r->success = false;
    snprintf(r->error, sizeof(r->error), fmt, a ? a : "");
    return r;
}

// ── istruzioni di gestione ──────────────────────────────────────

typedef struct { const TokenList* t; int i; } Cur;

static const Token* tk(Cur* c) { return c->i < c->t->count ? &c->t->tokens[c->i] : NULL; }
static bool at_end(Cur* c) { const Token* t = tk(c); return !t || t->type == TOK_EOF || t->type == TOK_SEMICOLON; }
static bool word(Cur* c, const char* w) {
    const Token* t = tk(c);
    if (t && t->type != TOK_STRING && t->text && !strcasecmp(t->text, w)) { c->i++; return true; }
    return false;
}
static bool name(Cur* c, char* out, size_t n) {          // nome: identificatore o stringa
    const Token* t = tk(c);
    if (!t || at_end(c) || !t->text || !t->text[0]) return false;
    if (t->type != TOK_IDENTIFIER && t->type != TOK_STRING && !isalpha((unsigned char)t->text[0])) return false;
    snprintf(out, n, "%s", t->text);
    c->i++;
    // 'utente'@'host' di MySQL: l'host si accetta e si ignora (il lexer legge @'host' come un nome solo)
    const Token* h = tk(c);
    if (h && !at_end(c) && h->type == TOK_IDENTIFIER && h->text && h->text[0] == '@' && h->text[1] != '@') c->i++;
    return true;
}
static bool valid_user_name(const char* s) {
    if (!s[0] || strlen(s) > 63) return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '_' && *s != '.' && *s != '-') return false;
    return true;
}

// legge le parole di w ("CREATE TEMPORARY TABLES") una per token; se non combaciano tutte non consuma niente
static bool words(Cur* c, const char* w) {
    int start = c->i;
    while (*w) {
        char one[16];
        size_t n = strcspn(w, " ");
        snprintf(one, sizeof(one), "%.*s", (int)n, w);
        if (!word(c, one)) { c->i = start; return false; }
        w += n + (w[n] == ' ');
    }
    return true;
}

// lista di permessi: ALL [PRIVILEGES] | SELECT, CREATE VIEW, ..., GRANT OPTION. Vince il nome più lungo che combacia
// ("CREATE VIEW" prima di "CREATE"); GRANT OPTION non è un bit: accende *option
// P4.29: SELECT (a, b), INSERT (c), UPDATE (...), REFERENCES (...) vanno in cols/ncols (MAX_COLSPEC al più)
typedef struct { unsigned priv; char col[SV_MAX_NAME_LEN]; } ColSpec;
enum { MAX_COLSPEC = 64 };
static bool col_list(Cur* c, unsigned bit, ColSpec* cols, int* ncols) {
    if (!(bit & AUTH_COL_PRIVS)) return false;
    c->i++;
    do {
        if (*ncols == MAX_COLSPEC || !name(c, cols[*ncols].col, SV_MAX_NAME_LEN)) return false;
        cols[(*ncols)++].priv = bit;
    } while (tk(c) && tk(c)->type == TOK_COMMA && (c->i++, true));
    if (!tk(c) || tk(c)->type != TOK_RPAREN) return false;
    c->i++;
    return true;
}

static bool priv_list(Cur* c, unsigned* out, bool* option, ColSpec* cols, int* ncols) {
    *out = 0;
    *ncols = 0;
    if (word(c, "ALL")) { word(c, "PRIVILEGES"); *out = AUTH_ALL; return true; }
    do {
        int best = -1, best_end = c->i, start = c->i;
        for (int i = 0; i < AUTH_NPRIVS; i++) {
            if (words(c, PRIV_NAMES[i]) && c->i > best_end) { best = i; best_end = c->i; }
            c->i = start;
        }
        if (best >= 0) {
            c->i = best_end;
            if (tk(c) && tk(c)->type == TOK_LPAREN) { if (!col_list(c, 1u << best, cols, ncols)) return false; }
            else *out |= 1u << best;
        }
        else if (words(c, "GRANT OPTION")) *option = true;
        else return false;
    } while (tk(c) && tk(c)->type == TOK_COMMA && (c->i++, true));
    return true;
}

// destinazione: *.* | db.* | db.tabella | tabella (database corrente)
static bool target(Cur* c, const char* cur_db, char* db, char* table) {
    const Token* t = tk(c);
    if (!t) return false;
    char first[SV_MAX_NAME_LEN];
    if (t->type == TOK_STAR) { snprintf(first, sizeof(first), "*"); c->i++; }
    else if (!name(c, first, sizeof(first))) return false;
    t = tk(c);
    if (t && t->type == TOK_DOT) {
        c->i++;
        t = tk(c);
        if (t && t->type == TOK_STAR) { snprintf(table, SV_MAX_NAME_LEN, "*"); c->i++; }
        else if (!name(c, table, SV_MAX_NAME_LEN)) return false;
        sv_strlcpy(db, SV_MAX_NAME_LEN, first);
        return !(db[0] == '*' && table[0] != '*');
    }
    if (!strcmp(first, "*")) {            // * = tutte le tabelle del database corrente
        if (!cur_db || !cur_db[0]) return false;
        sv_strlcpy(db, SV_MAX_NAME_LEN, cur_db);
        snprintf(table, SV_MAX_NAME_LEN, "*");
        return true;
    }
    if (!cur_db || !cur_db[0]) return false;
    sv_strlcpy(db, SV_MAX_NAME_LEN, cur_db);
    sv_strlcpy(table, SV_MAX_NAME_LEN, first);
    return true;
}

static void set_grant(User* u, const char* db, const char* table, unsigned add, unsigned remove) {
    for (int k = 0; k < u->ng; k++)
        if (!strcasecmp(u->g[k].db, db) && !strcasecmp(u->g[k].table, table)) {
            u->g[k].privs = (u->g[k].privs | add) & ~remove;
            if (!u->g[k].privs) { u->g[k] = u->g[u->ng - 1]; u->ng--; }
            return;
        }
    if (!add) return;
    Grant* ng = sv_realloc(u->g, sizeof(Grant) * (size_t)(u->ng + 1));
    if (!ng) return;
    u->g = ng;
    sv_strlcpy(ng[u->ng].db, SV_MAX_NAME_LEN, db);
    sv_strlcpy(ng[u->ng].table, SV_MAX_NAME_LEN, table);
    ng[u->ng].privs = add;
    u->ng++;
}

// GRANT SELECT (`a`, `b`), INSERT (`a`) ON `db`.`t` TO u: una riga per tabella, come MySQL
static void col_grant_rows(QueryResult* r, const User* u) {
    for (int k = 0; k < u->ncg; k++) {
        const ColGrant* g = &u->cg[k];
        bool seen = false;
        for (int j = 0; j < k && !seen; j++) seen = !strcasecmp(u->cg[j].db, g->db) && !strcasecmp(u->cg[j].table, g->table);
        if (seen) continue;
        char line[4096];
        size_t l = 0, n = sizeof(line);
#define PUT(...) (l += (size_t)snprintf(line + (l < n ? l : n - 1), l < n ? n - l : 1, __VA_ARGS__))
        PUT("GRANT");
        int groups = 0;
        for (int b = 0; b < AUTH_NPRIVS; b++) {
            if (!((1u << b) & AUTH_COL_PRIVS)) continue;
            int cols = 0;
            for (int j = k; j < u->ncg; j++) {
                const ColGrant* h = &u->cg[j];
                if (!(h->privs & (1u << b)) || strcasecmp(h->db, g->db) || strcasecmp(h->table, g->table)) continue;
                if (!cols++) PUT("%s %s (", groups++ ? "," : "", PRIV_NAMES[b]);
                else PUT(", ");
                PUT("`%s`", h->col);
            }
            if (cols) PUT(")");
        }
        PUT(" ON `%s`.`%s` TO %s", g->db, g->table, u->name);
#undef PUT
        const char* v[1] = { line };
        res_row(r, v);
    }
}

static void grant_rows(QueryResult* r, const User* u) {
    char line[2 * SV_MAX_NAME_LEN + 400], p[256];
    if (u->admin) {
        snprintf(line, sizeof(line), "GRANT ALL PRIVILEGES ON *.* TO %s WITH GRANT OPTION", u->name);
        const char* v[1] = { line };
        res_row(r, v);
    }
    for (int k = 0; k < u->ng; k++) {
        privs_text(u->g[k].privs, p, sizeof(p));
        // nomi tra backtick come MySQL: chi riesegue SHOW GRANTS (copia degli utenti, script) non deve eseguire
        // un nome come "x.* TO bob; DROP DATABASE y; --" come SQL
        char qd[SV_MAX_NAME_LEN + 3], qt[SV_MAX_NAME_LEN + 3];
        if (strcmp(u->g[k].db, "*")) snprintf(qd, sizeof(qd), "`%s`", u->g[k].db); else snprintf(qd, sizeof(qd), "*");
        const char* t = u->g[k].table, *kind = t[0] == AUTH_PROC_TAG ? "PROCEDURE " : t[0] == AUTH_FUNC_TAG ? "FUNCTION " : "";
        if (kind[0]) t++;
        if (strcmp(t, "*")) snprintf(qt, sizeof(qt), "`%s`", t); else snprintf(qt, sizeof(qt), "*");
        snprintf(line, sizeof(line), "GRANT %s ON %s%s.%s TO %s", p, kind, qd, qt, u->name);
        const char* v[1] = { line };
        res_row(r, v);
    }
    col_grant_rows(r, u);
    if (!u->admin && !u->ng && !u->ncg) {
        snprintf(line, sizeof(line), "GRANT USAGE ON *.* TO %s", u->name);
        const char* v[1] = { line };
        res_row(r, v);
    }
    for (int k = 0; k < u->nroles; k++) {          // una riga per ruolo (MySQL le unisce): rieseguibili così come sono
        snprintf(line, sizeof(line), "GRANT `%s` TO %s", u->roles[k], u->name);
        const char* v[1] = { line };
        res_row(r, v);
    }
}

// ── operazioni tipizzate (CR-M11): le istruzioni SQL qui sotto e le db_user_* / db_grant di db_api.h passano da
// qui, quindi i controlli (amministratore, nome valido, il proprio utente) sono scritti una volta sola ──

static bool deny(char* err, size_t n, const char* msg) { snprintf(err, n, "%s", msg); return false; }

typedef struct { const char* pw; bool native; int lock, expire, ssl; long long lim[4]; } AcctOpts;   // -1 = invariato
#define ACCT_KEEP -1, -1, -1, { -1, -1, -1, -1 }

// CREATE / ALTER USER e SET PASSWORD. Chi non è amministratore cambia solo la propria password (anche scaduta);
// chi ha la password scaduta non fa altro finché non la cambia (come MySQL, errore 1820)
static bool user_apply(const char* session_user, const char* name, bool create, bool if_not_exists, const AcctOpts* o,
                       char* err, size_t errn) {
    bool self = session_user && session_user[0] && name && !strcasecmp(session_user, name);
    bool own_pw = self && !create && o->pw && o->lock < 0 && o->expire < 0 && o->ssl < 0 && (o->lim[0] & o->lim[1] & o->lim[2] & o->lim[3]) < 0;
    bool admin = !session_user || !session_user[0] || auth_is_admin(session_user);
    if (!own_pw && session_user && expired_user(session_user)) return deny(err, errn, EXPIRED_MSG);
    if (!admin && !own_pw) return deny(err, errn, "Access denied: only administrators can manage users");
    if (!name || !valid_user_name(name)) return deny(err, errn, "Expected a user name (letters, digits, _ . -)");
    if (!o->pw && create) return deny(err, errn, "Expected IDENTIFIED BY 'password'");
    if (o->pw && strlen(o->pw) < 4) return deny(err, errn, "The password needs at least 4 characters");
    if (o->pw && strlen(o->pw) >= 256) return deny(err, errn, "The password is too long (up to 255 bytes)");
    if (self && o->lock == 1) return deny(err, errn, "You cannot lock your own user");
    User* us = find_user(name);
    if (us && (us->flags & UF_ROLE)) { snprintf(err, errn, "'%.63s' is a role: roles cannot log in", name); return false; }
    if (create && us) { if (if_not_exists) return true; snprintf(err, errn, "User '%.63s' already exists", name); return false; }
    if (!create && !us) { snprintf(err, errn, "User '%.63s' does not exist", name); return false; }
    char salt[33];
    if (o->pw && !random_salt(salt)) return deny(err, errn, "Cannot get random bytes from the system for the password salt");
    if (!us) us = add_user(name);
    if (!us) return deny(err, errn, "Out of memory");
    if (o->pw) {
        memcpy(us->salt, salt, sizeof(us->salt));
        password_hash(us->salt, o->pw, us->hash);
        auth_sha2_stage2(o->pw, us->sha2);
        us->has_sha2 = true;
        us->native[0] = '\0';
        us->flags &= ~UF_EXPIRED;
        if (o->native) {
            uint8_t s1[20], s2[20];
            auth_sha1(o->pw, strlen(o->pw), s1);
            auth_sha1(s1, 20, s2);
            hex(s2, 20, us->native);
            memset(s1, 0, sizeof(s1));
        }
    }
    if (o->lock >= 0)   us->flags = o->lock   ? us->flags | UF_LOCKED  : us->flags & ~UF_LOCKED;
    if (o->expire >= 0) us->flags = o->expire ? us->flags | UF_EXPIRED : us->flags & ~UF_EXPIRED;
    if (o->ssl >= 0)    us->flags = o->ssl    ? us->flags | UF_SSL     : us->flags & ~UF_SSL;
    for (int k = 0; k < 4; k++)
        if (o->lim[k] >= 0) { us->lim[k] = (unsigned)o->lim[k]; if (k < 3) atomic_store(&us->used[k], 0u); }  // come MySQL: un nuovo limite azzera il contatore
    return save_users() || deny(err, errn, "Cannot write the users file");
}

bool auth_user_set(const char* session_user, const char* name, const char* pw, bool create, bool if_not_exists,
                   bool native, char* err, size_t errn) {
    if (!pw) return deny(err, errn, "The password needs at least 4 characters");
    AcctOpts o = { pw, native, ACCT_KEEP };
    return user_apply(session_user, name, create, if_not_exists, &o, err, errn);
}

bool auth_user_drop(const char* session_user, const char* name, bool if_exists, char* err, size_t errn) {
    bool admin = !session_user || !session_user[0] || auth_is_admin(session_user);
    if (!admin) return deny(err, errn, "Access denied: only administrators can manage users");
    if (!name || !valid_user_name(name)) return deny(err, errn, "Expected a user name (letters, digits, _ . -)");
    User* us = find_user(name);
    if (!us) { if (if_exists) return true; snprintf(err, errn, "User '%.63s' does not exist", name); return false; }
    if (session_user && !strcasecmp(session_user, name)) return deny(err, errn, "You cannot drop your own user");
    remove_user(us);   // anche un ruolo, come MySQL
    return save_users() || deny(err, errn, "Cannot write the users file");
}

// GRANT / REVOKE priv (colonne) ON db.table: il chiamante ha già controllato che session_user sia amministratore
static bool col_grant(bool grant, const char* db, const char* table, const ColSpec* cols, int n, const char* name, char* err, size_t errn) {
    if (!strcmp(db, "*") || !strcmp(table, "*") || is_routine_grant(table)) return deny(err, errn, "Column privileges need ON db.table");
    User* us = find_user(name);
    if (!us) { snprintf(err, errn, "User '%.63s' does not exist: CREATE USER first", name); return false; }
    for (int i = 0; i < n; i++)
        if (!set_col_grant(us, db, table, cols[i].col, grant ? cols[i].priv : 0, grant ? 0 : cols[i].priv)) return deny(err, errn, "Out of memory");
    return save_users() || deny(err, errn, "Cannot write the users file");
}

bool auth_grant(const char* session_user, bool grant, unsigned privs, const char* db, const char* table, bool option,
                const char* name, char* err, size_t errn) {
    bool admin = !session_user || !session_user[0] || auth_is_admin(session_user);
    if (!admin) return deny(err, errn, "Access denied: only administrators can grant or revoke");
    if (!db || !table || !db[0] || !table[0] || (!strcmp(db, "*") && strcmp(table, "*")))
        return deny(err, errn, "Expected ON *.*, ON db.*, ON db.table or ON table");
    if (strlen(db) >= SV_MAX_NAME_LEN || strlen(table) >= SV_MAX_NAME_LEN) return deny(err, errn, "Database or table name too long");
    if (privs & ~AUTH_ALL) return deny(err, errn, "Unknown privilege");
    if (is_routine_grant(table) && (!strcmp(db, "*") || !table[1] || (privs & ~(AUTH_EXECUTE | AUTH_ALTER_ROUTINE)) || option))
        return deny(err, errn, "ON PROCEDURE / FUNCTION takes db.name and only EXECUTE, ALTER ROUTINE");
    if (!privs && !option) return deny(err, errn, "Expected privileges: ALL or SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, ALTER, EXECUTE, ALTER ROUTINE, CREATE ROUTINE, CREATE VIEW, SHOW VIEW, TRIGGER, INDEX, REFERENCES, EVENT, LOCK TABLES, CREATE TEMPORARY TABLES, GRANT OPTION");
    if (!name || !name[0]) return deny(err, errn, grant ? "Expected TO user" : "Expected FROM user");
    User* us = find_user(name);
    if (!us) { snprintf(err, errn, "User '%.63s' does not exist: CREATE USER first", name); return false; }
    if (option) {
        if (strcmp(db, "*") || strcmp(table, "*")) return deny(err, errn, "GRANT OPTION applies to *.* only");
        if (grant && (us->flags & UF_ROLE)) return deny(err, errn, "A role cannot hold GRANT OPTION: give it to the user");
        if (!grant && session_user && !strcasecmp(session_user, name)) return deny(err, errn, "You cannot remove your own administrator rights");
        us->admin = grant;
    }
    if (privs) set_grant(us, db, table, grant ? privs : 0, grant ? 0 : privs);
    for (int k = us->ncg - 1; !grant && k >= 0; k--)   // REVOKE sulla tabella toglie anche quei permessi dalle colonne (MySQL)
        if (!strcasecmp(us->cg[k].db, db) && !strcasecmp(us->cg[k].table, table)) set_col_grant(us, db, table, us->cg[k].col, 0, privs);
    return save_users() || deny(err, errn, "Cannot write the users file");
}

// utente di CREATE / ALTER / DROP USER: un nome, oppure USER() / CURRENT_USER[()] per quello della sessione
static bool user_ref(Cur* c, const char* session_user, char* out, size_t n) {
    const Token* t = tk(c);
    const Token* nx = t && !at_end(c) && c->i + 1 < c->t->count ? &c->t->tokens[c->i + 1] : NULL;
    bool cu = t && t->type != TOK_STRING && t->text && !strcasecmp(t->text, "CURRENT_USER");
    if ((cu || (t && t->type != TOK_STRING && t->text && !strcasecmp(t->text, "USER"))) && nx && nx->type == TOK_LPAREN) {
        if (c->i + 2 >= c->t->count || c->t->tokens[c->i + 2].type != TOK_RPAREN) return false;
        c->i += 3;
        cu = true;
    } else if (cu) c->i++;
    if (cu) { if (!session_user || !session_user[0]) return false; snprintf(out, n, "%s", session_user); return true; }
    return name(c, out, n) && valid_user_name(out);
}

// IDENTIFIED [WITH plugin] BY 'password' (IDENTIFIED già letto): mysql_native_password conserva anche SHA1(SHA1(pw))
// per i client MySQL che non conoscono caching_sha2_password (è un hash veloce senza sale: solo se chiesto)
static bool identified(Cur* c, char* pw, AcctOpts* o, char* err, size_t errn) {
    if (word(c, "WITH")) {
        char plugin[64];
        if (!name(c, plugin, sizeof(plugin))) return deny(err, errn, "Expected an authentication plugin after WITH");
        if (!strcasecmp(plugin, "mysql_native_password")) o->native = true;
        else if (strcasecmp(plugin, "caching_sha2_password") && strcasecmp(plugin, "sha256_password")) {
            snprintf(err, errn, "Unknown authentication plugin '%.63s' (use caching_sha2_password or mysql_native_password)", plugin);
            return false;
        }
    }
    if (!word(c, "BY") || !tk(c) || tk(c)->type != TOK_STRING) return deny(err, errn, "Expected IDENTIFIED BY 'password'");
    sv_strlcpy(pw, 256, tk(c)->text);
    c->i++;
    o->pw = pw;
    return true;
}

// [REQUIRE NONE | SSL] [WITH limiti] [PASSWORD EXPIRE [DEFAULT | NEVER]] [ACCOUNT LOCK | UNLOCK], in qualsiasi ordine. Il resto
// si rifiuta con un messaggio chiaro: mai una clausola accettata e ignorata
static bool acct_options(Cur* c, AcctOpts* o, char* err, size_t errn) {
    while (!at_end(c)) {
        if (word(c, "REQUIRE")) {
            if (word(c, "NONE")) o->ssl = 0;
            else if (word(c, "SSL")) o->ssl = 1;
            else return deny(err, errn, "Only REQUIRE SSL or REQUIRE NONE is supported (not X509, ISSUER, SUBJECT or CIPHER)");
        } else if (word(c, "ACCOUNT")) {
            if (word(c, "LOCK")) o->lock = 1;
            else if (word(c, "UNLOCK")) o->lock = 0;
            else return deny(err, errn, "Expected ACCOUNT LOCK or ACCOUNT UNLOCK");
        } else if (word(c, "PASSWORD")) {
            if (!word(c, "EXPIRE")) return deny(err, errn, "Only PASSWORD EXPIRE [DEFAULT | NEVER] is supported (no password history or reuse rules)");
            if (word(c, "INTERVAL")) return deny(err, errn, "PASSWORD EXPIRE INTERVAL is not supported: passwords never expire by themselves");
            if (!word(c, "NEVER") && !word(c, "DEFAULT")) o->expire = 1;   // NEVER / DEFAULT: già così, nessuna scadenza automatica
        } else if (word(c, "WITH")) {          // WITH MAX_QUERIES_PER_HOUR n [MAX_UPDATES_PER_HOUR n ...] (0 = nessun limite)
            static const char* const lims[4] = { "MAX_QUERIES_PER_HOUR", "MAX_UPDATES_PER_HOUR", "MAX_CONNECTIONS_PER_HOUR", "MAX_USER_CONNECTIONS" };
            int got = 0;
            for (;;) {
                int k = 0;
                while (k < 4 && !word(c, lims[k])) k++;
                if (k == 4) break;
                const Token* t = tk(c);
                char* end = NULL;
                long long v = t && t->type == TOK_INTEGER && t->text ? strtoll(t->text, &end, 10) : -1;
                if (v < 0 || v > 4000000000LL || !end || *end) { snprintf(err, errn, "Expected a whole number after %s", lims[k]); return false; }
                c->i++;
                o->lim[k] = v;
                got++;
            }
            if (!got) return deny(err, errn, "Expected WITH MAX_QUERIES_PER_HOUR, MAX_UPDATES_PER_HOUR, MAX_CONNECTIONS_PER_HOUR or MAX_USER_CONNECTIONS n");
        } else {
            const Token* t = tk(c);
            snprintf(err, errn, "'%.40s' is not supported here (expected IDENTIFIED BY, REQUIRE, PASSWORD EXPIRE or ACCOUNT LOCK)",
                     t && t->text ? t->text : "?");
            return false;
        }
    }
    return true;
}

// RENAME USER a TO b [, c TO d ...]: tutto o niente (si controllano tutte le coppie prima di cambiare un nome)
static bool rename_users(Cur* c, const char* session_user, char* err, size_t errn) {
    enum { MAXR = 32 };
    char from[MAXR][SV_MAX_NAME_LEN], to[MAXR][SV_MAX_NAME_LEN];
    int n = 0;
    do {
        if (n == MAXR) return deny(err, errn, "Too many users in one RENAME USER (up to 32)");
        if (!name(c, from[n], sizeof(from[n])) || !word(c, "TO") || !name(c, to[n], sizeof(to[n])))
            return deny(err, errn, "Expected RENAME USER old TO new [, old2 TO new2 ...]");
        if (!valid_user_name(to[n]) || strlen(to[n]) >= sizeof(g_users[0].name)) return deny(err, errn, "Expected a user name (letters, digits, _ . -)");
        n++;
    } while (tk(c) && tk(c)->type == TOK_COMMA && ++c->i);
    if (!at_end(c)) return deny(err, errn, "Unexpected text after RENAME USER");
    for (int i = 0; i < n; i++) {   // ogni coppia vede i nomi come saranno dopo le precedenti (come MySQL)
        bool have = false, taken = false;
        for (int k = 0; k < g_nusers; k++) {
            const char* cur = g_users[k].name;
            for (int j = 0; j < i; j++) if (!strcasecmp(cur, from[j])) cur = to[j];
            have  |= !strcasecmp(cur, from[i]);
            taken |= !strcasecmp(cur, to[i]);
        }
        if (!have) { snprintf(err, errn, "User '%.63s' does not exist", from[i]); return false; }
        if (taken && strcasecmp(from[i], to[i])) { snprintf(err, errn, "User '%.63s' already exists", to[i]); return false; }
        if (session_user && !strcasecmp(session_user, from[i])) return deny(err, errn, "You cannot rename your own user");
    }
    for (int i = 0; i < n; i++) {
        sv_strlcpy(find_user(from[i])->name, sizeof(g_users[0].name), to[i]);
        for (int k = 0; k < g_nusers; k++)            // GRANT r TO u segue il nuovo nome del ruolo
            for (int j = 0; j < g_users[k].nroles; j++)
                if (!strcasecmp(g_users[k].roles[j], from[i])) sv_strlcpy(g_users[k].roles[j], 64, to[i]);
    }
    return save_users() || deny(err, errn, "Cannot write the users file");
}

// CREATE ROLE [IF NOT EXISTS] r [, r2 ...] | DROP ROLE [IF EXISTS] r [, r2 ...]: tutto o niente
static bool role_ddl(Cur* c, bool create, char* err, size_t errn) {
    enum { MAXR = 32 };
    char rn[MAXR][SV_MAX_NAME_LEN];
    int n = 0;
    bool if_ = false;
    if (word(c, "IF")) {
        if ((create && !word(c, "NOT")) || !word(c, "EXISTS")) return deny(err, errn, create ? "Expected IF NOT EXISTS" : "Expected IF EXISTS");
        if_ = true;
    }
    do {
        if (n == MAXR) return deny(err, errn, "Too many roles in one statement (up to 32)");
        if (!name(c, rn[n], sizeof(rn[n])) || !valid_user_name(rn[n])) return deny(err, errn, "Expected a role name (letters, digits, _ . -)");
        n++;
    } while (tk(c) && tk(c)->type == TOK_COMMA && ++c->i);
    if (!at_end(c)) return deny(err, errn, "Unexpected text after the role names");
    for (int i = 0; i < n; i++) {
        User* us = find_user(rn[i]);
        if (create && us && !if_) { snprintf(err, errn, us->flags & UF_ROLE ? "Role '%.63s' already exists" : "'%.63s' is already a user", rn[i]); return false; }
        if (!create && !us && !if_) { snprintf(err, errn, "Role '%.63s' does not exist", rn[i]); return false; }
        if (!create && us && !(us->flags & UF_ROLE)) { snprintf(err, errn, "'%.63s' is a user, not a role: use DROP USER", rn[i]); return false; }
    }
    for (int i = 0; i < n; i++) {
        User* us = find_user(rn[i]);
        if (!create) { if (us) remove_user(us); continue; }
        if (us) continue;                              // IF NOT EXISTS
        if (!(us = add_user(rn[i]))) { save_users(); return deny(err, errn, "Out of memory"); }
        snprintf(us->salt, sizeof(us->salt), "-");     // nessuna password combacia: "-" non è un hash
        snprintf(us->hash, sizeof(us->hash), "-");
        us->flags = UF_ROLE | UF_LOCKED;
    }
    return save_users() || deny(err, errn, "Cannot write the users file");
}

// a arriva a b seguendo i ruoli (anche a == b)? Il limite di profondità chiude i giri scritti a mano nel file
static bool reaches(const User* a, const char* b, int depth) {
    if (!strcasecmp(a->name, b)) return true;
    EACH_ROLE(a, depth, r) if (reaches(r, b, depth + 1)) return true;
    return false;
}
static int below(const User* u, int depth) {      // archi più lunghi sotto u (al più ROLE_DEPTH: basta per dire "troppo")
    int best = 0;
    EACH_ROLE(u, depth, r) { int b = 1 + below(r, depth + 1); if (b > best) best = b; }
    return best;
}
static int above(const char* name, int depth) {   // archi più lunghi da un utente fino a name
    int best = 0;
    for (int i = 0; depth < ROLE_DEPTH && i < g_nusers; i++)
        if (has_role(&g_users[i], name)) { int a = 1 + above(g_users[i].name, depth + 1); if (a > best) best = a; }
    return best;
}

// GRANT r [, r2] TO u [, u2] | REVOKE r [, r2] FROM u [, u2]: tutto o niente (un errore toglie le coppie già date)
enum { MAX_ROLE_LIST = 16 };
static bool role_grant(bool grant, char (*rn)[SV_MAX_NAME_LEN], int nr, char (*un)[SV_MAX_NAME_LEN], int nu, char* err, size_t errn) {
    for (int i = 0; i < nr; i++) {
        bool priv = !strcasecmp(rn[i], "ALL");
        for (int p = 0; p < AUTH_NPRIVS; p++) priv |= !strcasecmp(rn[i], PRIV_NAMES[p]);
        if (priv) return deny(err, errn, "Expected ON *.*, ON db.*, ON db.table or ON table");
        User* r = find_user(rn[i]);
        if (!r || !(r->flags & UF_ROLE)) { snprintf(err, errn, "'%.63s' is not a role: CREATE ROLE first", rn[i]); return false; }
    }
    for (int j = 0; j < nu; j++)
        if (!find_user(un[j])) { snprintf(err, errn, "User '%.63s' does not exist: CREATE USER first", un[j]); return false; }
    int added[MAX_ROLE_LIST * MAX_ROLE_LIST][2], na = 0;
    for (int i = 0; i < nr; i++)
        for (int j = 0; j < nu; j++) {
            User* us = find_user(un[j]);
            const User* r = find_user(rn[i]);
            if (!grant) { drop_role(us, r->name); continue; }   // un ruolo mai dato: niente errore
            if (has_role(us, r->name)) continue;
            const char* why = reaches(r, us->name, 0) ? "it would make a cycle"
                            : above(us->name, 0) + 1 + below(r, 0) > ROLE_DEPTH ? "roles nest at most 4 deep"
                            : !add_role(us, r->name) ? "out of memory" : NULL;
            if (why) {
                snprintf(err, errn, "Cannot grant role '%.63s' to '%.63s': %s", r->name, us->name, why);
                while (na--) drop_role(find_user(un[added[na][1]]), find_user(rn[added[na][0]])->name);
                return false;
            }
            added[na][0] = i;
            added[na++][1] = j;
        }
    return save_users() || deny(err, errn, "Cannot write the users file");
}

bool auth_statement(const void* tokens, const char* session_user, const char* cur_db, void** out) {
    const TokenList* tl = tokens;
    Cur c = { tl, 0 };
    *out = NULL;
    if (!tl || tl->count == 0) return false;
    bool root = !session_user || !session_user[0];
    bool admin = root || auth_is_admin(session_user);
    bool expired = !root && expired_user(session_user);
    char u[SV_MAX_NAME_LEN], pw[256], db[SV_MAX_NAME_LEN], table[SV_MAX_NAME_LEN];

    // LOCK TABLES non fa niente (il motore isola già le transazioni), ma MySQL lo concede solo con LOCK TABLES
    if (word(&c, "LOCK") && (word(&c, "TABLES") || word(&c, "TABLE")) && !admin
        && (expired || !bit_in_db(session_user, cur_db ? cur_db : "", AUTH_LOCK_TABLES))) {
        char m[200];
        snprintf(m, sizeof(m), "Access denied for user '%.63s': LOCK TABLES on %.63s.*", session_user, cur_db ? cur_db : "");
        *out = res_err("%s", expired ? EXPIRED_MSG : m);   // shortcut: guarda solo il database corrente, non le tabelle elencate
        return true;
    }
    c.i = 0;

    // SHOW USERS | SHOW GRANTS [FOR utente]
    if (word(&c, "SHOW")) {
        if (expired && (word(&c, "USERS") || word(&c, "GRANTS"))) { *out = res_err("%s", EXPIRED_MSG); return true; }
        if (word(&c, "USERS")) {
            if (!admin) { *out = res_err("Access denied: only administrators can list users%s", ""); return true; }
            static const char* const N[4] = { "User", "Administrator", "Grants", "Role" };
            QueryResult* r = res_new(4, N);
            for (int i = 0; r && i < g_nusers; i++) {
                char n[16];
                snprintf(n, sizeof(n), "%d", g_users[i].ng);
                const char* v[4] = { g_users[i].name, g_users[i].admin ? "yes" : "no", n, g_users[i].flags & UF_ROLE ? "yes" : "no" };
                res_row(r, v);
            }
            *out = r;
            return true;
        }
        if (word(&c, "GRANTS")) {
            const char* who = session_user;
            if (word(&c, "FOR")) {                       // CURRENT_USER() della sessione desktop: l'amministratore (phpMyAdmin)
                if (root && word(&c, "CURRENT_USER")) { if (tk(&c) && tk(&c)->type == TOK_LPAREN && c.i + 1 < tl->count && tl->tokens[c.i + 1].type == TOK_RPAREN) c.i += 2; }
                else if (!user_ref(&c, session_user, u, sizeof(u))) { *out = res_err("Expected a user name after FOR%s", ""); return true; }
                else who = u;
            }
            if (!at_end(&c)) { *out = res_err("Only SHOW GRANTS [FOR user] is supported%s", ""); return true; }
            static const char* const N[1] = { "Grants" };
            // l'amministratore (sessione desktop o root senza utente con quel nome) ha tutti i privilegi:
            // Adminer e phpMyAdmin chiedono SHOW GRANTS [FOR root] per la pagina dei privilegi
            if (admin && (!who || !who[0] || (!strcasecmp(who, "root") && !find_user(who)))) {
                QueryResult* r = res_new(1, N);
                const char* v[1] = { "GRANT ALL PRIVILEGES ON *.* TO 'root'@'%' WITH GRANT OPTION" };
                if (r) res_row(r, v);
                *out = r;
                return true;
            }
            if (!who || !who[0]) { *out = res_err("SHOW GRANTS needs FOR user (the desktop session is the administrator)%s", ""); return true; }
            if (!admin && strcasecmp(who, session_user)) { *out = res_err("Access denied: you can only see your own grants%s", ""); return true; }
            User* us = find_user(who);
            if (!us) { *out = res_err("User '%.63s' does not exist", who); return true; }
            QueryResult* r = res_new(1, N);
            if (r) grant_rows(r, us);
            *out = r;
            return true;
        }
        return false;
    }

    bool is_create = false, is_alter = false, is_drop = false;
    c.i = 0;
    if (word(&c, "CREATE")) is_create = true;
    else if (word(&c, "ALTER")) is_alter = true;
    else if (word(&c, "DROP")) is_drop = true;
    if (is_create || is_alter || is_drop) {
        bool role = !is_alter && word(&c, "ROLE");
        if (!role && !word(&c, "USER")) return false;
        if (!is_alter && !admin) { *out = res_err("Access denied: only administrators can manage users%s", ""); return true; }
        if (!is_alter && expired) { *out = res_err("%s", EXPIRED_MSG); return true; }
        if (role) {
            char err[300];
            *out = role_ddl(&c, is_create, err, sizeof(err)) ? res_new(0, NULL) : res_err("%s", err);
            return true;
        }
        bool if_exists = false, if_not_exists = false;
        if (word(&c, "IF")) {
            if (word(&c, "NOT")) if_not_exists = true;
            else if_exists = true;
            word(&c, "EXISTS");
        }
        if (!user_ref(&c, session_user, u, sizeof(u))) { *out = res_err("Expected a user name (letters, digits, _ . -)%s", ""); return true; }
        char err[300];
        if (is_drop) {
            if (!at_end(&c)) { *out = res_err("Unexpected text after DROP USER %.63s", u); return true; }
            *out = auth_user_drop(session_user, u, if_exists, err, sizeof(err)) ? res_new(0, NULL) : res_err("%s", err);
            return true;
        }
        AcctOpts o = { NULL, false, ACCT_KEEP };
        if (is_alter && at_end(&c)) { *out = res_err("Expected IDENTIFIED BY, REQUIRE, PASSWORD EXPIRE or ACCOUNT after ALTER USER %.63s", u); return true; }
        bool ok = (!word(&c, "IDENTIFIED") || identified(&c, pw, &o, err, sizeof(err))) && acct_options(&c, &o, err, sizeof(err)) &&
                  user_apply(session_user, u, is_create, if_not_exists, &o, err, sizeof(err));
        memset(pw, 0, sizeof(pw));
        *out = ok ? res_new(0, NULL) : res_err("%s", err);
        return true;
    }

    c.i = 0;
    if (word(&c, "RENAME") && word(&c, "USER")) {
        char err[300];
        if (!admin) *out = res_err("Access denied: only administrators can manage users%s", "");
        else if (expired) *out = res_err("%s", EXPIRED_MSG);
        else *out = rename_users(&c, session_user, err, sizeof(err)) ? res_new(0, NULL) : res_err("%s", err);
        return true;
    }

    // SET ROLE ALL | DEFAULT, SET DEFAULT ROLE ALL TO u [, u2]: i ruoli sono sempre tutti attivi, quindi si accettano
    // solo le forme che non cambiano niente (i client che le mandano dopo il login funzionano)
    c.i = 0;
    if (word(&c, "SET")) {
        bool dflt = word(&c, "DEFAULT");
        if (word(&c, "ROLE")) {
            char err[300] = "";
            if (expired) snprintf(err, sizeof(err), "%s", EXPIRED_MSG);
            else if (dflt ? !(word(&c, "ALL") && word(&c, "TO")) : !(word(&c, "ALL") || word(&c, "DEFAULT")))
                snprintf(err, sizeof(err), "Roles are always all active: only SET ROLE ALL, SET ROLE DEFAULT and SET DEFAULT ROLE ALL TO user are accepted");
            else if (dflt) do {
                if (!user_ref(&c, session_user, u, sizeof(u))) { snprintf(err, sizeof(err), "Expected SET DEFAULT ROLE ALL TO user [, user2 ...]"); break; }
                if (!find_user(u)) { snprintf(err, sizeof(err), "User '%.63s' does not exist", u); break; }
                if (!admin && strcasecmp(u, session_user)) { snprintf(err, sizeof(err), "Access denied: only administrators can set the default roles of other users"); break; }
            } while (tk(&c) && tk(&c)->type == TOK_COMMA && ++c.i);
            if (!err[0] && !at_end(&c)) snprintf(err, sizeof(err), "Unexpected text at the end of the statement");
            *out = err[0] ? res_err("%s", err) : res_new(0, NULL);
            return true;
        }
    }

    // SET PASSWORD [FOR utente] = 'password'
    c.i = 0;
    if (word(&c, "SET") && word(&c, "PASSWORD")) {
        const char* who = session_user;
        if (word(&c, "FOR")) { if (!user_ref(&c, session_user, u, sizeof(u))) { *out = res_err("Expected a user name after FOR%s", ""); return true; } who = u; }
        if (!tk(&c) || tk(&c)->type != TOK_EQ) { *out = res_err("Expected SET PASSWORD [FOR user] = 'password'%s", ""); return true; }
        c.i++;
        if (!tk(&c) || tk(&c)->type != TOK_STRING) { *out = res_err("Expected SET PASSWORD [FOR user] = 'password'%s", ""); return true; }
        sv_strlcpy(pw, sizeof(pw), tk(&c)->text);
        c.i++;
        char err[300];
        AcctOpts o = { pw, false, ACCT_KEEP };
        bool ok = false;
        if (!at_end(&c)) snprintf(err, sizeof(err), "Unexpected text after the password");
        else if (!who || !who[0]) snprintf(err, sizeof(err), "SET PASSWORD needs FOR user (the desktop session has no password)");
        else ok = user_apply(session_user, who, false, false, &o, err, sizeof(err));
        memset(pw, 0, sizeof(pw));
        *out = ok ? res_new(0, NULL) : res_err("%s", err);
        return true;
    }

    // GRANT privilegi ON destinazione TO utente [WITH GRANT OPTION]
    // REVOKE privilegi ON destinazione FROM utente  |  REVOKE GRANT OPTION ON *.* FROM utente
    c.i = 0;
    bool grant = word(&c, "GRANT"), revoke = !grant && word(&c, "REVOKE");
    if (!grant && !revoke) return false;
    if (expired) { *out = res_err("%s", EXPIRED_MSG); return true; }
    if (!admin) { *out = res_err("Access denied: only administrators can grant or revoke%s", ""); return true; }
    unsigned privs = 0;
    bool option_only = false;
    ColSpec cols[MAX_COLSPEC];
    int ncols = 0;
    {   // GRANT r [, r2] TO u [, u2] | REVOKE r [, r2] FROM u [, u2]: una lista di nomi seguita da TO / FROM, senza ON
        int start = c.i, nr = 0, nu = 0;
        char rn[MAX_ROLE_LIST][SV_MAX_NAME_LEN], un[MAX_ROLE_LIST][SV_MAX_NAME_LEN];
        while (nr < MAX_ROLE_LIST && name(&c, rn[nr], sizeof(rn[nr])) && ++nr && tk(&c) && tk(&c)->type == TOK_COMMA) c.i++;
        if (nr && word(&c, grant ? "TO" : "FROM")) {
            char err[300] = "";
            do {
                if (nu == MAX_ROLE_LIST || !user_ref(&c, session_user, un[nu], sizeof(un[nu]))) { snprintf(err, sizeof(err), grant ? "Expected TO user [, user2 ...] (up to 16)" : "Expected FROM user [, user2 ...] (up to 16)"); break; }
                nu++;
            } while (tk(&c) && tk(&c)->type == TOK_COMMA && ++c.i);
            if (!err[0] && grant && word(&c, "WITH")) snprintf(err, sizeof(err), "WITH ADMIN OPTION is not supported: only administrators grant roles");
            else if (!err[0] && !at_end(&c)) snprintf(err, sizeof(err), "Unexpected text at the end of the statement");
            *out = !err[0] && role_grant(grant, rn, nr, un, nu, err, sizeof(err)) ? res_new(0, NULL) : res_err("%s", err);
            return true;
        }
        c.i = start;
    }
    if (revoke && word(&c, "GRANT")) { if (!word(&c, "OPTION")) { *out = res_err("Expected GRANT OPTION%s", ""); return true; } option_only = true; }
    else if (!priv_list(&c, &privs, &option_only, cols, &ncols)) { *out = res_err("Expected privileges: ALL or SELECT, INSERT, UPDATE, DELETE, CREATE, DROP, ALTER, EXECUTE, ALTER ROUTINE, CREATE ROUTINE, CREATE VIEW, SHOW VIEW, TRIGGER, INDEX, REFERENCES, EVENT, LOCK TABLES, CREATE TEMPORARY TABLES, GRANT OPTION; columns as SELECT (a, b)%s", ""); return true; }
    if (!word(&c, "ON")) { *out = res_err("Expected ON *.*, ON db.*, ON db.table or ON table%s", ""); return true; }
    char tag = word(&c, "PROCEDURE") ? AUTH_PROC_TAG : word(&c, "FUNCTION") ? AUTH_FUNC_TAG : (word(&c, "TABLE"), 0);
    if (!target(&c, cur_db, db, table) || (unsigned char)table[0] < ' ') {   // un nome quotato non finge una routine
        *out = res_err("Expected ON *.*, ON db.*, ON db.table or ON table%s", "");
        return true;
    }
    if (tag) {                                         // ALL su una routine: quello che le si può dare
        if (privs == AUTH_ALL) privs = AUTH_EXECUTE | AUTH_ALTER_ROUTINE;
        if (!strcmp(table, "*") || strlen(table) + 2 > SV_MAX_NAME_LEN) { *out = res_err("Expected ON PROCEDURE db.name or ON FUNCTION db.name%s", ""); return true; }
        memmove(table + 1, table, strlen(table) + 1);
        table[0] = tag;
    }
    if (!word(&c, grant ? "TO" : "FROM") || !name(&c, u, sizeof(u))) { *out = res_err(grant ? "Expected TO user%s" : "Expected FROM user%s", ""); return true; }
    bool with_option = false;
    if (grant && word(&c, "WITH")) {
        if (!word(&c, "GRANT") || !word(&c, "OPTION")) { *out = res_err("Expected WITH GRANT OPTION%s", ""); return true; }
        with_option = true;
    }
    if (!at_end(&c)) { *out = res_err("Unexpected text at the end of the statement%s", ""); return true; }
    char err[300];
    bool ok = true;
    if (ncols) ok = !tag && col_grant(grant, db, table, cols, ncols, u, err, sizeof(err));
    if (ncols && tag) snprintf(err, sizeof(err), "Column privileges need ON db.table");
    if (ok && (privs || with_option || option_only || !ncols))
        ok = auth_grant(session_user, grant, privs, db, table, with_option || option_only, u, err, sizeof(err));
    *out = ok ? res_new(0, NULL) : res_err("%s", err);
    return true;
}

// ── controllo degli statement ───────────────────────────────────

typedef struct {
    const char* user;
    const char* db;
    char  ctes[16][SV_MAX_NAME_LEN];
    int   nctes;
    char* err;
    size_t errn;
    bool  ok;
} Chk;

static bool is_cte(Chk* k, const char* t) {
    for (int i = 0; i < k->nctes; i++) if (!strcasecmp(k->ctes[i], t)) return true;
    return false;
}

static void need(Chk* k, unsigned priv, const char* table) {
    if (!k->ok || !table || !table[0] || is_cte(k, table)) return;
    if (!k->db || !k->db[0]) {
        if (auth_privs(k->user, "*", "*") & priv) return;
        snprintf(k->err, k->errn, "No database selected");
        k->ok = false;
        return;
    }
    if (auth_privs(k->user, k->db, table) & priv) return;
    snprintf(k->err, k->errn, "Access denied for user '%.63s': %s on %s.%s", k->user, auth_priv_name(priv), k->db,
             strcmp(table, "*") ? table : "*");
    k->ok = false;
}

bool auth_only_admins(const char* db, const char* table, unsigned privs) {
    for (int i = 0; i < g_nusers; i++)
        if (!g_users[i].admin && (auth_privs(g_users[i].name, db, table) & privs)) return false;
    return true;
}

// la tabella degli endpoint salvati: il suo autore (colonna definer) lo scrive il motore a ogni
// scrittura; cambiarne la struttura (aggiungere o rinominare colonne, riempirla con CREATE ... AS
// SELECT, rinominarci un'altra tabella) permetterebbe di scegliere l'autore, quindi solo gli amministratori
static bool is_endpoints_table(const char* t) { return t && !strcasecmp(t, AUTH_ENDPOINTS_TABLE); }

bool auth_check(const char* user, const ASTNode* stmt, const char* cur_db, char* err, size_t errn) {
    if (!user || !user[0] || !stmt) return true;
    User* u = find_user(user);
    if (!u) { snprintf(err, errn, "User '%.63s' no longer exists", user); return false; }
    // password scaduta: solo SET (i client mandano SET NAMES appena connessi) finché ALTER USER non la cambia
    if ((u->flags & UF_EXPIRED) && stmt->type != NODE_SET) { snprintf(err, errn, "%s", EXPIRED_MSG); return false; }
    if (u->admin) return true;
    bool ep = false;
    if (stmt->type == NODE_CREATE_TABLE && is_endpoints_table(stmt->create_table.table_name)) {
        ep = stmt->create_table.as_select != NULL;
        // una chiave esterna con ON UPDATE CASCADE / SET DEFAULT cambierebbe definer senza passare dal motore
        for (int i = 0; i < stmt->create_table.num_cons && !ep; i++) ep = stmt->create_table.cons[i].kind == CONS_FOREIGN;
    }
    if (stmt->type == NODE_ALTER_TABLE)
        for (const ASTNode* a = stmt; a && !ep; a = a->chain)
            ep = a->type == NODE_ALTER_TABLE && (is_endpoints_table(a->alter_table.table_name) || is_endpoints_table(a->alter_table.new_name));
    if (ep) {
        snprintf(err, errn, "Access denied for user '%.63s': only administrators can change the structure of " AUTH_ENDPOINTS_TABLE, user);
        return false;
    }
    Chk k = { user, cur_db, {{0}}, 0, err, errn, true };
    switch (stmt->type) {
        case NODE_SELECT: case NODE_INSERT: case NODE_UPDATE: case NODE_DELETE: case NODE_EXPLAIN: case NODE_MERGE:
        case NODE_LOAD_DATA:
            // le tabelle lette e scritte si controllano nell'executor, dove vengono aperte
            // (executor_priv_ok): così nessuna forma dello statement (CTE, subquery in SET, RETURNING,
            // ON DUPLICATE KEY UPDATE, JOIN di UPDATE / DELETE, finestre, trigger...) sfugge al controllo
            break;
        case NODE_BEGIN: case NODE_COMMIT: case NODE_ROLLBACK: case NODE_SAVEPOINT: case NODE_ROLLBACK_TO: case NODE_SET:
            break;
        case NODE_USE:                                     // (information_schema: tutti, ognuno vede i suoi database)
            if (strcasecmp(stmt->use_stmt.db_name, "information_schema") && strcasecmp(stmt->use_stmt.db_name, "performance_schema")
                && strcasecmp(stmt->use_stmt.db_name, "sys") && !any_in_db(user, stmt->use_stmt.db_name)) {   // (P4.5: mysql no)
                snprintf(err, errn, "Access denied for user '%.63s' to database '%s'", user, stmt->use_stmt.db_name);
                k.ok = false;
            }
            break;
        case NODE_SHOW: case NODE_DESCRIBE:
            if (stmt->type == NODE_SHOW && !strcmp(stmt->select_stmt.table_name, "CREATE VIEW")) {
                need(&k, AUTH_SHOW_VIEW, stmt->select_stmt.table_alias);
                break;
            }
            if (cur_db && cur_db[0] && !any_in_db(user, cur_db)) {
                snprintf(err, errn, "Access denied for user '%.63s' to database '%s'", user, cur_db);
                k.ok = false;
            }
            break;
        case NODE_CREATE_DB: {
            const char* d = stmt->create_db.db_name;
            if (!(auth_privs(user, d, "*") & AUTH_CREATE)) { snprintf(err, errn, "Access denied for user '%.63s': CREATE on %s.*", user, d); k.ok = false; }
            break;
        }
        case NODE_DROP_DB: {
            const char* d = stmt->drop_db.db_name;
            if (!(auth_privs(user, d, "*") & AUTH_DROP)) { snprintf(err, errn, "Access denied for user '%.63s': DROP on %s.*", user, d); k.ok = false; }
            break;
        }
        case NODE_CREATE_TABLE:
            need(&k, stmt->create_table.temporary ? AUTH_CREATE_TMP : AUTH_CREATE, stmt->create_table.table_name);
            for (int i = 0; i < stmt->create_table.num_cons; i++)
                if (stmt->create_table.cons[i].kind == CONS_FOREIGN) need(&k, AUTH_REFERENCES, stmt->create_table.cons[i].ref_table);
            break;
        case NODE_CREATE_VIEW:  need(&k, AUTH_CREATE_VIEW, stmt->create_view.view_name); break;
        case NODE_DROP_TABLE:   // DROP TABLE a, b, c: il permesso serve su ognuna (prima solo sulla prima)
            need(&k, AUTH_DROP, stmt->drop_table.table_name);
            for (int i = 0; i < stmt->drop_table.nmore; i++) need(&k, AUTH_DROP, stmt->drop_table.more[i]);
            break;
        case NODE_DROP_VIEW:    need(&k, AUTH_DROP, stmt->drop_view.view_name); break;
        case NODE_TRUNCATE:     need(&k, AUTH_DROP, stmt->delete_stmt.table_name); break;
        case NODE_ALTER_TABLE:
            need(&k, AUTH_ALTER, stmt->alter_table.table_name);
            for (const ASTNode* a = stmt; a; a = a->chain)
                if (a->type == NODE_ALTER_TABLE && a->alter_table.has_add && a->alter_table.add->kind == CONS_FOREIGN)
                    need(&k, AUTH_REFERENCES, a->alter_table.add->ref_table);
            break;
        case NODE_CREATE_INDEX: need(&k, AUTH_INDEX, stmt->create_index.table_name); break;
        case NODE_DROP_INDEX:   need(&k, AUTH_INDEX, stmt->drop_index.table_name); break;
        case NODE_CREATE_TRIGGER: need(&k, AUTH_TRIGGER, stmt->create_trigger.table_name); break;
        case NODE_DROP_TRIGGER: need(&k, AUTH_TRIGGER, "*"); break;
        case NODE_CREATE_PROCEDURE: need(&k, AUTH_CREATE_ROUTINE, "*"); break;
        case NODE_TABLE_MAINT:
            for (int i = 0; i < stmt->maint.ntables; i++)
                need(&k, strcmp(stmt->maint.op, "CHECK") && strcmp(stmt->maint.op, "ANALYZE") && strcmp(stmt->maint.op, "CHECKSUM")
                         ? AUTH_ALTER : AUTH_SELECT, stmt->maint.tables[i]);
            break;
        case NODE_DROP_PROCEDURE:
            if (cur_db && cur_db[0] && !auth_routine_ok(user, cur_db, stmt->drop_trigger.name, stmt->drop_trigger.is_function, AUTH_ALTER_ROUTINE)) {
                snprintf(err, errn, "Access denied for user '%.63s': ALTER ROUTINE on %s.%s", user, cur_db, stmt->drop_trigger.name);
                k.ok = false;
            } else if (!cur_db || !cur_db[0]) need(&k, AUTH_ALTER_ROUTINE, "*");   // nessun database: l'errore di need
            break;
        case NODE_EVENT: need(&k, AUTH_EVENT, "*"); break;   // P4.1
        case NODE_CALL:          // le istruzioni della procedura si controllano una per una (auth_hook)
            if (stmt->call.name[0] == '\x1e') break;   // corpo di un evento (pianificatore): conta EVENT, non EXECUTE
            if (!cur_db || !cur_db[0] || !auth_routine_ok(user, cur_db, stmt->call.name, false, AUTH_EXECUTE)) {
                snprintf(err, errn, "Access denied for user '%.63s': EXECUTE on %s.%s", user, cur_db ? cur_db : "", stmt->call.name);
                k.ok = false;
            }
            break;
        default:
            snprintf(err, errn, "Access denied for user '%.63s': this statement needs an administrator", user);
            k.ok = false;
            break;
    }
    return k.ok;
}
