/*
SCOPO: login con utente e password (Authorization: Basic) e freno ai tentativi sbagliati per utente e indirizzo
       (P2.6), usati da HTTP e dal protocollo MySQL. Diviso da server.c (CR-M6).
*/
#ifdef _WIN32
  #define _CRT_RAND_S
#endif
#include "server_int.h"

// ── login con utente e password (Authorization: Basic) ─────────

static int b64v(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static size_t b64_decode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    unsigned acc = 0;
    int bits = 0;
    for (; *in && *in != '='; in++) {
        int v = b64v(*in);
        if (v < 0) { if (*in == ' ') continue; return 0; }
        acc = (acc << 6 | (unsigned)v) & 0xFFFFu;        // bastano gli ultimi 16 bit
        bits += 6;
        if (bits >= 8) { bits -= 8; if (n + 1 >= cap) return 0; out[n++] = (char)((acc >> bits) & 0xFF); }
    }
    out[n] = '\0';
    return n;
}

// le credenziali giuste si ricordano per un minuto (l'hash della password è volutamente lento);
// chiave = SHA-256 di "utente:password", mai la password. Una password cambiata smette di valere
// entro un minuto, un utente eliminato subito (la query controlla che esista)
#define LOGIN_CACHE 16
#define LOGIN_TTL_MS (60 * 1000)
// ver: versione degli utenti quando il login è entrato in cache; una modifica qualsiasi (ALTER USER, DROP USER,
// GRANT...) invalida tutte le voci, così una password cambiata non vale più nemmeno per un minuto
static struct { uint8_t key[32]; char user[64]; double until; unsigned long ver; } g_login_cache[LOGIN_CACHE];

// ── tentativi di login sbagliati (P2.6) ─────────────────────────
// Per coppia utente + indirizzo: i primi LOGIN_FREE_FAILS errori non costano niente (errori di battitura), poi
// ogni errore raddoppia l'attesa prima del prossimo tentativo (1 s, 2 s, 4 s, ... fino a 5 minuti). Durante
// l'attesa i tentativi si rifiutano senza calcolare l'hash; un login riuscito azzera il conto.
// Anche per indirizzo da solo (P3.11), con più errori gratis: con 64 voci e solo la coppia utente + indirizzo,
// chi provava password per "root" alternandole con 64 nomi inventati faceva uscire la voce di root dalla
// tabella e il conto ripartiva da zero a ogni giro, senza mai aspettare.
#define LOGIN_FREE_FAILS 5
#define LOGIN_FREE_FAILS_ADDR 20
#define LOGIN_MAX_WAIT_MS (5 * 60 * 1000)

static uint64_t login_key(const char* user, const char* addr) {
    uint64_t h = 1469598103934665603ull;
    for (const char* p = user ? user : ""; *p; p++) h = (h ^ (uint8_t)tolower((unsigned char)*p)) * 1099511628211ull;
    h = (h ^ 0xff) * 1099511628211ull;
    for (const char* p = addr ? addr : ""; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
    return h | 1;
}

#define LOGIN_FORGET_MS (15 * 60 * 1000)      // un conto fermo da 15 minuti si dimentica

// chiave del solo indirizzo (un utente che nessuno può chiamare così: '\x01'). Non per la macchina stessa:
// lì girano tutte le app di sviluppo, e una con la password sbagliata in un ciclo bloccherebbe le altre
static bool login_loopback(const char* a) {
    return a && (!strncmp(a, "127.", 4) || !strcmp(a, "::1") || !strncmp(a, "::ffff:127.", 11));
}
static uint64_t login_addr_key(const char* addr) { return login_loopback(addr) ? 0 : login_key("\x01", addr); }

static double login_wait_of(SvServer* s, uint64_t k, double now) {
    for (int i = 0; i < LOGIN_SLOTS; i++)
        if (s->login_fail[i].key == k) return s->login_fail[i].until > now ? s->login_fail[i].until - now : 0;
    return 0;
}

// millisecondi da aspettare prima di poter riprovare (0 = si può): la coppia utente + indirizzo o l'indirizzo
double login_blocked(SvServer* s, const char* user, const char* addr) {
    double now = now_ms();
    mx_lock(&s->conn_mx);
    uint64_t ka = login_addr_key(addr);
    double a = login_wait_of(s, login_key(user, addr), now), b = ka ? login_wait_of(s, ka, now) : 0;
    mx_unlock(&s->conn_mx);
    return a > b ? a : b;
}

// conta un errore sulla voce k (creata se manca): free errori gratis, poi l'attesa raddoppia
static void login_count(SvServer* s, uint64_t k, int free_fails, double now) {
    int slot = -1;
    for (int i = 0; i < LOGIN_SLOTS && slot < 0; i++) if (s->login_fail[i].key == k) slot = i;
    if (slot >= 0 && now - s->login_fail[slot].last > LOGIN_FORGET_MS) s->login_fail[slot].fails = 0;
    if (slot < 0) {
        // una voce libera, altrimenti quella meno recente fra le non bloccate: una voce che sta facendo
        // aspettare qualcuno esce solo se lo fanno tutte (servono LOGIN_SLOTS coppie bloccate insieme)
        int best = -1;
        for (int i = 0; i < LOGIN_SLOTS; i++) {
            if (!s->login_fail[i].key) { best = i; break; }
            bool blocking = s->login_fail[i].until > now;
            if (best < 0) { best = i; continue; }
            bool best_blocking = s->login_fail[best].until > now;
            if ((best_blocking && !blocking) || (best_blocking == blocking && s->login_fail[i].last < s->login_fail[best].last)) best = i;
        }
        slot = best;
        memset(&s->login_fail[slot], 0, sizeof(s->login_fail[slot]));
        s->login_fail[slot].key = k;
    }
    int f = ++s->login_fail[slot].fails;
    s->login_fail[slot].last = now;
    if (f >= free_fails) {
        int sh = f - free_fails;
        double wait = sh >= 20 ? LOGIN_MAX_WAIT_MS : 1000.0 * (double)(1u << sh);
        s->login_fail[slot].until = now + (wait > LOGIN_MAX_WAIT_MS ? LOGIN_MAX_WAIT_MS : wait);
    }
}

void login_failed(SvServer* s, const char* user, const char* addr) {
    double now = now_ms();
    mx_lock(&s->conn_mx);
    login_count(s, login_key(user, addr), LOGIN_FREE_FAILS, now);
    uint64_t ka = login_addr_key(addr);
    if (ka) login_count(s, ka, LOGIN_FREE_FAILS_ADDR, now);
    mx_unlock(&s->conn_mx);
}

// azzera solo la coppia: il conto dell'indirizzo resta (un account valido non cancella i tentativi sugli altri)
void login_succeeded(SvServer* s, const char* user, const char* addr) {
    uint64_t k = login_key(user, addr);
    mx_lock(&s->conn_mx);
    for (int i = 0; i < LOGIN_SLOTS; i++) if (s->login_fail[i].key == k) memset(&s->login_fail[i], 0, sizeof(s->login_fail[i]));
    mx_unlock(&s->conn_mx);
}

bool basic_login(SvServer* s, const char* b64, const char* client, char* user, size_t un, double* wait) {
    char dec[400];
    if (!b64_decode(b64, dec, sizeof(dec))) return false;
    char* colon = strchr(dec, ':');
    if (!colon) return false;
    *colon = '\0';
    uint8_t key[32];
    *colon = ':';
    auth_sha256(dec, strlen(dec), key);
    *colon = '\0';
    unsigned long uver = db_users_version();
    double now = now_ms();
    mx_lock(&s->conn_mx);
    for (int i = 0; i < LOGIN_CACHE; i++)
        if (g_login_cache[i].until > now && g_login_cache[i].ver == uver && !memcmp(g_login_cache[i].key, key, 32) &&
            !strcmp(g_login_cache[i].user, dec)) {
            snprintf(user, un, "%s", dec);
            mx_unlock(&s->conn_mx);
            return true;
        }
    mx_unlock(&s->conn_mx);
    *wait = login_blocked(s, dec, client);
    if (*wait > 0) { memset(colon + 1, 0, strlen(colon + 1)); return false; }   // troppi errori: non si prova nemmeno
    bool ok = db_login(dec, colon + 1);
    memset(colon + 1, 0, strlen(colon + 1));
    if (!ok) {
        login_failed(s, dec, client);
        sleep_ms(300);                           // rallenta i tentativi di indovinare la password
        return false;
    }
    login_succeeded(s, dec, client);
    snprintf(user, un, "%s", dec);
    mx_lock(&s->conn_mx);
    int slot = 0;
    for (int i = 1; i < LOGIN_CACHE; i++) if (g_login_cache[i].until < g_login_cache[slot].until) slot = i;
    memcpy(g_login_cache[slot].key, key, 32);
    snprintf(g_login_cache[slot].user, sizeof(g_login_cache[slot].user), "%s", dec);
    g_login_cache[slot].until = now + LOGIN_TTL_MS;
    g_login_cache[slot].ver = uver;
    mx_unlock(&s->conn_mx);
    return true;
}

